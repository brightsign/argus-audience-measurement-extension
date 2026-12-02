#!/usr/bin/env python3
"""Prepare the two-person FUNCTIONAL SMOKE-TEST dataset (docs/FACE_EVAL_DATASET_PLAN.md): validate the approved smoke manifest, verify image hashes, make controlled-size 640x360 frames and
synthetic advertisement scenes, and write a custody / deletion log skeleton.

  prepare_smoke_dataset.py --manifest M.json --images DIR --out OUT_DIR [--sizes 30,50,80,120]          real run (needs a completed approval + consent)
  prepare_smoke_dataset.py --manifest M.json --images DIR --out OUT_DIR --synthetic-selftest            self-test mode: ONLY for a manifest flagged "synthetic": true (generated, non-face images)

Exit 2 = refused before any image is read or written. It never loads a model and never runs inference.

What it is NOT: the manifest of a two-person smoke test can never satisfy docs/FACE_TEST_MEDIA_REQUIREMENTS.md (it needs >= 5 dev and >= 10 eval identities), so scripts/face/eval_face_matching.py
(threshold / accuracy driver) correctly refuses it. Smoke frames are matched with `host_face_pipeline.py rank` (raw cosines, no threshold) and nothing here supports an accuracy claim.

Reuse: the controlled face-size windows come from make_scale_fixtures.build(); advertisement scenes paste make_scale_fixtures.make_window() patches (same scaling / landmark mapping) onto a generated
background; approval fields come from validation/manifest_check.APPROVAL_FIELDS.

Smoke manifest = the section 5 manifest of docs/FACE_TEST_MEDIA_REQUIREMENTS.md plus:
  "kind": "smoke_functional"
  "participants": [{"identity": "P001", "adult_confirmed": true, "consent_ref": "...", "consent_date": "YYYY-MM-DD", "withdrawn": false}, ...]    (pseudonymous; the key to real names is NOT stored here)
  approval.custodian (named person holding the images)
  items: {"image", "sha256", "scenario": "A1|A2|B1|B2|AB|NONE", "identities": [...], "width", "height", "faces": [{"identity", "box": [x,y,w,h], "landmarks": [[x,y] x5]}]}
Boxes and landmarks are human-checked annotations of the photographs.
"""
import argparse, datetime, hashlib, json, os, re, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "validation")); sys.path.insert(0, HERE)
import manifest_check
import make_scale_fixtures as MS

REPO_ROOT = os.path.realpath(os.path.join(HERE, "..", ".."))
SCENARIOS = ("A1", "A2", "B1", "B2", "AB", "NONE")
PLACEHOLDER = re.compile(r"^\s*(_+|<.*>|todo.*|fill.*|tbd|n/?a|none|xxx+)?\s*$", re.I)
PSEUDONYM = re.compile(r"^P\d{3,}$")
MAX_RETENTION_DAYS = 30
WATERMARK = "SYNTHETIC SELF-TEST OUTPUT: generated non-face patterns; no person, no consent, no biometric content; not evidence of anything."


class Refused(Exception):
    pass


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def _inside(path, root):
    path, root = os.path.realpath(path), os.path.realpath(root)
    return path == root or path.startswith(root + os.sep)


def validate(m, images_dir, out_dir, synthetic_mode, today=None):
    """Returns a list of problems (empty = eligible). Pure: reads only the image files for the hash check."""
    P = []
    today = today or datetime.date.today()
    syn = bool(m.get("synthetic", False))
    if m.get("kind") != "smoke_functional":
        P.append('kind must be "smoke_functional"')
    if synthetic_mode and not syn:
        P.append("--synthetic-selftest accepts only a manifest flagged synthetic: true (a real manifest can not be run in self-test mode)")
    if syn and not synthetic_mode:
        P.append('manifest is flagged synthetic: true: a real run refuses it (use --synthetic-selftest for generated fixtures)')
    ap = m.get("approval", {}) or {}
    if not synthetic_mode:
        for f in manifest_check.APPROVAL_FIELDS + ("custodian",):
            v = ap.get(f)
            if v in (None, "", [], False) and f != "encrypted_storage" or (isinstance(v, str) and PLACEHOLDER.match(v)):
                P.append(f"approval.{f} is empty or a placeholder")
        if ap.get("encrypted_storage") is not True:
            P.append("approval.encrypted_storage must be true")
        if not (isinstance(ap.get("access_list"), list) and ap.get("access_list") and all(isinstance(x, str) and not PLACEHOLDER.match(x) for x in ap["access_list"])):
            P.append("approval.access_list must be a non-empty list of named people")
        if "evaluation" not in str(ap.get("permitted_use", "")).lower():
            P.append("approval.permitted_use must be internal offline evaluation")
        try:
            d = datetime.date.fromisoformat(ap.get("delete_by", "")); a = datetime.date.fromisoformat(ap.get("date", ""))
            rd = int(ap.get("retention_days", 0))
            if not (d > today and 0 < (d - a).days <= rd <= MAX_RETENTION_DAYS):
                P.append(f"delete_by must be in the future and within retention_days <= {MAX_RETENTION_DAYS} of the approval date")
        except Exception as e:
            P.append(f"approval date / delete_by / retention_days invalid ({e})")
        sp = str(ap.get("storage_path", ""))
        if sp and (not os.path.isabs(sp) or _inside(sp, REPO_ROOT) or sp.startswith("/storage")):
            P.append("approval.storage_path must be an absolute host path outside the Git working tree and outside the player storage")
        for label, pth in (("images directory", images_dir), ("output directory", out_dir)):
            if _inside(pth, REPO_ROOT):
                P.append(f"{label} is inside the repository working tree (face data must live outside Git)")
            if str(pth).startswith("/storage"):
                P.append(f"{label} is on player storage")
    parts = m.get("participants", []) or []
    ids = []
    for p in parts:
        i = str(p.get("identity", ""))
        ids.append(i)
        if not PSEUDONYM.match(i):
            P.append(f"participant identity {i!r} is not a pseudonymous label P001...")
        if any(k in p for k in ("name", "full_name", "email", "phone")):
            P.append(f"participant {i}: personal identifiers are not allowed in the manifest")
        if p.get("withdrawn"):
            P.append(f"participant {i} has withdrawn: their images must be deleted, not processed")
        if not synthetic_mode:
            if p.get("adult_confirmed") is not True:
                P.append(f"participant {i}: adult_confirmed must be true")
            for f in ("consent_ref", "consent_date"):
                if not p.get(f) or PLACEHOLDER.match(str(p.get(f))):
                    P.append(f"participant {i}: {f} missing (a signed consent form is required before any photograph is processed)")
    if len(set(ids)) != 2:
        P.append("exactly two distinct participants (person A and person B) are required")
    items = m.get("items", []) or []
    by = {}
    for it in items:
        by.setdefault(it.get("scenario"), []).append(it)
    need = {"A1": 1, "A2": 1, "B1": 1, "B2": 1, "AB": 1, "NONE": 1}
    for s, n in need.items():
        if len(by.get(s, [])) != n:
            P.append(f"scenario {s}: exactly {n} image required (found {len(by.get(s, []))})")
    for s in by:
        if s not in SCENARIOS:
            P.append(f"unknown scenario {s!r}")
    if len(ids) == 2 and not P:
        a, b = ids
        want = {"A1": {a}, "A2": {a}, "B1": {b}, "B2": {b}, "AB": {a, b}, "NONE": set()}
        for s, it in ((s, by[s][0]) for s in SCENARIOS):
            got = {f.get("identity") for f in it.get("faces", [])}
            if got != want[s]:
                P.append(f"scenario {s}: faces {sorted(map(str, got))} do not match the expected people {sorted(want[s])}")
    for it in items:
        name = it.get("image", "")
        pth = os.path.join(images_dir, name)
        if not name or os.path.isabs(name) or ".." in name.split("/"):
            P.append(f"unsafe image path {name!r}")
            continue
        if not os.path.isfile(pth):
            P.append(f"{name}: file not found")
            continue
        if not it.get("sha256") or sha256_file(pth) != it["sha256"]:
            P.append(f"{name}: sha256 missing or does not match the file")
        for f in it.get("faces", []):
            if len(f.get("box", [])) != 4 or len(f.get("landmarks", [])) != 5:
                P.append(f"{name}: every face needs a box and 5 landmarks (human-checked annotation)")
                break
        if not synthetic_mode and (not it.get("source") or PLACEHOLDER.match(str(it.get("source")))):
            P.append(f"{name}: source (who took the photograph, under which consent) is missing")
    return P


def _bg(seed, W=640, H=360):
    """Generated advertisement background (no person): vertical gradient plus seeded coloured bars and text-like blocks."""
    r = np.random.RandomState(seed)
    c0, c1 = r.randint(30, 200, 3), r.randint(30, 200, 3)
    t = np.linspace(0, 1, H)[:, None, None]
    bg = (c0[None, None, :] * (1 - t) + c1[None, None, :] * t) * np.ones((H, W, 3))
    for _ in range(5):
        x0, y0 = r.randint(0, W - 80), r.randint(0, H - 30); w, h = r.randint(40, 220), r.randint(10, 26)
        bg[y0:y0 + h, x0:x0 + w] = r.randint(0, 255, 3)
    return np.clip(bg, 0, 255).astype(np.uint8)


def _paste_scene(bg, placements, load):
    """placements: [(item, face_dict, target_px)]. Returns (frame, faces[]) with boxes / landmarks in the frame."""
    H, W = bg.shape[:2]
    frame = bg.copy(); faces = []; n = len(placements)
    for k, (it, g, size) in enumerate(placements):
        pw = ph = int(round(max(size * 2.4, 64)))
        pw, ph = min(pw, W), min(ph, H)
        win, nb, nl, _, _ = MS.make_window(load(it), g["box"], g["landmarks"], size, pw, ph)
        cx = int(round(W * (k + 1) / (n + 1))); x0 = int(np.clip(cx - pw // 2, 0, W - pw)); y0 = (H - ph) // 2
        frame[y0:y0 + ph, x0:x0 + pw] = win
        box = [nb[0] + x0, nb[1] + y0, nb[2], nb[3]]
        if box[0] < 0 or box[1] < 0 or box[0] + box[2] > W or box[1] + box[3] > H:
            raise Refused(f"face of {g['identity']} does not fit the 640x360 scene at {size}px")
        faces.append({"identity": g["identity"], "box": [round(v, 1) for v in box], "landmarks": [[round(p[0] + x0, 1), round(p[1] + y0, 1)] for p in nl],
                      "face_px": round(min(box[2], box[3]), 1), "source_image": it["image"]})
    return frame, faces


def scene_plan(m):
    """Default synthetic-advertisement scenes. A and B are the two participants in manifest order; each person appears in two different ad scenes, from different source photographs."""
    a, b = [p["identity"] for p in m["participants"]]
    S = {it["scenario"]: it for it in m["items"]}
    face = lambda s, ident: next(f for f in S[s]["faces"] if f["identity"] == ident)
    return [
        {"scene": "ad-1-both", "ad": "ad-1", "bg_seed": 11, "note": "two people in one advertisement (A large, B small)", "place": [(S["A1"], face("A1", a), 120), (S["B1"], face("B1", b), 50)]},
        {"scene": "ad-2-both", "ad": "ad-2", "bg_seed": 22, "note": "the same two people again, other photographs and sizes, in a second advertisement", "place": [(S["A2"], face("A2", a), 80), (S["B2"], face("B2", b), 30)]},
        {"scene": "ad-3-B-only", "ad": "ad-3", "bg_seed": 33, "note": "person A is ABSENT (absent-person query for A)", "place": [(S["B2"], face("B2", b), 80)]},
        {"scene": "ad-4-A-only", "ad": "ad-4", "bg_seed": 44, "note": "person B is ABSENT (absent-person query for B)", "place": [(S["A1"], face("A1", a), 50)]},
        {"scene": "ad-5-together-photo", "ad": "ad-5", "bg_seed": 55, "note": "both people from the one photograph that contains both", "place": [(S["AB"], face("AB", a), 80), (S["AB"], face("AB", b), 80)]},
        {"scene": "ad-6-no-people", "ad": "ad-6", "bg_seed": 66, "note": "advertisement without any person", "place": []},
    ]


def prepare(m, images_dir, out_dir, sizes, synthetic_mode, loader=None, saver=None):
    import cv2
    load_cache = {}

    def load(it):
        if it["image"] not in load_cache:
            im = cv2.imread(os.path.join(images_dir, it["image"]), cv2.IMREAD_COLOR)
            if im is None:
                raise Refused("cannot read " + it["image"])
            load_cache[it["image"]] = im[..., ::-1].copy()
        return load_cache[it["image"]]
    save = saver or (lambda name, rgb: cv2.imwrite(os.path.join(out_dir, "frames", name), rgb[..., ::-1]))
    os.makedirs(os.path.join(out_dir, "frames"), mode=0o700, exist_ok=True)
    os.chmod(out_dir, 0o700); os.chmod(os.path.join(out_dir, "frames"), 0o700)
    out_items, files = [], []

    # 1. controlled face-size windows from every face-bearing photograph (make_scale_fixtures.build: same box / landmark transform, same inheritance of approval)
    face_items = [it for it in m["items"] if it.get("faces")]
    ladder, _ = MS.build({**{k: v for k, v in m.items() if k != "items"}, "items": face_items}, load, lambda n, rgb: save("size_" + n, rgb), sizes)
    for it in ladder["items"]:
        it = {**it, "image": "size_" + it["image"], "ad": "size-ladder", "kind": "photo_window", "subset": "smoke"}
        out_items.append(it)
    # 2. synthetic advertisement scenes
    presence = {}
    for sc in scene_plan(m):
        frame, faces = _paste_scene(_bg(sc["bg_seed"]), sc["place"], load)
        name = sc["scene"] + ".png"; save(name, frame)
        out_items.append({"image": name, "frame_id": sc["scene"], "subset": "smoke", "ad": sc["ad"], "scene": sc["scene"], "kind": "ad_composite", "note": sc["note"],
                          "width": 640, "height": 360, "faces": faces, "derived_from": sorted({f["source_image"] for f in faces})})
        for f in faces:
            presence.setdefault(f["identity"], []).append({"scene": sc["scene"], "ad": sc["ad"], "face_px": f["face_px"], "source_image": f["source_image"]})
    # 3. the no-people photograph, letterboxed to 640x360 (a real no-face frame)
    none = next(it for it in m["items"] if it["scenario"] == "NONE")
    im = load(none); s = min(640 / im.shape[1], 360 / im.shape[0]); nw, nh = int(round(im.shape[1] * s)), int(round(im.shape[0] * s))
    canvas = np.full((360, 640, 3), 114, np.uint8); canvas[(360 - nh) // 2:(360 - nh) // 2 + nh, (640 - nw) // 2:(640 - nw) // 2 + nw] = cv2.resize(im, (nw, nh), interpolation=cv2.INTER_AREA)
    save("no_people_photo.png", canvas)
    out_items.append({"image": "no_people_photo.png", "frame_id": "no-people-photo", "subset": "smoke", "ad": "none", "kind": "no_face_photo", "width": 640, "height": 360, "faces": [], "derived_from": [none["image"]]})

    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    syn = bool(m.get("synthetic"))
    fm = {"dataset_id": m.get("dataset_id"), "kind": "smoke_frames", "synthetic": syn, "approval": m.get("approval"), "participants": [{"identity": p["identity"]} for p in m["participants"]],
          "derived": {"sizes": list(sizes), "width": 640, "height": 360, "from": "smoke_functional manifest " + str(m.get("dataset_id"))}, "items": out_items,
          "SCOPE": "functional smoke test only: two people cannot support a threshold, calibration or any accuracy statement; report raw cosines and rankings only"}
    if syn:
        fm["WATERMARK"] = WATERMARK
    json.dump(fm, open(os.path.join(out_dir, "smoke_frames_manifest.json"), "w"), indent=1)
    json.dump({"dataset_id": m.get("dataset_id"), "persons": presence, "note": "which advertisement scene each person appears in; A and B each appear in >= 2 different ads from different photographs, and each is absent from at least one ad"},
              open(os.path.join(out_dir, "scene_index.json"), "w"), indent=1)
    for root, _, fs in os.walk(out_dir):
        for f in sorted(fs):
            if f in ("custody_log.json",):
                continue
            p = os.path.join(root, f); os.chmod(p, 0o600)
            files.append({"path": os.path.relpath(p, out_dir), "sha256": sha256_file(p), "bytes": os.path.getsize(p)})
    ap = m.get("approval", {}) or {}
    log = {"dataset_id": m.get("dataset_id"), "synthetic": syn, "created_utc": now, "custodian": ap.get("custodian"), "storage_path": os.path.realpath(out_dir), "delete_by": ap.get("delete_by"),
           "source_images": [{"image": it["image"], "sha256": it.get("sha256"), "scenario": it.get("scenario")} for it in m["items"]], "derived_files": files,
           "access_events": [], "copies_made": [],
           "deletion": {"deleted_utc": None, "deleted_by": None, "method": None, "scope": "source images, derived frames, crops, embeddings, faces.db rows, ONNX/RKNN outputs, reports with per-face rows, copies listed above",
                        "verified_by": None, "remaining_copies_checked": None, "notes": None},
           "withdrawal_requests": []}
    if syn:
        log["WATERMARK"] = WATERMARK
    json.dump(log, open(os.path.join(out_dir, "custody_log.json"), "w"), indent=1); os.chmod(os.path.join(out_dir, "custody_log.json"), 0o600)
    return fm, log


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--manifest", required=True); ap.add_argument("--images", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--sizes", default="30,50,80,120"); ap.add_argument("--synthetic-selftest", action="store_true"); a = ap.parse_args(argv)
    m = json.load(open(a.manifest))
    probs = validate(m, a.images, a.out, a.synthetic_selftest)
    if probs:
        print("REFUSED: the smoke manifest / handling rules are not met; no image was processed and nothing was written.", file=sys.stderr)
        for p in probs:
            print("  -", p, file=sys.stderr)
        return 2
    if a.synthetic_selftest:
        print("SELF-TEST MODE: " + WATERMARK, file=sys.stderr)
    try:
        fm, log = prepare(m, a.images, a.out, [int(s) for s in a.sizes.split(",")], a.synthetic_selftest)
    except Refused as e:
        print("REFUSED:", e, file=sys.stderr); return 2
    print(f"wrote {len(fm['items'])} frames, scene_index.json, smoke_frames_manifest.json and custody_log.json to {a.out} (delete by {log['delete_by']}; derived data follows the same retention)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
