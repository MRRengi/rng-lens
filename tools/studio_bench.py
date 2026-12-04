"""Studio light bench: the real app (GPU chain + vision worker) against the fake phone streaming a portrait
lit from one side, then numbers on the face it sends out:
  evenness   - light on the dark half of the face / light on the bright half (1.0 = even)
  level      - mean face brightness (studio target is about 0.45-0.6)
  separation - face brightness minus backdrop brightness
  clipped    - share of face pixels blown out
  hue shift  - how far the skin colour moved (degrees)
  python3 tools/studio_bench.py [path/to/rng-lens] [portrait.png ...]   (needs Xvfb or a display, onnxruntime, numpy, PIL)
"""
import colorsys
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.request

import numpy as np
import onnxruntime as ort
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "desktop/build-linux/rng-lens")
OUT = os.path.join(ROOT, "tools/bench-studio")
MODELS = os.path.join(ROOT, "third_party/vision/models")
PORTRAIT_URL = "https://raw.githubusercontent.com/ageitgey/face_recognition/master/examples/obama.jpg"  # public domain
PORT = 38492
os.makedirs(OUT, exist_ok=True)


def lit_variants():
    """A 16:9 webcam-like portrait, then the same lit by a window on the left and in a dim room."""
    src = os.path.join(OUT, "portrait.jpg")
    if not os.path.exists(src):
        urllib.request.urlretrieve(PORTRAIT_URL, src)
    im = Image.open(src).convert("RGB")
    w, _ = im.size
    even = im.crop((0, 60, w, 60 + int(w * 9 / 16))).resize((1280, 720), Image.LANCZOS)
    lin = (np.asarray(even).astype(np.float32) / 255) ** 2.2
    x = np.linspace(0, 1, 1280)[None, :, None]
    out = {}
    t = np.clip((x - 0.35) / 0.3, 0, 1)
    window = 0.22 + 1.2 * (1 - t * t * (3 - 2 * t))  # a window on the left: the right half of the face falls into shadow
    for name, light in (("side", window), ("dim", 0.28 + 0 * x)):
        p = os.path.join(OUT, name + ".png")
        Image.fromarray((np.clip(lin * light, 0, 1) ** (1 / 2.2) * 255).astype(np.uint8)).save(p)
        out[name] = p
    return out


seg = ort.InferenceSession(os.path.join(MODELS, "human_segmentation_pphumanseg_2023mar.onnx"))
yunet = ort.InferenceSession(os.path.join(MODELS, "face_detection_yunet_2023mar.onnx"))


def person_mask(img):
    x = np.asarray(img.resize((192, 192)), np.float32) / 255.0
    x = ((x - 0.5) / 0.5).transpose(2, 0, 1)[None]
    p = seg.run(None, {"x": x})[0][0, 1]
    return np.asarray(Image.fromarray((p * 255).astype(np.uint8)).resize(img.size)) / 255.0


def face(img):
    """Largest YuNet face as a pixel box (x0, y0, x1, y1), or None."""
    w, h = img.size
    s = min(640 / w, 640 / h)
    sm = img.resize((int(w * s), int(h * s)))
    canvas = np.zeros((640, 640, 3), np.float32)
    canvas[: sm.size[1], : sm.size[0]] = np.asarray(sm, np.float32)
    x = canvas[..., ::-1].transpose(2, 0, 1)[None].copy()
    names = [o.name for o in yunet.get_outputs()]
    res = dict(zip(names, yunet.run(None, {"input": x})))
    best = None
    for st in (8, 16, 32):
        cls, obj, box = res[f"cls_{st}"][0, :, 0], res[f"obj_{st}"][0, :, 0], res[f"bbox_{st}"][0]
        cols = 640 // st
        score = np.sqrt(np.clip(cls, 0, 1) * np.clip(obj, 0, 1))
        for i in np.where(score > 0.6)[0]:
            r, c = divmod(i, cols)
            cx, cy = (c + box[i, 0]) * st, (r + box[i, 1]) * st
            bw, bh = np.exp(box[i, 2]) * st, np.exp(box[i, 3]) * st
            if best is None or bh > best[3] - best[1]:
                best = ((cx - bw / 2) / s, (cy - bh / 2) / s, (cx + bw / 2) / s, (cy + bh / 2) / s)
    return best


def run(name, filters, source, frames=150):
    home = os.path.join(OUT, "home-" + name)
    shutil.rmtree(home, ignore_errors=True)
    os.makedirs(os.path.join(home, "rng-lens"))
    slot = {"autoRotate": False, "outWidth": 1280, "outHeight": 720, "virtualCamera": False, "autoConnect": False,
            "filters": filters}
    json.dump({"slots": [slot, {}], "audio": False}, open(os.path.join(home, "rng-lens", "rng-lens.json"), "w"))
    phone = subprocess.Popen(["java", "-cp", os.path.join(ROOT, "tools/bench-out/classes"), "FakePhone", str(PORT), "opus",
                              source], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    png = os.path.join(OUT, name + ".png")
    env = dict(os.environ, XDG_CONFIG_HOME=home, HOME=home)
    try:
        subprocess.run([BIN, "--connect", f"127.0.0.1:{PORT}", "--dump-output", png, "--dump-after", str(frames)],
                       env=env, capture_output=True, text=True, timeout=90)
    finally:
        phone.kill()
        phone.wait()
    return Image.open(png).convert("RGB")


def luma(a):
    return (a.astype(np.float32) / 255) @ np.array([0.2126, 0.7152, 0.0722], np.float32)


def stats(img, box, person):
    a = np.asarray(img)
    x0, y0, x1, y1 = [int(v) for v in box]
    # inner face (skip hair and the background corners of the box)
    fx0, fx1 = int(x0 + (x1 - x0) * 0.2), int(x1 - (x1 - x0) * 0.2)
    fy0, fy1 = int(y0 + (y1 - y0) * 0.25), int(y1 - (y1 - y0) * 0.1)
    f = luma(a[fy0:fy1, fx0:fx1])
    mid = f.shape[1] // 2
    left, right = f[:, :mid].mean(), f[:, mid:].mean()
    back = luma(a)[person < 0.2]
    rgb = a[fy0:fy1, fx0:fx1].reshape(-1, 3).mean(0) / 255
    hue = colorsys.rgb_to_hsv(*rgb)[0] * 360
    return {"evenness": min(left, right) / max(left, right), "level": float(f.mean()),
            "separation": float(f.mean() - back.mean()), "clipped": float((a[fy0:fy1, fx0:fx1].max(2) >= 250).mean()),
            "hue": hue}


results = []


def check(ok, what):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + what)


srcs = lit_variants()
extra = sys.argv[2:]
for name, src in list(srcs.items()) + [(os.path.splitext(os.path.basename(p))[0], p) for p in extra]:
    base = run(name + "-off", {}, src)
    box = face(base)
    if box is None:
        check(False, f"{name}: face found in the baseline")
        continue
    person = person_mask(base)
    s0 = stats(base, box, person)
    for d, label in ((-1, "left"), (0, "front")):
        lit = run(f"{name}-studio-{label}", {"studio": 0.8, "studioDir": d}, src)
        s1 = stats(lit, box, person)
        print(f"  {name} key {label}: " + ", ".join(f"{k} {s0[k]:.3f} -> {s1[k]:.3f}" for k in s0))
        if name == "side":
            check(s1["evenness"] > s0["evenness"] + 0.12, f"{name}/{label}: the shadowed half of the face comes up "
                  f"(evenness {s0['evenness']:.2f} -> {s1['evenness']:.2f})")
        if name == "dim":
            check(s1["level"] > s0["level"] + 0.12, f"{name}/{label}: a dim face is lit (level {s0['level']:.2f} -> {s1['level']:.2f})")
        check(0.38 <= s1["level"] <= 0.68, f"{name}/{label}: face lands at a studio level ({s1['level']:.2f})")
        check(s1["separation"] > s0["separation"], f"{name}/{label}: face stands out more from the backdrop "
              f"({s0['separation']:+.2f} -> {s1['separation']:+.2f})")
        check(s1["clipped"] < 0.01 + s0["clipped"], f"{name}/{label}: no blown-out skin ({s1['clipped']:.1%})")
        # halo: the backdrop right next to the person must not get the person's light
        core = person > 0.5
        near = core.copy()
        for _ in range(14):
            near = near | np.roll(near, 1, 0) | np.roll(near, -1, 0) | np.roll(near, 1, 1) | np.roll(near, -1, 1)
        ring, far = near & ~core & (person < 0.3), ~near & (person < 0.05)
        l0, l1 = luma(np.asarray(base)), luma(np.asarray(lit))
        r_ring, r_far = l1[ring].mean() / l0[ring].mean(), l1[far].mean() / l0[far].mean()
        check(r_ring < r_far + 0.08, f"{name}/{label}: no halo round the person (backdrop next to them x{r_ring:.2f}, "
              f"far backdrop x{r_far:.2f})")
        check(abs(((s1["hue"] - s0["hue"] + 180) % 360) - 180) < 8, f"{name}/{label}: skin keeps its colour "
              f"(hue {s0['hue']:.0f} -> {s1['hue']:.0f})")

print(f"studio bench: {sum(results)} passed, {len(results) - sum(results)} failed")
sys.exit(0 if all(results) else 1)
