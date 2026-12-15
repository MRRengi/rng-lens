"""Motion bench for the mask effects (studio light, background): a person sliding across a busy backdrop, streamed
by the fake phone, then a run of what the virtual camera sends out, each frame matched to the exact input picture
by a barcode in the corner. The person mask reaches the effects a few frames late; if the effects don't follow the
motion, the person's light stays where they were (a bright ghost on the backdrop) and the side they move into
stays unlit.
  ghost  - extra light gain on the backdrop next to the person, over the rest of the backdrop (0 = clean)
  trail  - the same, only on backdrop the person covered 3 frames ago (where a lagging mask leaves light)
  dark   - the backdrop next to the person made darker than the rest (a dark outline)
  blotch - patchy light inside the person (local gain changes; the static picture's own shading sets the floor)
  python3 tools/motion_bench.py [path/to/rng-lens] [--label name]   (needs Xvfb or a display, onnxruntime, numpy, PIL)
"""
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.request

import numpy as np
import onnxruntime as ort
from PIL import Image, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
args = [a for a in sys.argv[1:]]
label = "run"
if "--label" in args:
    i = args.index("--label")
    label = args[i + 1]
    del args[i:i + 2]
BIN = args[0] if args else os.path.join(ROOT, "desktop/build-linux/rng-lens")
OUT = os.path.join(ROOT, "tools/bench-motion")
MODELS = os.path.join(ROOT, "third_party/vision/models")
PORTRAIT_URL = "https://raw.githubusercontent.com/ageitgey/face_recognition/master/examples/obama.jpg"  # public domain
PORT = 38493
W, H, FPS, FRAMES = 1280, 720, 30, 360
BITS, CELL = 10, 12
os.makedirs(OUT, exist_ok=True)


def cutout():
    """The portrait's person with a soft alpha (from the same segmentation model, run at full size)."""
    src = os.path.join(OUT, "portrait.jpg")
    if not os.path.exists(src):
        urllib.request.urlretrieve(PORTRAIT_URL, src)
    im = Image.open(src).convert("RGB")
    seg = ort.InferenceSession(os.path.join(MODELS, "human_segmentation_pphumanseg_2023mar.onnx"))
    x = np.asarray(im.resize((192, 192)), np.float32) / 255.0
    p = seg.run(None, {"x": ((x - 0.5) / 0.5).transpose(2, 0, 1)[None]})[0][0, 1]
    a = Image.fromarray((np.clip(p, 0, 1) * 255).astype(np.uint8)).resize(im.size, Image.BILINEAR)
    a = np.asarray(a.filter(ImageFilter.GaussianBlur(1.5)), np.float32) / 255
    a = np.clip((a - 0.5) * 4 + 0.5, 0, 1)
    h = int(H * 0.85)
    s = h / im.size[1]
    size = (int(im.size[0] * s), h)
    rgb = np.asarray(im.resize(size, Image.LANCZOS), np.float32) / 255 * 0.55  # a dim room: studio light has work to do
    alpha = np.asarray(Image.fromarray((a * 255).astype(np.uint8)).resize(size, Image.BILINEAR), np.float32) / 255
    return rgb, alpha


def backdrop():
    """A busy, colourful backdrop (like patterned wallpaper): what a naive matcher finds hardest."""
    rng = np.random.default_rng(7)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    img = np.zeros((H, W, 3), np.float32) + 0.35
    for _ in range(500):
        cx, cy, r = rng.uniform(0, W), rng.uniform(0, H), rng.uniform(8, 40)
        col = rng.uniform(0.2, 0.95, 3)
        g = np.exp(-((xx - cx) ** 2 + (yy - cy) ** 2) / (2 * r * r))[..., None]
        img = img * (1 - g * 0.8) + col * g * 0.8
    img += rng.normal(0, 0.03, (H, W, 1)).astype(np.float32)
    return np.clip(img, 0, 1)


def position(k):
    """Person's left edge and top for frame k: side to side, 7 px a frame at the fastest. The software-rendered
    bench runs the effects several times slower than a real PC, so the mask is that much later here: at this speed
    the gap it leaves (about 100 px) is what a quick head move leaves on a real machine."""
    t = k / FPS
    return int(W / 2 - 230 + 190 * np.sin(2 * np.pi * t / 6.0)), int(H * 0.15 + 12 * np.sin(2 * np.pi * t / 2.7))


def barcode(img, k):
    for b in range(BITS):
        v = 1.0 if (k >> b) & 1 else 0.0
        img[4:4 + CELL, 4 + b * CELL:4 + (b + 1) * CELL] = v


def read_barcode(a):
    k = 0
    for b in range(BITS):
        if a[4 + 3:4 + CELL - 3, 4 + b * CELL + 3:4 + (b + 1) * CELL - 3].mean() > 0.45:
            k |= 1 << b
    return k


person, alpha = cutout()
back = backdrop()


def frame(k):
    img = back.copy()
    m = np.zeros((H, W), np.float32)
    x, y = position(k)
    ph, pw = alpha.shape
    x0, x1 = max(0, x), min(W, x + pw)
    y0, y1 = max(0, y), min(H, y + ph)
    a = alpha[y0 - y:y1 - y, x0 - x:x1 - x]
    img[y0:y1, x0:x1] = img[y0:y1, x0:x1] * (1 - a[..., None]) + person[y0 - y:y1 - y, x0 - x:x1 - x] * a[..., None]
    m[y0:y1, x0:x1] = a
    barcode(img, k)
    return img, m


def make_video():
    path = os.path.join(OUT, "motion.mp4")
    if os.path.exists(path):
        return path
    p = subprocess.Popen(["ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r",
                          str(FPS), "-i", "-", "-c:v", "libx264", "-crf", "12", "-pix_fmt", "yuv420p", path],
                         stdin=subprocess.PIPE)
    for k in range(FRAMES):
        p.stdin.write((frame(k)[0] * 255).astype(np.uint8).tobytes())
    p.stdin.close()
    p.wait()
    return path


def run(name, filters, video, count=150):
    home = os.path.join(OUT, "home-" + name)
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(os.path.join(home, "rng-lens"))
    slot = {"autoRotate": False, "outWidth": W, "outHeight": H, "virtualCamera": False, "autoConnect": False,
            "filters": filters, "phone": {"width": W, "height": H}}
    json.dump({"slots": [slot, {}], "audio": False}, open(os.path.join(home, "rng-lens", "rng-lens.json"), "w"))
    dumps = os.path.join(OUT, name)
    if os.environ.get("REUSE") and os.path.isdir(dumps) and os.listdir(dumps):
        return load(dumps)
    shutil.rmtree(dumps, ignore_errors=True)
    os.makedirs(dumps)
    phone = subprocess.Popen(["java", "-cp", os.path.join(ROOT, "tools/bench-out/classes"), "FakePhone", str(PORT), "opus",
                              video], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    env = dict(os.environ, XDG_CONFIG_HOME=home, HOME=home)
    try:
        subprocess.run([BIN, "--connect", f"127.0.0.1:{PORT}", "--dump-output", os.path.join(dumps, "f.png"),
                        "--dump-after", "90", "--dump-count", str(count)], env=env, capture_output=True, text=True,
                       timeout=240)
    finally:
        phone.kill()
        phone.wait()
    return load(dumps)


def load(dumps):
    out = {}
    for f in sorted(os.listdir(dumps)):
        a = np.asarray(Image.open(os.path.join(dumps, f)).convert("RGB"), np.float32) / 255
        k = read_barcode(a.mean(2))
        if k not in out:
            out[k] = a
    return out


def luma(a):
    return a @ np.array([0.2126, 0.7152, 0.0722], np.float32)


def grow(m, n):
    for _ in range(n):
        m = m | np.roll(m, 1, 0) | np.roll(m, -1, 0) | np.roll(m, 1, 1) | np.roll(m, -1, 1)
    return m


def box(a, r=4):
    k = 2 * r + 1
    p = np.pad(a, r, mode="edge").cumsum(0).cumsum(1)
    p = np.pad(p, ((1, 0), (1, 0)))
    return (p[k:, k:] - p[:-k, k:] - p[k:, :-k] + p[:-k, :-k]) / (k * k)


def measure(frames_out, ref_out):
    """Per output frame: compare with the same input frame streamed with the effect off (same encoder losses)."""
    rows = []
    for k, out in frames_out.items():
        if k not in ref_out:
            continue
        _, m = frame(k)
        _, m3 = frame(k - 3)
        r = box((luma(out) + 0.03) / (luma(ref_out[k]) + 0.03))
        core = ~grow(m < 0.95, 10)
        bg = m < 0.02
        near = grow(m > 0.5, 70) & ~grow(m > 0.02, 6) & bg
        far = bg & ~grow(m > 0.02, 120)
        far[:40, :200] = False
        trail = near & (m3 > 0.5)
        rb, rp = np.median(r[far]), np.median(r[core])
        ghost = np.clip(r[near] - rb, 0, None).mean()
        tr = np.clip(r[trail] - rb, 0, None).mean() if trail.sum() > 200 else 0.0
        dark = np.clip(rb - r[near], 0, None).mean()
        inner = ~grow(m < 0.95, 24)
        blotch = np.abs(r - box(r, 12))[inner].mean() if inner.sum() > 500 else 0.0
        rows.append((k, ghost, tr, dark, rp, rb, blotch))
    return rows


video = make_video()
studio = {"studio": 0.8, "studioDir": -1}
ref = run(label + "-off", {}, video)
lit = run(label + "-studio", studio, video)
rows = measure(lit, ref)
if not rows:
    print("FAIL: no matching frames between the runs")
    sys.exit(1)
g = np.array([r[1] for r in rows])
t = np.array([r[2] for r in rows])
h = np.array([r[3] for r in rows])
print(f"{label}: {len(rows)} frames, person gain x{np.mean([r[4] for r in rows]):.2f}, backdrop x{np.mean([r[5] for r in rows]):.2f}")
print(f"  ghost mean {g.mean():.3f} p90 {np.percentile(g, 90):.3f}")
print(f"  trail mean {t.mean():.3f} p90 {np.percentile(t, 90):.3f}")
print(f"  dark ring mean {h.mean():.3f} p90 {np.percentile(h, 90):.3f}")
bl = np.array([r[6] for r in rows])
print(f"  blotch mean {bl.mean():.4f} p90 {np.percentile(bl, 90):.4f}")
json.dump({"label": label, "rows": [[float(v) for v in r] for r in rows]}, open(os.path.join(OUT, label + ".json"), "w"))
ok = np.percentile(t, 90) < 0.03 and np.percentile(g, 90) < 0.03 and np.percentile(h, 90) < 0.03
print("motion bench: " + ("PASS" if ok else "FAIL"))
sys.exit(0 if ok else 1)
