#!/usr/bin/env python3
"""READ-ONLY review of face-index rows that an unintended (unscoped) backfill left in faces.db, and an exact session-scoped cleanup plan / dry-run report.

  review_unintended_progress.py --db FACES_DB_COPY --sessions ID[,ID...] [--server VM_API_SERVER --workdir DIR] [--json OUT.json]

* Works on a COPY of faces.db (never on the player): the copy is opened with SQLite `mode=ro&immutable=1`; nothing is written to it.
* Section 1 lists, per named session, every face_frame_progress row group (status, faces found / indexed, time span of the frames and of the processing), counts the
  observations (face_regions), vectors (face_vectors) and crops that exist for that session (they must all be 0 for a session that only has "no face" progress rows),
  and checks that no vector exists without a region.
* Section 2 prints the exact cleanup plan: the API request and the equivalent SQL that WOULD remove exactly those rows, plus when retention would remove them anyway.
* Section 3 (only with --server) runs the application's own dry-run purge (`POST /api/vm/faces/purge {session_id, scope: "faces", dry_run: true}`) on a SECOND copy of the
  database with a throw-away HOST vm_api_server (loopback, scratch directory); the dry run is read-only by design. It is never sent to a player.
No file on any player is touched, nothing is deleted, no admin token is needed or used.
"""
import argparse, hashlib, json, os, shutil, signal, sqlite3, subprocess, sys, time, urllib.request, urllib.error


def ro(path):
    return sqlite3.connect(f"file:{os.path.abspath(path)}?mode=ro&immutable=1", uri=True)


def ts(ms):
    return time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(ms / 1000)) if ms else "-"


def review(db, sessions):
    c = ro(db); rep = {"db": os.path.basename(db), "sha256": hashlib.sha256(open(db, "rb").read()).hexdigest(), "sessions": {}}
    rep["integrity_check"] = c.execute("PRAGMA integrity_check").fetchone()[0]
    rep["totals"] = {t: c.execute(f"SELECT COUNT(*) FROM {t}").fetchone()[0] for t in ("face_frame_progress", "face_regions", "face_vectors")}
    rep["vectors_without_region"] = c.execute("SELECT COUNT(*) FROM face_vectors WHERE face_id NOT IN (SELECT face_id FROM face_regions)").fetchone()[0]
    for sid in sessions:
        groups = c.execute("SELECT status,faces_found,faces_indexed,faces_rejected,source_kind,COUNT(*),MIN(capture_utc_ms),MAX(capture_utc_ms),MIN(processed_at),MAX(processed_at),MIN(attempts),MAX(attempts) "
                           "FROM face_frame_progress WHERE pop_session_id=? GROUP BY 1,2,3,4,5 ORDER BY 1", (sid,)).fetchall()
        n_prog = sum(g[5] for g in groups)
        regions = c.execute("SELECT COUNT(*) FROM face_regions WHERE pop_session_id=?", (sid,)).fetchone()[0]
        vectors = c.execute("SELECT COUNT(*) FROM face_vectors WHERE face_id IN (SELECT face_id FROM face_regions WHERE pop_session_id=?)", (sid,)).fetchone()[0]
        crops = c.execute("SELECT COUNT(*) FROM face_regions WHERE pop_session_id=? AND crop_path<>'' AND (crop_removed_at IS NULL OR crop_removed_at=0)", (sid,)).fetchone()[0]
        models = [r[0] for r in c.execute("SELECT DISTINCT model_id FROM face_frame_progress WHERE pop_session_id=?", (sid,))]
        only_nofaces = all(g[0] == "ok" and g[1] == 0 and g[2] == 0 for g in groups) if groups else None
        rep["sessions"][sid] = {"progress_rows": n_prog, "observations": regions, "vectors": vectors, "retained_crops": crops, "models": models, "only_no_face_ok_rows": only_nofaces,
                                "groups": [{"status": g[0], "faces_found": g[1], "faces_indexed": g[2], "faces_rejected": g[3], "kind": g[4], "rows": g[5], "frames_captured": [ts(g[6]), ts(g[7])],
                                            "processed": [ts(g[8]), ts(g[9])], "attempts": [g[10], g[11]], "processed_ms": [g[8], g[9]]} for g in groups]}
    return rep


def print_review(rep, retention_h):
    print(f"DB copy {rep['db']} sha256 {rep['sha256'][:16]}…  integrity_check={rep['integrity_check']}")
    print(f"totals: {rep['totals']}  vectors without a region: {rep['vectors_without_region']}")
    all_rows = 0
    for sid, s in rep["sessions"].items():
        all_rows += s["progress_rows"]
        print(f"\nsession {sid}: {s['progress_rows']} progress rows | observations {s['observations']} | vectors {s['vectors']} | retained crops {s['retained_crops']} | models {s['models']}")
        for g in s["groups"]:
            print(f"   {g['rows']:3d} x {g['kind']} status={g['status']} found={g['faces_found']} indexed={g['faces_indexed']} rejected={g['faces_rejected']}  frames {g['frames_captured'][0]} .. {g['frames_captured'][1]}  processed {g['processed'][0]} .. {g['processed'][1]}")
        ok = s["observations"] == 0 and s["vectors"] == 0 and s["retained_crops"] == 0 and s["only_no_face_ok_rows"]
        last = max((g["processed_ms"][1] for g in s["groups"]), default=0)
        print(f"   -> face-derived data created from these frames: {'NONE (only \"no face\" progress rows)' if ok else 'PRESENT - REVIEW'}; retention removes the rows after {retention_h} h, i.e. from {ts(last + retention_h * 3600000)}")
    print(f"\nprogress rows in the named sessions: {all_rows}")


def api(base, method, path, body=None):
    req = urllib.request.Request(base + path, method=method, data=json.dumps(body).encode() if body is not None else None, headers={"Content-Type": "application/json", "Origin": base})
    try:
        with urllib.request.urlopen(req, timeout=30) as r: return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e: return e.code, json.loads(e.read() or b"{}")


def dry_run(server, db, workdir, sessions):
    root = os.path.join(workdir, "dryrun"); faces = os.path.join(root, "faces"); pop = os.path.join(root, "pop"); cam = os.path.join(root, "cam")
    for d in (faces, pop, cam, os.path.join(root, "jobs")): os.makedirs(d, exist_ok=True)
    shutil.copy(db, os.path.join(faces, "faces.db")); open(os.path.join(root, "events.jsonl"), "w").close()
    cfg = os.path.join(root, "cfg.json")
    json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": cam, "stored_width": 640, "stored_height": 360, "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
               "pop": {"enabled": True, "storage_root": pop, "events_path": os.path.join(root, "events.jsonl"), "jobs_dir": os.path.join(root, "jobs"), "poll_ms": 100, "capture_backend": "resilience_grpc", "history": {"enabled": True}},
               "faces": {"enabled": True, "backend": "none", "live_scan": False, "storage_root": faces, "housekeeping_interval_s": 0, "mock_dimension": 128}}}, open(cfg, "w"))
    port = 20479; base = f"http://127.0.0.1:{port}"
    p = subprocess.Popen([server, "--config", cfg, "--port", str(port), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--face-backend", "mock", "--status-file", os.path.join(root, "st.json")],
                         stdout=open(os.path.join(root, "server.log"), "w"), stderr=subprocess.STDOUT)
    out = {}
    try:
        for _ in range(80):
            try:
                if api(base, "GET", "/api/vm/status")[0] == 200: break
            except Exception: pass
            time.sleep(0.2)
        for sid in sessions:
            st, r = api(base, "POST", "/api/vm/faces/purge", {"session_id": sid, "scope": "faces", "dry_run": True})
            out[sid] = {"http": st, "report": r}
    finally:
        p.send_signal(signal.SIGTERM)
        try: p.wait(10)
        except Exception: p.kill()
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--db", required=True); ap.add_argument("--sessions", required=True); ap.add_argument("--retention-hours", type=int, default=72)
    ap.add_argument("--server"); ap.add_argument("--workdir"); ap.add_argument("--json")
    a = ap.parse_args(); sessions = [x for x in a.sessions.split(",") if x]
    rep = review(a.db, sessions); print_review(rep, a.retention_hours)
    print("\n=== CLEANUP PLAN (nothing below has been executed; it needs separate approval) ===")
    for sid in sessions:
        n = rep["sessions"][sid]["progress_rows"]
        print(f"""session {sid}: {n} progress rows
   preferred (application path, audited, tombstones the session so it is not indexed again):
      POST /api/vm/faces/purge  X-VM-Admin-Token: <administrator token>
      {{"session_id": "{sid}", "scope": "faces", "dry_run": false, "confirm": "purge session", "reason": "unscoped backfill 2026-11-23", "suppress": true}}
      (scope "faces": removes face observations, vectors, crops and progress rows of this session only; it never touches a Proof-of-Play frame; first run it with dry_run true)
   equivalent SQL (for review only; the application path is the one to use): DELETE FROM face_frame_progress WHERE pop_session_id='{sid}' AND status='ok' AND faces_found=0 AND faces_indexed=0;  -- expects {n} rows
   alternative: do nothing; the rows are removed by retention (see above) or earlier, when housekeeping finds the source frame gone""")
    print("   NOTE: an administrator token is NOT provisioned on the player (visual_memory.faces.purge.admin_token_sha256 is empty), so the application cannot purge there today.")
    res = None
    if a.server:
        res = dry_run(a.server, a.db, a.workdir or "/tmp", sessions)
        print("\n=== DRY RUN with the application's own purge planner (host server, scratch copy of the database) ===")
        for sid, r in res.items():
            rp = r["report"]; pl = rp.get("plan", {})
            print(f"{sid}: HTTP {r['http']} state={rp.get('state')} dry_run={rp.get('dry_run')} faces plan={json.dumps(pl.get('faces'))}")
    if a.json: json.dump({"review": rep, "dry_run": res}, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()
