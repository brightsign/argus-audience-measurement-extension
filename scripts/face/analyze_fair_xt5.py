#!/usr/bin/env python3
"""Offline analysis of an XT5 fair-scheduler validation run (reads the sampler files; touches nothing).

  analyze_fair_xt5.py STATUS.jsonl LAG.jsonl [SESSION ...]

1. per-frame phase times recovered from the sampler's phase means: while a ring is not full, sample_n = mean_n*window_n - mean_(n-1)*window_(n-1)
2. storage lag of history and checkpoint frames (first seen vs capture time) and frames that appeared AFTER a frame with a later capture time (what a capture-time cursor can skip)
"""
import json, statistics as S, sys

status, lagf, sessions = sys.argv[1], sys.argv[2], sys.argv[3:]
rows = [json.loads(l) for l in open(status)]
frames = []; prev = None
for i, r in enumerate(rows):
    ph = r.get("phases") or {}
    if "total" not in ph: continue
    if prev is not None and ph["total"][0] == prev["total"][0] + 1 and ph["total"][1] < 512:
        v = {k: ph[k][2] * ph[k][1] - prev[k][2] * prev[k][1] for k in ph if k != "discovery" and k in prev and ph[k][0] == prev[k][0] + 1}
        v["_t"] = r["t"] - rows[0]["t"]; v["_active"] = any(x["disp_active"] for x in rows[max(0, i - 3):i + 1]); frames.append(v)
    prev = ph
print(f"per-frame phase times recovered: {len(frames)} frames ({sum(f['_active'] for f in frames)} with Proof-of-Play capture active, {sum(not f['_active'] for f in frames)} idle)")
cols = ["frame_lookup", "jpeg_read", "lock_wait", "jpeg_decode", "detect", "align", "embed", "crop_encode", "crop_write", "db_statements", "db_commit", "inference", "storage", "total"]
print(f"{'#':>2} {'t(s)':>5} {'PoP':>4} " + " ".join(f"{c[:9]:>9}" for c in cols))
for n, f in enumerate(frames, 1): print(f"{n:2d} {f['_t']:5.0f} {'act' if f['_active'] else 'idle':>4} " + " ".join(f"{f.get(c, 0):9.1f}" for c in cols))


def pct(a, p): a = sorted(a); return a[min(len(a) - 1, int(p * len(a)))]


def table(sel, label):
    print(f"\n{label}: n={len(sel)}"); print(f"  {'phase':14s} {'p50':>9} {'p95':>9} {'p99':>9} {'max':>9}")
    for c in cols:
        a = [f[c] for f in sel if c in f]
        if a: print(f"  {c:14s} {pct(a, .5):9.1f} {pct(a, .95):9.1f} {pct(a, .99):9.1f} {max(a):9.1f}")
table(frames, "all frames"); table([f for f in frames if f["_active"]], "PoP capture active"); table([f for f in frames if not f["_active"]], "PoP idle")
slow = [f for f in frames if f["total"] >= 300]
for f in slow: print("slow frame: total %.0f ms; largest phase %s %.0f ms" % (f["total"], *max(((c, f[c]) for c in cols if c not in ("inference", "storage", "total") and c in f), key=lambda x: x[1])))

lag = [json.loads(l) for l in open(lagf)]
print()
for kind in ("history", "checkpoint"):
    a = sorted(x["lag_ms"] for x in lag if x["kind"] == kind)
    if a: print(f"storage lag {kind:10s} n={len(a):3d} p50 {a[len(a) // 2]} ms  p95 {a[max(0, int(.95 * len(a)) - 1)]} ms  max {a[-1]} ms   (30 s floor assumed)")
for s in sessions:
    fr = sorted([r for r in lag if r["session"] == s], key=lambda r: (r["first_seen_player_ms"], r["capture_utc_ms"]))
    mx = 0; over = []
    for r in fr:
        if r["capture_utc_ms"] < mx: over.append((r["kind"], r["id"], mx - r["capture_utc_ms"]))
        mx = max(mx, r["capture_utc_ms"])
    print(f"{s}: {len(fr)} frames; appeared after a frame with a later capture time (1 s polling): {over}")
