#!/usr/bin/env python3
"""Host harness for the 28-check live Face-search UI test (faces_xt5_live_cdp.py): it CREATES the known synthetic sessions deterministically instead of relying on what a player happens to hold.

  faces_live_ui_host.py VM_API_SERVER DASHBOARD_SERVER VM_POP_FIXTURE OUTDIR

Data (all SYNTHETIC: coloured squares inside a magenta marker frame, no real face): the frames of the synthetic ads (scripts/face/synthetic_ads.py, scaled to 640x360 like the player's capture)
  synth-a2-1, synth-a2-2   ad A (Person 1 + Person 3), 12 frames each
  synth-b2-1               ad B (Person 1 + Person 2), 12 frames
  filter-test-1            a NON-synthetic session (ad B), outside the indexing scope (index_session_prefixes = ["synth-"]); it must stay unindexed
The indexer is the mock backend; the synthetic sessions are indexed by an explicit bounded backfill, one session at a time. Then faces_xt5_live_cdp.py runs against the real dashboard server with those names.
"""
import importlib.util, json, os, shutil, signal, subprocess, sys, tempfile, time, urllib.request
import numpy as np
from PIL import Image

API_BIN, DASH_BIN, FIXTURE_BIN, OUT = sys.argv[1:5]
os.makedirs(OUT, exist_ok=True)
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
API_PORT, DASH_PORT = 20733, 20732
tmp = tempfile.mkdtemp(prefix="faces_live_host_")
POP, CAM = os.path.join(tmp, "pop"), os.path.join(tmp, "cam")
procs = []
spec = importlib.util.spec_from_file_location("synthetic_ads", os.path.join(ROOT, "scripts", "face", "synthetic_ads.py")); ads = importlib.util.module_from_spec(spec); spec.loader.exec_module(ads)


def start(cmd, log):
    p = subprocess.Popen(cmd, stdout=open(os.path.join(tmp, log), "w"), stderr=subprocess.STDOUT); procs.append(p); return p


def call(method, path, body=None):
    req = urllib.request.Request(f"http://127.0.0.1:{API_PORT}{path}", method=method, data=json.dumps(body).encode() if body is not None else None, headers={"Content-Type": "application/json", "Origin": f"http://127.0.0.1:{API_PORT}"})
    return json.loads(urllib.request.urlopen(req, timeout=60).read())


def wait_backfill(timeout=90):
    t0 = time.time()
    while time.time() - t0 < timeout:
        st = call("GET", "/api/vm/faces/status")["indexer"]
        if st["backfill"]["state"] in ("done", "error", "cancelled", "idle"): return st
        time.sleep(0.3)
    raise SystemExit("backfill did not finish")


rc = 1
try:
    os.makedirs(CAM); os.makedirs(os.path.join(tmp, "dsp")); os.makedirs(os.path.join(tmp, "jobs")); open(os.path.join(tmp, "events.jsonl"), "w").close()
    now = int(time.time() * 1000)
    sessions = [("synth-a2-1", "a", "synth-ad-a2", now - 3600000), ("synth-a2-2", "a", "synth-ad-a2", now - 3300000), ("synth-b2-1", "b", "synth-ad-b2", now - 3000000), ("filter-test-1", "b", "synth-ad-b2", now - 2700000)]
    args = [FIXTURE_BIN, "--root", POP]
    for sid, kind, ad, t0 in sessions: args += ["--session", f"{sid}:{ad}:{ad}:{t0}"]
    for sid, kind, ad, t0 in sessions:
        for k in range(12):
            f = os.path.join(tmp, "dsp", f"{sid}_{k}.jpg"); Image.fromarray(ads.frame_at(kind, 1.0 + k)).resize((640, 360), Image.LANCZOS).save(f, quality=92)
            args += ["--hist", f"{sid}:{k}:{t0 + 500 + k * 1000}:{f}:{ad}"]
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
    cfg = os.path.join(tmp, "cfg.json")
    json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": CAM, "stored_width": 640, "stored_height": 360,
                                 "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"}, "objects": {"enabled": False},
                                 "pop": {"enabled": True, "storage_root": POP, "events_path": os.path.join(tmp, "events.jsonl"), "jobs_dir": os.path.join(tmp, "jobs"), "poll_ms": 100,
                                         "capture_backend": "resilience_grpc", "history": {"enabled": True}},
                                 "faces": {"enabled": True, "backend": "mock", "live_scan": False, "index_session_prefixes": ["synth-"], "backfill_pause_ms": 20, "housekeeping_interval_s": 0,
                                           "min_face_px": 40, "min_det_score": 0.5, "min_sharpness": 8.0}}}, open(cfg, "w"))
    start([API_BIN, "--config", cfg, "--port", str(API_PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--face-backend", "mock", "--status-file", os.path.join(tmp, "st.json")], "api.log")
    start([DASH_BIN, "-port", str(DASH_PORT), "-dir", os.path.join(ROOT, "dashboard"), "-vm-upstream", f"127.0.0.1:{API_PORT}"], "dash.log")
    time.sleep(2.5)
    for sid in ("synth-a2-1", "synth-a2-2", "synth-b2-1"):
        r = call("POST", "/api/vm/faces/backfill", {"limit": 50, "session_id": sid}); assert r["status"] == "queued", r
        st = wait_backfill(); print(f"backfilled {sid}: frames_processed {st['frames_processed']}, faces_indexed {st['faces_indexed']}", flush=True)
    refused = call("POST", "/api/vm/faces/backfill", {"limit": 5, "session_id": "filter-test-1"}) if False else None
    tot = call("GET", "/api/vm/faces?limit=1")["total"]; print("faces in the index:", tot, flush=True)
    p = subprocess.run([sys.executable, os.path.join(ROOT, "tests", "browser", "faces_xt5_live_cdp.py"), f"http://127.0.0.1:{DASH_PORT}/", OUT, "--session-a", "synth-a2-1", "--session-b", "synth-b2-1",
                        "--ad-a", "synth-ad-a2", "--ad-b", "synth-ad-b2", "--non-synth", "filter-test-1"])
    rc = p.returncode
finally:
    for pr in procs:
        try: pr.send_signal(signal.SIGTERM); pr.wait(timeout=5)
        except Exception: pr.kill()
    shutil.copytree(tmp, os.path.join(OUT, "work"), dirs_exist_ok=True, ignore=shutil.ignore_patterns("*.jpg", "pop", "cam"))
sys.exit(rc)
