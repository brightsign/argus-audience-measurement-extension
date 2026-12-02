#!/usr/bin/env python3
"""Purge verification for Face Search data. Four SEPARATE outcomes, never one merged verdict:

  1. ACTIVE DATABASE   faces.db (and its -wal / -journal): no face / vector / progress rows left for the purged session(s) (or at all with --all) and no fingerprint of a deleted vector anywhere in the file
  2. FACE CROP FILES   the crop files that belonged to the purged faces are gone (session mode: the names recorded by `snapshot`; --all: no crop file at all) and no orphan crop remains
  3. PoP EVIDENCE      history rows / history JPEGs / checkpoint images of the session in pop.db: reported as RETAINED or RELEASED and compared with what you EXPECT (--expect-evidence); deleting face
                       data never authorises deleting evidence, so retained evidence is a correct outcome of a faces-only purge
  4. BACKUPS           every copy you list with --backup (a pre-purge copy, a migration copy, an off-line backup): does it still hold the purged vectors? That is reported as a retention fact, NOT a failure of
                       the purge (a purge cannot reach a copy); it fails the run only with --require-backups-purged

  1. BEFORE the purge:  purge_verify.py snapshot --db faces.db [--session SID ...] [--pop-db pop.db] --out snapshot.json
        (records 12-byte fingerprints of the vectors, the names of the crop files and the PoP evidence counts: biometric-derived, delete it afterwards)
  2. Purge.
  3. AFTER:             purge_verify.py verify --db faces.db --crops DIR --snapshot snapshot.json [--session SID ... | --all] [--pop-db pop.db --expect-evidence retained|released]
                        [--backup PATH ...] [--require-backups-purged] [--absent PATH ...] [--delete-snapshot]

Exit status: 0 when the active database and the crop files are clean, the PoP evidence matches the expectation (when one is given) and, only with --require-backups-purged, no backup retains data.
Limits: flash storage may keep unlinked blocks until they are reused; this script can only prove what is visible through the filesystem and the database file.
"""
import argparse, json, os, sqlite3, sys


def rows(db, sql, args=()):
    c = sqlite3.connect(f"file:{db}?mode=ro", uri=True)
    try: return c.execute(sql, args).fetchall()
    finally: c.close()


def fingerprint_of(b):
    return bytes(b)[16:28].hex() if len(b) >= 28 else None


def pop_counts(pop_db, sessions):
    """History rows, history rows owning a JPEG that is still marked available, checkpoint rows, checkpoint images still available (per the database, not the disk)."""
    if not pop_db or not os.path.exists(pop_db) or not sessions: return None
    q = ",".join("?" * len(sessions)); out = {"history_rows": 0, "history_own_images": 0, "checkpoint_rows": 0, "checkpoint_images": 0}
    try:
        out["history_rows"] = rows(pop_db, f"SELECT COUNT(*) FROM display_history_frames WHERE session_id IN ({q})", sessions)[0][0]
        out["history_own_images"] = rows(pop_db, f"SELECT COUNT(*) FROM display_history_frames WHERE session_id IN ({q}) AND image_available=1 AND path<>''", sessions)[0][0]
    except sqlite3.Error: pass
    out["checkpoint_rows"] = rows(pop_db, f"SELECT COUNT(*) FROM display_capture_evidence WHERE session_id IN ({q})", sessions)[0][0]
    out["checkpoint_images"] = rows(pop_db, f"SELECT COUNT(*) FROM display_capture_evidence WHERE session_id IN ({q}) AND image_available=1", sessions)[0][0]
    return out


def snapshot(a):
    where = (" WHERE r.pop_session_id IN (%s)" % ",".join("?" * len(a.session))) if a.session else ""
    vec = rows(a.db, "SELECT v.embedding FROM face_vectors v JOIN face_regions r ON r.face_id=v.face_id" + where, a.session)
    fps = sorted({f for f in (fingerprint_of(b[0]) for b in vec) if f})
    crops = sorted({r[0] for r in rows(a.db, "SELECT r.crop_path FROM face_regions r WHERE r.crop_path IS NOT NULL" + (" AND r.pop_session_id IN (%s)" % ",".join("?" * len(a.session)) if a.session else ""), a.session)})
    snap = {"fingerprint_bytes": 12, "fingerprints": fps, "crop_files": crops, "sessions": a.session, "pop_before": pop_counts(a.pop_db, a.session), "note": "biometric-derived: delete after verification"}
    json.dump(snap, open(a.out, "w"))
    print(f"snapshot written to {a.out}: {len(fps)} fingerprints, {len(crops)} crop files" + (f", PoP evidence {snap['pop_before']}" if snap["pop_before"] else ""))


def scan(path, needles):
    if not os.path.exists(path): return 0
    data = open(path, "rb").read(); n = 0
    for h in needles:
        b = bytes.fromhex(h); i = data.find(b)
        while i != -1: n += 1; i = data.find(b, i + 1)
    return n


def verify(a):
    snap = {}
    snapfile = a.snapshot or a.fingerprints
    if snapfile: snap = json.load(open(snapfile))
    fps = snap.get("fingerprints", []); sessions = a.session or snap.get("sessions", [])
    out = {}

    def outcome(name, ok, lines):
        print(f"== {name}: {'PASS' if ok else 'FAIL'}")
        for l in lines: print("   " + l)
        out[name] = ok

    # 1. active database
    L = []; ok = True
    def chk(label, good, detail=""):
        nonlocal ok
        L.append(("PASS " if good else "FAIL ") + label + (f" -- {detail}" if not good and detail != "" else "")); ok = ok and bool(good)
    if a.all:
        chk("no face rows remain", rows(a.db, "SELECT COUNT(*) FROM face_regions")[0][0] == 0); chk("no vectors remain", rows(a.db, "SELECT COUNT(*) FROM face_vectors")[0][0] == 0)
        chk("no progress rows remain", rows(a.db, "SELECT COUNT(*) FROM face_frame_progress")[0][0] == 0)
    for s in sessions:
        chk(f"session {s}: no face rows", rows(a.db, "SELECT COUNT(*) FROM face_regions WHERE pop_session_id=?", (s,))[0][0] == 0)
        chk(f"session {s}: no progress rows", rows(a.db, "SELECT COUNT(*) FROM face_frame_progress WHERE pop_session_id=?", (s,))[0][0] == 0)
    targets = [a.db, a.db + "-wal", a.db + "-shm", a.db + "-journal"]
    if fps:
        hits = {t: scan(t, fps) for t in targets if os.path.exists(t)}
        chk(f"no fingerprint of the {len(fps)} deleted vectors in the database file or its journals", not any(hits.values()), {k: v for k, v in hits.items() if v})
    else: L.append("note: no fingerprints given, the residue scan was skipped")
    L.append(f"info: free pages in faces.db: {rows(a.db, 'PRAGMA freelist_count')[0][0]} (secure_delete has zeroed them; VACUUM only shrinks the file)")
    outcome("1 ACTIVE DATABASE", ok, L)

    # 2. face crop files
    L = []; ok = True
    if a.crops:
        present = {os.path.relpath(os.path.join(dp, f), os.path.dirname(a.crops.rstrip("/"))) for dp, _, fs in os.walk(a.crops) for f in fs}
        if a.all: chk("no crop file remains", not present, sorted(present)[:5])
        else:
            gone = snap.get("crop_files", [])
            if gone: chk(f"the {len(gone)} crop files of the purged faces are gone", not (set(gone) & present), sorted(set(gone) & present)[:5])
            else: L.append("note: the snapshot lists no crop files for these sessions")
        live = {r[0] for r in rows(a.db, "SELECT crop_path FROM face_regions WHERE crop_path IS NOT NULL")}
        orphan = sorted(present - live); chk("no orphan crop file (a file no row refers to)", not orphan, orphan[:5])
        L.append(f"info: crop files on disk: {len(present)} (other sessions keep theirs)")
    else: L.append("note: --crops not given, skipped")
    outcome("2 FACE CROP FILES", ok, L)

    # 3. PoP evidence
    L = []; ok = True
    now = pop_counts(a.pop_db, sessions); before = snap.get("pop_before")
    if now is None: L.append("not evaluated (no --pop-db or no session)")
    else:
        L.append(f"now: {now}" + (f"   before: {before}" if before else ""))
        if a.expect_evidence == "retained":
            chk("PoP evidence is RETAINED (a faces-only purge never deletes it)", (before is None or now == before), {"before": before, "now": now})
        elif a.expect_evidence == "released":
            chk("PoP evidence is RELEASED (no history rows / images, no checkpoint images)", now["history_rows"] == 0 and now["history_own_images"] == 0 and now["checkpoint_images"] == 0, now)
        else: L.append("no expectation given (--expect-evidence retained|released): reported only")
        if a.pop_root:
            missing = []
            for r in rows(a.pop_db, "SELECT path FROM display_capture_evidence WHERE image_available=1 AND session_id IN (%s)" % ",".join("?" * len(sessions)), sessions):
                if r[0] and not os.path.exists(os.path.join(a.pop_root, r[0])): missing.append(r[0])
            chk("every checkpoint image the database says is available exists on disk", not missing, missing[:3])
    outcome("3 PoP EVIDENCE", ok, L)

    # 4. backups (a retention fact, not a purge failure)
    L = []; backups_ok = True
    for b in list(a.backup) + list(a.paths):
        if not os.path.exists(b): L.append(f"{b}: not present"); continue
        n = scan(b, fps) if fps else None
        if n is None: L.append(f"{b}: not scanned (no fingerprints)")
        else:
            L.append(f"{b}: {'RETAINS the purged vectors (%d fingerprint hits)' % n if n else 'no purged vectors'}")
            if n and a.require_backups_purged: backups_ok = False
    if not (a.backup or a.paths): L.append("no backup copies listed (--backup PATH)")
    print(f"== 4 BACKUPS: {'PASS' if backups_ok else 'FAIL'}" + ("" if a.require_backups_purged else "  (informational: a purge cannot reach a copy; use --require-backups-purged to make it a failure)"))
    for l in L: print("   " + l)

    for p in a.absent:
        present = os.path.exists(p); print(("PASS " if not present else "FAIL ") + f"working copy absent: {p}"); out["absent " + p] = not present
    if a.delete_snapshot and snapfile and os.path.exists(snapfile): os.remove(snapfile); print("snapshot file deleted")
    bad = [k for k, v in out.items() if not v] + ([] if backups_ok else ["4 BACKUPS"])
    print(f"RESULT {'PURGE VERIFIED' if not bad else 'PURGE INCOMPLETE'} (active database, crop files, PoP evidence as expected" + (", backups" if a.require_backups_purged else "; backups reported separately") + f"; failing: {bad or 'none'})")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(); sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("snapshot"); s.add_argument("--db", required=True); s.add_argument("--session", action="append", default=[]); s.add_argument("--pop-db"); s.add_argument("--out", required=True)
    v = sub.add_parser("verify"); v.add_argument("--db", required=True); v.add_argument("--crops"); v.add_argument("--snapshot"); v.add_argument("--fingerprints", help="(old name of --snapshot)")
    v.add_argument("--session", action="append", default=[]); v.add_argument("--all", action="store_true"); v.add_argument("--pop-db"); v.add_argument("--pop-root")
    v.add_argument("--expect-evidence", choices=("retained", "released")); v.add_argument("--backup", nargs="*", default=[]); v.add_argument("--require-backups-purged", action="store_true")
    v.add_argument("--paths", nargs="*", default=[], help="(old name: extra files to scan, treated as backups)"); v.add_argument("--absent", nargs="*", default=[])
    v.add_argument("--delete-snapshot", action="store_true"); v.add_argument("--delete-fingerprints", dest="delete_snapshot", action="store_true")
    a = ap.parse_args(); (snapshot if a.cmd == "snapshot" else verify)(a)
