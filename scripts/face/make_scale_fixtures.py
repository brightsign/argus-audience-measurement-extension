#!/usr/bin/env python3
"""Make 640x360 test frames with controlled face sizes from APPROVED source frames (Stage 4 of the real-face POC).

  make_scale_fixtures.py --manifest SRC_MANIFEST.json --images SRC_DIR --out OUT_DIR --sizes 30,50,80,120 [--width 640 --height 360]

For every source frame and every ground-truth face (box + 5 landmarks) and every target size S the whole frame is rescaled so that the face's shorter box side becomes S pixels, then a
640x360 window centred on that face is cut (grey 114 padding where the scaled frame is smaller than the window). The new manifest items get the transformed box / landmarks, "face_px": S,
"derived_from" and "ad" copied; every other face that remains inside the window is kept with its transformed box (and its own size). The identity, subset and approval block are copied
unchanged, so derived frames inherit the SAME approval, retention and delete-by date: delete them with the sources.

It refuses a manifest whose approval block is incomplete (manifest_check.APPROVAL_FIELDS) or flagged synthetic-and-unapproved is not special-cased here: derived synthetic fixtures are fine for tests
(they stay flagged synthetic in the manifest and can never produce a threshold). No image of a person is created for an unapproved source.
"""
import argparse, json, os, sys
import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "validation"))
import manifest_check


def make_window(img, box, lms, size, W=640, H=360, bg=114):
    """Returns (window RGB uint8 HxW, new_box, new_landmarks, scale, (ox, oy)) with the face's shorter side == size."""
    import cv2
    s = size / float(min(box[2], box[3]))
    nw, nh = max(1, int(round(img.shape[1] * s))), max(1, int(round(img.shape[0] * s)))
    big = cv2.resize(img, (nw, nh), interpolation=cv2.INTER_AREA if s < 1 else cv2.INTER_CUBIC)
    cx, cy = (box[0] + box[2] / 2) * s, (box[1] + box[3] / 2) * s
    ox, oy = int(round(cx - W / 2)), int(round(cy - H / 2))                 # window origin in the scaled frame (may be negative)
    win = np.full((H, W, 3), bg, np.uint8)
    x0, y0, x1, y1 = max(0, ox), max(0, oy), min(nw, ox + W), min(nh, oy + H)
    if x1 > x0 and y1 > y0:
        win[y0 - oy: y1 - oy, x0 - ox: x1 - ox] = big[y0:y1, x0:x1]
    nb = [box[0] * s - ox, box[1] * s - oy, box[2] * s, box[3] * s]
    nl = [[p[0] * s - ox, p[1] * s - oy] for p in lms]
    return win, nb, nl, s, (ox, oy)


def build(manifest, load, save, sizes, W=640, H=360):
    out = {k: v for k, v in manifest.items() if k != "items"}; out["items"] = []; out["derived"] = {"sizes": list(sizes), "width": W, "height": H, "source_dataset": manifest.get("dataset_id")}
    n = 0
    for it in manifest["items"]:
        img = load(it)
        for g in it.get("faces", []):
            for S in sizes:
                win, nb, nl, s, (ox, oy) = make_window(img, g["box"], g["landmarks"], S, W, H)
                name = f"{os.path.splitext(os.path.basename(it['image']))[0]}_f{it['faces'].index(g)}_s{S}.png"
                save(name, win); n += 1
                faces = []
                for h in it["faces"]:
                    b = [h["box"][0] * s - ox, h["box"][1] * s - oy, h["box"][2] * s, h["box"][3] * s]
                    if b[0] >= 0 and b[1] >= 0 and b[0] + b[2] <= W and b[1] + b[3] <= H:
                        faces.append({**h, "box": [round(v, 1) for v in b], "landmarks": [[round(p[0] * s - ox, 1), round(p[1] * s - oy, 1)] for p in h["landmarks"]], "face_px": round(min(b[2], b[3]), 1)})
                out["items"].append({**{k: v for k, v in it.items() if k not in ("faces", "image")}, "image": name, "frame_id": f"{it.get('frame_id')}-f{it['faces'].index(g)}-s{S}", "width": W, "height": H,
                                     "faces": faces, "derived_from": it["image"], "target_face_px": S})
    return out, n


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--manifest", required=True); ap.add_argument("--images", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--sizes", default="30,50,80,120"); ap.add_argument("--width", type=int, default=640); ap.add_argument("--height", type=int, default=360); a = ap.parse_args()
    import cv2
    m = json.load(open(a.manifest)); miss = [f for f in manifest_check.APPROVAL_FIELDS if not m.get("approval", {}).get(f)]
    if miss:
        print("REFUSED: the source manifest has an incomplete approval block, missing:", miss); sys.exit(2)
    os.makedirs(a.out, exist_ok=True)

    def load(it):
        im = cv2.imread(os.path.join(a.images, it["image"]), cv2.IMREAD_COLOR)
        if im is None:
            raise SystemExit("cannot read " + it["image"])
        return im[..., ::-1].copy()

    def save(name, rgb):
        cv2.imwrite(os.path.join(a.out, name), rgb[..., ::-1])
    out, n = build(m, load, save, [int(s) for s in a.sizes.split(",")], a.width, a.height)
    json.dump(out, open(os.path.join(a.out, "manifest.json"), "w"), indent=1)
    print(f"wrote {n} frames and manifest.json to {a.out} (same approval / delete-by date as the sources: delete them together)")


if __name__ == "__main__":
    main()
