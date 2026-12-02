#!/usr/bin/env python3
"""Host end-to-end test of the HOST ONNX face backend ("onnx-host"): API level.

  vm_faces_onnx_host_e2e.py VM_API_SERVER VM_POP_FIXTURE STANDIN_DIR WORKDIR

VM_API_SERVER must be built with the host option (tests/host/face_onnx_host: -DFACE_ONNX_HOST=ON). STANDIN_DIR is the output of tests/host/face_onnx_host/gen_standin_models.py:
GENERATED stand-in ONNX graphs (a constant-tensor "YuNet" that emits a fixed face, a fixed random-projection "SFace"); no real weights, no real face, no real person and no third-party image
is used. "Persons" are coloured 6x6 patterns. This tests the policy and plumbing of the real-model path (approval, hash allow-list, refusal reasons, model-space separation, scope,
retention), NOT recognition accuracy.
"""
import hashlib, json, os, random, shutil, signal, subprocess, sys, time, urllib.error, urllib.request
from PIL import Image

SERVER, FIXTURE, STANDIN, WORK = sys.argv[1:5]
PORT = 20473
BASE = f"http://127.0.0.1:{PORT}"
shutil.rmtree(WORK, ignore_errors=True); os.makedirs(WORK)
CAM, POP = os.path.join(WORK, "cam"), os.path.join(WORK, "pop")
EVENTS, JOBS = os.path.join(WORK, "events.jsonl"), os.path.join(WORK, "jobs")
FACES = os.path.join(WORK, "faces_shared")        # one faces.db shared by every phase: the mock and the real model must live side by side in it
fails = []


def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + ((" -- " + str(extra)[:500]) if not cond and extra != "" else ""), flush=True)
    if not cond: fails.append(name)


def sha(n): return hashlib.sha256(open(os.path.join(STANDIN, n), "rb").read()).hexdigest()


def call(method, path, body=None, timeout=60):
    data = json.dumps(body).encode() if body is not None else None
    h = {"Content-Type": "application/json", "Origin": BASE} if data else {}
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=h)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            b = r.read(); return r.status, (json.loads(b) if "json" in r.headers.get("Content-Type", "") else b)
    except urllib.error.HTTPError as e:
        b = e.read(); return e.code, (json.loads(b) if "json" in e.headers.get("Content-Type", "") else b)


def write_cfg(path, **fx):
    f = {"enabled": True, "backend": "onnx-host", "live_scan": False, "backfill_pause_ms": 20, "max_backfill_frames": 100, "housekeeping_interval_s": 0, "mock_dimension": 128,
         "min_face_px": 40, "min_det_score": 0.5, "min_sharpness": 8.0, "storage_root": FACES,
         "detector_model": os.path.join(STANDIN, "yunet_one.onnx"), "embedder_model": os.path.join(STANDIN, "sface_ok.onnx")}
    f.update(fx)
    json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": CAM, "stored_width": 640, "stored_height": 360,
                                 "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
                                 "pop": {"enabled": True, "storage_root": POP, "events_path": EVENTS, "jobs_dir": JOBS, "poll_ms": 100, "capture_backend": "resilience_grpc", "history": {"enabled": True}},
                                 "faces": f}}, open(path, "w"))


def start(cfg, name, backend="onnx-host"):
    p = subprocess.Popen([SERVER, "--config", cfg, "--port", str(PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--status-file", os.path.join(WORK, "st.json"),
                          "--face-backend", backend], stdout=open(os.path.join(WORK, name + ".log"), "w"), stderr=subprocess.STDOUT)
    for _ in range(100):
        try:
            if call("GET", "/api/vm/status")[0] == 200: return p
        except Exception: pass
        time.sleep(0.2)
    raise SystemExit("server did not start: " + name)


def stop(p):
    p.send_signal(signal.SIGTERM)
    try: p.wait(10)
    except Exception: p.kill()


def wait_backfill(timeout=90):
    t0 = time.time()
    while time.time() - t0 < timeout:
        st, s = call("GET", "/api/vm/faces/status")
        if st == 200 and s.get("indexer", {}).get("backfill", {}).get("state") in ("done", "cancelled", "error"): return s
        time.sleep(0.25)


def person_jpg(path, person, seed, gain=1.0):
    rnd = random.Random(1000 + person); pat = [[tuple(rnd.randint(40, 220) for _ in range(3)) for _ in range(6)] for _ in range(6)]
    im = Image.new("RGB", (640, 360), (110, 110, 110)); nz = random.Random(seed)
    for y in range(160):
        for x in range(160):
            c = pat[y * 6 // 160][x * 6 // 160]; im.putpixel((240 + x, 80 + y), tuple(min(255, max(0, int(v * gain) + nz.randint(-6, 6))) for v in c))
    im.save(path, quality=92)


os.makedirs(os.path.join(WORK, "dsp")); os.makedirs(JOBS); os.makedirs(CAM); open(EVENTS, "w").close()
now = int(time.time() * 1000); T_A, T_B = now - 3600000, now - 3000000
SPEC = [("sa", 0, 1, 21, 1.0), ("sa", 1, 1, 22, 0.85), ("sa", 2, 2, 23, 1.0), ("sb", 0, 3, 24, 1.0)]       # session, k, person, noise seed, gain
args = [FIXTURE, "--root", POP, "--session", f"sa:ad-a:ad-a:{T_A}", "--session", f"sb:ad-b:ad-b:{T_B}"]
for sid, k, person, seed, gain in SPEC:
    f = os.path.join(WORK, "dsp", f"{sid}_{k}.jpg"); person_jpg(f, person, seed, gain)
    args += ["--hist", f"{sid}:{k}:{(T_A if sid == 'sa' else T_B) + 500 + k * 1000}:{f}:{'ad-a' if sid == 'sa' else 'ad-b'}"]
subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True)
YS, SF = sha("yunet_one.onnx"), sha("sface_ok.onnx")
cfgn = [0]


def run(name, backend="onnx-host", **fx):
    cfgn[0] += 1; c = os.path.join(WORK, f"cfg{cfgn[0]}.json"); write_cfg(c, **fx); return start(c, name, backend)


def frames():
    st, fl = call("GET", "/api/vm/display-frames?limit=100"); return {(f["session_id"], f["playback_offset_ms"]): f["id"] for f in fl["frames"] if f["kind"] == "history"}


def nfaces(sid=""): return call("GET", "/api/vm/faces?limit=100" + (f"&session_id={sid}" if sid else ""))[1]["total"]


BF = "/api/vm/faces/backfill"
# ---------------------------------------------------------------- 1. refusals that need no model at all
srv = run("cfg_rknn_paths", detector_model="model/RetinaFace.rknn", embedder_model="model/face/sface_fp16.rknn", allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=[SF])
st, s = call("GET", "/api/vm/faces/status")
check("refused: the RKNN default paths are not accepted by onnx-host, with a clear reason", st == 200 and ".onnx" in s["reason"] and "refused" in s["reason"], s.get("reason"))
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": 1}); check("refused: detect -> 503 models_unavailable carrying the reason", st == 503 and r["error"] == "models_unavailable" and ".onnx" in r["message"], (st, r))
stop(srv)
srv = run("missing_file", detector_model=os.path.join(STANDIN, "nope.onnx"), allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=[SF])
st, s = call("GET", "/api/vm/faces/status"); check("refused: a missing model file is reported in the status reason", "not found" in s["reason"] and "nope.onnx" in s["reason"], s.get("reason"))
stop(srv)

# ---------------------------------------------------------------- 2. the policy gates (same behaviour as the other real backends)
srv = run("unapproved")
F = frames(); fid = F[("sa", 520)]
st, s = call("GET", "/api/vm/faces/status"); ix = s["indexer"]
check("allow_real_biometrics=false: blocked at start, NOTHING loaded", s["backend"] == "onnx-host" and ix["halted"] and ix["halted_kind"] == "approval" and ix["model_loads"] == 0 and ix["models_loaded"] is False, ix)
check("... status says what the backend is", "HOST real ONNX backend" in s["reason"] and s["config"]["allow_real_biometrics"] is False, s["reason"])
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid}); check("... detect -> 403 biometrics_not_approved", st == 403 and r["error"] == "biometrics_not_approved", (st, r))
st, r = call("POST", BF, {"session_id": "sa"}); check("... backfill -> 403", st == 403, (st, r))
check("... nothing indexed", nfaces() == 0)
stop(srv)
srv = run("nohash", allow_real_biometrics=True)
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid}); check("approved but no approved hash: the runner refuses the file by its hash BEFORE parsing it (503 models_unavailable, 'not in the approved model list')", st == 503 and r["error"] == "models_unavailable" and "not in the approved model list" in r["message"], (st, r))
check("... nothing indexed", nfaces() == 0); stop(srv)
srv = run("wronghash", allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=["c" * 64])
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid}); check("embedder hash not on the list: refused by the runner's hash gate, not loaded (503 models_unavailable naming the hash)", st == 503 and r["error"] == "models_unavailable" and "not in the approved model list" in r["message"] and sha("sface_ok.onnx") in r["message"], (st, r))
check("... nothing indexed", nfaces() == 0)
stop(srv)

# ---------------------------------------------------------------- 3. approved: the real runner classes run end to end
srv = run("approved", allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=[SF])
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid})
fc = r.get("faces", []) if st == 200 else []
check("approved + both hashes listed: detect runs the ONNX detector", st == 200 and len(fc) == 1 and fc[0]["status"] == "usable" and len(fc[0]["landmarks"]) == 5 and abs(fc[0]["box"]["x"] - 240) <= 4 and abs(fc[0]["box"]["w"] - 160) <= 5, r)
check("... not flagged synthetic", r.get("synthetic") is False, r.get("synthetic"))
st, r = call("POST", BF, {"session_id": "sa"}); wait_backfill()
check("backfill indexes session sa (3 pictures, one face each)", st == 200 and nfaces("sa") == 3, (st, r, nfaces("sa")))
st, r = call("POST", BF, {"session_id": "sb"}); wait_backfill(); check("... and session sb", nfaces("sb") == 1, nfaces("sb"))
st, s = call("GET", "/api/vm/faces/status"); m = s["index"]["models"]
real = [x for x in m if not x["synthetic"]]
check("the model is recorded as a REAL model with its file hashes and measured dimension", len(real) == 1 and real[0]["dimension"] == 128 and real[0]["embedder"].startswith("sface 2021dec-onnx-opencv-dnn") and s["index"]["synthetic_faces"] == 0, m)
fl = call("GET", "/api/vm/faces?limit=100")[1]["faces"]
check("every stored face is non-synthetic with a crop, five landmarks and a session", len(fl) == 4 and all(not f["synthetic"] and len(f["landmarks"]) == 5 and f["session_id"] in ("sa", "sb") for f in fl))
sa = {f["frame_id"]: f for f in fl if f["session_id"] == "sa"}
q = next(f["face_id"] for f in fl if f["frame_id"] == F[("sa", 520)])
st, r = call("POST", "/api/vm/faces/search", {"face_id": q, "top_k": 10})
hits = r.get("hits", []) if st == 200 else []
check("search by an indexed face: never itself or its own frame", st == 200 and all(h["face_id"] != q for h in hits) and len(hits) == 3, r)
by_frame = {h["frame_id"]: h["similarity"] for h in hits}
same, others = by_frame.get(F[("sa", 1520)]), [v for k, v in by_frame.items() if k != F[("sa", 1520)]]
check("same pattern (other noise, 15% darker) ranks above the other patterns; raw cosines are reported", same is not None and others and same > max(others), by_frame)
check("results are real-model hits (not synthetic)", all(h["synthetic"] is False for h in hits) if hits and "synthetic" in hits[0] else r.get("synthetic") is False, r.get("synthetic"))
stop(srv)

# ---------------------------------------------------------------- 4. mock and real share a database but never a search space (same 128 dimension)
srv = run("mock", backend="mock", allow_real_biometrics=False)
call("POST", BF, {"session_id": "sa"}); wait_backfill()
st, s = call("GET", "/api/vm/faces/status"); m = s["index"]["models"]
check("mock backend on the SAME faces.db adds a separate synthetic model (2 models, both 128-d)", len(m) == 2 and sorted(x["synthetic"] for x in m) == [False, True] and all(x["dimension"] == 128 for x in m), m)
fl = call("GET", "/api/vm/faces?limit=100")[1]["faces"]
mock_faces = [f for f in fl if f["synthetic"]]
check("... the mock backend's markers are not found in these (non-marker) pictures: it indexed nothing of the real faces, and the real faces stay", len(fl) >= 4 and sum(1 for f in fl if not f["synthetic"]) == 4, [(f["face_id"], f["synthetic"]) for f in fl])
if mock_faces:
    st, r = call("POST", "/api/vm/faces/search", {"face_id": mock_faces[0]["face_id"], "top_k": 20})
    check("a mock query only ever returns mock faces", st == 200 and all(h["synthetic"] for h in r["hits"]), r)
stop(srv)
srv = run("approved2", allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=[SF])
st, r = call("POST", "/api/vm/faces/search", {"face_id": q, "top_k": 50})
check("after a restart the real search still returns only real faces (the mock model's vectors are another space)", st == 200 and r["hits"] and all(h["synthetic"] is False for h in r["hits"]) and len(r["hits"]) == 3, r)
stop(srv)

# ---------------------------------------------------------------- 5. a no-face detector graph and a non-finite embedder graph
srv = run("noface", detector_model=os.path.join(STANDIN, "yunet_none.onnx"), allow_real_biometrics=True, approved_detector_sha256=[sha("yunet_none.onnx")], approved_embedder_sha256=[SF], storage_root=os.path.join(WORK, "faces_noface"))
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid}); check("a picture with no face: 200, no faces, no error", st == 200 and r["faces"] == [] and r["counts"]["detected"] == 0, (st, r))
call("POST", BF, {"session_id": "sa"}); fin = wait_backfill(); check("... backfill indexes no embedding", call("GET", "/api/vm/faces?limit=100")[1]["total"] == 0 and fin["indexer"]["faces_indexed"] == 0, fin and fin["indexer"])
stop(srv)
srv = run("nan", embedder_model=os.path.join(STANDIN, "sface_nan.onnx"), allow_real_biometrics=True, approved_detector_sha256=[YS], approved_embedder_sha256=[sha("sface_nan.onnx")], storage_root=os.path.join(WORK, "faces_nan"))
st, r = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": fid})
check("NaN embedder: detect reports the face as rejected (embedding_failed), not usable", st == 200 and r["counts"]["usable"] == 0 and r["counts"]["detected"] >= 1 and r["counts"]["reject_reasons"].get("embedding_failed", 0) >= 1 and all(f["status"] == "rejected" and f.get("reject_reason") == "embedding_failed" for f in r["faces"]), (st, r))
f0 = r["faces"][0]["box"] if st == 200 and r.get("faces") else None
if f0:
    st2, r2 = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": fid, "x": f0["x"], "y": f0["y"], "w": f0["w"], "h": f0["h"], "top_k": 5})
    check("NaN embedder: a search by that box is refused with the same reason and returns no hits", (st2 in (200, 422) and (r2.get("status") == "rejected" or r2.get("error")) and not r2.get("hits")), (st2, r2))
call("POST", BF, {"session_id": "sa"}); wait_backfill()
check("a non-finite embedding is never stored", call("GET", "/api/vm/faces?limit=100")[1]["total"] == 0)
fs = call("GET", "/api/vm/faces/status")[1]; print("nan embedder indexer stats:", json.dumps(fs.get("indexer", {}))[:300])
stop(srv)

print("\n%d failure(s)" % len(fails)); [print("  - " + f) for f in fails]
sys.exit(1 if fails else 0)
