#!/usr/bin/env python3
"""NPU / CPU / RSS / latency measurement of Face Search on a player (HOST driver; talks to the dashboard API only; read-mostly).

  face_perf_matrix.py --api http://PLAYER:20300 --session SID --out DIR --i-have-approval REF [--limit 30] [--queries 30]

Phases (each sampled every 2 s from the existing read-only endpoints /api/pop/system, /api/vm/status, /api/vm/faces/status):
  A  baseline      nothing running: vm_api_server RSS with the face models NOT loaded (verifies lazy loading: models_loaded must be false)
  B  backfill      ONE bounded backfill (POST /api/vm/faces/backfill, mode new, limit N) restricted to the approved session: RSS growth, NPU load per core, CPU, per-frame time
  C  on-demand     K x POST /api/vm/faces/detect and K x POST /api/vm/faces/search on already indexed faces: client-side p50 / p95 / max latency
  D  idle release  waits for the idle unload (models_loaded -> false) and samples RSS again (verifies the memory is given back)
Also records the Argus camera FPS before / during (the camera pipeline must not change), indexer moving averages (detector, alignment, embedder, per frame), queue depth, drops, errors.

It starts exactly one bounded backfill on an APPROVED session and never changes configuration. It needs --i-have-approval (the approval reference of the hardware validation) and refuses
to run otherwise; it is not run on a player until the hardware validation is approved. --selftest runs the same code against a host vm_api_server with the SYNTHETIC mock backend
(--face-backend mock) to prove the harness: those numbers say nothing about the real models.
Limits written into the summary: NPU load is the OS text sampled at the interval (a sample, not an integral); RSS only (no PSS, no NPU/CMA memory); latencies include JPEG read/decode.
"""
import argparse, json, os, re, statistics, sys, time, urllib.request, urllib.error

ap = argparse.ArgumentParser()
ap.add_argument("--api", required=True); ap.add_argument("--session", required=True); ap.add_argument("--out", required=True); ap.add_argument("--i-have-approval", default="")
ap.add_argument("--limit", type=int, default=30); ap.add_argument("--queries", type=int, default=30); ap.add_argument("--baseline-s", type=int, default=20); ap.add_argument("--idle-wait-s", type=int, default=200)
ap.add_argument("--interval", type=float, default=2.0); ap.add_argument("--selftest", action="store_true")
a = ap.parse_args()
if not a.i_have_approval and not a.selftest:
    sys.exit("REFUSED: --i-have-approval REF is required (the approved hardware-validation reference).")
os.makedirs(a.out, exist_ok=True)


def call(method, path, body=None, timeout=60):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(a.api + path, data=data, method=method, headers={"Content-Type": "application/json", "Origin": a.api} if data else {})
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read()), (time.time() - t0) * 1000
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read()), (time.time() - t0) * 1000
        except Exception: return e.code, {}, (time.time() - t0) * 1000
    except Exception as e:
        return 0, {"_error": str(e)}, (time.time() - t0) * 1000


def npu(txt):
    return {int(i): int(p) for i, p in re.findall(r"Core(\d):\s*(\d+)%", txt or "")}


def sample():
    _, s, _ = call("GET", "/api/pop/system"); _, v, _ = call("GET", "/api/vm/status"); _, f, _ = call("GET", "/api/vm/faces/status")
    pr = {p.get("comm"): p for p in s.get("processes", [])}
    vm = pr.get("vm_api_server", {}); ind = (f.get("indexer") or {}); cap = (v.get("capture") or {})
    return {"t": time.time(), "vm_rss_kb": vm.get("rss_kb"), "vm_hwm_kb": vm.get("hwm_kb"), "mem_avail_kb": (s.get("memory") or {}).get("mem_available_kb"), "npu": npu(s.get("npu_load")),
            "argus_fps": cap.get("fps"), "models_loaded": ind.get("models_loaded"), "state": ind.get("state"), "queue": ind.get("queue_depth"), "dropped": ind.get("dropped_queue_full"),
            "avg_detect_ms": ind.get("avg_detect_ms"), "avg_align_ms": ind.get("avg_align_ms"), "avg_embed_ms": ind.get("avg_embed_ms"), "avg_frame_total_ms": ind.get("avg_frame_total_ms"),
            "frames_processed": ind.get("frames_processed"), "faces_indexed": ind.get("faces_indexed"), "errors": (ind.get("detector_errors"), ind.get("embedder_errors"), ind.get("db_errors")),
            "backfill": (ind.get("backfill") or {}).get("state"), "model_loads": ind.get("model_loads"), "model_unloads": ind.get("model_unloads")}


def pct(v, p):
    v = sorted(x for x in v if x is not None)
    return round(v[min(len(v) - 1, int(round(p / 100 * (len(v) - 1))))], 2) if v else None


def summ(v):
    v = [x for x in v if x is not None]
    return {"n": len(v), "median": round(statistics.median(v), 2), "p95": pct(v, 95), "max": round(max(v), 2)} if v else None


def phase(seconds, until=None):
    rows = []; end = time.time() + seconds
    while time.time() < end:
        rows.append(sample())
        if until and until(rows[-1]): break
        time.sleep(a.interval)
    return rows


rep = {"api": a.api, "session": a.session, "approval": a.i_have_approval or "SELFTEST (synthetic mock backend)", "limits": "RSS only (no PSS / NPU / CMA memory); NPU load is a sample; latencies include JPEG read and decode"}
st, f0, _ = call("GET", "/api/vm/faces/status")
if st != 200 or not f0.get("enabled") or not (f0.get("indexer") or {}).get("running"): sys.exit(f"face search is not running on this player: {f0.get('reason') or f0}")
if not a.selftest and (f0.get("indexer") or {}).get("synthetic"): print("note: the indexer reports a SYNTHETIC pipeline")
A = phase(a.baseline_s); rep["A_baseline"] = {"models_loaded_all_false": all(not r["models_loaded"] for r in A), "vm_rss_kb": summ([r["vm_rss_kb"] for r in A]), "argus_fps": summ([r["argus_fps"] for r in A])}
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": a.limit, "mode": "new", "session_id": a.session}); rep["B_request"] = {"status": st, "response": r}
B = phase(900, until=lambda x: x["backfill"] in ("done", "error", "cancelled") and x["state"] in ("idle", "backoff"))
rss = [r["vm_rss_kb"] for r in B]; core = {c: [r["npu"].get(c) for r in B] for c in (0, 1, 2)}
rep["B_backfill"] = {"duration_s": round(B[-1]["t"] - B[0]["t"], 1), "final_backfill_state": B[-1]["backfill"], "frames_processed": B[-1]["frames_processed"], "faces_indexed": B[-1]["faces_indexed"],
                     "vm_rss_kb": summ(rss), "vm_rss_peak_minus_baseline_kb": (max(x for x in rss if x) - (rep["A_baseline"]["vm_rss_kb"] or {}).get("median", 0)) if any(rss) else None,
                     "npu_load_percent_by_core": {c: summ(v) for c, v in core.items()}, "argus_fps": summ([r["argus_fps"] for r in B]), "queue_depth_max": max([r["queue"] or 0 for r in B]), "dropped": B[-1]["dropped"],
                     "indexer_moving_avg_ms": {k: B[-1][k] for k in ("avg_detect_ms", "avg_align_ms", "avg_embed_ms", "avg_frame_total_ms")}, "errors_detector_embedder_db": B[-1]["errors"], "models_loaded_during": any(r["models_loaded"] for r in B)}
st, lst, _ = call("GET", f"/api/vm/faces?session_id={a.session}&limit=100"); faces = lst.get("faces", []) if st == 200 else []
st, fl, _ = call("GET", f"/api/vm/display-frames?session_id={a.session}&limit=100"); frames = fl.get("frames", []) if st == 200 else []
det_ms, srch_ms, ok_d, ok_s = [], [], 0, 0
for i in range(a.queries):
    if frames:
        fr = frames[i % len(frames)]; s1, r1, t1 = call("POST", "/api/vm/faces/detect", {"kind": fr["kind"], "frame_id": fr["id"]})
        if s1 == 200: det_ms.append(t1); ok_d += 1
    if faces:
        s2, r2, t2 = call("POST", "/api/vm/faces/search", {"face_id": faces[i % len(faces)]["face_id"], "top_k": 10})
        if s2 == 200: srch_ms.append(t2); ok_s += 1
rep["C_on_demand"] = {"detect_ms": summ(det_ms), "search_by_indexed_face_ms": summ(srch_ms), "index_size_faces": len(faces), "ok": [ok_d, ok_s]}
D = phase(a.idle_wait_s, until=lambda x: x["models_loaded"] is False)
rep["D_idle_release"] = {"models_unloaded": D[-1]["models_loaded"] is False, "waited_s": round(D[-1]["t"] - D[0]["t"], 1), "vm_rss_kb_after": D[-1]["vm_rss_kb"], "model_loads": D[-1]["model_loads"], "model_unloads": D[-1]["model_unloads"]}
json.dump(rep, open(os.path.join(a.out, "face_perf.json"), "w"), indent=1); print(json.dumps(rep, indent=1))
if a.selftest:
    ok = rep["A_baseline"]["models_loaded_all_false"] and rep["B_backfill"]["final_backfill_state"] == "done" and rep["B_backfill"]["faces_indexed"] > 0 and rep["C_on_demand"]["ok"][0] > 0 and rep["C_on_demand"]["ok"][1] > 0 and rep["D_idle_release"]["models_unloaded"]
    print("SELFTEST", "PASS" if ok else "FAIL", "(harness verified on the synthetic mock backend; the numbers above say nothing about the real models)"); sys.exit(0 if ok else 1)
