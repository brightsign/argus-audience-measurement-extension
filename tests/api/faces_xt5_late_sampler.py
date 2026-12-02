#!/usr/bin/env python3
"""Read-only sampler of an XT5 running the fair face scheduler (writes nothing to the player).

  faces_xt5_late_sampler.py status OUT.jsonl SECONDS STEP      every STEP s: Argus / display / face-indexer / system status (compact) -> JSONL
  faces_xt5_late_sampler.py lag    OUT.jsonl SECONDS STEP      every STEP s: list the newest display frames and record when each was FIRST seen, against its capture time
                                                               (player clock corrected with /api/vm/status server_time_utc_ms): the storage lag of history / checkpoint frames

`status` rows keep, per phase, count / window / mean / max so that the per-frame phase times can be recovered exactly: while a phase's ring (512 samples) is not full,
the new sample = mean_n * window_n - mean_(n-1) * window_(n-1) (one frame per sampling step, a frame every 10 s at 6 frames/min).
"""
import json, os, sys, time, urllib.request

API = os.environ.get("XT5_API", "http://192.168.0.165:20300")
mode, OUT, SECS, STEP = sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4])


def get(path, timeout=8):
    try:
        with urllib.request.urlopen(API + path, timeout=timeout) as r:
            return json.loads(r.read())
    except Exception as e:
        return {"_error": str(e)[:80]}


def status_row():
    t = time.time(); v = get("/api/vm/status"); d = get("/api/display/status"); f = get("/api/vm/faces/status"); s = get("/api/pop/system")
    ix = f.get("indexer", {}) if isinstance(f, dict) else {}
    keep = ("state", "queue_depth", "frames_processed", "frames_with_faces", "faces_indexed", "frames_filtered", "frames_discovered", "frames_skipped_rate", "frames_expired", "skipped_stale",
            "dropped_queue_full", "frames_failed", "db_errors", "detector_errors", "embedder_errors", "model_loads", "models_loaded", "halted", "sessions_tracked", "sessions_evicted",
            "discovery_runs", "discovery_floor_advances", "cursor_utc_ms", "slow_frames", "frames_out_of_scope", "backfill_refused_scope", "frames_already_done", "frames_shared_evidence", "discovery_rows", "discovery_rows_max", "recent_tracked", "scheduler", "last_error")
    row = {"t": round(t, 2), "cap_fps": (v.get("capture") or {}).get("fps"), "errors": v.get("errors"), "ingest": (v.get("ingest") or {}).get("state"),
           "disp_fps": d.get("fps"), "disp_health": d.get("display_health"), "disp_active": d.get("active"), "disp_rpc_errors": (d.get("counters") or {}).get("rpc_errors"),
           "bridge_pid": (d.get("bridge") or {}).get("pid"), "bridge_restarts": (d.get("bridge") or {}).get("restarts"),
           "ix": {k: ix.get(k) for k in keep},
           "phases": {p["phase"]: [p["count"], p["window"], p["mean_ms"], p["max_ms"]] for p in ix.get("phases", [])},
           "sessions": {x["session_id"]: [x["frames_discovered"], x["frames_indexed"], x["frames_pending"], x["frames_skipped_rate"], x["frames_expired"], x["frames_failed"], x["frames_quality_rejected"], x["faces_indexed"]] for x in ix.get("sessions", [])},
           "slow_log": [[x["utc_ms"], round(x["total_ms"], 1), x["dominant_phase"], round(x["dominant_ms"], 1)] for x in ix.get("slow_frame_log", [])],
           "cpu": s.get("cpu"), "load": s.get("loadavg"), "npu": (s.get("npu_load") or "").strip().replace("\n", " "), "mem_avail_kb": (s.get("mem_kb") or {}).get("MemAvailable"),
           "rss": {str(p.get("pid")) + ":" + str(p.get("comm")): [p.get("rss_kb"), p.get("hwm_kb"), p.get("cpu_jiffies")] for p in s.get("processes", []) if isinstance(p, dict)}, "sd": (s.get("disks") or {}).get("mmcblk1")}
    return row


def lag_loop(f, end):
    seen = {}                                          # (kind, id) -> first-seen host time
    first = True                                       # frames already stored when the poller starts are not lag samples
    offs = []                                          # player clock minus host clock, ms
    while time.time() < end:
        t0 = time.time(); st = get("/api/vm/status"); t1 = time.time()
        sv = st.get("server_time_utc_ms")
        if sv: offs.append(sv - (t0 + t1) / 2 * 1000)
        off = sorted(offs[-20:])[len(offs[-20:]) // 2] if offs else 0
        fr = get("/api/vm/display-frames?limit=100", timeout=15)
        now_player = t1 * 1000 + off
        for x in fr.get("frames", []) if isinstance(fr, dict) else []:
            key = (x["kind"], x["id"])
            if key in seen: continue
            seen[key] = 1
            if first: continue
            f.write(json.dumps({"kind": x["kind"], "id": x["id"], "session": x["session_id"], "capture_utc_ms": x["capture_utc_ms"], "first_seen_player_ms": round(now_player),
                                "lag_ms": round(now_player - x["capture_utc_ms"]), "image": x.get("image_available"), "offset_ms": round(off)}) + "\n"); f.flush()
        first = False
        time.sleep(max(0, STEP - (time.time() - t0)))


end = time.time() + SECS
with open(OUT, "a") as f:
    if mode == "lag": lag_loop(f, end)
    else:
        while time.time() < end:
            t0 = time.time(); f.write(json.dumps(status_row()) + "\n"); f.flush(); time.sleep(max(0, STEP - (time.time() - t0)))
