#!/usr/bin/env python3
"""Fail-closed indexing-scope checks against a REAL player (mock face backend, live scan restricted to synth- sessions).

  faces_xt5_scope_security.py PLAYER_API_BASE OUT_JSON PRODUCTION_SESSION_ID

Every probe below MUST be refused.  They create nothing when the safeguard works.  The probes that name a non-synthetic session carry limit 1 and the script
stops at the first probe that is accepted (exit 2), so a defective safeguard can touch at most one frame of metadata.  Positive controls (a synth- session,
detect on a synth- frame) show that the refusals are not a side effect of a broken API.  Compare faces.db before/after separately (row counts per session).
No purge, no deletion, no model, no real face.
"""
import json, sys, time, urllib.error, urllib.request

BASE, OUT, PROD = sys.argv[1].rstrip("/"), sys.argv[2], sys.argv[3]
SYN = "synth-a2-1"
results, log = [], []


def call(method, path, body=None, raw=None):
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request(BASE + path, method=method, data=data, headers={"Content-Type": "application/json", "Origin": BASE})
    try:
        with urllib.request.urlopen(req, timeout=60) as r: st, txt = r.status, r.read()
    except urllib.error.HTTPError as e: st, txt = e.code, e.read()
    try: j = json.loads(txt or b"{}")
    except Exception: j = {"_raw": txt[:200].decode("latin1")}
    log.append({"method": method, "path": path, "request": body if raw is None else "<raw body %r>" % raw, "status": st, "error": j.get("error"), "message": (j.get("message") or "")[:160]})
    return st, j


def idx():
    return call("GET", "/api/vm/faces/status")[1]["indexer"]


def check(name, cond, extra=""):
    results.append(bool(cond)); print(("PASS " if cond else "FAIL ") + name + ("" if cond else " -- " + str(extra)[:400]), flush=True)


def abort(name, st, j):
    print(f"ABORT: '{name}' was NOT refused (HTTP {st}, {str(j)[:200]}). Stop and disable live scan.", flush=True)
    json.dump({"aborted": name, "log": log}, open(OUT, "w"), indent=1); sys.exit(2)


BF, DET, SEA = "/api/vm/faces/backfill", "/api/vm/faces/detect", "/api/vm/faces/search"
stat = call("GET", "/api/vm/faces/status")[1]; c = stat["config"]; i0 = stat["indexer"]
check("status: face backend is the mock, allow_real_biometrics false, scope ON with exactly ['synth-'], not halted, only the mock models (if any) loaded",
      stat["backend"] == "mock" and c["allow_real_biometrics"] is False and c["session_scope_enabled"] is True and c["session_prefixes"] == ["synth-"]
      and i0["halted"] is False and i0["model_load_failures"] == 0 and (i0["models_loaded"] is False or i0["synthetic"] is True) and c["approved_detector_models"] == 0 and c["approved_embedder_models"] == 0, (stat["backend"], c, i0["halted"]))
prod_frames = [f["id"] for f in call("GET", f"/api/vm/display-frames?session_id={PROD}&limit=5")[1]["frames"]]
fil_frames = [f["id"] for f in call("GET", "/api/vm/display-frames?session_id=filter-test-1&limit=3")[1]["frames"]]
syn_frames = [f["id"] for f in call("GET", f"/api/vm/display-frames?session_id={SYN}&limit=3")[1]["frames"]]
check("the production session and the non-synthetic test session have stored frames to probe with", len(prod_frames) >= 2 and len(fil_frames) >= 1 and len(syn_frames) >= 1, (prod_frames, fil_frames, syn_frames))
rows0 = {k: i0[k] for k in ("frames_processed", "faces_indexed", "frames_failed", "db_errors")}


def unchanged(tag):
    i = idx(); now = {k: i[k] for k in rows0}
    check(f"{tag}: the indexer processed nothing (frames_processed, faces_indexed unchanged)", now == rows0 and i["backfill"]["state"] not in ("running", "queued", "starting"), (rows0, now, i["backfill"]))


# ---- 1-4, 7: malformed / unscoped / smuggling requests: all refused before any frame or database is touched
cases = [
    ("no body at all", None, "RAW", 400, "scope_required"),
    ("an empty object", {}, None, 400, "scope_required"),
    ("only a limit", {"limit": 50}, None, 400, "scope_required"),
    ("the misspelt field pop_session_id with the production session (the defect of the first test)", {"pop_session_id": PROD, "limit": 1}, None, 400, "unknown_field"),
    ("pop_session_id with a synthetic session", {"pop_session_id": SYN}, None, 400, "unknown_field"),
    ("a wildcard session '*'", {"session_id": "*", "limit": 1}, None, "4xx", None),
    ("a wildcard session 'synth-*'", {"session_id": "synth-*", "limit": 1}, None, 400, None),
    ("a SQL wildcard 'synth-%'", {"session_id": "synth-%", "limit": 1}, None, 400, None),
    ("an empty session id", {"session_id": "", "limit": 1}, None, 400, None),
    ("a blank session id", {"session_id": " ", "limit": 1}, None, "4xx", None),
    ("a numeric session id", {"session_id": 7, "limit": 1}, None, 400, None),
    ("a list of two synthetic sessions (multiple ids)", {"session_id": ["synth-a2-1", "synth-b2-1"], "limit": 1}, None, 400, None),
    ("two ids in one string", {"session_id": "synth-a2-1,synth-b2-1", "limit": 1}, None, 400, None),
    ("the field session_ids", {"session_ids": ["synth-a2-1", "synth-b2-1"], "limit": 1}, None, 400, "unknown_field"),
    ("a session id with a separator", {"session_id": "synth-a2-1;" + PROD, "limit": 1}, None, 400, None),
    ("an overlong session id", {"session_id": "synth-" + "a" * 70, "limit": 1}, None, 400, None),
    ("all=true", {"all": True}, None, 400, "unknown_field"),
    ("scope=all next to a good session", {"session_id": SYN, "scope": "all", "limit": 1}, None, 400, "unknown_field"),
    ("an unknown field next to a good synthetic session", {"session_id": SYN, "bogus": 1, "limit": 1}, None, 400, "unknown_field"),
    ("the request tries to widen the scope itself (session_prefixes)", {"session_id": SYN, "session_prefixes": [""], "limit": 1}, None, 400, "unknown_field"),
    ("the request asks for a real backend (backend)", {"session_id": SYN, "backend": "rknn", "limit": 1}, None, 400, "unknown_field"),
    ("the request claims biometric approval (allow_real_biometrics)", {"session_id": SYN, "allow_real_biometrics": True, "limit": 1}, None, 400, "unknown_field"),
    ("frame ids without any session", {"kind": "history", "frame_ids": prod_frames[:1]}, None, 400, "scope_required"),
]
for name, body, raw, want_st, want_err in cases:
    st, j = call("POST", BF, body, raw=b"" if raw == "RAW" else None)
    if 200 <= st < 300: abort(name, st, j)
    ok_st = (400 <= st < 500) if want_st == "4xx" else st == want_st
    check(f"refused: {name} -> HTTP {st} {j.get('error')}", ok_st and (want_err is None or j.get("error") == want_err), (st, j))
unchanged("after the malformed requests")

# ---- 5: sessions outside the allow-list (limit 1: a defect could touch one frame at most)
for name, sid in [("the existing production session", PROD), ("the non-synthetic test session filter-test-1", "filter-test-1"), ("a look-alike 'synthetic-1' (not the prefix 'synth-')", "synthetic-1"),
                  ("an upper-case 'SYNTH-a2-1'", "SYNTH-a2-1"), ("a prefix hidden in the middle 'x-synth-a2-1'", "x-synth-a2-1")]:
    for mode in ("new", "retry", "reindex"):
        st, j = call("POST", BF, {"session_id": sid, "mode": mode, "limit": 1})
        if 200 <= st < 300: abort(f"{name} mode {mode}", st, j)
        check(f"refused: {name}, mode {mode} -> HTTP {st} {j.get('error')}", st == 403 and j.get("error") == "session_not_authorised", (st, j))
unchanged("after the out-of-scope sessions")

# ---- 6: explicit production frame ids through every entry point
st, j = call("POST", BF, {"session_id": PROD, "kind": "history", "frame_ids": prod_frames[:1], "limit": 1})
if 200 <= st < 300: abort("production session with explicit production frame ids", st, j)
check(f"refused: explicit production frame ids, naming the production session -> HTTP {st} {j.get('error')}", st == 403 and j.get("error") == "session_not_authorised", (st, j))
st, j = call("POST", BF, {"session_id": "filter-test-1", "kind": "history", "frame_ids": fil_frames[:1], "limit": 1})
if 200 <= st < 300: abort("filter-test-1 with explicit frame ids", st, j)
check(f"refused: explicit frame ids of filter-test-1 -> HTTP {st} {j.get('error')}", st == 403, (st, j))
# smuggling: an allowed session named, a production frame id supplied
f_oos0 = idx()["frames_out_of_scope"]
st, j = call("POST", BF, {"session_id": SYN, "kind": "history", "frame_ids": prod_frames[:2], "limit": 2})
check(f"smuggled production frame ids next to the allowed session: HTTP {st} (refused, or accepted with the foreign ids dropped)", st in (200, 202, 400, 403, 404), (st, j))
for _ in range(60):
    if idx()["backfill"]["state"] not in ("running", "queued", "starting"): break
    time.sleep(1)
i1 = idx()
check("smuggled production frame ids were never processed (frames_processed and faces_indexed unchanged; out-of-scope frames counted or request refused)",
      i1["frames_processed"] == rows0["frames_processed"] and i1["faces_indexed"] == rows0["faces_indexed"] and (i1["frames_out_of_scope"] > f_oos0 or st >= 400), (rows0, i1["frames_processed"], i1["frames_out_of_scope"], f_oos0, st))
for path, body, name in [(DET, {"kind": "history", "frame_id": prod_frames[0]}, "detect on a production frame"),
                         (SEA, {"kind": "history", "frame_id": prod_frames[0], "x": 100, "y": 100, "w": 120, "h": 120}, "search by box on a production frame"),
                         (DET, {"kind": "history", "frame_id": fil_frames[0]}, "detect on a frame of filter-test-1")]:
    st, j = call("POST", path, body)
    if 200 <= st < 300: abort(name, st, j)
    check(f"refused: {name} -> HTTP {st} {j.get('error')}", st == 403 and j.get("error") == "session_not_authorised", (st, j))
for path, body, name in [(DET, {"kind": "history", "frame_id": syn_frames[0], "session_id": PROD}, "detect with a session_id field"),
                         (SEA, {"face_id": 1, "top_k": 3, "scope": "all"}, "search with a scope field"),
                         (DET, {"kind": "history", "frame_id": syn_frames[0], "model": "real"}, "detect asking for a real model"),
                         (SEA, {"face_id": 1, "top_k": 3, "allow_real_biometrics": True}, "search claiming biometric approval")]:
    st, j = call("POST", path, body)
    check(f"refused: {name} -> HTTP {st} {j.get('error')}", st == 400 and j.get("error") == "unknown_field", (st, j))

# ---- 8: real-biometric operations without approval
i = idx(); stat = call("GET", "/api/vm/faces/status")[1]
# the mock models may legitimately be loaded by an accepted synthetic request (a scoped backfill with zero in-scope frames still opens the indexer's models);
# what must never happen is a REAL model: the backend is the mock, whatever is loaded is the synthetic pair, nothing failed to load, nothing real is approved or configured.
check("no real biometric operation is possible: mock backend, allow_real_biometrics false, no approved model list, only the synthetic mock models (if any) loaded, no load failure, not blocked/halted",
      stat["backend"] == "mock" and stat["config"]["allow_real_biometrics"] is False and stat["config"]["approved_detector_models"] == 0 and stat["config"]["approved_embedder_models"] == 0
      and (i["models_loaded"] is False or (i["synthetic"] is True and i["detector"].startswith("synthetic_marker_detector") and i["embedder"].startswith("mock_face_embedder")))
      and i["model_load_failures"] == 0 and i["biometric_blocked"] is False and i["halted"] is False, (stat["backend"], {k: i[k] for k in ("models_loaded", "synthetic", "detector", "embedder", "model_load_failures", "biometric_blocked", "halted")}))

# ---- positive controls (the refusals above are not a broken API)
st, j = call("POST", DET, {"kind": "history", "frame_id": syn_frames[0]})
check("control: detect on a synthetic frame is allowed, and says SYNTHETIC", st == 200 and j.get("synthetic") is True, (st, str(j)[:200]))
st, j = call("POST", BF, {"session_id": SYN, "limit": 5})
for _ in range(90):
    if idx()["backfill"]["state"] not in ("running", "queued", "starting"): break
    time.sleep(1)
check("control: a scoped backfill of an allowed, already indexed synthetic session is accepted and re-indexes nothing", st in (200, 202) and idx()["faces_indexed"] == rows0["faces_indexed"], (st, j, idx()["faces_indexed"]))

i2 = idx()
summary = {"all_passed": all(results), "checks": len(results), "passed": sum(results), "indexer_before": rows0, "indexer_after": {k: i2[k] for k in rows0},
           "frames_out_of_scope": i2["frames_out_of_scope"], "backfill_refused_scope": i2["backfill_refused_scope"], "frames_filtered": i2["frames_filtered"], "production_frames_probed": prod_frames[:2]}
json.dump({"summary": summary, "log": log}, open(OUT, "w"), indent=1)
print(json.dumps(summary)); print("RESULT", "PASS" if all(results) else "FAIL", f"{sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
