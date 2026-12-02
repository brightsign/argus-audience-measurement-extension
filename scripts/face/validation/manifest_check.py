#!/usr/bin/env python3
"""Check an evaluation-dataset manifest against the minimum requirements of docs/FACE_TEST_MEDIA_REQUIREMENTS.md.

  manifest_check.py MANIFEST.json [--json OUT]       exit 0 only when every REQUIRED check passes

The manifest holds pseudonymous identity labels (P001 ...), never names. A manifest without a complete approval block, or flagged "synthetic", is never eligible for
threshold selection or accuracy reporting: the evaluation scripts call check() and refuse.
"""
import argparse, collections, datetime, json, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

MIN = {"identities_dev": 5, "identities_eval": 10, "frames_per_identity": 5, "faces_per_bucket": 30, "no_face_frames": 50, "cross_ad_identities": 3, "multi_face_frames": 20}
BUCKETS = ("small", "medium", "large", "blurred")
APPROVAL_FIELDS = ("approved_by", "approval_ref", "date", "consent_basis", "permitted_use", "retention_days", "delete_by", "storage_path", "access_list", "encrypted_storage")


def check(m):
    res = []

    def add(name, ok, detail="", required=True):
        res.append({"check": name, "pass": bool(ok), "detail": str(detail), "required": required})

    ap = m.get("approval", {})
    missing = [f for f in APPROVAL_FIELDS if not ap.get(f)]
    add("approval block complete (approver, reference, date, consent basis, permitted use, retention, delete-by date, storage path, access list, encrypted storage)", not missing, missing)
    add("not flagged synthetic (synthetic data can never produce accuracy figures or a threshold)", not m.get("synthetic", False))
    try:
        d = datetime.date.fromisoformat(ap.get("delete_by", ""))
        days = (d - datetime.date.fromisoformat(ap.get("date", "1970-01-01"))).days
        add("delete-by date is in the future and within the retention window", d > datetime.date.today() and 0 < days <= int(ap.get("retention_days", 0)), d)
    except Exception as e:
        add("delete-by date valid", False, e)
    add("permitted use is internal offline evaluation", "evaluation" in str(ap.get("permitted_use", "")).lower(), ap.get("permitted_use"))
    items = m.get("items", [])
    faces = [(it, f) for it in items for f in it.get("faces", [])]
    subs = collections.defaultdict(list)
    for it, f in faces:
        subs[it.get("subset")].append((it, f))
    add("two independent subsets, dev and eval", set(subs) >= {"dev", "eval"}, sorted(str(k) for k in subs))
    ids = {s: {f["identity"] for _, f in subs[s] if f.get("identity")} for s in ("dev", "eval")}
    add("identities are DISJOINT between dev and eval (thresholds are calibrated on people the evaluation never sees)", not (ids["dev"] & ids["eval"]), sorted(ids["dev"] & ids["eval"])[:5])
    imgs = {s: {it.get("image") for it in items if it.get("subset") == s and it.get("image")} for s in ("dev", "eval")}
    add("dev and eval share no source image (a frame cannot calibrate and evaluate)", not (imgs["dev"] & imgs["eval"]), sorted(imgs["dev"] & imgs["eval"])[:5])
    ads_by = {s: {it.get("ad") for it in items if it.get("subset") == s and it.get("ad")} for s in ("dev", "eval")}
    add("dev and eval come from different advertisements (recommended: near-identical frames of one clip must not sit on both sides)", not (ads_by["dev"] & ads_by["eval"]), sorted(ads_by["dev"] & ads_by["eval"])[:5], required=False)
    add(f"at least {MIN['identities_dev']} dev and {MIN['identities_eval']} eval identities", len(ids["dev"]) >= MIN["identities_dev"] and len(ids["eval"]) >= MIN["identities_eval"], {k: len(v) for k, v in ids.items()})
    for s in ("dev", "eval"):
        per = collections.defaultdict(set)
        for it, f in subs[s]:
            if f.get("identity"):
                per[f["identity"]].add(it.get("frame_id"))
        short = [i for i, fr in per.items() if len(fr) < MIN["frames_per_identity"]]
        add(f"{s}: every identity appears in at least {MIN['frames_per_identity']} different frames", bool(per) and not short, short[:5])
    ads = collections.defaultdict(set)
    for it, f in subs["eval"]:
        if f.get("identity"):
            ads[f["identity"]].add(it.get("ad"))
    cross = [i for i, a in ads.items() if len(a) >= 2]
    add(f"at least {MIN['cross_ad_identities']} eval identities appear in two or more advertisements", len(cross) >= MIN["cross_ad_identities"], len(cross))
    for b in BUCKETS:
        n = sum(1 for _, f in subs["eval"] if f.get("bucket") == b)
        add(f"eval: at least {MIN['faces_per_bucket']} '{b}' faces", n >= MIN["faces_per_bucket"], n)
    add(f"at least {MIN['no_face_frames']} no-face frames (eval)", sum(1 for it in items if it.get("subset") == "eval" and not it.get("faces")) >= MIN["no_face_frames"])
    add(f"at least {MIN['multi_face_frames']} frames with two or more faces (eval)", sum(1 for it in items if it.get("subset") == "eval" and len(it.get("faces", [])) >= 2) >= MIN["multi_face_frames"])
    add("every face has a pseudonymous identity label (no names), a bucket, a box and 5 landmarks",
        bool(faces) and all(f.get("bucket") in BUCKETS and len(f.get("landmarks", [])) == 5 and len(f.get("box", [])) == 4 and not any(k in f for k in ("name", "full_name")) for _, f in faces))
    add("frames have the stored display resolution 640x360", bool(items) and all(it.get("width") == 640 and it.get("height") == 360 for it in items))
    return res


def eligible(m):
    return all(x["pass"] for x in check(m) if x["required"])


if __name__ == "__main__":
    ap = argparse.ArgumentParser(); ap.add_argument("manifest"); ap.add_argument("--json"); a = ap.parse_args()
    r = check(json.load(open(a.manifest)))
    for x in r:
        print(("PASS " if x["pass"] else "FAIL ") + x["check"] + ("" if x["pass"] or not x["detail"] else f" -- {x['detail']}"))
    bad = [x for x in r if x["required"] and not x["pass"]]
    try:
        import stat_bounds
        m_ = json.load(open(a.manifest)); n_eval = len({f["identity"] for it in m_.get("items", []) if it.get("subset") == "eval" for f in it.get("faces", []) if f.get("identity")})
        if n_eval:
            print("STATISTICAL REACH of the eval subset (independent units are PEOPLE, not face pairs):")
            print("  identities %d, identity pairs %d, disjoint identity pairs %d" % (n_eval, n_eval * (n_eval - 1) // 2, n_eval // 2))
            for t_ in (0.05, 0.01, 0.001): print("  to bound the false-match rate at %g with zero observed false matches: %d identities (identity-pair basis) / %d (disjoint-pair basis)" % (t_, stat_bounds.identities_needed(t_), stat_bounds.identities_needed(t_, basis="disjoint")))
    except Exception: pass
    print(f"RESULT {'ELIGIBLE' if not bad else 'NOT ELIGIBLE'} ({len(bad)} required checks failing)")
    if a.json:
        json.dump(r, open(a.json, "w"), indent=1)
    sys.exit(1 if bad else 0)
