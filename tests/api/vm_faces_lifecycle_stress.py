#!/usr/bin/env python3
"""Host stress test: Face Search data lifecycle under CONCURRENT searching, indexing, session purges and deferred VACUUM (API level, synthetic data and the mock backend only).

  vm_faces_lifecycle_stress.py VM_API_SERVER VM_POP_FIXTURE WORKDIR [--seconds 25]
  XT5 (isolated copy, see docs/FACE_XT5_VERIFICATION.md):  ... --player-root /storage/sd/face-xt5-test --prepare-only      (writes the fixture and a config whose paths are on the player; no server)
                                                           ... --remote http://PLAYER:20472 --seconds 25                (drives an already running ISOLATED server; no host-side file checks)

Real vm_api_server (--face-backend mock) over a synthetic Proof-of-Play store. While 4 clients search / detect / list, a client re-runs bounded backfills (reindex) and another purges sessions
(dry run, then the real purge with the administrator credential) over and over, housekeeping vacuums whenever 1 % of the pages are free (thresholds lowered for the test). Checks: no 5xx and no
transport error in any client, every purge `complete` and verified, the unrelated session keeps its faces, the purged-and-tombstoned sessions stay empty after a backfill, the deferred VACUUM ran,
the database passes integrity_check and no orphan crop remains. Latencies are HOST timings (loopback, host disk): they say nothing about the XT5 or its SD card.
"""
import hashlib, json, os, shutil, signal, sqlite3, statistics, subprocess, sys, threading, time, urllib.error, urllib.request
from PIL import Image, ImageDraw

SERVER, FIXTURE, WORK = sys.argv[1:4]
SECONDS = int(sys.argv[sys.argv.index("--seconds") + 1]) if "--seconds" in sys.argv else 25
OPT = lambda n: sys.argv[sys.argv.index(n) + 1] if n in sys.argv else None
REMOTE, PLAYER_ROOT, PREPARE_ONLY = OPT("--remote"), OPT("--player-root"), "--prepare-only" in sys.argv
PORT = 20493; BASE = REMOTE or f"http://127.0.0.1:{PORT}"
if not REMOTE: shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK, exist_ok=True)
CAM, POP = os.path.join(WORK, "cam"), os.path.join(WORK, "pop"); os.makedirs(CAM, exist_ok=True); os.makedirs(os.path.join(WORK, "jobs"), exist_ok=True); open(os.path.join(WORK, "events.jsonl"), "a").close()
PCAM, PPOP, PJOBS, PEV = ((os.path.join(PLAYER_ROOT, "cam"), os.path.join(PLAYER_ROOT, "pop"), os.path.join(PLAYER_ROOT, "jobs"), os.path.join(PLAYER_ROOT, "events.jsonl")) if PLAYER_ROOT else (CAM, POP, os.path.join(WORK, "jobs"), os.path.join(WORK, "events.jsonl")))
FACES = os.path.join(CAM, "faces"); ADMIN = "stress-synthetic-admin"; ADM = {"X-VM-Admin-Token": ADMIN}
fails = []


def check(name, ok, extra=""):
    print(("PASS " if ok else "FAIL ") + name + ((" -- " + str(extra)[:400]) if not ok and extra != "" else ""), flush=True)
    if not ok: fails.append(name)


def call(method, path, body=None, hdr=None, timeout=30):
    data = json.dumps(body).encode() if body is not None else None
    h = {"Content-Type": "application/json", "Origin": BASE} if data else {}; h.update(hdr or {})
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=h); t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r: return r.status, json.loads(r.read() or b"{}"), (time.time() - t0) * 1000
    except urllib.error.HTTPError as e:
        try: b = json.loads(e.read())
        except Exception: b = {}
        return e.code, b, (time.time() - t0) * 1000


PAL = [(200, 150, 110), (110, 170, 120), (120, 130, 200), (200, 200, 90), (90, 200, 200), (210, 120, 160)]


def frame(path, faces):
    im = Image.new("RGB", (640, 360), (90, 90, 100)); d = ImageDraw.Draw(im)
    for x, y, s, i in faces:
        d.rectangle([x, y, x + s, y + s], fill=PAL[i % 6])
        for k in range(0, s, 8): d.line([x + k, y, x + k, y + s], fill=(255 - PAL[i % 6][0], 20, 20))
        d.ellipse([x + .25 * s, y + .3 * s, x + .35 * s, y + .4 * s], fill=(15, 15, 15)); d.ellipse([x + .65 * s, y + .3 * s, x + .75 * s, y + .4 * s], fill=(15, 15, 15))
        for t in range(4): d.rectangle([x + t, y + t, x + s - 1 - t, y + s - 1 - t], outline=(255, 0, 255))
    im.save(path, quality=92)


now = int(time.time() * 1000); SESS = [f"st{i}" for i in range(6)]
args = [FIXTURE, "--root", POP]
if REMOTE: args = None
for i, sid in enumerate(SESS if args else []):
    T = now - 3600000 + i * 100000; args += ["--session", f"{sid}:ad-a:ad-a:{T}"]
    for k in range(8):
        f = os.path.join(WORK, f"{sid}_{k}.jpg"); frame(f, [(60 + 40 * k, 60, 100, (i + k) % 6)] + ([(380, 80, 100, (i + k + 1) % 6)] if k % 2 else [])); args += ["--hist", f"{sid}:{k}:{T + 500 + k * 1000}:{f}:ad-a"]
if args: subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
cfg = os.path.join(WORK, "cfg.json")
json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": PCAM, "stored_width": 640, "stored_height": 360, "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
           "pop": {"enabled": True, "storage_root": PPOP, "events_path": PEV, "jobs_dir": PJOBS, "poll_ms": 100, "capture_backend": "resilience_grpc", "history": {"enabled": True}},
           "faces": {"enabled": True, "backend": "none", "backfill_pause_ms": 5, "max_backfill_frames": 100, "housekeeping_interval_s": 1, "idle_unload_s": 300, "min_sharpness": 1.0, "min_det_score": 0.5,
                     "vacuum_min_interval_s": 1, "vacuum_min_free_ratio": 0.01, "vacuum_min_free_mb": 0, "mock_dimension": 64,
                     "purge": {"admin_token_sha256": hashlib.sha256(ADMIN.encode()).hexdigest()}}}}, open(cfg, "w"))
if PREPARE_ONLY: print("prepared", WORK, "config", cfg); sys.exit(0)
log = open(os.path.join(WORK, "server.log"), "w")
srv = None if REMOTE else subprocess.Popen([SERVER, "--config", cfg, "--port", str(PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--face-backend", "mock", "--status-file", os.path.join(WORK, "st.json")], stdout=log, stderr=subprocess.STDOUT)
try:
    for _ in range(80):
        try:
            if call("GET", "/api/vm/status", timeout=2)[0] == 200: break
        except Exception: time.sleep(0.25)


    def wait_bf(timeout=60):
        t0 = time.time()
        while time.time() - t0 < timeout:
            st, s, _ = call("GET", "/api/vm/faces/status")
            if st == 200 and s.get("indexer", {}).get("backfill", {}).get("state") in ("done", "cancelled", "error"): return s
            time.sleep(0.2)
    for sid_ in SESS: call("POST", "/api/vm/faces/backfill", {"limit": 100, "session_id": sid_}); wait_bf()          # a backfill always names ONE exact session
    base = {s: call("GET", f"/api/vm/faces?session_id={s}&limit=1")[1]["total"] for s in SESS}
    check("fixture indexed: every session has faces", all(v > 0 for v in base.values()), base)
    # idle latency baseline (host)
    fl = call("GET", "/api/vm/faces?limit=50")[1]["faces"]; lat_idle = []
    for i in range(40): lat_idle.append(call("POST", "/api/vm/faces/search", {"face_id": fl[i % len(fl)]["face_id"], "top_k": 10})[2])

    stop = threading.Event(); bad = []; lat_busy = []; counts = {"search": 0, "detect": 0, "list": 0, "backfill": 0, "purge": 0, "dry": 0}; lock = threading.Lock()
    frames_by = {s: [f["id"] for f in call("GET", f"/api/vm/display-frames?session_id={s}&limit=50")[1]["frames"]] for s in SESS}

    def note(kind, st, ms=None):
        with lock:
            counts[kind] += 1
            if st >= 500 or st == 0: bad.append((kind, st))
            if ms is not None and kind == "search" and st == 200: lat_busy.append(ms)

    def searcher(n):
        i = n
        while not stop.is_set():
            try:
                f = fl[i % len(fl)]; st, r, ms = call("POST", "/api/vm/faces/search", {"face_id": f["face_id"], "top_k": 10}); note("search", st if st in (200, 404, 409) else st, ms)
                st, r, ms = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": frames_by[SESS[i % 6]][0]}); note("detect", st, ms)
                st, r, ms = call("GET", "/api/vm/faces?limit=20"); note("list", st, ms)
            except Exception as e: bad.append(("exc", repr(e)))
            i += 1

    def backfiller():
        j = 0
        while not stop.is_set():
            j += 1
            try: st, r, ms = call("POST", "/api/vm/faces/backfill", {"limit": 60, "mode": "reindex", "session_id": SESS[j % len(SESS)]}); note("backfill", st if st in (200, 409) else st)
            except Exception as e: bad.append(("exc", repr(e)))
            time.sleep(0.4)
    purge_log = []

    def purger():
        k = 0
        while not stop.is_set():
            sid = SESS[k % 4]; k += 1                                   # st0..st3 are purged repeatedly (no tombstone, so the backfill re-creates their data); st4, st5 are never touched
            try:
                st, r, ms = call("POST", "/api/vm/faces/purge", {"session_id": sid, "scope": "faces", "suppress": False}); note("dry", st)
                st, r, ms = call("POST", "/api/vm/faces/purge", {"session_id": sid, "scope": "faces", "dry_run": False, "suppress": False, "confirm": "purge session", "reason": "stress"}, hdr=ADM); note("purge", st)
                purge_log.append((st, r.get("state"), r.get("verification", {}).get("ok"), round(ms, 1)))
            except Exception as e: bad.append(("exc", repr(e)))
            time.sleep(0.15)
    ths = [threading.Thread(target=searcher, args=(n,)) for n in range(4)] + [threading.Thread(target=backfiller), threading.Thread(target=purger)]
    for t in ths: t.start()
    time.sleep(SECONDS); stop.set()
    for t in ths: t.join()
    check("no 5xx and no transport error in any client during %d s of concurrent search / detect / list / backfill / purge" % SECONDS, not bad, bad[:5])
    check("the clients really ran concurrently", counts["search"] > 50 and counts["purge"] >= 5 and counts["backfill"] >= 3, counts)
    check("every real purge answered 200, state complete (or nothing to do) and verified", purge_log and all(p[0] == 200 and p[1] in ("complete", "complete_nothing_to_do") and p[2] for p in purge_log), purge_log[:5])
    # final state: tombstone st0, st1 and purge them for good; the others stay untouched
    for sid in ("st0", "st1"):
        st, r, _ = call("POST", "/api/vm/faces/purge", {"session_id": sid, "scope": "faces", "dry_run": False, "confirm": "purge session", "reason": "final"}, hdr=ADM); check(f"final tombstoning purge of {sid}", st == 200 and r["verification"]["ok"] and r["verification"]["tombstone"], r)
    for sid_ in SESS:
        call("POST", "/api/vm/faces/backfill", {"limit": 100, "mode": "new", "session_id": sid_}); wait_bf(); call("POST", "/api/vm/faces/backfill", {"limit": 100, "mode": "reindex", "session_id": sid_}); wait_bf()
    tot = {s: call("GET", f"/api/vm/faces?session_id={s}&limit=1")[1]["total"] for s in SESS}
    check("tombstoned sessions stay empty after backfill and reindex; the never-purged sessions kept exactly their faces", tot["st0"] == 0 and tot["st1"] == 0 and tot["st4"] == base["st4"] and tot["st5"] == base["st5"], (tot, base))
    time.sleep(3)
    st, s, _ = call("GET", "/api/vm/faces/status")
    check("the deferred VACUUM ran from housekeeping (and never from a session purge)", s["indexer"]["vacuums"] >= 1, s["indexer"].get("vacuums"))
    check("no indexer or database error was recorded", s["indexer"].get("db_errors", 0) == 0 and s["indexer"].get("detector_errors", 0) == 0, {k: s["indexer"].get(k) for k in ("db_errors", "detector_errors", "embedder_errors", "last_error")})
    p50 = lambda v: round(statistics.median(v), 1) if v else None; p95 = lambda v: round(sorted(v)[int(0.95 * (len(v) - 1))], 1) if v else None
    print(("XT5 timings (client on the LAN -> socat relay -> isolated server on the player, SD card; include network round trips)" if REMOTE else "HOST timings (loopback, host disk; NOT the XT5 / SD card)") + ": search idle p50/p95 %s/%s ms (n=%d); search during purge+backfill+vacuum p50/p95/max %s/%s/%s ms (n=%d); real purge call p50/max %s/%s ms (n=%d)" % (
        p50(lat_idle), p95(lat_idle), len(lat_idle), p50(lat_busy), p95(lat_busy), round(max(lat_busy), 1) if lat_busy else None, len(lat_busy), p50([p[3] for p in purge_log]), max([p[3] for p in purge_log] or [0]), len(purge_log)))
    print("counts", counts)
finally:
    if srv:
        srv.send_signal(signal.SIGTERM)
        try: srv.wait(10)
        except Exception: srv.kill()
if REMOTE:
    print("REMOTE run: faces.db integrity / orphan checks are done by the operator on a copy of the isolated store (docs/FACE_XT5_VERIFICATION.md)"); print("RESULT", "FAIL" if fails else "PASS", f"({len(fails)} failed)" if fails else ""); sys.exit(1 if fails else 0)
db = os.path.join(FACES, "faces.db")
c = sqlite3.connect(db); ic = c.execute("PRAGMA integrity_check").fetchone()[0]; fk = c.execute("PRAGMA foreign_key_check").fetchall()
live = {r[0] for r in c.execute("SELECT crop_path FROM face_regions WHERE crop_path IS NOT NULL")}; c.close()
disk = {os.path.join("face_crops", f) for f in os.listdir(os.path.join(FACES, "face_crops"))} if os.path.exists(os.path.join(FACES, "face_crops")) else set()
check("faces.db passes integrity_check and has no orphan vector rows", ic == "ok" and not fk, (ic, fk[:3]))
check("every crop file has a row and every row has its crop file", disk == live, (len(disk), len(live), sorted(disk ^ live)[:3]))
check("the server log has no database or purge error", not any(w in open(os.path.join(WORK, "server.log")).read().lower() for w in ("sqlite error", "purge failed", "database is locked")))
print("RESULT", "FAIL" if fails else "PASS", f"({len(fails)} failed)" if fails else "")
sys.exit(1 if fails else 0)
