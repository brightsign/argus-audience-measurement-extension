#!/usr/bin/env python3
"""Host-only, read-only assessment helpers for the XT5 mock live-scan observations (no player access, nothing written except stdout).

  assess_live_scan.py latency SAMPLES.jsonl [SAMPLES2.jsonl ...]   per-frame latency recovered from the sampler's avg_frame_total_ms
  assess_live_scan.py sampling                                      model of FaceIndexer::refill_live (current) against a fair per-session sampler

latency: FaceIndexer keeps avg_frame_total_ms as an EMA, ema = 0.8*prev + 0.2*x (libs/visual-memory/src/face_indexer.cpp: ema()).  When exactly one frame was processed between two
samples, x = (avg - 0.8*prev)/0.2 is that frame's own time (read JPEG + decode + analyse + crop + SQLite commit).  Frames that straddle a sample are skipped.
sampling: pure-Python model of the algorithm (queue_depth 8, 1 frame / 10 s, newest-N taken when the queue is empty, scope filter applied after the cut) and of the proposed fair sampler.
"""
import json, statistics as S, sys
from collections import Counter, defaultdict


def latency(paths):
    for name in paths:
        rows = [json.loads(l) for l in open(name)]; fr = []; pn = 0; pa = 0.0
        for i, r in enumerate(rows):
            ix = r["ix"]; n = ix.get("frames_processed") or 0; a = ix.get("avg_frame_total_ms") or 0.0
            if n == pn + 1: fr.append((i, (a - 0.8 * pa) / 0.2 if pa > 0 else a))
            if n != pn or a != pa: pn, pa = n, a
        v = [x for _, x in fr]; slow = [(i, x) for i, x in fr if x > 300]; typ = [x for _, x in fr if x <= 300]
        print(f"{name}: {len(v)} recoverable frames; median {S.median(v):.0f} ms, mean {S.mean(v):.0f}, p90 {sorted(v)[9 * len(v) // 10]:.0f}, max {max(v):.0f}")
        print(f"   typical (<=300 ms) n={len(typ)} median {S.median(typ):.0f} mean {S.mean(typ):.0f}; slow (>300 ms) n={len(slow)} = {100 * len(slow) / len(v):.0f}% of frames at {[round(x) for _, x in slow]}")

        def d(i, key):
            a, b = rows[i - 1].get("sd") or {}, rows[i].get("sd") or {}
            return (b.get(key, 0) - a.get(key, 0)) * 512 / 1024 if a and b else None
        for lab, sel in (("slow", slow), ("typical", [(i, x) for i, x in fr if x <= 300])):
            w = [d(i, "sectors_written") for i, _ in sel if d(i, "sectors_written") is not None]
            act = [rows[i]["disp_active"] for i, _ in sel]
            print(f"   {lab:8s}: SD KiB written in the sample step median {S.median(w):.0f}; display active in {100 * sum(act) / len(act):.0f}% of them")
        print(f"   EMA at the last sample: {rows[-1]['ix'].get('avg_frame_total_ms'):.0f} ms")


def build(sessions): return sorted((s + i, n) for n, s, c in sessions for i in range(c))


def current(frames, T, qd=8, period=10):
    cursor = -1; q = []; due = 0; proc = Counter(); stale = Counter(); filt = Counter()
    for t in range(T):
        avail = [(ft, n) for ft, n in frames if ft <= t and ft > cursor]
        if not q and avail:
            for ft, n in avail[:-qd]: stale[n] += 1
            for ft, n in avail[-qd:]:
                if n.startswith("synth-"): q.append((ft, n))
                else: filt[n] += 1
            cursor = avail[-1][0]
        if q and due <= t: ft, n = q.pop(0); proc[n] += 1; due = t + period
    return proc, stale, filt


def fair(frames, T, period=10, per_session_pending=6, max_sessions=16):
    pend = defaultdict(list); proc = Counter(); seen = set(); order = []; due = 0
    for t in range(T):
        for ft, n in frames:
            if ft == t and n.startswith("synth-"):
                if n not in seen:
                    if len(seen) >= max_sessions: continue
                    seen.add(n); order.append(n)
                p = pend[n]; p.append(ft)
                if len(p) > per_session_pending:
                    _, i = min((p[i + 1] - p[i - 1], i) for i in range(1, len(p) - 1)); p.pop(i)
        if due <= t:
            c = [n for n in order if pend[n]]
            if c: n = min(c, key=lambda s: (proc[s], order.index(s))); pend[n].pop(0); proc[n] += 1; due = t + period
    return proc


def sampling():
    obs = build([("synth-v4-a1", 50, 20), ("synth-v4-b1", 100, 19), ("filter-test-2", 128, 30)])   # start second, 1 fps history frames (approximate timeline of the XT5 run)
    p, s, f = current(obs, 400)
    print("observed XT5 timeline, current algorithm: processed", dict(p), "stale", dict(s), "filtered", dict(f))
    print("observed XT5 timeline, fair sampler     : processed", dict(fair(obs, 400)))
    st = build([(f"synth-s{i}", 40 * i, 20) for i in range(5)] + [(f"prod-{i}", 20 + 40 * i, 25) for i in range(5)])
    print("stress 5 synth + 5 other sessions, current:", dict(current(st, 600)[0]))
    print("stress 5 synth + 5 other sessions, fair   :", dict(fair(st, 600)))


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "latency": latency(sys.argv[2:])
    elif len(sys.argv) == 2 and sys.argv[1] == "sampling": sampling()
    else: print(__doc__); sys.exit(2)
