#include "renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

#include "stb_image.h"

static constexpr float Vision_kMaskSize = 192.f; // person mask resolution (vision.h kMaskSize)

// Convention everywhere: texture y = 0 is the top of the picture, and so is framebuffer row 0.

static const char* kVertex = R"(#version 330 core
uniform vec4 uRect; // x0, y0, x1, y1 in NDC
out vec2 vUv;
void main() {
    vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1);
    vUv = c;
    gl_Position = vec4(mix(uRect.xy, uRect.zw, c), 0.0, 1.0);
}
)";

// YUV -> RGB, rotated upright.
static const char* kConvert = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D texY, texU, texV;
uniform int uTurns; uniform bool uNv12; uniform mat3 uMat; uniform vec3 uOff;
void main() {
    vec2 p = vUv, s = p;
    if (uTurns == 1) s = vec2(p.y, 1.0 - p.x);
    else if (uTurns == 2) s = vec2(1.0 - p.x, 1.0 - p.y);
    else if (uTurns == 3) s = vec2(1.0 - p.y, p.x);
    float y = texture(texY, s).r;
    vec2 uv = uNv12 ? texture(texU, s).rg : vec2(texture(texU, s).r, texture(texV, s).r);
    o = vec4(clamp(uMat * (vec3(y, uv) - uOff), 0.0, 1.0), 1.0);
}
)";

// Night mode: blend into the running average, but follow quickly wherever the picture really changed.
static const char* kNight = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D cur, hist; uniform vec2 texel; uniform float strength;
float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
float box(sampler2D t) { // 3x3 luma average, 2 px apart: noise averages out, real motion doesn't
    float s = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) s += lum(texture(t, vUv + vec2(x, y) * texel * 2.0).rgb);
    return s / 9.0;
}
void main() {
    vec3 c = texture(cur, vUv).rgb, h = texture(hist, vUv).rgb;
    float motion = abs(box(cur) - box(hist));
    float keep = mix(0.0, 0.9, strength);               // how much history a still pixel keeps
    float a = clamp((1.0 - keep) + smoothstep(0.035, 0.11, motion), 0.0, 1.0);
    o = vec4(mix(h, c, a), 1.0);
}
)";

static const char* kDown = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src; uniform vec2 texel;
void main() { // 4 bilinear taps = 16 texels: a clean 4x reduction
    o = 0.25 * (texture(src, vUv + texel * vec2(-1, -1)) + texture(src, vUv + texel * vec2(1, -1))
              + texture(src, vUv + texel * vec2(-1, 1)) + texture(src, vUv + texel * vec2(1, 1)));
}
)";

static const char* kGauss = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src; uniform vec2 dir;
void main() { // 9-tap gaussian using linear sampling (5 fetches)
    vec4 c = texture(src, vUv) * 0.2270270270;
    c += (texture(src, vUv + dir * 1.3846153846) + texture(src, vUv - dir * 1.3846153846)) * 0.3162162162;
    c += (texture(src, vUv + dir * 3.2307692308) + texture(src, vUv - dir * 3.2307692308)) * 0.0702702703;
    o = c;
}
)";

// Mask motion, step 1. The person mask is a few frames old by the time it arrives (picture readback, the ML
// worker), so anything that moved since would leave the effect behind as a halo. Block matching between the
// newest picture and the one the mask was made from (both at mask size): for each block, where it was then.
// Out: offset in mask texels (rg, +-44 mapped to 0..1), match error (b).
static const char* kFlow = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D now, then; uniform vec2 tx;
const int R = 40; // a fifth of the picture: a head turned fast while the mask is ~6 frames old
float cost(vec2 uv, vec2 off, float lod, float sp) {
    float c = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec2 p = uv + vec2(x, y) * sp * tx;
            vec3 d = textureLod(now, p, lod).rgb - textureLod(then, p + off * tx, lod).rgb;
            c += abs(d.r) + abs(d.g) + abs(d.b);
        }
    return c / 27.0 + 0.0008 * length(off); // flat areas match anywhere: prefer no motion there
}
void main() {
    // Coarse to fine: the whole range on an eighth-size picture, then a refinement at each finer size.
    vec2 best = vec2(0.0);
    float bc = cost(vUv, best, 3.0, 8.0);
    for (int y = -R; y <= R; y += 8)
        for (int x = -R; x <= R; x += 8) {
            float c = cost(vUv, vec2(x, y), 3.0, 8.0);
            if (c < bc) { bc = c; best = vec2(x, y); }
        }
    vec2 b0 = best;
    bc = cost(vUv, b0, 2.0, 4.0);
    for (int y = -4; y <= 4; y += 4)
        for (int x = -4; x <= 4; x += 4) {
            float c = cost(vUv, b0 + vec2(x, y), 2.0, 4.0);
            if (c < bc) { bc = c; best = b0 + vec2(x, y); }
        }
    b0 = best;
    bc = cost(vUv, b0, 1.0, 2.0);
    for (int y = -2; y <= 2; y += 2)
        for (int x = -2; x <= 2; x += 2) {
            float c = cost(vUv, b0 + vec2(x, y), 1.0, 2.0);
            if (c < bc) { bc = c; best = b0 + vec2(x, y); }
        }
    b0 = best;
    bc = cost(vUv, b0, 0.0, 2.0);
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            float c = cost(vUv, b0 + vec2(x, y), 0.0, 2.0);
            if (c < bc) { bc = c; best = b0 + vec2(x, y); }
        }
    o = vec4((best + 44.0) / 88.0, min(bc * 4.0, 1.0), 1.0);
}
)";

// Mask motion, step 1b: how the person as a whole moved. For every whole-texel shift up to +-40, how well the
// person in the old picture lands on the new one (sparse samples over the old mask); kPick takes the best.
// Blocks on skin or plain clothes can match the wrong spot; this answer is safe for them and moves the face box.
static const char* kShift = R"(#version 330 core
out vec4 o;
uniform sampler2D now, then, mask;
float shiftError(vec2 off) {
    vec2 tx = 1.0 / vec2(textureSize(now, 0));
    float e = 0.0, n = 0.0;
    for (int y = 0; y < 24; y++)
        for (int x = 0; x < 24; x++) {
            vec2 p = (vec2(x, y) + 0.5) / 24.0; // a spot in the old picture
            if (texture(mask, p).r < 0.6) continue;
            vec3 d = textureLod(then, p, 1.0).rgb - textureLod(now, p - off * tx, 1.0).rgb;
            e += abs(d.r) + abs(d.g) + abs(d.b);
            n += 1.0;
        }
    return n > 8.0 ? e / (3.0 * n) : 1.0;
}
#ifdef PICK
uniform sampler2D shifts;
void main() {
    float best = 1e9;
    vec2 off = vec2(0.0);
    for (int y = 0; y < 41; y++)
        for (int x = 0; x < 41; x++) {
            vec2 d = (vec2(x, y) - 20.0) * 2.0;
            float e = texelFetch(shifts, ivec2(x, y), 0).r * 0.25 + 0.0004 * length(d);
            if (e < best) { best = e; off = d; }
        }
    vec2 c = off;
    for (int i = 0; i < 9; i++) { // the in-between texels around the best
        vec2 d = c + vec2(i % 3 - 1, i / 3 - 1);
        if (i == 4) continue;
        float e = shiftError(d) + 0.0004 * length(d);
        if (e < best) { best = e; off = d; }
    }
    o = vec4((off + 44.0) / 88.0, best < 0.22 ? 1.0 : 0.0, 1.0); // b = found the body
}
#else
void main() { // every other texel up to +-40
    o = vec4(min(shiftError((floor(gl_FragCoord.xy) - 20.0) * 2.0) * 4.0, 1.0), 0.0, 0.0, 1.0); // x4: finer 8-bit steps
}
#endif
)";

// Mask motion, step 2: per mask texel, decide where it was in the mask's picture - with the body, with its own
// block or a neighbour's, or standing still - by which fits this texel best (keeps the person's edge sharp where
// the body and the backdrop move differently), and fetch the mask from there.
static const char* kWarp = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D now, then, flow, mask, body; uniform vec2 tx;
const float R1 = 44.0;
float fit(vec2 off) { // 3x3 texels: how well the old picture at uv+off matches the new one at uv
    float e = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec3 d = texture(now, vUv + vec2(x, y) * tx).rgb - texture(then, vUv + (vec2(x, y) + off) * tx).rgb;
            e += abs(d.r) + abs(d.g) + abs(d.b);
        }
    return e / 27.0;
}
void main() {
    ivec2 fs = textureSize(flow, 0);
    ivec2 fc = ivec2(vUv * vec2(fs));
    vec4 bm = texelFetch(body, ivec2(0), 0);
    vec2 b = bm.rg * (2.0 * R1) - R1;
    // Far from the person (no mask here, where the body came from, or where this block came from): backdrop.
    vec2 own = texelFetch(flow, fc, 0).rg * (2.0 * R1) - R1;
    if (max(max(texture(mask, vUv).r, texture(mask, vUv + b * tx).r), texture(mask, vUv + own * tx).r) < 0.01 &&
        max(texture(mask, vUv + vec2(6.0, 0.0) * tx).r, texture(mask, vUv - vec2(6.0, 0.0) * tx).r) < 0.01) {
        o = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    // The body's own motion (fine-tuned by a texel): right for nearly all of the person, never blotchy.
    vec2 bodyOff = vec2(0.0);
    float bodyE = 1e9;
    if (bm.b > 0.5) {
        for (int i = 0; i < 9; i++) {
            vec2 off = b + vec2(i % 3 - 1, i / 3 - 1);
            float e = fit(off);
            if (e < bodyE) { bodyE = e; bodyOff = off; }
        }
    }
    // The blocks' own motion (this one or a neighbour's), and standing still (a webcam's backdrop doesn't move):
    // for what moves differently from the body - the backdrop showing up behind it, a hand. Kept apart by what
    // they say: "backdrop" (lands outside the old mask) or "person" (lands inside it).
    vec2 bgOff = vec2(0.0), pOff = bodyOff;
    float bgE = 1e9, pE = bodyE;
    for (int i = 0; i < 10; i++) {
        ivec2 n = i == 9 ? ivec2(0) : ivec2(i % 3 - 1, i / 3 - 1);
        vec2 off = i == 9 ? vec2(0.0) : texelFetch(flow, clamp(fc + n, ivec2(0), fs - 1), 0).rg * (2.0 * R1) - R1;
        float e = fit(off) + 0.004 * float(abs(n.x) + abs(n.y));
        if (texture(mask, vUv + off * tx).r > 0.5) {
            // Putting the person somewhere the body doesn't explain takes a really good fit, and the further from
            // the body's motion the better it must be (a head turns, it doesn't fly the other way): where the
            // backdrop just came out from behind someone, a wall the colour of skin would otherwise fit "the face
            // stayed here" and paint them back in.
            if (bm.b > 0.5) e += 0.004 * length(off - b);
            if (e < 0.06 && e < pE - 0.03) { pE = e; pOff = off; }
        } else if (e < bgE) {
            bgE = e;
            bgOff = off;
        }
    }
    // Close calls go to the backdrop: light spilt onto the wall (say a skin-coloured patch of it next to the head,
    // which fits the body's motion by chance) shows far more than a slightly tight edge. Unless the person fits
    // really well: then a patch of wall that happens to match a cheek must do clearly better.
    vec2 off = bgE < pE + (pE < 0.03 ? -0.012 : 0.005) ? bgOff : pOff;
    float m = texture(mask, vUv + off * tx).r;
    o = vec4(m, 0.0, 0.0, 1.0);
}
)";

// Background: refine the low-res person mask against the full-res picture (joint bilateral), then mix.
static const char* kComposite = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D cur, back, mask; uniform vec2 maskTexel; uniform bool useImage; uniform vec4 imgRect;
void main() {
    vec3 c = texture(cur, vUv).rgb;
    float sum = 0.0, wsum = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec2 uv = vUv + vec2(x, y) * maskTexel;
            vec3 n = texture(cur, uv).rgb;
            float w = exp(-dot(n - c, n - c) * 40.0) * exp(-float(x * x + y * y) * 0.5);
            sum += texture(mask, uv).r * w;
            wsum += w;
        }
    float m = smoothstep(0.3, 0.7, sum / max(wsum, 1e-4));
    vec3 b = useImage ? texture(back, imgRect.xy + vUv * imgRect.zw).rgb : texture(back, vUv).rgb;
    o = vec4(mix(b, c, m), 1.0);
}
)";

// Studio light: relights the person as if a soft lamp stood in front of them. No depth camera, so the shape
// comes from what the ML already gives: the person mask (its edges bend the body's normals) and the face box
// (an ellipsoid for the head). Steps: expose the person for the face, take the room's uneven light off the
// head, shade with a wrapped key light, add a thin rim light on the side away from the key, lower the
// backdrop a little. Gains act on luminance with a soft shoulder, so
// colour stays and highlights don't clip.
static const char* kStudio = R"(#version 330 core
in vec2 vUv; out vec4 o;
uniform sampler2D cur, low, mask, body;
uniform float strength, keyX, aspect, faceW;
uniform vec4 face0; // x, y, w, h of the face box, 0..1, top-left origin (like vUv here)
uniform vec2 maskTexel;
uniform bool motion; // the mask was moved to this picture; body = how the person moved since the face was found
float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
float M(vec2 uv) { return smoothstep(0.2, 0.8, texture(mask, uv).r); }
void main() {
    vec3 c = texture(cur, vUv).rgb;
    vec4 face = face0;
    if (motion) { // the face was found in the mask's picture: move it along with the body
        vec4 bm = texelFetch(body, ivec2(0), 0);
        if (bm.b > 0.5) face.xy -= (bm.rg * 88.0 - 44.0) * maskTexel / 0.6;
    }
    // The mask is coarse (192 px): snap its edge to the picture's edges, as the background composite does,
    // or the light spills onto the backdrop as a halo.
    float sum = 0.0, wsum = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec2 uv = vUv + vec2(x, y) * maskTexel;
            vec3 nb = texture(cur, uv).rgb;
            float w = exp(-dot(nb - c, nb - c) * 40.0) * exp(-float(x * x + y * y) * 0.5);
            sum += texture(mask, uv).r * w;
            wsum += w;
        }
    float m = smoothstep(0.35, 0.75, sum / max(wsum, 1e-4));
    // Body shape from the mask: wide gradient for the normals, narrow one for the rim.
    vec2 r = vec2(0.035 / aspect, 0.035), r2 = r * 0.3;
    vec2 g = vec2(M(vUv + vec2(r.x, 0)) - M(vUv - vec2(r.x, 0)), M(vUv + vec2(0, r.y)) - M(vUv - vec2(0, r.y)));
    vec2 g2 = vec2(M(vUv + vec2(r2.x, 0)) - M(vUv - vec2(r2.x, 0)), M(vUv + vec2(0, r2.y)) - M(vUv - vec2(0, r2.y)));
    vec3 n = normalize(vec3(-g * 1.6, 1.0));
    // Head: an ellipsoid over the face box (x right, y down, z towards the camera).
    vec2 fc = face.xy + face.zw * vec2(0.5, 0.47);
    vec2 d = (vUv - fc) / max(face.zw * vec2(0.62, 0.66), vec2(1e-4));
    float dl = length(d);
    if (faceW > 0.0 && dl < 1.0) {
        vec3 nf = vec3(d * 0.85, sqrt(max(1.0 - dot(d * 0.85, d * 0.85), 0.0)));
        n = normalize(mix(n, normalize(nf), smoothstep(1.0, 0.6, dl) * faceW));
    }
    vec3 L = normalize(vec3(keyX * 0.6, -0.5, 0.75));
    float shade = clamp((dot(n, L) + 0.55) / 1.55, 0.0, 1.0);
    float keyGain = mix(0.8, 1.18, shade);
    // Exposure: bring the face to a studio level (one gain for the whole person, so dark clothes stay dark).
    // Evenness: only across the head, divide out the room's light (very blurred picture vs the face's mean),
    // which lifts the half of the face away from the window.
    float lowL = max(luma(texture(low, vUv).rgb), 0.02);
    float faceL = max(luma(texture(low, fc).rgb), 0.02);
    float expo = mix(1.0, clamp(0.5 / faceL, 0.75, 2.4), faceW);
    float head = faceW * smoothstep(1.45, 0.95, dl);
    float even = mix(1.0, pow(clamp(faceL / lowL, 0.6, 2.2), 0.9), head);
    float s = clamp(strength, 0.0, 1.0);
    float gain = mix(1.0, expo * even * keyGain, s * m) * mix(1.0, 0.8, s * (1.0 - m));
    float Y = luma(c), Yo = Y * gain;
    if (Yo > 0.78) Yo = 0.78 + 0.22 * (1.0 - exp(-(Yo - 0.78) / 0.22));
    Yo = mix(Yo, Yo * Yo * (3.0 - 2.0 * Yo), 0.3 * s * m); // a little contrast back, so even light doesn't look flat
    vec3 outc = c * (Yo / max(Y, 1e-3));
    float mx = max(max(outc.r, outc.g), outc.b);
    if (mx > 1.0) outc /= mx;
    // Rim: thin edge of the person, on the side away from the key, from above.
    float edge = clamp(length(g2) * 1.8, 0.0, 1.0) * m;
    vec2 outward = -g2 / max(length(g2), 1e-4);
    float side = clamp(dot(outward, normalize(vec2(-keyX * 0.8, -0.6))), 0.0, 1.0);
    outc += vec3(1.0, 0.96, 0.9) * edge * side * 0.16 * s;
    // A touch of warm studio light on the person.
    outc *= mix(vec3(1.0), vec3(1.025, 1.0, 0.965), s * m);
    o = vec4(clamp(outc, 0.0, 1.0), 1.0);
}
)";

// Skin smoothing: edge-preserving blur, only where the colour looks like skin.
static const char* kSmooth = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src; uniform vec2 texel; uniform float strength;
void main() {
    vec3 c = texture(src, vUv).rgb;
    // Local average first: both the skin test and the edge weights use it, so grain can't fool them.
    vec3 k = c;
    for (int i = 0; i < 8; i++) {
        float a = float(i) * 0.7853982;
        k += texture(src, vUv + vec2(cos(a), sin(a)) * texel * 2.0).rgb;
    }
    k /= 9.0;
    vec3 sum = c; float wsum = 1.0;
    for (int i = 0; i < 8; i++) {
        float a = float(i) * 0.7853982 + 0.3926991;
        for (int r = 1; r <= 3; r++) {
            vec2 off = vec2(cos(a + float(r)), sin(a + float(r))) * texel * float(r) * 3.0;
            vec3 n = texture(src, vUv + off).rgb;
            float w = exp(-dot(n - k, n - k) * 45.0);
            sum += n * w; wsum += w;
        }
    }
    vec3 smoothed = sum / max(wsum, 1e-4);
    float Y = dot(k, vec3(0.299, 0.587, 0.114));
    float cb = 0.5 + (k.b - Y) * 0.564, cr = 0.5 + (k.r - Y) * 0.713;
    float skin = smoothstep(0.0, 0.03, 0.09 - abs(cb - 0.43)) * smoothstep(0.0, 0.03, 0.07 - abs(cr - 0.585));
    o = vec4(mix(c, smoothed, skin * strength), 1.0);
}
)";

// Sharpen, then brightness / contrast / saturation / warmth, then a look.
static const char* kColor = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src; uniform vec2 texel;
uniform float sharpen, brightness, contrast, saturation, warmth, lookAmount; uniform int look;
float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
vec3 sat(vec3 c, float s) { return mix(vec3(luma(c)), c, s); }
vec3 applyLook(vec3 c) {
    if (look == 1) return sat(c * vec3(1.06, 1.0, 0.90), 1.05);                       // warm
    if (look == 2) return c * vec3(0.93, 1.0, 1.07);                                   // cool
    if (look == 3) {                                                                    // film
        c = 0.04 + c * 0.94; c = c * c * (3.0 - 2.0 * c) * 0.35 + c * 0.65;
        float l = luma(c);
        return sat(c + mix(vec3(-0.02, 0.01, 0.04), vec3(0.04, 0.01, -0.03), l), 0.9);
    }
    if (look == 4) return clamp(sat((c - 0.5) * 1.1 + 0.5, 1.35), 0.0, 1.0);          // vivid
    if (look == 5) return sat(0.08 + c * 0.86, 0.75);                                  // fade
    if (look == 6) { float l = luma(c); l = clamp((l - 0.5) * 1.12 + 0.5, 0.0, 1.0); return vec3(l); } // b&w
    return c;
}
void main() {
    vec3 c = texture(src, vUv).rgb;
    if (sharpen > 0.0) {
        vec3 b = (texture(src, vUv + vec2(texel.x, 0)).rgb + texture(src, vUv - vec2(texel.x, 0)).rgb
                + texture(src, vUv + vec2(0, texel.y)).rgb + texture(src, vUv - vec2(0, texel.y)).rgb) * 0.25;
        c = clamp(c + (c - b) * sharpen * 2.0, 0.0, 1.0);
    }
    c += brightness * 0.25;
    c = (c - 0.5) * (1.0 + contrast * 0.6) + 0.5;
    c = sat(c, 1.0 + saturation);
    c *= vec3(1.0 + warmth * 0.08, 1.0, 1.0 - warmth * 0.10);
    c = clamp(c, 0.0, 1.0);
    if (look > 0) c = mix(c, clamp(applyLook(c), 0.0, 1.0), lookAmount);
    o = vec4(c, 1.0);
}
)";

// Crop + mirror/flip into the letterboxed output.
static const char* kOutput = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src; uniform vec4 crop; uniform bool mirror, flip, hasFrame;
void main() {
    if (!hasFrame) { o = vec4(0.055, 0.055, 0.07, 1.0); return; }
    vec2 p = vUv;
    if (flip) p.y = 1.0 - p.y;
    if (mirror) p.x = 1.0 - p.x;
    o = vec4(texture(src, crop.xy + p * (crop.zw - crop.xy)).rgb, 1.0);
}
)";

// Still picture for pause / reconnect: blurred and dimmed snapshot, plus the badge (premultiplied RGBA).
static const char* kHold = R"(#version 330 core
in vec2 vUv; out vec4 o; uniform sampler2D src, blurred, badge; uniform float blurMix, dim;
uniform vec4 rect; uniform bool hasBadge;
void main() {
    vec3 c = mix(texture(src, vUv).rgb, texture(blurred, vUv).rgb, blurMix) * (1.0 - dim);
    if (hasBadge && vUv.x >= rect.x && vUv.x <= rect.z && vUv.y >= rect.y && vUv.y <= rect.w) {
        vec2 b = (vUv - rect.xy) / (rect.zw - rect.xy);
        b.y = 1.0 - b.y; // the badge was drawn top-down by ImGui, the output is stored top row first
        vec4 t = texture(badge, b);
        c = c * (1.0 - t.a) + t.rgb;
    }
    o = vec4(c, 1.0);
}
)";

static GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        fprintf(stderr, "shader: %s\n", log);
    }
    return s;
}

static GLuint makeTex(GLenum filter = GL_LINEAR) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

void Renderer::Target::ensure(int nw, int nh, GLenum filter) {
    if (nw == w && nh == h && fbo) return;
    w = nw;
    h = nh;
    if (!tex) tex = makeTex(filter);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (!fbo) glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::Target::release() {
    if (fbo) glDeleteFramebuffers(1, &fbo);
    if (tex) glDeleteTextures(1, &tex);
    fbo = tex = 0;
    w = h = 0;
}

Renderer::Program Renderer::build(const char* fragment) {
    Program p;
    GLuint vs = compile(GL_VERTEX_SHADER, kVertex), fs = compile(GL_FRAGMENT_SHADER, fragment);
    p.id = glCreateProgram();
    glAttachShader(p.id, vs);
    glAttachShader(p.id, fs);
    glLinkProgram(p.id);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

bool Renderer::init() {
    convert_ = build(kConvert);
    night_ = build(kNight);
    down_ = build(kDown);
    gauss_ = build(kGauss);
    composite_ = build(kComposite);
    studio_ = build(kStudio);
    flow_ = build(kFlow);
    warp_ = build(kWarp);
    shift_ = build(kShift);
    pick_ = build((std::string(kShift).insert(std::string(kShift).find('\n') + 1, "#define PICK\n")).c_str());
    smooth_ = build(kSmooth);
    color_ = build(kColor);
    output_ = build(kOutput);
    hold_prog_ = build(kHold);
    glUseProgram(convert_.id);
    glUniform1i(convert_.loc("texY"), 0);
    glUniform1i(convert_.loc("texU"), 1);
    glUniform1i(convert_.loc("texV"), 2);
    glUseProgram(night_.id);
    glUniform1i(night_.loc("cur"), 0);
    glUniform1i(night_.loc("hist"), 1);
    glUseProgram(composite_.id);
    glUniform1i(composite_.loc("cur"), 0);
    glUniform1i(composite_.loc("back"), 1);
    glUniform1i(composite_.loc("mask"), 2);
    glGenVertexArrays(1, &vao_);
    texY_ = makeTex();
    texU_ = makeTex();
    texV_ = makeTex();
    maskTex_ = makeTex();
    maskSrcTex_ = makeTex();
    GLint ok = 0;
    glGetProgramiv(output_.id, GL_LINK_STATUS, &ok);
    return ok != 0;
}

void Renderer::shutdown() {
    unmapReadback();
    unmapAnalysis();
    if (fence_) glDeleteSync(fence_);
    if (afence_) glDeleteSync(afence_);
    if (pbo_) glDeleteBuffers(1, &pbo_);
    if (apbo_) glDeleteBuffers(1, &apbo_);
    for (Target* t : {&work_, &tmp_, &hist_, &histNext_, &q1_, &q2_, &analysis_, &out_, &glassA_, &glassB_, &glass_, &hold_, &badge_, &small_, &flowT_, &moved_, &bodyT_, &shiftT_}) t->release();
    GLuint t[6] = {texY_, texU_, texV_, maskTex_, bgTex_, maskSrcTex_};
    glDeleteTextures(6, t);
    glDeleteVertexArrays(1, &vao_);
    for (Program* p : {&convert_, &night_, &down_, &gauss_, &composite_, &studio_, &smooth_, &color_, &output_, &hold_prog_, &flow_, &warp_, &shift_, &pick_}) glDeleteProgram(p->id);
}

void Renderer::ensurePlanes(int w, int h, bool nv12) {
    if (w == srcW_ && h == srcH_ && nv12 == nv12_) return;
    srcW_ = w;
    srcH_ = h;
    nv12_ = nv12;
    histValid_ = false;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    glBindTexture(GL_TEXTURE_2D, texY_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, texU_);
    glTexImage2D(GL_TEXTURE_2D, 0, nv12 ? GL_RG8 : GL_R8, cw, ch, 0, nv12 ? GL_RG : GL_RED, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, texV_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, nv12 ? 1 : cw, nv12 ? 1 : ch, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
}

static void colorMatrix(const AVFrame* f, float m[9], float off[3]) {
    bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
    bool bt709 = f->colorspace == AVCOL_SPC_BT709;
    float kr = bt709 ? 0.2126f : 0.299f, kb = bt709 ? 0.0722f : 0.114f, kg = 1.f - kr - kb;
    float ys = full ? 1.f : 255.f / 219.f, cs = full ? 1.f : 255.f / 224.f;
    float rv = 2.f * (1.f - kr) * cs, bu = 2.f * (1.f - kb) * cs;
    float gu = -bu * kb / kg, gv = -rv * kr / kg;
    float mm[9] = {ys, ys, ys, 0.f, gu, bu, rv, gv, 0.f}; // column-major
    memcpy(m, mm, sizeof(mm));
    off[0] = full ? 0.f : 16.f / 255.f;
    off[1] = 128.f / 255.f;
    off[2] = 128.f / 255.f;
}

void Renderer::upload(AVFrame* f) {
    bool nv12 = f->format == AV_PIX_FMT_NV12;
    ensurePlanes(f->width, f->height, nv12);
    colorMatrix(f, mat_, off_);
    int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, texY_);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, f->width, f->height, GL_RED, GL_UNSIGNED_BYTE, f->data[0]);
    if (nv12) {
        glBindTexture(GL_TEXTURE_2D, texU_);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[1] / 2);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RG, GL_UNSIGNED_BYTE, f->data[1]);
    } else {
        glBindTexture(GL_TEXTURE_2D, texU_);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[1]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RED, GL_UNSIGNED_BYTE, f->data[1]);
        glBindTexture(GL_TEXTURE_2D, texV_);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[2]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RED, GL_UNSIGNED_BYTE, f->data[2]);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    AVFrame* tmp = f;
    av_frame_free(&tmp);
}

void Renderer::setMask(const uint8_t* mask, int w, int h, const uint8_t* src) {
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, maskTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, mask);
    hasMask_ = true;
    hasMaskSrc_ = src != nullptr && w == Vision_kMaskSize && h == Vision_kMaskSize;
    if (hasMaskSrc_) {
        glBindTexture(GL_TEXTURE_2D, maskSrcTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, src);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
        glGenerateMipmap(GL_TEXTURE_2D); // the motion search starts on the quarter-size picture
    }
    motionDirty_ = true;
}

// Moves the mask to the newest picture (see kFlow / kWarp). small_ is refreshed with every analysis picture.
void Renderer::followMotion() {
    if (!hasMaskSrc_ || !small_.tex) {
        motionValid_ = false;
        return;
    }
    if (!motionDirty_ && motionValid_) return;
    const int S = Vision_kMaskSize;
    glBindTexture(GL_TEXTURE_2D, small_.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    glGenerateMipmap(GL_TEXTURE_2D);
    flowT_.ensure(S / 2, S / 2, GL_NEAREST); // one search per 2x2 mask texels
    moved_.ensure(S, S);
    glUseProgram(flow_.id);
    glUniform1i(flow_.loc("now"), 0);
    glUniform1i(flow_.loc("then"), 1);
    glUniform2f(flow_.loc("tx"), 1.f / S, 1.f / S);
    bindTex(0, small_.tex);
    bindTex(1, maskSrcTex_);
    draw(flowT_);
    shiftT_.ensure(41, 41, GL_NEAREST);
    glUseProgram(shift_.id);
    glUniform1i(shift_.loc("now"), 0);
    glUniform1i(shift_.loc("then"), 1);
    glUniform1i(shift_.loc("mask"), 2);
    bindTex(0, small_.tex);
    bindTex(1, maskSrcTex_);
    bindTex(2, maskTex_);
    draw(shiftT_);
    bodyT_.ensure(1, 1, GL_NEAREST);
    glUseProgram(pick_.id);
    glUniform1i(pick_.loc("now"), 0);
    glUniform1i(pick_.loc("then"), 1);
    glUniform1i(pick_.loc("mask"), 2);
    glUniform1i(pick_.loc("shifts"), 3);
    bindTex(3, shiftT_.tex);
    draw(bodyT_);
    glUseProgram(warp_.id);
    glUniform1i(warp_.loc("now"), 0);
    glUniform1i(warp_.loc("then"), 1);
    glUniform1i(warp_.loc("flow"), 2);
    glUniform1i(warp_.loc("mask"), 3);
    glUniform1i(warp_.loc("body"), 4);
    glUniform2f(warp_.loc("tx"), 1.f / S, 1.f / S);
    bindTex(0, small_.tex);
    bindTex(1, maskSrcTex_);
    bindTex(2, flowT_.tex);
    bindTex(3, maskTex_);
    bindTex(4, bodyT_.tex);
    draw(moved_);
    glActiveTexture(GL_TEXTURE0);
    motionDirty_ = false;
    motionValid_ = true;
}

void Renderer::setFace(float x, float y, float w, float h, bool valid) {
    faceValid_ = valid;
    if (valid) {
        faceTarget_[0] = x;
        faceTarget_[1] = y;
        faceTarget_[2] = w;
        faceTarget_[3] = h;
    }
}

bool Renderer::setBackgroundImage(const std::string& path) {
    if (path == bgPath_ && (bgTex_ || path.empty())) return bgTex_ != 0 || path.empty();
    bgPath_ = path;
    if (path.empty()) return true;
    int w, h, n;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 3);
    if (!px) {
        if (bgTex_) glDeleteTextures(1, &bgTex_);
        bgTex_ = 0;
        return false;
    }
    if (!bgTex_) bgTex_ = makeTex();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, bgTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, px);
    stbi_image_free(px);
    bgW_ = w;
    bgH_ = h;
    return true;
}

void Renderer::bindTex(int unit, GLuint tex) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex);
}

void Renderer::draw(const Target& dst, float x0, float y0, float x1, float y1) {
    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    glViewport(0, 0, dst.w, dst.h);
    GLint prog = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glUniform4f(glGetUniformLocation((GLuint)prog, "uRect"), x0, y0, x1, y1);
    glBindVertexArray(vao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// Leaves a blurred copy of `src` (quarter size) in q1_.
void Renderer::blurInto(const Target& src, float strength) {
    int qw = std::max(16, src.w / 4), qh = std::max(16, src.h / 4);
    q1_.ensure(qw, qh);
    q2_.ensure(qw, qh);
    glUseProgram(down_.id);
    glUniform1i(down_.loc("src"), 0);
    glUniform2f(down_.loc("texel"), 1.f / src.w, 1.f / src.h);
    bindTex(0, src.tex);
    draw(q1_);
    glUseProgram(gauss_.id);
    glUniform1i(gauss_.loc("src"), 0);
    int passes = 1 + (int)std::lround(strength * 4.f);
    for (int i = 0; i < passes; i++) {
        float spread = 1.f + i * 0.75f;
        glUniform2f(gauss_.loc("dir"), spread / qw, 0.f);
        bindTex(0, q1_.tex);
        draw(q2_);
        glUniform2f(gauss_.loc("dir"), 0.f, spread / qh);
        bindTex(0, q2_.tex);
        draw(q1_);
    }
}

void Renderer::captureHold() {
    if (!out_.fbo) return;
    hold_.ensure(out_.w, out_.h);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, out_.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, hold_.fbo);
    glBlitFramebuffer(0, 0, out_.w, out_.h, 0, 0, hold_.w, hold_.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::renderHold(float blur, float dim) {
    if (!hold_.fbo || !out_.fbo) return;
    if (blur > 0) blurInto(hold_, blur);
    glUseProgram(hold_prog_.id);
    glUniform1i(hold_prog_.loc("src"), 0);
    glUniform1i(hold_prog_.loc("blurred"), 1);
    glUniform1i(hold_prog_.loc("badge"), 2);
    glUniform1f(hold_prog_.loc("blurMix"), blur > 0 ? 1.f : 0.f);
    glUniform1f(hold_prog_.loc("dim"), dim);
    glUniform1i(hold_prog_.loc("hasBadge"), badgeOn_ && badge_.tex);
    if (badgeOn_ && badge_.tex) {
        // In the middle of the picture (output uv y = 0 is the top row).
        float bw = (float)badge_.w / out_.w, bh = (float)badge_.h / out_.h;
        glUniform4f(hold_prog_.loc("rect"), 0.5f - bw / 2, 0.5f - bh / 2, 0.5f + bw / 2, 0.5f + bh / 2);
    }
    bindTex(0, hold_.tex);
    bindTex(1, blur > 0 ? q1_.tex : hold_.tex);
    bindTex(2, badge_.tex);
    draw(out_);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

bool Renderer::beginBadge(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    badge_.ensure(w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, badge_.fbo);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

void Renderer::endBadge() {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    badgeOn_ = true;
}

void Renderer::updateGlass() {
    if (!out_.tex || out_.w < 64) return;
    // out -> 1/4 -> 1/16 (box-filtered), then a wide gaussian: a frosted copy for the glass UI.
    int w4 = std::max(16, out_.w / 4), h4 = std::max(16, out_.h / 4);
    int w16 = std::max(8, out_.w / 16), h16 = std::max(8, out_.h / 16);
    glassA_.ensure(w4, h4);
    glass_.ensure(w16, h16);
    glassB_.ensure(w16, h16);
    glUseProgram(down_.id);
    glUniform1i(down_.loc("src"), 0);
    glUniform2f(down_.loc("texel"), 1.f / out_.w, 1.f / out_.h);
    bindTex(0, out_.tex);
    draw(glassA_);
    glUniform2f(down_.loc("texel"), 1.f / w4, 1.f / h4);
    bindTex(0, glassA_.tex);
    draw(glass_);
    glUseProgram(gauss_.id);
    glUniform1i(gauss_.loc("src"), 0);
    for (int i = 0; i < 2; i++) {
        glUniform2f(gauss_.loc("dir"), (1.f + i) / w16, 0.f);
        bindTex(0, glass_.tex);
        draw(glassB_);
        glUniform2f(gauss_.loc("dir"), 0.f, (1.f + i) / h16);
        bindTex(0, glassB_.tex);
        draw(glass_);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::render(int outW, int outH, const OutputTransform& t, const FilterPrefs& f, const CropRect& crop, bool newFrame) {
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    out_.ensure(outW, outH);
    int ww = std::max(16, workWidth(t.quarterTurns)), wh = std::max(16, workHeight(t.quarterTurns));
    // Effects run at the size the output actually needs (a 4K phone stream into a 1080p camera is
    // processed at 1080p); auto-frame keeps headroom for zooming in. Stepped so it doesn't reallocate.
    {
        bool cropped = crop.x1 - crop.x0 < 0.999f || crop.y1 - crop.y0 < 0.999f || f.autoFrame;
        float need = std::max((float)outW / ww, (float)outH / wh) * (cropped ? 2.5f : 1.f);
        if (need < 1.f) {
            float sc = std::ceil(need * 8.f) / 8.f;
            ww = std::max(16, (int)(ww * sc) & ~1);
            wh = std::max(16, (int)(wh * sc) & ~1);
        }
    }
    const Target* cur = nullptr;

    if (srcW_ > 0) {
        if (work_.w != ww || work_.h != wh) histValid_ = false;
        work_.ensure(ww, wh);
        tmp_.ensure(ww, wh);
        glUseProgram(convert_.id);
        glUniform1i(convert_.loc("uTurns"), t.quarterTurns & 3);
        glUniform1i(convert_.loc("uNv12"), nv12_);
        glUniformMatrix3fv(convert_.loc("uMat"), 1, GL_FALSE, mat_);
        glUniform3fv(convert_.loc("uOff"), 1, off_);
        bindTex(0, texY_);
        bindTex(1, texU_);
        bindTex(2, texV_);
        draw(work_);
        cur = &work_;
        if (analysisWant_ > 0) { // the ML wants the real scene, before any effect
            readAnalysis(analysisWant_);
            analysisWant_ = 0;
        }

        // Night mode keeps a running average in hist_; it only advances on a new picture.
        if (f.night > 0.f) {
            hist_.ensure(ww, wh);
            histNext_.ensure(ww, wh);
            if (newFrame || !histValid_) {
                glUseProgram(night_.id);
                glUniform2f(night_.loc("texel"), 1.f / ww, 1.f / wh);
                glUniform1f(night_.loc("strength"), histValid_ ? std::min(f.night, 1.f) : 0.f);
                bindTex(0, work_.tex);
                bindTex(1, hist_.tex);
                draw(histNext_);
                std::swap(hist_, histNext_);
                histValid_ = true;
            }
            cur = &hist_;
        } else {
            histValid_ = false;
        }

        auto pingpong = [&]() -> const Target& { return cur == &tmp_ ? work_ : tmp_; };
        bool motion = false;
        if (hasMask_ && (f.background != "off" || f.studio > 0.f)) {
            followMotion();
            motion = motionValid_;
        }
        GLuint maskNow = motion ? moved_.tex : maskTex_;

        if (f.background != "off" && hasMask_) {
            bool image = f.background == "image" && bgTex_;
            if (!image) blurInto(*cur, f.blur);
            const Target& dst = cur == &hist_ ? tmp_ : pingpong();
            glUseProgram(composite_.id);
            glUniform2f(composite_.loc("maskTexel"), 0.6f / Vision_kMaskSize, 0.6f / Vision_kMaskSize);
            glUniform1i(composite_.loc("useImage"), image);
            if (image) { // cover-fit the picture
                float ia = (float)bgW_ / bgH_, wa = (float)ww / wh;
                float sw = ia > wa ? wa / ia : 1.f, sh = ia > wa ? 1.f : ia / wa;
                glUniform4f(composite_.loc("imgRect"), (1.f - sw) / 2, (1.f - sh) / 2, sw, sh);
            }
            bindTex(0, cur->tex);
            bindTex(1, image ? bgTex_ : q1_.tex);
            bindTex(2, maskNow);
            draw(dst);
            cur = &dst;
        }

        if (f.studio > 0.f && hasMask_) {
            // The face box eases towards the newest detection (a few a second) and fades in and out. Light easing:
            // the studio shader moves it with the picture, more easing would only add lag.
            for (int i = 0; i < 4; i++) face_[i] += (faceTarget_[i] - face_[i]) * (faceWeight_ > 0.f ? 0.5f : 1.f);
            faceWeight_ = std::clamp(faceWeight_ + (faceValid_ ? 0.08f : -0.04f), 0.f, 1.f);
            blurInto(*cur, 1.f); // q1_ = very blurred picture = the light falling on things
            const Target& dst = cur == &hist_ ? tmp_ : pingpong();
            glUseProgram(studio_.id);
            glUniform1i(studio_.loc("cur"), 0);
            glUniform1i(studio_.loc("low"), 1);
            glUniform1i(studio_.loc("mask"), 2);
            glUniform1f(studio_.loc("strength"), std::min(f.studio, 1.f));
            glUniform1f(studio_.loc("keyX"), (float)f.studioDir);
            glUniform1f(studio_.loc("aspect"), (float)ww / wh);
            glUniform1f(studio_.loc("faceW"), faceWeight_);
            glUniform2f(studio_.loc("maskTexel"), 0.6f / Vision_kMaskSize, 0.6f / Vision_kMaskSize);
            glUniform4fv(studio_.loc("face0"), 1, face_);
            glUniform1i(studio_.loc("body"), 3);
            glUniform1i(studio_.loc("motion"), motion);
            bindTex(0, cur->tex);
            bindTex(1, q1_.tex);
            bindTex(2, maskNow);
            bindTex(3, motion ? bodyT_.tex : maskTex_);
            draw(dst);
            cur = &dst;
        }

        if (f.smooth > 0.f) {
            const Target& dst = cur == &hist_ ? tmp_ : pingpong();
            glUseProgram(smooth_.id);
            glUniform1i(smooth_.loc("src"), 0);
            glUniform2f(smooth_.loc("texel"), 1.f / ww, 1.f / wh);
            glUniform1f(smooth_.loc("strength"), std::min(f.smooth, 1.f));
            bindTex(0, cur->tex);
            draw(dst);
            cur = &dst;
        }

        static const char* looks[] = {"none", "warm", "cool", "film", "vivid", "fade", "bw"};
        int look = 0;
        for (int i = 1; i < 7; i++)
            if (f.look == looks[i]) look = i;
        bool colour = f.sharpen > 0 || f.brightness != 0 || f.contrast != 0 || f.saturation != 0 || f.warmth != 0 || look;
        if (colour) {
            const Target& dst = cur == &hist_ ? tmp_ : pingpong();
            glUseProgram(color_.id);
            glUniform1i(color_.loc("src"), 0);
            glUniform2f(color_.loc("texel"), 1.f / ww, 1.f / wh);
            glUniform1f(color_.loc("sharpen"), f.sharpen);
            glUniform1f(color_.loc("brightness"), f.brightness);
            glUniform1f(color_.loc("contrast"), f.contrast);
            glUniform1f(color_.loc("saturation"), f.saturation);
            glUniform1f(color_.loc("warmth"), f.warmth);
            glUniform1f(color_.loc("lookAmount"), f.lookAmount);
            glUniform1i(color_.loc("look"), look);
            bindTex(0, cur->tex);
            draw(dst);
            cur = &dst;
        }
    }

    // Letterbox the (cropped) upright picture into the output.
    glBindFramebuffer(GL_FRAMEBUFFER, out_.fbo);
    glViewport(0, 0, outW, outH);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    float x0 = -1, y0 = -1, x1 = 1, y1 = 1;
    if (cur) {
        float sw = ww * (crop.x1 - crop.x0), sh = wh * (crop.y1 - crop.y0);
        float scale = std::min(outW / sw, outH / sh);
        float w = sw * scale / outW, h = sh * scale / outH;
        x0 = -w;
        x1 = w;
        y0 = -h;
        y1 = h;
    }
    glUseProgram(output_.id);
    glUniform1i(output_.loc("src"), 0);
    glUniform4f(output_.loc("crop"), crop.x0, crop.y0, crop.x1, crop.y1);
    glUniform1i(output_.loc("mirror"), t.mirror);
    glUniform1i(output_.loc("flip"), t.flip);
    glUniform1i(output_.loc("hasFrame"), cur != nullptr);
    bindTex(0, cur ? cur->tex : 0);
    draw(out_, x0, y0, x1, y1);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::beginReadback() {
    if (!out_.fbo) return;
    unmapReadback();
    size_t need = (size_t)out_.w * out_.h * 3;
    if (!pbo_) glGenBuffers(1, &pbo_);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_);
    if (need != pboSize_) {
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)need, nullptr, GL_STREAM_READ);
        pboSize_ = need;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, out_.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, out_.w, out_.h, GL_BGR, GL_UNSIGNED_BYTE, nullptr); // returns at once; DMA runs meanwhile
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    if (fence_) glDeleteSync(fence_);
    fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

const uint8_t* Renderer::mapReadback() {
    if (!fence_) return nullptr;
    glClientWaitSync(fence_, GL_SYNC_FLUSH_COMMANDS_BIT, 20 * 1000 * 1000);
    glDeleteSync(fence_);
    fence_ = nullptr;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_);
    void* p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)pboSize_, GL_MAP_READ_BIT);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    mapped_ = p != nullptr;
    return (const uint8_t*)p;
}

void Renderer::unmapReadback() {
    if (!mapped_) return;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    mapped_ = false;
}

void Renderer::readAnalysis(int w) {
    unmapAnalysis();
    int h = std::max(16, (int)std::lround((double)w * work_.h / work_.w)) & ~1;
    analysis_.ensure(w, h);
    glUseProgram(down_.id);
    glUniform1i(down_.loc("src"), 0);
    glUniform2f(down_.loc("texel"), 0.25f * work_.w / w / work_.w, 0.25f * work_.h / h / work_.h);
    bindTex(0, work_.tex);
    draw(analysis_);
    // The same picture at mask size, sampled the way the ML worker samples it (bilinear at texel centres).
    small_.ensure(Vision_kMaskSize, Vision_kMaskSize);
    glUniform2f(down_.loc("texel"), 0.f, 0.f);
    bindTex(0, analysis_.tex);
    draw(small_);
    motionDirty_ = true;
    size_t need = (size_t)w * h * 3;
    if (!apbo_) glGenBuffers(1, &apbo_);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, apbo_);
    if (need != apboSize_) {
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)need, nullptr, GL_STREAM_READ);
        apboSize_ = need;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, analysis_.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (afence_) glDeleteSync(afence_);
    afence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

const uint8_t* Renderer::mapAnalysis(int& w, int& h) {
    if (!afence_) return nullptr;
    glClientWaitSync(afence_, GL_SYNC_FLUSH_COMMANDS_BIT, 20 * 1000 * 1000);
    glDeleteSync(afence_);
    afence_ = nullptr;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, apbo_);
    void* p = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)apboSize_, GL_MAP_READ_BIT);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    amapped_ = p != nullptr;
    w = analysis_.w;
    h = analysis_.h;
    return (const uint8_t*)p;
}

void Renderer::unmapAnalysis() {
    if (!amapped_) return;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, apbo_);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    amapped_ = false;
}
