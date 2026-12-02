#!/usr/bin/env python3
"""SYNTHETIC advertisement clips for exercising Face Search with the MOCK backend (no real face, no real person).

A "face" is a square with a thick magenta frame (what SyntheticFaceDetector looks for) and a distinctive interior pattern (what the mock embedder compares):
  P1 blue/yellow stripes, P2 green/red checker, P3 cyan/black rings.  Ad A shows P1 + P3, ad B shows P1 (elsewhere) + P2.

  synthetic_ads.py make  OUTDIR            writes synth_ad_a.mp4 / synth_ad_b.mp4 (1280x720, 25 fps, 20 s, H.264 yuv420p)
  synthetic_ads.py check OUTDIR            decodes them the way the player pipeline does (scale to 640x360, JPEG) and applies the detector's rule;
                                          prints detections per sampled second and the mock-feature cosine between the persons
Needs numpy, Pillow, ffmpeg. Output is for dev players only; the scores it prints are mock artefacts, not accuracy.
"""
import io, os, subprocess, sys
import numpy as np
from PIL import Image

W, H, FPS, SECS = 1280, 720, 25, 20
SIZE, FRAME = 200, 24


def interior(person, n):
    yy, xx = np.mgrid[0:n, 0:n]
    img = np.zeros((n, n, 3), np.uint8)
    if person == 1:
        s = ((yy // 19) % 2).astype(bool); img[s] = (30, 60, 200); img[~s] = (230, 200, 30)
    elif person == 2:
        s = (((yy // 38) + (xx // 38)) % 2).astype(bool); img[s] = (20, 170, 40); img[~s] = (200, 30, 30)
    else:
        r = np.hypot(yy - n / 2, xx - n / 2); s = ((r // 19) % 2).astype(bool); img[s] = (20, 200, 220); img[~s] = (10, 10, 10)
    return img


def face(person):
    f = np.zeros((SIZE, SIZE, 3), np.uint8); f[:] = (255, 0, 255)
    f[FRAME:SIZE - FRAME, FRAME:SIZE - FRAME] = interior(person, SIZE - 2 * FRAME)
    return f


def background(kind, t):
    yy, xx = np.mgrid[0:H, 0:W]
    img = np.zeros((H, W, 3), np.uint8)
    if kind == "a": img[..., 0] = 10; img[..., 1] = 40 + (yy * 60 // H); img[..., 2] = 60 + (xx * 50 // W)
    else: img[..., 0] = 70 + (xx * 60 // W); img[..., 1] = 40 + (yy * 40 // H); img[..., 2] = 10
    bx = int((t * 90) % (W - 120)); img[H - 60:H - 30, bx:bx + 120] = (240, 240, 240)       # moving bar so the clip is not static
    return img


def frame_at(kind, t):
    img = background(kind, t)
    drift = int(25 * np.sin(t * 0.8))
    # SAFE AREA: on the XT5 test player the clip is shown larger than the 640x360 capture (only about the top-left 860x537 px of the video are captured), so every
    # marker must lie inside x < 760, y < 430 (a marker cut by the frame edge is correctly rejected as too small).
    spots = [(1, 70 + drift, 110), (3, 440 - drift, 290)] if kind == "a" else [(1, 460 + drift, 100), (2, 90 - drift, 280)]
    for person, x, y in spots: img[y:y + SIZE, x:x + SIZE] = face(person)
    return img


def make(out):
    os.makedirs(out, exist_ok=True)
    for kind in ("a", "b"):
        p = subprocess.Popen(["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(FPS), "-i", "-",
                              "-c:v", "libx264", "-preset", "medium", "-crf", "16", "-pix_fmt", "yuv420p", "-g", "25", os.path.join(out, f"synth_ad_{kind}.mp4")], stdin=subprocess.PIPE)
        for i in range(FPS * SECS): p.stdin.write(frame_at(kind, i / FPS).tobytes())
        p.stdin.close(); p.wait()
    print("written", [f for f in sorted(os.listdir(out)) if f.startswith("synth_ad_")])


def detect(rgb):
    from scipy import ndimage
    m = (rgb[..., 0] > 170) & (rgb[..., 2] > 170) & (rgb[..., 1] < 110)
    lab, n = ndimage.label(m, structure=np.ones((3, 3)))
    out = []
    for i, sl in enumerate(ndimage.find_objects(lab), 1):
        ys, xs = sl; bw, bh = xs.stop - xs.start, ys.stop - ys.start; cnt = int((lab[sl] == i).sum())
        if cnt >= 20 and bw >= 12 and bh >= 12: out.append((xs.start, ys.start, bw, bh))
    return sorted(out)


def feat(rgb, box):
    x, y, w, h = box; c = rgb[y:y + h, x:x + w].astype(np.float32); f = []
    for gy in range(8):
        for gx in range(8): f.extend((c[gy * h // 8:(gy + 1) * h // 8, gx * w // 8:(gx + 1) * w // 8].reshape(-1, 3).mean(0) - 128) / 128)
    f = np.array(f); return f / (np.linalg.norm(f) + 1e-9)


def check(out):
    feats = {}
    for kind in ("a", "b"):
        path = os.path.join(out, f"synth_ad_{kind}.mp4"); ok = 0; tot = 0
        for sec in (1, 4, 8, 12, 16, 19):
            raw = subprocess.run(["ffmpeg", "-loglevel", "error", "-ss", str(sec), "-i", path, "-frames:v", "1", "-vf", "scale=640:360", "-f", "image2pipe", "-vcodec", "mjpeg", "-q:v", "3", "-"],
                                 capture_output=True).stdout
            rgb = np.array(Image.open(io.BytesIO(raw)).convert("RGB")); boxes = detect(rgb); tot += 1; ok += (len(boxes) == 2)
            print(f"ad {kind} t={sec:2d}s: {len(boxes)} detections {boxes}")
            if sec == 8:
                for b, tag in zip(boxes, ("left", "right")): feats[(kind, tag)] = feat(rgb, b)
        print(f"ad {kind}: {ok}/{tot} sampled frames with exactly 2 detections")
    names = {("a", "left"): "ad A left (P1)", ("a", "right"): "ad A right (P3)", ("b", "left"): "ad B left (P2)", ("b", "right"): "ad B right (P1)"}
    print("MOCK feature cosine (artefact, not accuracy):")
    print("  P1 in A vs P1 in B: %.3f" % float(feats[("a", "left")] @ feats[("b", "right")]))
    print("  P1 vs P2         : %.3f" % float(feats[("a", "left")] @ feats[("b", "left")]))
    print("  P1 vs P3         : %.3f" % float(feats[("a", "left")] @ feats[("a", "right")]))


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("make", "check"): print(__doc__); sys.exit(2)
    (make if sys.argv[1] == "make" else check)(sys.argv[2])
