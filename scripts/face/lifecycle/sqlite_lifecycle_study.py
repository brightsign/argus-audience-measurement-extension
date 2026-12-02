#!/usr/bin/env python3
"""Host measurements behind docs/FACE_DATA_LIFECYCLE.md section 5 (SQLite security and performance). SYNTHETIC data only: random vectors, no face, no model.

  sqlite_lifecycle_study.py --tool BUILD/vm_face_lifecycle --work DIR [--sizes 2000,20000] [--json OUT.json]

Measures, with the product's own FaceIndex / SessionPurger code (through vm_face_lifecycle):
  A  purge of one session (10 % of the faces): wall time, bytes handed to write() (device independent, includes the rollback journal), residue scan with purge_verify.py
  B  deferred VACUUM: wall time, bytes written, file size before / after
  C  concurrency during VACUUM: latency and BUSY errors of a reader and a writer that use the product's 3 s busy timeout
  D  a residue matrix for rollback-journal vs WAL mode x secure_delete off / on (plain sqlite3 module: a property of SQLite, independent of the product)
  E  what the rollback journal holds while a transaction is open
Time on a host disk says little about an SD card: the byte counts are the portable numbers. The SD timings must be measured on the player (a separate approval).
"""
import argparse, json, os, shutil, sqlite3, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
PURGE_VERIFY = os.path.join(HERE, "..", "validation", "purge_verify.py")
ap = argparse.ArgumentParser(); ap.add_argument("--tool", required=True); ap.add_argument("--work", required=True); ap.add_argument("--sizes", default="2000,20000"); ap.add_argument("--json")
a = ap.parse_args()
os.makedirs(a.work, exist_ok=True)
OUT = {"sqlite_module_version": sqlite3.sqlite_version, "note": "synthetic random vectors; host disk timings are not SD timings; bytes written are device independent"}


def tool(*args, check=True, timeout=None):
    try:
        r = subprocess.run([a.tool, *args], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"timed_out_after_s": timeout}
    if check and r.returncode != 0: raise SystemExit(f"tool failed: {args}\n{r.stdout}\n{r.stderr}")
    return json.loads(r.stdout.strip().splitlines()[-1]) if r.stdout.strip() else {}


def count(path, needle):
    if not os.path.exists(path): return 0
    d = open(path, "rb").read(); n = i = 0
    while True:
        i = d.find(needle, i)
        if i < 0: return n
        n += 1; i += 1


# ------------------------------------------------------------------ A, B, C on the product's faces.db
for size in [int(s) for s in a.sizes.split(",")]:
    root = os.path.join(a.work, f"faces_{size}"); shutil.rmtree(root, ignore_errors=True)
    t0 = time.time(); mk = tool("make", "--faces-root", root, "--faces", str(size), "--sessions", "10", "--crops"); mk["seconds_wall"] = round(time.time() - t0, 1)
    st = tool("stats", "--faces-root", root); db = os.path.join(root, "faces.db"); res = {"make": mk, "before": st}
    fp = os.path.join(a.work, f"fp_{size}.json")
    subprocess.run([sys.executable, PURGE_VERIFY, "snapshot", "--db", db, "--session", "sess-3", "--out", fp], check=True, capture_output=True)
    pre_copy = os.path.join(a.work, f"pre_{size}.db"); shutil.copy(db, pre_copy)
    res["A_dry_run"] = tool("purge", "--faces-root", root, "--session", "sess-3")
    res["A_purge"] = tool("purge", "--faces-root", root, "--session", "sess-3", "--execute", "--confirm", "purge session")
    res["A_after"] = tool("stats", "--faces-root", root)
    v = subprocess.run([sys.executable, PURGE_VERIFY, "verify", "--db", db, "--crops", os.path.join(root, "face_crops"), "--fingerprints", fp, "--session", "sess-3", "--backup", pre_copy], capture_output=True, text=True)
    res["A_residue_scan_after_purge_without_vacuum"] = "== 1 ACTIVE DATABASE: PASS" in v.stdout           # the four outcomes are separate (docs/FACE_DATA_LIFECYCLE.md): active db, crops, PoP evidence, backups
    res["A_crop_files_check"] = "== 2 FACE CROP FILES: PASS" in v.stdout
    res["A_residue_scan_output_tail"] = v.stdout.strip().splitlines()[-3:]
    res["A_backup_copy_made_before_the_purge_still_has_the_vectors"] = count(pre_copy, bytes.fromhex(json.load(open(fp))["fingerprints"][0])) > 0
    # B: VACUUM alone, on a copy of the post-purge database (no other connection)
    alone = os.path.join(a.work, f"alone_{size}"); shutil.rmtree(alone, ignore_errors=True); shutil.copytree(root, alone)
    res["B_vacuum_alone"] = tool("vacuum", "--faces-root", alone, "--force", timeout=300)
    # C: vacuum while a reader and a writer keep working (paced like the product: a search every 20 ms, an indexer write every 50 ms)
    lat = {"read_ms": [], "read_err": 0, "write_ms": [], "write_busy": 0}; stop = threading.Event()

    def reader():
        while not stop.is_set():
            t = time.time()
            try:
                c = sqlite3.connect(db, timeout=3.0); c.execute("SELECT COUNT(*) FROM face_regions").fetchone(); c.close()
                lat["read_ms"].append((time.time() - t) * 1000)
            except Exception: lat["read_err"] += 1
            time.sleep(0.02)

    def writer():
        while not stop.is_set():
            t = time.time()
            try:
                c = sqlite3.connect(db, timeout=0.05); c.execute("INSERT INTO face_meta(key,value) VALUES('probe','x') ON CONFLICT(key) DO UPDATE SET value=excluded.value"); c.commit(); c.close()
                lat["write_ms"].append((time.time() - t) * 1000)
            except Exception: lat["write_busy"] += 1
            time.sleep(0.05)
    th = [threading.Thread(target=reader), threading.Thread(target=writer)]
    for t in th: t.start()
    time.sleep(0.3); res["C_vacuum_with_traffic"] = tool("vacuum", "--faces-root", root, "--force", timeout=120); time.sleep(0.3); stop.set()
    for t in th: t.join()
    rd = sorted(lat["read_ms"]) or [0]
    res["C_during_vacuum"] = {"reader_calls": len(lat["read_ms"]), "reader_max_ms": round(rd[-1], 1), "reader_p95_ms": round(rd[int(0.95 * (len(rd) - 1))], 1), "reader_errors": lat["read_err"],
                              "writer_ok": len(lat["write_ms"]), "writer_busy_with_50ms_timeout": lat["write_busy"], "writer_max_ms": round(max(lat["write_ms"] or [0]), 1)}
    res["after_vacuum"] = tool("stats", "--faces-root", root)
    OUT[f"faces_{size}"] = res
    print(json.dumps({f"faces_{size}": {k: res[k] for k in ("A_purge", "B_vacuum_alone", "C_vacuum_with_traffic", "C_during_vacuum")}}), flush=True)

# ------------------------------------------------------------------ D residue matrix (plain SQLite)
NEEDLE = bytes(range(1, 17))
D = []
for mode in ("DELETE", "WAL"):
    for sec in (0, 1):
        d = os.path.join(a.work, f"mat_{mode}_{sec}"); shutil.rmtree(d, ignore_errors=True); os.makedirs(d); p = os.path.join(d, "m.db")
        c = sqlite3.connect(p, isolation_level=None); c.execute(f"PRAGMA journal_mode={mode}"); c.execute("PRAGMA wal_autocheckpoint=0"); c.execute(f"PRAGMA secure_delete={sec}")
        c.execute("CREATE TABLE v(id INTEGER PRIMARY KEY, e BLOB)"); c.execute("BEGIN")
        for _ in range(100): c.execute("INSERT INTO v(e) VALUES(?)", (NEEDLE + os.urandom(496),))
        c.execute("COMMIT"); row = {"journal_mode": mode, "secure_delete": bool(sec)}
        row["after_insert"] = {"main": count(p, NEEDLE), "wal": count(p + "-wal", NEEDLE)}
        if mode == "WAL": c.execute("PRAGMA wal_checkpoint(TRUNCATE)"); row["after_insert_checkpoint"] = {"main": count(p, NEEDLE), "wal": count(p + "-wal", NEEDLE)}
        c.execute("DELETE FROM v"); row["after_delete"] = {"main": count(p, NEEDLE), "wal": count(p + "-wal", NEEDLE)}
        if mode == "WAL": c.execute("PRAGMA wal_checkpoint(TRUNCATE)"); row["after_delete_checkpoint_truncate"] = {"main": count(p, NEEDLE), "wal": count(p + "-wal", NEEDLE)}
        c.execute("VACUUM"); row["after_vacuum"] = {"main": count(p, NEEDLE), "wal": count(p + "-wal", NEEDLE)}
        c.close(); D.append(row)
OUT["D_residue_matrix_needles_found"] = D

# ------------------------------------------------------------------ E rollback journal contents during an open transaction
d = os.path.join(a.work, "journal"); shutil.rmtree(d, ignore_errors=True); os.makedirs(d); p = os.path.join(d, "j.db")
c = sqlite3.connect(p, isolation_level=None); c.execute("PRAGMA journal_mode=DELETE"); c.execute("PRAGMA secure_delete=ON"); c.execute("CREATE TABLE v(id INTEGER PRIMARY KEY, e BLOB)"); c.execute("BEGIN")
for _ in range(100): c.execute("INSERT INTO v(e) VALUES(?)", (NEEDLE + os.urandom(496),))
c.execute("COMMIT"); c.execute("BEGIN"); c.execute("DELETE FROM v"); c.execute("PRAGMA cache_spill=0")
E = {"journal_exists_during_txn": os.path.exists(p + "-journal"), "journal_needles_during_txn": count(p + "-journal", NEEDLE)}
c.execute("COMMIT"); E["journal_exists_after_commit"] = os.path.exists(p + "-journal"); E["main_needles_after_commit"] = count(p, NEEDLE)
OUT["E_rollback_journal"] = E
c.close()

if a.json: json.dump(OUT, open(a.json, "w"), indent=1)
print(json.dumps({"D": D, "E": E}, indent=1))
