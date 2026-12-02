#!/usr/bin/env python3
"""Host self-test of every real-model validation procedure, with SYNTHETIC data only (no face, no third-party weights unless the quarantined / zoo files are passed).

  selftest.py --server BUILD/vm_api_server --fixture BUILD/vm_pop_fixture --work DIR [--retina-onnx RetinaFace_mobile320.onnx --py-onnx PYTHON] [--standin-onnx F.onnx --py-rknn PYTHON]

It proves the PROCEDURES work (they run, refuse what they must refuse, detect what they must detect). It produces no accuracy figure and no threshold.
"""
import argparse, hashlib, json, os, shutil, signal, subprocess, sys, time, urllib.error, urllib.request
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser(); ap.add_argument("--server", required=True); ap.add_argument("--fixture", required=True); ap.add_argument("--work", required=True)
ap.add_argument("--retina-onnx"); ap.add_argument("--py-onnx", default=sys.executable); ap.add_argument("--standin-onnx"); ap.add_argument("--py-rknn"); a = ap.parse_args()
shutil.rmtree(a.work, ignore_errors=True); os.makedirs(a.work)
results = []


def check(name, ok, extra=""):
    results.append(bool(ok)); print(("PASS " if ok else "FAIL ") + name + ((" -- " + str(extra)[:300]) if not ok and extra else ""), flush=True)


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


# ---- 1. manifest eligibility: a synthetic manifest must be refused everywhere ------------------------------------------------------------------
sys.path.insert(0, HERE)
import manifest_check
synthetic = {"synthetic": True, "approval": {}, "items": [{"subset": "eval", "frame_id": 1, "ad": "a", "width": 640, "height": 360, "faces": [{"identity": "P1", "bucket": "small", "box": [1, 2, 3, 4], "landmarks": [[0, 0]] * 5}]}]}
chk = manifest_check.check(synthetic); bad = [c for c in chk if c["required"] and not c["pass"]]
check("manifest_check refuses a synthetic / unapproved manifest (approval, subsets, identities, counts)", len(bad) >= 6 and not manifest_check.eligible(synthetic), len(bad))
json.dump(synthetic, open(os.path.join(a.work, "synthetic_manifest.json"), "w"))
open(os.path.join(a.work, "emb.npz"), "wb").write(b"")
import numpy as np
np.savez(os.path.join(a.work, "emb.npz"), vectors=np.zeros((2, 4), np.float32), identity=np.array(["a", "b"]), frame=np.array(["x", "y"]), ad=np.array(["1", "1"]), bucket=np.array(["small", "small"]), subset=np.array(["dev", "eval"]))
r = run([sys.executable, os.path.join(HERE, "retrieval_eval.py"), "--embeddings", os.path.join(a.work, "emb.npz"), "--manifest", os.path.join(a.work, "synthetic_manifest.json")])
check("retrieval_eval refuses to report a threshold or accuracy for an ineligible manifest (exit 2, no numbers)", r.returncode == 2 and "NOT ELIGIBLE" in r.stdout and "false_match_rate" not in r.stdout, r.stdout[-200:])

# ---- 2. retrieval and RGB/BGR machinery on synthetic clusters -----------------------------------------------------------------------------------
r = run([sys.executable, os.path.join(HERE, "retrieval_eval.py"), "--selftest"]); check("retrieval_eval machinery (synthetic clusters, no threshold output)", r.returncode == 0 and "SELFTEST PASS" in r.stdout and "WATERMARK" in r.stdout, r.stdout[-200:])
r = run([sys.executable, os.path.join(HERE, "rgb_bgr_check.py"), "--selftest"]); check("rgb_bgr_check identifies the channel order a toy embedder depends on (bootstrap over identities)", r.returncode == 0 and "SELFTEST PASS" in r.stdout, r.stdout[-200:])

# ---- 3. detector pipeline smoke (zoo RetinaFace ONNX, synthetic non-face frames) ---------------------------------------------------------------------
if a.retina_onnx:
    r = run([a.py_onnx, os.path.join(HERE, "detector_eval.py"), "--onnx", a.retina_onnx, "--smoke"]); check("detector_eval runs whole / tiles x rgb / bgr on synthetic non-face frames (1 vs 6 inferences per frame)", r.returncode == 0 and "SMOKE PASS" in r.stdout, r.stdout[-300:])
    r = run([a.py_onnx, os.path.join(HERE, "detector_eval.py"), "--onnx", a.retina_onnx, "--manifest", os.path.join(a.work, "synthetic_manifest.json"), "--images", a.work]); check("detector_eval refuses an ineligible manifest", r.returncode == 2 and "NOT ELIGIBLE" in r.stdout, r.stdout[-200:])

# ---- 4. ONNX vs RKNN FP16 on the random-weight stand-in; refusal without the licence flag ------------------------------------------------------------
if a.standin_onnx and a.py_rknn:
    r = run([a.py_rknn, os.path.join(HERE, "onnx_vs_rknn_compare.py"), "--onnx", a.standin_onnx, "--build-fp16", "--synthetic", "6", "--work", os.path.join(a.work, "cmp")]); check("onnx_vs_rknn_compare refuses to convert without --licence-cleared", r.returncode == 3 and "REFUSED" in r.stdout, r.stdout[-200:])
    r = run([a.py_rknn, os.path.join(HERE, "onnx_vs_rknn_compare.py"), "--onnx", a.standin_onnx, "--build-fp16", "--licence-cleared", "--synthetic", "12", "--work", os.path.join(a.work, "cmp"), "--json", os.path.join(a.work, "cmp.json")], timeout=280)
    try: j = json.load(open(os.path.join(a.work, "cmp.json")))
    except Exception: j = {}
    check("onnx_vs_rknn_compare: FP16 simulator vs ONNX on the stand-in (cosine >= 0.9999, pairwise structure preserved)", j.get("cosine_min", 0) > 0.9999 and j.get("pairwise_cosine_max_abs_diff", 1) < 0.01, j)

# ---- 5. perf harness and purge verification against the host server (synthetic mock backend) ------------------------------------------------------
PORT = 20491; BASE = f"http://127.0.0.1:{PORT}"; POP = os.path.join(a.work, "pop"); CAM = os.path.join(a.work, "cam"); os.makedirs(CAM); os.makedirs(os.path.join(a.work, "jobs")); open(os.path.join(a.work, "events.jsonl"), "w").close()
PAL = [(200, 150, 110), (110, 170, 120), (120, 130, 200), (200, 200, 90)]


def frame(path, faces):
    im = Image.new("RGB", (640, 360), (90, 90, 100)); d = ImageDraw.Draw(im)
    for x, y, s, i in faces:
        d.rectangle([x, y, x + s, y + s], fill=PAL[i % 4])
        for k in range(0, s, 8): d.line([x + k, y, x + k, y + s], fill=(255 - PAL[i % 4][0], 20, 20))
        d.ellipse([x + .25 * s, y + .3 * s, x + .35 * s, y + .4 * s], fill=(15, 15, 15)); d.ellipse([x + .65 * s, y + .3 * s, x + .75 * s, y + .4 * s], fill=(15, 15, 15))
        for t in range(4): d.rectangle([x + t, y + t, x + s - 1 - t, y + s - 1 - t], outline=(255, 0, 255))
    im.save(path, quality=92)


now = int(time.time() * 1000); T = now - 600000; args = [a.fixture, "--root", POP, "--session", f"sv:ad-a:ad-a:{T}"]
for k in range(6):
    f = os.path.join(a.work, f"f{k}.jpg"); frame(f, [(100 + 30 * k, 60, 100, k)]); args += ["--hist", f"sv:{k}:{T + 500 + k * 1000}:{f}:ad-a"]
subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
cfg = os.path.join(a.work, "cfg.json")
json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": CAM, "stored_width": 640, "stored_height": 360, "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
           "pop": {"enabled": True, "storage_root": POP, "events_path": os.path.join(a.work, "events.jsonl"), "jobs_dir": os.path.join(a.work, "jobs"), "poll_ms": 100, "capture_backend": "resilience_grpc", "history": {"enabled": True}},
           "faces": {"enabled": True, "backend": "none", "backfill_pause_ms": 20, "housekeeping_interval_s": 0, "idle_unload_s": 3, "min_sharpness": 1.0, "min_det_score": 0.5,
           "purge": {"admin_token_sha256": hashlib.sha256(b"selftest-synthetic-admin").hexdigest(), "require_approval_ref": True}}}}, open(cfg, "w"))
srv = subprocess.Popen([a.server, "--config", cfg, "--port", str(PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--face-backend", "mock", "--status-file", os.path.join(a.work, "st.json")], stdout=open(os.path.join(a.work, "srv.log"), "w"), stderr=subprocess.STDOUT)
try:
    for _ in range(60):
        try:
            urllib.request.urlopen(BASE + "/api/vm/status", timeout=2); break
        except Exception: time.sleep(0.3)
    r = run([sys.executable, os.path.join(HERE, "face_perf_matrix.py"), "--api", BASE, "--session", "sv", "--out", os.path.join(a.work, "perf"), "--selftest", "--limit", "6", "--queries", "6", "--baseline-s", "3", "--idle-wait-s", "40"], timeout=200)
    check("face_perf_matrix harness: baseline (models not loaded), bounded backfill, on-demand latencies, idle release (synthetic mock backend)", r.returncode == 0 and "SELFTEST PASS" in r.stdout, r.stdout[-400:] + r.stderr[-200:])
    r2 = run([sys.executable, os.path.join(HERE, "face_perf_matrix.py"), "--api", BASE, "--session", "sv", "--out", a.work]); check("face_perf_matrix refuses to run without --i-have-approval", r2.returncode != 0 and "REFUSED" in (r2.stdout + r2.stderr))
    db = os.path.join(CAM, "faces", "faces.db"); fp = os.path.join(a.work, "fp.json"); before = os.path.join(a.work, "faces_before_purge.db"); shutil.copy(db, before)
    popdb = os.path.join(POP, "pop.db"); crops = os.path.join(CAM, "faces", "face_crops")
    ADM = {"X-VM-Admin-Token": "selftest-synthetic-admin"}

    def post(body, hdr=None):
        req = urllib.request.Request(BASE + "/api/vm/faces/purge", data=json.dumps(body).encode(), method="POST", headers={"Content-Type": "application/json", "Origin": BASE, **(hdr or {})})
        try: return 200, json.loads(urllib.request.urlopen(req, timeout=30).read())
        except urllib.error.HTTPError as e: return e.code, json.loads(e.read())
    V = [sys.executable, os.path.join(HERE, "purge_verify.py")]
    r = run(V + ["snapshot", "--db", db, "--session", "sv", "--pop-db", popdb, "--out", fp]); check("purge_verify snapshot records vector fingerprints, crop file names and the PoP evidence counts", r.returncode == 0 and "fingerprints" in r.stdout and json.load(open(fp))["fingerprints"] and json.load(open(fp))["crop_files"] and json.load(open(fp))["pop_before"]["history_rows"] > 0, r.stdout + r.stderr)
    neg = run(V + ["verify", "--db", before, "--snapshot", fp, "--session", "sv"]); check("negative control: the residue scan of the ACTIVE database finds the vectors in a copy taken BEFORE the purge (so it can detect leftovers)", neg.returncode == 1 and "1 ACTIVE DATABASE: FAIL" in neg.stdout and "PURGE INCOMPLETE" in neg.stdout, neg.stdout[-300:])
    st_, rj = post({"session_id": "sv", "scope": "faces", "dry_run": False, "confirm": "purge session", "reason": "selftest"}); check("a real purge without the administrator credential is refused (the confirmation phrase is not an authorisation)", st_ == 403 and rj["error"] == "admin_required", rj)
    st_, rj = post({"session_id": "sv", "scope": "faces", "dry_run": False, "confirm": "purge session", "reason": "selftest"}, ADM)
    check("session purge (faces only): crop files and PoP evidence files are reported SEPARATELY (crops deleted, no evidence file touched)", st_ == 200 and rj["result"]["crop_files_unlinked"] > 0 and rj["result"]["pop_files_unlinked"] == 0 and rj["result"]["history_rows_removed"] == 0 and rj["verification"]["ok"], rj)
    v = run(V + ["verify", "--db", db, "--crops", crops, "--snapshot", fp, "--session", "sv", "--pop-db", popdb, "--pop-root", POP, "--expect-evidence", "retained", "--backup", before])
    check("purge_verify reports four separate outcomes: active database PASS, crop files PASS, PoP evidence retained as expected, backup retains the data - and exits 0", v.returncode == 0 and "1 ACTIVE DATABASE: PASS" in v.stdout and "2 FACE CROP FILES: PASS" in v.stdout and "3 PoP EVIDENCE: PASS" in v.stdout and "RETAINS the purged vectors" in v.stdout and "4 BACKUPS: PASS" in v.stdout, v.stdout[-900:])
    v2 = run(V + ["verify", "--db", db, "--crops", crops, "--snapshot", fp, "--session", "sv", "--backup", before, "--require-backups-purged"]); check("... with --require-backups-purged the retained backup makes the run fail while the active database is still reported PASS", v2.returncode == 1 and "1 ACTIVE DATABASE: PASS" in v2.stdout and "4 BACKUPS: FAIL" in v2.stdout, v2.stdout[-500:])
    st_, rj = post({"session_id": "sv", "scope": "faces+history", "dry_run": False, "confirm": "purge session", "approval_ref": "SELFTEST-1"}, ADM)
    check("releasing the history evidence is a separate, approved step (pop files unlinked, crops already gone)", st_ == 200 and rj["result"]["history_rows_removed"] > 0 and rj["result"]["pop_files_unlinked"] > 0 and rj["result"]["crop_files_unlinked"] == 0, rj)
    v3 = run(V + ["verify", "--db", db, "--crops", crops, "--snapshot", fp, "--session", "sv", "--pop-db", popdb, "--pop-root", POP, "--expect-evidence", "released"]); check("purge_verify: PoP evidence RELEASED as expected", v3.returncode == 0 and "3 PoP EVIDENCE: PASS" in v3.stdout, v3.stdout[-500:])
    st_, pj = post({"all": True, "confirm": "delete all face data"}, ADM)
    check("purge-all API deletes and vacuums (with the administrator credential)", st_ == 200 and pj.get("vacuumed") is True, pj)
    r = run(V + ["verify", "--db", db, "--crops", crops, "--snapshot", fp, "--all", "--absent", before + ".gone"]); check("purge_verify --all: no rows, no crops, no vector fingerprint left in faces.db after purge + secure_delete + VACUUM", r.returncode == 0 and "PURGE VERIFIED" in r.stdout, r.stdout[-500:])
finally:
    srv.send_signal(signal.SIGTERM)
    try: srv.wait(8)
    except Exception: srv.kill()
print(f"RESULT {sum(results)}/{len(results)} passed"); sys.exit(0 if all(results) else 1)
