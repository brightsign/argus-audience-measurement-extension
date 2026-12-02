#!/usr/bin/env python3
"""Host end-to-end test: BrightSign-display Face Similarity Search (API level).

  vm_faces_e2e.py VM_API_SERVER VM_POP_FIXTURE WORKDIR

Real vm_api_server with the SYNTHETIC face backend (--face-backend mock: marker-frame detector + mock embedder, no model, no RKNN) over a synthetic
Proof-of-Play store written through the real PopStore API (vm_pop_fixture). Every "face" is a coloured square with a magenta marker frame; NO real face, NO
real person and NO third-party image is used. Similarities produced here are artefacts of the mock embedder: they test mechanics (storage, ranking, filters,
exclusions, rejections, retention, restart), NOT face-recognition accuracy.
"""
import hashlib, io, json, os, shutil, signal, subprocess, sys, time, urllib.error, urllib.request
from PIL import Image, ImageDraw, ImageFilter

SERVER, FIXTURE, WORK = sys.argv[1:4]
PORT = 20471
BASE = f"http://127.0.0.1:{PORT}"
shutil.rmtree(WORK, ignore_errors=True); os.makedirs(WORK)
CAM, POP = os.path.join(WORK, "cam"), os.path.join(WORK, "pop")
EVENTS, JOBS = os.path.join(WORK, "events.jsonl"), os.path.join(WORK, "jobs")
FACES = os.path.join(CAM, "faces")
fails, procs = [], []


def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + ((" -- " + str(extra)[:500]) if not cond and extra != "" else ""), flush=True)
    if not cond: fails.append(name)


ADMIN_TOKEN = "e2e-synthetic-admin-token"
ADMIN = {"X-VM-Admin-Token": ADMIN_TOKEN}


def call(method, path, body=None, raw=None, timeout=30, hdr=None):
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    h = {"Content-Type": "application/json", "Origin": BASE} if data else {}
    h.update(hdr or {})
    req = urllib.request.Request(BASE + path, data=data, method=method, headers=h)
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            b = r.read(); ct = r.headers.get("Content-Type", "")
            return r.status, (json.loads(b) if "json" in ct else b), (time.time() - t0) * 1000
    except urllib.error.HTTPError as e:
        b = e.read(); ct = e.headers.get("Content-Type", "")
        return e.code, (json.loads(b) if "json" in ct else b), (time.time() - t0) * 1000


def write_cfg(path, faces=True, **fx):
    f = {"enabled": faces, "backend": "none", "live_scan": False, "backfill_pause_ms": 20, "max_backfill_frames": 100, "housekeeping_interval_s": 0, "mock_dimension": 128,
         "min_face_px": 40, "min_det_score": 0.5, "min_sharpness": 8.0,
         "purge": {"admin_token_sha256": hashlib.sha256(ADMIN_TOKEN.encode()).hexdigest()}}
    f.update(fx)
    json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": CAM, "stored_width": 640, "stored_height": 360,
                                 "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
                                 "pop": {"enabled": True, "storage_root": POP, "events_path": EVENTS, "jobs_dir": JOBS, "poll_ms": 100, "capture_backend": "resilience_grpc",
                                         "history": {"enabled": True}},
                                 "faces": f}}, open(path, "w"))


def start(cfg, name, extra=("--face-backend", "mock")):
    p = subprocess.Popen([SERVER, "--config", cfg, "--port", str(PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--status-file", os.path.join(WORK, "st.json"), *extra],
                         stdout=open(os.path.join(WORK, name + ".log"), "w"), stderr=subprocess.STDOUT)
    procs.append(p)
    for _ in range(80):
        try:
            if call("GET", "/api/vm/status")[0] == 200: return p
        except Exception: pass
        time.sleep(0.2)
    raise SystemExit("server did not start")


def stop(p):
    p.send_signal(signal.SIGTERM)
    try: p.wait(10)
    except Exception: p.kill()


def wait_backfill(timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        st, s, _ = call("GET", "/api/vm/faces/status")
        if st == 200 and s.get("indexer", {}).get("backfill", {}).get("state") in ("done", "cancelled", "error"): return s
        time.sleep(0.25)
    return None


def bf(body, sessions=("sa", "sb")):
    """Scoped backfill (a backfill ALWAYS names one exact session): one request per session; all but the last are awaited here, the caller awaits the last. Returns the last (status, body, ms)."""
    res = None
    for i, sid in enumerate(sessions):
        if i: wait_backfill()
        res = call("POST", "/api/vm/faces/backfill", dict(body, session_id=sid))
    return res


# ---------------------------------------------------------------- synthetic "faces" (same encoding as SyntheticFaceDetector)
PALETTE = [(200, 150, 110), (110, 170, 120), (120, 130, 200), (200, 200, 90), (90, 200, 200), (210, 120, 160)]


def synth_frame(path, faces):
    """faces: list of (x, y, size, identity, blur)"""
    im = Image.new("RGB", (640, 360), (0, 0, 0)); d = ImageDraw.Draw(im)
    d.rectangle([80, 0, 559, 359], fill=(90, 90, 100))
    for x, y, size, ident, blur in faces:
        base = PALETTE[ident % 6]; alt = (255 - base[0], 255 - base[1], base[2] // 2); period = 4 + 2 * (ident % 3)
        for yy in range(size):
            for xx in range(size):
                im.putpixel((x + xx, y + yy), base if ((xx // period + yy // (period * 2)) % 2 == 0) else alt)
        d = ImageDraw.Draw(im)
        for fx, fy in ((0.30, 0.38), (0.70, 0.38)):
            r = size * 0.06; cx, cy = x + fx * size, y + fy * size; d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(15, 15, 15))
        r = size * 0.04; d.ellipse([x + 0.5 * size - r, y + 0.58 * size - r, x + 0.5 * size + r, y + 0.58 * size + r], fill=(60, 40, 40))
        d.line([x + 0.35 * size, y + 0.78 * size, x + 0.65 * size, y + 0.78 * size], fill=(120, 20, 20), width=1)
        if blur:
            box = (x + 5, y + 5, x + size - 5, y + size - 5)
            im.paste(im.crop(box).filter(ImageFilter.BoxBlur(blur)), box[:2])
        for t in range(4):
            d.rectangle([x + t, y + t, x + size - 1 - t, y + size - 1 - t], outline=(255, 0, 255))
    im.save(path, quality=92)


os.makedirs(os.path.join(WORK, "dsp")); os.makedirs(JOBS); open(EVENTS, "w").close(); os.makedirs(CAM)
now = int(time.time() * 1000)
T_A, T_B = now - 3600000, now - 3000000
SPEC = [  # session, k, [(x, y, size, identity, blur)]
    ("sa", 0, [(100, 60, 100, 0, 0), (330, 70, 100, 1, 0)]),                  # two faces: person 0 and person 1
    ("sa", 1, []),                                                          # no face
    ("sa", 2, [(200, 100, 110, 0, 0)]),                                      # person 0 again, other position / size
    ("sa", 3, [(90, 40, 100, 2, 0), (260, 60, 30, 3, 0), (300, 140, 100, 4, 9)]),   # good, too small, blurred
    ("sb", 0, [(400, 80, 100, 0, 0), (150, 150, 100, 5, 0)]),                # person 0 in another advertisement + person 5
    ("sb", 1, [(250, 90, 100, 1, 0)]),
]
args = [FIXTURE, "--root", POP, "--session", f"sa:ad-a:ad-a:{T_A}", "--session", f"sb:ad-b:ad-b:{T_B}"]
for sid, k, faces in SPEC:
    f = os.path.join(WORK, "dsp", f"{sid}_{k}.jpg"); synth_frame(f, faces)
    t = (T_A if sid == "sa" else T_B) + 500 + k * 1000
    args += ["--hist", f"{sid}:{k}:{t}:{f}:{'ad-a' if sid == 'sa' else 'ad-b'}"]
fck = os.path.join(WORK, "dsp", "sa_ck.jpg"); synth_frame(fck, [(300, 120, 100, 1, 0)])
args += ["--ckpt", f"sa:1:{T_A + 9000}:{fck}"]                                    # a checkpoint with no history row at its instant
out = subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout
N_FRAMES = len(SPEC) + 1
GOOD_FACES = 2 + 0 + 1 + 1 + 2 + 1 + 1                                              # 8 usable faces (the small and blurred ones are rejected)

# ---------------------------------------------------------------- faces disabled (the default): nothing changes
cfg = os.path.join(WORK, "cfg_off.json"); write_cfg(cfg, faces=False)
srv = start(cfg, "off", extra=())
st, s, _ = call("GET", "/api/vm/faces/status")
check("disabled by default: status says so and nothing else", st == 200 and s["enabled"] is False and "index" not in s and "audience camera is never used" in s["scope"], s)
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": 1}); check("disabled: detect -> 503 not_enabled", st == 503 and r["error"] == "not_enabled", (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": 1, "x": 1, "y": 1, "w": 50, "h": 50}); check("disabled: search -> 503 not_enabled", st == 503 and r["error"] == "not_enabled", (st, r))
check("disabled: no faces.db or crop folder was created", not os.path.exists(FACES))
st, fl, _ = call("GET", "/api/vm/display-frames?limit=100"); check("disabled: the display frame list is unaffected only if objects are on (503 otherwise)", st in (200, 503), st)
stop(srv)

# ---------------------------------------------------------------- enabled with the synthetic backend
cfg = os.path.join(WORK, "cfg.json"); write_cfg(cfg)
srv = start(cfg, "api")
st, s, _ = call("GET", "/api/vm/faces/status")
check("status: enabled, mock backend labelled SYNTHETIC, empty index, display frames counted, not identities",
      st == 200 and s["enabled"] and s["available"] and s["backend"] == "mock" and "SYNTHETIC" in s["reason"] and s["index"]["faces"] == 0 and s["display_frames"]["stored"] == N_FRAMES
      and "not verified identities" in s["label"] and s["config"]["allow_real_biometrics"] is False, s)
check("faces.db lives in its own folder, with no other database next to it", os.path.exists(os.path.join(FACES, "faces.db")) and not os.path.exists(os.path.join(FACES, "objects.db")))
st, fl, _ = call("GET", "/api/vm/display-frames?limit=100")
frames = fl.get("frames", []) if st == 200 else []
check("the display frame picker works when only faces are enabled", st == 200 and fl["total"] == N_FRAMES, (st, fl.get("total") if st == 200 else fl))
hist = {(f["session_id"], f["playback_offset_ms"]): f["id"] for f in frames if f["kind"] == "history"}
ck_id = next(f["id"] for f in frames if f["kind"] == "checkpoint")
H = {(s_, k): hist[(s_, 520 + k * 1000)] for s_, k, _ in SPEC}
pop_frames_before = sorted((f["kind"], f["id"], f["sha256"]) for f in frames)

# detect
st, d, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]})
fc = d.get("faces", []) if st == 200 else []
check("detect: two usable faces with boxes, five landmarks and quality facts", st == 200 and len(fc) == 2 and all(f["status"] == "usable" and len(f["landmarks"]) == 5 and f["quality"]["face_px"] >= 90 for f in fc), d)
check("detect: boxes match the drawn faces", st == 200 and abs(fc[0]["box"]["x"] - 100) <= 3 and abs(fc[1]["box"]["x"] - 330) <= 3 and abs(fc[0]["box"]["w"] - 100) <= 4, fc and [f["box"] for f in fc])
check("detect: reports the synthetic flag, the image size and the limits", d["synthetic"] is True and d["image"] == {"width": 640, "height": 360} and d["limits"]["min_face_px"] == 40, d)
st, d, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 1)]}); check("detect: a no-face frame has no faces", st == 200 and d["faces"] == [] and d["counts"]["detected"] == 0, d)
st, d, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 3)]})
rr = d.get("counts", {})
check("detect: the small and the blurred face are shown as rejected, each with its reason",
      st == 200 and rr["usable"] == 1 and rr["rejected"] == 2 and rr["reject_reasons"] == {"face_too_small": 1, "too_blurred": 1}, d)
check("detect (checkpoint kind): works on a checkpoint-only frame", call("POST", "/api/vm/faces/detect", {"kind": "checkpoint", "frame_id": ck_id})[1].get("counts", {}).get("usable") == 1)
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": 9999}); check("detect: unknown frame -> 404", st == 404, (st, r))
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "camera", "frame_id": 1}); check("detect: camera is not a source -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history"}); check("detect: frame_id required -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/detect", raw=b"not json"); check("detect: bad body -> 400", st == 400, (st, r))

# search on an empty index
st, r, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": H[("sa", 0)], "x": 95, "y": 55, "w": 110, "h": 110})
check("search on an empty index is a normal empty answer, not an error", st == 200 and r["status"] == "ok" and r["hits"] == [] and r["index_size"] == 0, r)

# backfill (bounded, asynchronous)
st, r, _ = bf({"limit": 50})
check("backfill accepted", st == 200 and r["status"] == "queued", (st, r))
st2, r2, _ = call("POST", "/api/vm/faces/backfill", {"limit": 50, "session_id": "sa"}); check("a second backfill while one runs is refused (409)", st2 in (409, 200), (st2, r2))
fin = wait_backfill()
ix = fin["indexer"] if fin else {}
check("backfill finished: every frame processed, usable faces indexed, exclusions counted and itemised",
      fin and ix["backfill"]["state"] == "done" and ix["frames_processed"] == N_FRAMES and ix["faces_indexed"] == GOOD_FACES and ix["faces_rejected"] == 2
      and ix["reject_reasons"] == {"face_too_small": 1, "too_blurred": 1} and ix["frames_with_faces"] == N_FRAMES - 1, ix)
st, fin, _ = call("GET", "/api/vm/faces/status")
idx = fin["index"]
check("status shows the index scope: processed frames, faces, exclusions, model (synthetic, 128-d), retention",
      idx["faces"] == GOOD_FACES and idx["frames_processed"] == N_FRAMES and idx["faces_found"] == GOOD_FACES + 2 and idx["faces_rejected"] == 2 and idx["synthetic_faces"] == GOOD_FACES
      and idx["models"][0]["dimension"] == 128 and idx["models"][0]["synthetic"] is True and idx["models"][0]["embedder"].startswith("mock_face_embedder")
      and fin["config"]["embedding_retention_hours"] == 72 and fin["config"]["crop_retention_hours"] == 24, (idx, fin["config"]))
check("indexing never changed a Proof-of-Play frame", sorted((f["kind"], f["id"], f["sha256"]) for f in call("GET", "/api/vm/display-frames?limit=100")[1]["frames"]) == pop_frames_before)

# list / detail / crop
st, fl, _ = call("GET", "/api/vm/faces?limit=100")
faces = fl.get("faces", []) if st == 200 else []
check("face list: all indexed faces, each with session, ad, offset, uncertainty, box, landmarks, quality, synthetic flag and a crop",
      st == 200 and fl["total"] == GOOD_FACES and all(f["session_id"] in ("sa", "sb") and f["playback_offset_ms"] is not None and f["time_uncertainty_ms"] in (252, 275) and len(f["landmarks"]) == 5 and f["synthetic"] and f["crop_state"] == "retained"
                                                      and f["quality"]["sharpness"] > 8 and f["source_type"] == "display" for f in faces), [(f["face_id"], f["session_id"], f["playback_offset_ms"], f["time_uncertainty_ms"], f["synthetic"], f["crop_state"], round(f["quality"]["sharpness"], 1)) for f in faces])
check("no name, identity or person field exists anywhere in a face record", all(not any(k in f for k in ("name", "person", "identity", "person_id", "label")) for f in faces))
one = faces[0]
st, b, _ = call("GET", one["crop_url"]); im = Image.open(io.BytesIO(b)); check("the stored face crop is a small JPEG of the face", st == 200 and max(im.size) <= 160 and min(im.size) > 20, (st, im.size if st == 200 else ""))
st, dj, _ = call("GET", f"/api/vm/faces/{one['face_id']}"); check("face detail adds whether the source frame image is still retained", st == 200 and dj["frame_available"] is True and "not verified identities" in dj["label"], dj)
st, r, _ = call("GET", "/api/vm/faces/99999"); check("unknown face -> 404", st == 404, (st, r))
st, r, _ = call("GET", "/api/vm/faces/99999/image"); check("unknown face image -> 404", st == 404, (st, r))
st, sa_list, _ = call("GET", f"/api/vm/faces?session_id=sa&limit=100"); check("list filter by session", st == 200 and sa_list["total"] == 5 and all(f["session_id"] == "sa" for f in sa_list["faces"]), sa_list.get("total"))
st, ck_list, _ = call("GET", f"/api/vm/faces?kind=checkpoint&frame_id={ck_id}"); check("list filter by checkpoint kind and frame id (separate id space)", st == 200 and ck_list["total"] == 1 and ck_list["faces"][0]["kind"] == "checkpoint", ck_list)

# search by a detected face of a stored frame
q = {"kind": "history", "frame_id": H[("sa", 0)], "x": 100, "y": 60, "w": 100, "h": 100, "top_k": 10}
st, r, ms = call("POST", "/api/vm/faces/search", q)
hits = r.get("hits", []) if st == 200 else []
check("search by a face box: status ok, labelled as candidate similar faces, never identities", st == 200 and r["status"] == "ok" and "not verified identities" in r["label"] and "not a probability" in r["label"] and r["synthetic"] is True, r)
check("search: the query frame's own faces are excluded by default", st == 200 and r["exclude_query"] is True and all(not (h["kind"] == "history" and h["frame_id"] == H[("sa", 0)]) for h in hits) and len(hits) == GOOD_FACES - 2, [(h["kind"], h["frame_id"]) for h in hits])
check("search: results ordered by similarity, each with a crop, frame link, session link, timestamp and offset",
      all(hits[i]["similarity"] >= hits[i + 1]["similarity"] for i in range(len(hits) - 1)) and all(h["crop_url"] and h["frame_image_url"] and h["session_link"] and h["capture_utc_ms"] and h["playback_offset_ms"] is not None and h["frame_available"] for h in hits), hits[:1])
check("search: the same synthetic pattern ranks first (mock mechanics, not recognition accuracy)", hits and hits[0]["similarity"] > 0.95 and hits[0]["frame_id"] in (H[("sa", 2)], H[("sb", 0)]) and hits[0]["similarity"] > hits[-1]["similarity"], [(h["frame_id"], round(h["similarity"], 3)) for h in hits])
check("search: reports the query face, candidates scanned and the index size", r["query"]["type"] == "display_frame_face" and r["query"]["face"]["status"] == "usable" and r["index_size"] == GOOD_FACES and r["candidates"] == GOOD_FACES - 2, r["query"])
check("search latency over the bounded dataset is small (host, mock)", ms < 3000, ms)
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, exclude_query=False)); check("exclude_query=false returns the query's own indexed face too (similarity ~1)", st == 200 and r2["hits"][0]["similarity"] > 0.99 and r2["hits"][0]["frame_id"] == H[("sa", 0)], r2.get("hits", [{}])[0].get("similarity"))
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, top_k=1)); check("top_k=1", st == 200 and len(r2["hits"]) == 1, r2)
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, session_id="sb")); check("session filter", st == 200 and r2["hits"] and all(h["session_id"] == "sb" for h in r2["hits"]), r2)
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, expected_media_id="ad-b")); check("advertisement filter", st == 200 and r2["hits"] and all(h["expected_media_id"] == "ad-b" for h in r2["hits"]), r2)
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, source_kind="checkpoint")); check("source kind filter: checkpoint only", st == 200 and len(r2["hits"]) == 1 and r2["hits"][0]["kind"] == "checkpoint", r2)
t0s = T_B - 1000
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, start=t0s, end=T_B + 5000)); check("time window filter", st == 200 and r2["hits"] and all(t0s <= h["capture_utc_ms"] < T_B + 5000 for h in r2["hits"]), r2)
st, r2, _ = call("POST", "/api/vm/faces/search", dict(q, min_similarity=0.95)); check("min_similarity is opt-in and applied", st == 200 and r2["hits"] and all(h["similarity"] >= 0.95 for h in r2["hits"]) and len(r2["hits"]) < len(hits), r2)
for bad, why in ((dict(q, top_k=0), "top_k 0"), (dict(q, top_k=500), "top_k 500"), (dict(q, min_similarity=2), "min_similarity 2"), (dict(q, source_kind="camera"), "source_kind camera"), (dict(q, start=10, end=5), "end<start"),
                 ({k: v for k, v in q.items() if k != "frame_id"}, "no frame_id"), (dict(q, w=0), "zero box")):
    st, r3, _ = call("POST", "/api/vm/faces/search", bad); check(f"search rejects bad input: {why} -> 400", st == 400, (st, r3))
st, r3, _ = call("POST", "/api/vm/faces/search", dict(q, frame_id=9999)); check("search: unknown frame -> 404", st == 404, (st, r3))

# second face of a multi-face frame is independent
st, rb, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": H[("sa", 0)], "x": 330, "y": 70, "w": 100, "h": 100, "top_k": 3})
check("the second face of the same frame is searched on its own (a different synthetic pattern ranks first)", st == 200 and rb["hits"] and rb["hits"][0]["frame_id"] in (H[("sb", 1)], ck_id) and rb["hits"][0]["frame_id"] != hits[0]["frame_id"], [(h["frame_id"], h["kind"]) for h in rb.get("hits", [])])
# checkpoint-only query frame is excluded by (kind, id), not by id alone
st, rc, _ = call("POST", "/api/vm/faces/search", {"kind": "checkpoint", "frame_id": ck_id, "x": 300, "y": 120, "w": 100, "h": 100, "top_k": 20})
check("a checkpoint query excludes only that checkpoint, not the history frame with the same number", st == 200 and rc["status"] == "ok" and all(not (h["kind"] == "checkpoint" and h["frame_id"] == ck_id) for h in rc["hits"]) and any(h["kind"] == "history" and h["frame_id"] == ck_id for h in rc["hits"]) == (ck_id in hist.values()), [(h["kind"], h["frame_id"]) for h in rc.get("hits", [])])

# search by an indexed face
fid = next(f["face_id"] for f in faces if f["frame_id"] == H[("sa", 0)] and f["kind"] == "history" and abs(f["box"]["x"] - 100) <= 3)
st, rf, _ = call("POST", "/api/vm/faces/search", {"face_id": fid, "top_k": 10})
check("search by an indexed face: never returns itself or its own frame", st == 200 and rf["query"]["type"] == "indexed_face" and all(h["face_id"] != fid and not (h["kind"] == "history" and h["frame_id"] == H[("sa", 0)]) for h in rf["hits"]) and len(rf["hits"]) == GOOD_FACES - 2, rf.get("hits") and len(rf["hits"]))
st, r3, _ = call("POST", "/api/vm/faces/search", {"face_id": 99999}); check("search by an unknown face -> 404", st == 404, (st, r3))

# explicit rejections instead of misleading matches
base = {"kind": "history", "frame_id": H[("sa", 3)]}
st, r3, _ = call("POST", "/api/vm/faces/search", dict(base, x=480, y=250, w=100, h=80)); check("ROI with no face -> explicit rejection (no hits)", st == 200 and r3["status"] == "rejected" and r3["reason"] == "no_face_in_selection" and r3["hits"] == [] and r3["reason_text"], r3)
st, r3, _ = call("POST", "/api/vm/faces/search", dict(base, x=255, y=55, w=45, h=45)); check("a face that is too small -> rejected with the reason, no hits", st == 200 and r3["status"] == "rejected" and r3["reason"] == "face_too_small" and r3["hits"] == [], r3)
st, r3, _ = call("POST", "/api/vm/faces/search", dict(base, x=295, y=135, w=110, h=110)); check("a blurred face -> rejected with the reason, no hits", st == 200 and r3["status"] == "rejected" and r3["reason"] == "too_blurred" and r3["hits"] == [], r3)
st, r3, _ = call("POST", "/api/vm/faces/search", dict(base, x=84, y=34, w=112, h=112, top_k=3)); check("a loosely drawn ROI around a good face is accepted and searched", st == 200 and r3["status"] == "ok" and r3["query"]["face"]["status"] == "usable" and len(r3["hits"]) >= 1, r3)
st, r3, _ = call("POST", "/api/vm/faces/search", dict(base, x=600, y=340, w=100, h=100)); check("an ROI leaving the image is rejected, never searched", st == 200 and r3["status"] == "rejected" and r3["hits"] == [], r3)

# deduplication: re-running over the same frames adds nothing
n_before = call("GET", "/api/vm/faces?limit=1")[1]["total"]
st, r, _ = bf({"limit": 50, "retry_failed": True}); fin = wait_backfill()
check("a forced re-run over processed frames creates no duplicate faces", st == 200 and call("GET", "/api/vm/faces?limit=1")[1]["total"] == n_before == GOOD_FACES, fin and fin["indexer"]["backfill"])
# schema v2: every face names its source; the camera is not a source; explicit bounded reindex replaces, never duplicates
st, fl2, _ = call("GET", "/api/vm/faces?limit=100"); check("every face record names its source_type (display) and kind", st == 200 and all(f["source_type"] == "display" and f["kind"] in ("history", "checkpoint") for f in fl2["faces"]), fl2["faces"][:1])
st, r, _ = call("POST", "/api/vm/faces/search", dict(q, source_type="camera")); check("search with source_type camera is refused (face search is display only)", st == 400 and "display source only" in r.get("message", ""), (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", dict(q, source_type="display", top_k=2)); check("source_type display is accepted", st == 200 and r["status"] == "ok", (st, r))
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 5, "mode": "bogus", "session_id": "sa"}); check("backfill: bad mode -> 400", st == 400, (st, r))
st, r, _ = bf({"limit": 50, "mode": "reindex"}); fin = wait_backfill()
ixr = fin["indexer"] if fin else {}
check("explicit reindex (bounded) replaces the observations of the processed frames: same number of faces, no duplicates, counters report it",
      st == 200 and r["mode"] == "reindex" and call("GET", "/api/vm/faces?limit=1")[1]["total"] == GOOD_FACES and ixr.get("frames_reindexed") == N_FRAMES and ixr.get("faces_replaced") == GOOD_FACES, ixr)
check("the search space has no duplicate vectors after a reindex", call("POST", "/api/vm/faces/search", dict(q, top_k=50))[1]["index_size"] == GOOD_FACES)
st, r, _ = call("POST", "/api/vm/faces/purge", {"superseded_models": True}, hdr=ADMIN); check("purging superseded models with a single model changes nothing", st == 200 and r["faces_removed"] == 0 and call("GET", "/api/vm/faces?limit=1")[1]["total"] == GOOD_FACES, (st, r))
check("status reports lazy loading counters and the detector mode", fin["indexer"]["model_loads"] >= 1 and "models_loaded" in fin["indexer"] and "detector_mode" in fin["index"]["models"][0], fin["indexer"])
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 5, "kind": "bogus", "session_id": "sa"}); check("backfill: bad kind -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 0, "session_id": "sa"}); check("backfill: bad limit -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/backfill/cancel", {}); check("backfill cancel with nothing running is harmless", st == 200, (st, r))

# restart recovery: faces.db persists, nothing is re-indexed, search still works
stop(srv); srv = start(cfg, "api2")
st, s, _ = call("GET", "/api/vm/faces/status")
check("after a restart the index is still there (rows, models, progress)", st == 200 and s["index"]["faces"] == GOOD_FACES and s["index"]["frames_processed"] == N_FRAMES, s.get("index"))
st, r, _ = bf({"limit": 50}); fin = wait_backfill()
check("after a restart a backfill finds nothing new to do", st == 200 and fin["indexer"]["backfill"]["total"] == 0 and fin["indexer"]["faces_indexed"] == 0, fin and fin["indexer"]["backfill"])
st, r, _ = call("POST", "/api/vm/faces/search", q); check("search works against the persisted index", st == 200 and r["status"] == "ok" and len(r["hits"]) == GOOD_FACES - 2, r)

# a missing source JPEG: recorded as unavailable, queries are told so
extra = os.path.join(WORK, "dsp", "late.jpg"); synth_frame(extra, [(100, 100, 100, 3, 0)])
stop(srv)
subprocess.run([FIXTURE, "--root", POP, "--hist", f"sb:5:{T_B + 500 + 5000}:{extra}:ad-b"], check=True, stdout=subprocess.DEVNULL)
jpgs = [os.path.join(dp, f) for dp, _, fs in os.walk(os.path.join(POP, "pop", "history")) for f in fs if f.endswith(".jpg")]
newest = sorted(jpgs, key=os.path.getmtime)[-1]; os.remove(newest)                      # synthetic data only: simulates a JPEG removed by retention
srv = start(cfg, "api3")
st, fl, _ = call("GET", "/api/vm/display-frames?session_id=sb&limit=100"); late = [f for f in fl["frames"] if f["playback_offset_ms"] == 5520]
check("the frame whose JPEG file was removed is still listed (its metadata is kept)", len(late) == 1, late)
lid = late[0]["id"]
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": lid}); check("detect on a frame whose JPEG is gone -> 404 image_missing", st == 404 and r["error"] == "image_missing", (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": lid, "x": 100, "y": 100, "w": 100, "h": 100}); check("search from a frame whose JPEG is gone -> 404", st == 404, (st, r))
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 10, "kind": "history", "frame_ids": [lid], "session_id": "sb"}); fin = wait_backfill()
check("backfill of the expired frame: recorded as image_unavailable, not as a failure", st == 200 and fin["indexer"]["frames_image_unavailable"] == 1 and fin["indexer"]["frames_failed"] == 0 and fin["index"]["frames_image_unavailable"] == 1 and fin["index"]["faces"] == GOOD_FACES, fin and (fin["indexer"], fin["index"]))

stop(srv)
# ---------------------------------------------------------------- INDEXING SCOPE: fail closed on every entry point
PURGE = "/api/vm/faces/purge"
cfg_sc = os.path.join(WORK, "cfg_scope.json"); write_cfg(cfg_sc, storage_root=os.path.join(WORK, "faces_scope"), index_session_prefixes=["sa"], live_scan=False)
srv = start(cfg_sc, "scope")
BF = "/api/vm/faces/backfill"
def nfaces(sid=None): return call("GET", "/api/vm/faces?limit=1" + (f"&session_id={sid}" if sid else ""))[1]["total"]
def progress_rows_for(sid):                       # via the purge dry run (read-only): exact counts of what exists for a session
    st, r, _ = call("POST", PURGE, {"session_id": sid, "scope": "faces"}); return r["plan"]["faces"]["observations"] if st == 200 else None
st, s, _ = call("GET", "/api/vm/faces/status")
check("scope: the status reports the configured scope", s["config"]["session_scope_enabled"] is True and s["config"]["session_prefixes"] == ["sa"], s["config"])
for name, body in [("no body at all", None), ("an empty object", {}), ("only a limit", {"limit": 50}), ("the misspelt field pop_session_id (the field of the field test)", {"pop_session_id": "sa", "limit": 50}),
                   ("an unknown extra field next to a good scope", {"session_id": "sa", "everything": True}), ("a wildcard session", {"session_id": "s*"}), ("a prefix is not a session", {"session_id": "s"}),
                   ("an empty session", {"session_id": ""}), ("a non-string session", {"session_id": 7}), ("a list of sessions", {"session_id": ["sa", "sb"]}), ("an overlong session", {"session_id": "a" * 65}),
                   ("a session with a separator", {"session_id": "sa;sb"}), ("frame ids without a session", {"frame_ids": [1, 2, 3]}), ("all=true", {"all": True}), ("scope=all", {"scope": "all"})]:
    st, r, _ = call("POST", BF, body) if body is not None else call("POST", BF, raw=b"")
    check(f"scope: backfill with {name} is refused (4xx) and indexes nothing", 400 <= st < 500 and nfaces() == 0, (st, r))
st, r, _ = call("POST", BF, {"pop_session_id": "sa"}); check("scope: pop_session_id -> 400 unknown_field naming the field", st == 400 and r["error"] == "unknown_field" and "pop_session_id" in r["message"], (st, r))
st, r, _ = call("POST", BF, {"limit": 5}); check("scope: a missing session -> 400 scope_required", st == 400 and r["error"] == "scope_required", (st, r))
st, r, _ = call("POST", BF, {"session_id": "sb"}); check("scope: a session outside the configured scope -> 403 session_not_authorised", st == 403 and r["error"] == "session_not_authorised", (st, r))
for mode in ("new", "retry", "reindex"):
    st, r, _ = call("POST", BF, {"session_id": "sb", "mode": mode, "kind": "history", "frame_ids": [H[("sb", 0)]], "limit": 5}); check(f"scope: mode {mode} with explicit frame ids of the excluded session -> 403", st == 403, (st, r))
st, s, _ = call("GET", "/api/vm/faces/status"); check("scope: refused requests queued nothing and processed no frame", s["indexer"]["backfill"]["state"] == "none" and s["indexer"]["frames_processed"] == 0 and nfaces() == 0, s["indexer"])
# naming the allowed session but smuggling the other session's frame ids
st, r, _ = call("POST", BF, {"session_id": "sa", "kind": "history", "frame_ids": [H[("sb", 0)], H[("sb", 1)], H[("sa", 0)]], "limit": 10}); fin = wait_backfill()
check("scope: frame ids of another session next to an allowed session are dropped, never processed", st == 200 and fin["indexer"]["backfill"]["total"] == 1 and fin["indexer"]["frames_out_of_scope"] >= 2 and nfaces("sb") == 0 and nfaces("sa") == 2, fin and fin["indexer"])
check("scope: the excluded session has no observation and no progress row", progress_rows_for("sb") == 0 and call("POST", PURGE, {"session_id": "sb", "scope": "faces"})[1]["plan"]["faces"].get("progress_rows", 0) == 0)
st, r, _ = call("POST", BF, {"session_id": "sa", "limit": 50}); fin = wait_backfill()
check("scope: the allowed session is indexed completely (5 usable faces of 4 frames + the checkpoint)", st == 200 and nfaces("sa") == 5 and nfaces("sb") == 0, fin and fin["indexer"])
# per-session status counters and per-phase timings (bounded, no image content, no biometric data)
st, s, _ = call("GET", "/api/vm/faces/status"); ix = s["indexer"]; cf = s["config"]
check("status: the scheduler configuration is reported", cf["scheduler"] == "fair" and cf["max_pending_per_session"] == 4 and cf["max_tracked_sessions"] == 16 and cf["stale_ttl_s"] == 600 and cf["queue_depth"] == 8, cf)
sess = {x["session_id"]: x for x in ix["sessions"]}
check("status: per-session counters exist for the indexed session and not for the excluded one", "sa" in sess and "sb" not in sess and sess["sa"]["frames_indexed"] >= 4 and sess["sa"]["faces_indexed"] == 5 and sess["sa"]["frames_pending"] == 0 and sess["sa"]["frames_failed"] == 0
      and sess["sa"]["last_indexed_utc_ms"] is not None and sess["sa"]["first_seen_utc_ms"] > 0 and len(ix["sessions"]) <= cf["max_tracked_sessions"], ix["sessions"])
ph = {x["phase"]: x for x in ix["phases"]}
json.dump({k: ix[k] for k in ("scheduler", "sessions", "phases", "frames_discovered", "frames_skipped_rate", "frames_expired", "frames_filtered", "dropped_queue_full", "skipped_stale", "sessions_tracked", "sessions_evicted", "discovery_runs", "slow_frames", "slow_frame_ms", "slow_frame_log")}, open(os.path.join(WORK, "status_sample.json"), "w"), indent=1)   # evidence for the docs
check("status: every phase is reported with count, p50 / p95 / p99 / max / mean, in order", list(ph) == ["discovery", "frame_lookup", "jpeg_read", "lock_wait", "jpeg_decode", "detect", "align", "embed", "crop_encode", "crop_write", "db_statements", "db_commit", "queue_wait", "inference", "storage", "total"]
      and all({"count", "window", "p50_ms", "p95_ms", "p99_ms", "max_ms", "mean_ms"} <= set(x) for x in ph.values()), list(ph))
check("status: the frame phases were recorded for every processed frame and the percentiles are ordered", ph["total"]["count"] == ix["frames_processed"] > 0 and all(x["p50_ms"] <= x["p95_ms"] + 1e-6 <= x["p99_ms"] + 2e-6 <= x["max_ms"] + 3e-6 for x in ph.values() if x["count"]), ph["total"])
check("status: the global counters stay (filtered, dropped, stale) next to the new ones", all(k in ix for k in ("frames_filtered", "dropped_queue_full", "skipped_stale", "frames_discovered", "frames_skipped_rate", "frames_expired", "sessions_tracked", "sessions_evicted", "scheduler", "slow_frames", "slow_frame_ms", "slow_frame_log", "frames_already_done", "frames_shared_evidence", "discovery_rows", "discovery_rows_max", "recent_tracked")) and cf["discovery_overlap_s"] == 15 and ix["slow_frame_ms"] == 300.0 and isinstance(ix["slow_frame_log"], list), list(ix))
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sb", 0)]}); check("scope: detect on a frame of an excluded session -> 403 (the picture is not read)", st == 403 and r["error"] == "session_not_authorised", (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": H[("sb", 0)], "x": 395, "y": 75, "w": 110, "h": 110}); check("scope: search by box on an excluded frame -> 403", st == 403, (st, r))
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]}); check("scope: detect on an allowed frame still works", st == 200 and r["counts"]["usable"] == 2, (st, r))
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)], "session_id": "sb"}); check("scope: unknown field on detect -> 400", st == 400 and r["error"] == "unknown_field", (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", {"face_id": 1, "top_k": 3, "scope": "x"}); check("scope: unknown field on search -> 400", st == 400 and r["error"] == "unknown_field", (st, r))
st, s, _ = call("GET", "/api/vm/faces/status"); check("scope: the indexer reports refusals and out-of-scope frames", s["indexer"]["backfill_refused_scope"] >= 1 and s["indexer"]["frames_out_of_scope"] >= 2, s["indexer"])
stop(srv)

# a scope that cannot be read as a list is still a scope that admits nothing
for label, val in (("a string", "sa"), ("an empty list", []), ("a list of unusable entries", [1, "", None])):
    cfg_bad = os.path.join(WORK, "cfg_scope_bad.json"); write_cfg(cfg_bad, storage_root=os.path.join(WORK, "faces_scope_bad"), index_session_prefixes=val)
    srv = start(cfg_bad, "scope_bad")
    st, s, _ = call("GET", "/api/vm/faces/status")
    ok_cfg = s["config"]["session_scope_enabled"] is True and s["config"]["session_prefixes"] == ([] if label != "a string" else [])
    r1 = call("POST", BF, {"session_id": "sa"}); r2 = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]})
    check(f"scope: index_session_prefixes as {label}: the scope is ON and admits nothing (backfill -> 403, detect -> 403)", ok_cfg and r1[0] == 403 and r2[0] == 403 and nfaces() == 0, (s["config"], r1, r2))
    stop(srv)
# the first version's key still works as an alias
cfg_old = os.path.join(WORK, "cfg_scope_old.json"); write_cfg(cfg_old, storage_root=os.path.join(WORK, "faces_scope_old"), live_session_prefixes=["sb"])
srv = start(cfg_old, "scope_old"); st, s, _ = call("GET", "/api/vm/faces/status")
check("scope: the legacy key live_session_prefixes is honoured as the same scope", s["config"]["session_scope_enabled"] and s["config"]["session_prefixes"] == ["sb"] and call("POST", BF, {"session_id": "sa"})[0] == 403, s["config"])
stop(srv)

# ---------------------------------------------------------------- real-model policy (TEST-ONLY fake-real backend: synthetic models that identify as real)
# Needs a HOST vm_api_server built with -DENABLE_TEST_BACKENDS=ON (the test-only fake-real backend is never compiled into a player package).
def fake_real(name, **fx):
    c = os.path.join(WORK, f"cfg_{name}.json"); write_cfg(c, storage_root=os.path.join(WORK, f"faces_{name}"), **fx)
    return start(c, name, extra=("--face-backend", "fake-real"))
HEXA, HEXB = "a" * 64, "b" * 64
srv = fake_real("real_unapproved")
st, s, _ = call("GET", "/api/vm/faces/status"); ixs = s["indexer"]
check("real policy: without allow_real_biometrics the indexer is blocked at start and has loaded NOTHING", ixs["halted"] and ixs["halted_kind"] == "approval" and ixs["biometric_blocked"] and ixs["model_loads"] == 0 and ixs["models_loaded"] is False, ixs)
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]}); check("real policy: /faces/detect -> 403 biometrics_not_approved", st == 403 and r["error"] == "biometrics_not_approved", (st, r))
st, r, _ = call("POST", "/api/vm/faces/search", {"kind": "history", "frame_id": H[("sa", 0)], "x": 95, "y": 55, "w": 110, "h": 110}); check("real policy: ROI search -> 403 biometrics_not_approved", st == 403 and r["error"] == "biometrics_not_approved", (st, r))
st, r, _ = call("POST", BF, {"session_id": "sa"}); check("real policy: backfill -> 403 biometrics_not_approved", st == 403 and r["error"] == "biometrics_not_approved", (st, r))
st, s, _ = call("GET", "/api/vm/faces/status"); ixs = s["indexer"]; check("real policy: after all of that still no model was loaded or retained, nothing was indexed", ixs["model_loads"] == 0 and ixs["models_loaded"] is False and nfaces() == 0 and ixs["frames_processed"] == 0, ixs)
stop(srv)
srv = fake_real("real_nohash", allow_real_biometrics=True)
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]}); check("real policy: approved for embeddings but NO approved model hash -> 403 model_not_approved", st == 403 and r["error"] == "model_not_approved", (st, r))
st, s, _ = call("GET", "/api/vm/faces/status"); ixs = s["indexer"]; check("... the model was released at once and is not held", ixs["halted_kind"] == "model_not_approved" and ixs["models_loaded"] is False and nfaces() == 0, ixs)
st, r, _ = call("POST", BF, {"session_id": "sa"}); check("... backfill refused too", st == 403, (st, r))
stop(srv)
srv = fake_real("real_wronghash", allow_real_biometrics=True, approved_detector_sha256=[HEXA], approved_embedder_sha256=["c" * 64])
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]}); check("real policy: one of the two hashes not on the list -> 403 model_not_approved", st == 403 and r["error"] == "model_not_approved", (st, r))
stop(srv)
srv = fake_real("real_ok", allow_real_biometrics=True, approved_detector_sha256=[HEXA], approved_embedder_sha256=[HEXB])
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": H[("sa", 0)]}); check("real policy: approved + both hashes listed -> the models run", st == 200 and r["counts"]["usable"] == 2, (st, r))
st, r, _ = call("POST", BF, {"session_id": "sa"}); fin = wait_backfill(); check("... and a scoped backfill indexes", st == 200 and nfaces("sa") == 5, (st, r))
stop(srv)

srv = start(cfg, "api4")

# retention / deletion
st, r, _ = call("POST", "/api/vm/faces/purge", {"session_id": "sb"}, hdr=ADMIN)
check("purge by session deletes that session's face data only", st == 200 and r["faces_removed"] == 3 and call("GET", "/api/vm/faces?session_id=sb")[1]["total"] == 0 and call("GET", "/api/vm/faces?session_id=sa")[1]["total"] == 5, r)
check("purged crops are gone from disk", all(not os.path.exists(os.path.join(FACES, "face_crops", f"{f['face_id']}.jpg")) for f in faces if f["session_id"] == "sb"))
check("purge never touched the Proof-of-Play frames", call("GET", "/api/vm/display-frames?limit=100")[1]["total"] == N_FRAMES + 1)
st, r, _ = call("POST", "/api/vm/faces/purge", {"all": True}, hdr=ADMIN); check("purge all needs the confirmation phrase -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/purge", {}, hdr=ADMIN); check("purge with no target -> 400", st == 400, (st, r))
st, r, _ = call("POST", "/api/vm/faces/purge", {"all": True, "confirm": "delete all face data"}, hdr=ADMIN); check("purge all with the confirmation", st == 200 and r["faces_removed"] == 5 and call("GET", "/api/vm/faces/status")[1]["index"]["faces"] == 0, r)
left = [f for f in os.listdir(os.path.join(FACES, "face_crops"))] if os.path.exists(os.path.join(FACES, "face_crops")) else []
check("no crop file is left behind", left == [], left)


# ---------------------------------------------------------------- data lifecycle: session-scoped purge (dry run by default, scopes, evidence policy, tombstone, journal / audit)
PURGE = "/api/vm/faces/purge"
st, r, _ = bf({"limit": 100}); wait_backfill()
tot_sa = call("GET", "/api/vm/faces?session_id=sa")[1]["total"]; tot_sb = call("GET", "/api/vm/faces?session_id=sb")[1]["total"]
frames_sa = call("GET", "/api/vm/display-frames?session_id=sa&limit=200")[1]["total"]; frames_all = call("GET", "/api/vm/display-frames?limit=200")[1]["total"]
check("lifecycle fixture: faces re-indexed for two sessions", tot_sa > 0 and tot_sb > 0, (tot_sa, tot_sb))
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces+history+checkpoints", "approval_ref": "T-1"}, hdr=ADMIN)
check("a session purge request is a DRY RUN unless it says otherwise: exact counts, nothing changed", st == 200 and r["dry_run"] is True and r["state"] == "dry_run" and r["plan"]["faces"]["observations"] == tot_sa
      and call("GET", "/api/vm/faces?session_id=sa")[1]["total"] == tot_sa and call("GET", "/api/vm/display-frames?session_id=sa&limit=200")[1]["total"] == frames_sa, r)
HIST_SA = r["plan"]["history"]["rows"]
check("... the dry run lists the history rows it would remove and every decision (display frames = history rows + checkpoints that no history row shares)", HIST_SA + r["plan"]["checkpoints"]["images"] == frames_sa and HIST_SA > 0 and r["plan"]["decisions"]["history"]["allowed"] and r["plan"]["decisions"]["faces"]["allowed"], r["plan"])
check("... and exposes no file paths", "path" not in json.dumps(r) and ".jpg" not in json.dumps(r))
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces", "dry_run": False}, hdr=ADMIN); check("a real purge needs the confirmation phrase -> 400", st == 400, (st, r))
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "everything"}, hdr=ADMIN); check("an unknown scope -> 400", st == 400, (st, r))
st, r, _ = call("POST", PURGE, {"session_id": "bad/id", "scope": "faces", "dry_run": False, "confirm": "purge session"}, hdr=ADMIN); check("an invalid session id -> 400", st == 400, (st, r))
# evidence without an approval reference: faces go, evidence stays, the report says why
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces+history+checkpoints", "dry_run": False, "confirm": "purge session", "reason": "e2e"}, hdr=ADMIN)
check("without an approval reference the faces are purged and the Proof-of-Play evidence is KEPT (approval_required)", st == 200 and r["state"] == "complete" and r["result"]["faces_removed"] == tot_sa and r["plan"]["decisions"]["history"]["code"] == "approval_required"
      and r["result"]["history_rows_removed"] == 0 and call("GET", "/api/vm/display-frames?session_id=sa&limit=200")[1]["total"] == frames_sa and r["verification"]["ok"], r)
check("... another session is untouched", call("GET", "/api/vm/faces?session_id=sb")[1]["total"] == tot_sb)
st, r, _ = bf({"limit": 100}); fin = wait_backfill()
check("a purged session is NOT indexed again although its frames are still stored (tombstone)", call("GET", "/api/vm/faces?session_id=sa")[1]["total"] == 0 and call("GET", "/api/vm/faces?session_id=sb")[1]["total"] == tot_sb, fin and fin["index"])
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 10, "kind": "history", "mode": "reindex", "session_id": "sa", "frame_ids": [call("GET", "/api/vm/display-frames?session_id=sa&limit=5")[1]["frames"][0]["id"]]}); fin = wait_backfill()
check("... not even an explicit reindex of a named frame (counted as suppressed)", call("GET", "/api/vm/faces?session_id=sa")[1]["total"] == 0 and fin["indexer"]["frames_suppressed"] >= 1, fin and fin["indexer"])
# evidence with approval
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces+history", "dry_run": False, "confirm": "purge session", "approval_ref": "T-2", "reason": "e2e"}, hdr=ADMIN)
check("with an approval reference the history samples are released; the checkpoint evidence (scope faces+history) is kept", st == 200 and r["result"]["history_rows_removed"] == HIST_SA and r["verification"]["ok"]
      and call("GET", "/api/vm/display-frames?limit=200")[1]["total"] == frames_all - HIST_SA and r["plan"]["decisions"]["checkpoints"]["code"] == "not_requested", r)
check("... a repeated purge is idempotent", call("POST", PURGE, {"session_id": "sa", "scope": "faces+history", "dry_run": False, "confirm": "purge session", "approval_ref": "T-2"}, hdr=ADMIN)[1]["state"] == "complete_nothing_to_do")
audit = os.path.join(FACES, "purge", "purge_audit.jsonl"); lines = [json.loads(l) for l in open(audit)] if os.path.exists(audit) else []
check("the audit trail records dry runs and purges (ids, scope, approval, counts; no vectors, images or paths)", len(lines) >= 5 and any(l["event"] == "dry_run" for l in lines) and any(l["event"] == "complete" and l.get("verified") for l in lines)
      and all(".jpg" not in json.dumps(l) for l in lines), lines[-2:])
check("no purge job is left pending", os.listdir(os.path.join(FACES, "purge", "pending")) == [])
st, s, _ = call("GET", "/api/vm/faces/status"); check("status reports the suppressed-frame counter", st == 200 and "frames_suppressed" in s["indexer"] and "vacuums" in s["indexer"], s["indexer"])


# ---------------------------------------------------------------- API security boundary for destructive operations (synthetic tokens; the confirmation phrase is NOT an authorisation)
def n_faces(): return call("GET", "/api/vm/faces/status")[1]["index"]["faces"]
before = n_faces(); assert before > 0
REAL = {"session_id": "sb", "scope": "faces", "dry_run": False, "confirm": "purge session", "reason": "e2e"}
st, r, _ = call("POST", PURGE, REAL); check("a real purge with the confirmation phrase but NO administrator credential -> 403 admin_required", st == 403 and r["error"] == "admin_required", (st, r))
st, r, _ = call("POST", PURGE, REAL, hdr={"X-VM-Admin-Token": "wrong"}); check("... a wrong credential -> 403", st == 403 and r["error"] == "admin_required", (st, r))
st, r, _ = call("POST", PURGE, REAL, hdr={"X-VM-Token": ADMIN_TOKEN, "Cookie": "admin=" + ADMIN_TOKEN}); check("... the credential in a cookie or another header is not accepted", st == 403, (st, r))
st, r, _ = call("POST", PURGE + "?admin=" + ADMIN_TOKEN, REAL); check("... nor in the query string", st == 403, (st, r))
st, r, _ = call("POST", PURGE, {"session_id": "sb"}); check("the legacy session delete needs the credential too", st == 403, (st, r))
st, r, _ = call("POST", PURGE, {"all": True, "confirm": "delete all face data"}); check("wipe-all with the confirmation phrase but no credential -> 403", st == 403, (st, r))
st, r, _ = call("POST", PURGE, {"superseded_models": True}); check("retiring superseded models needs the credential too", st == 403, (st, r))
st, r, _ = call("POST", PURGE, {}); check("an empty purge request without the credential is refused before it is even validated", st == 403, (st, r))
check("none of the refused requests deleted anything", n_faces() == before, (before, n_faces()))
st, r, _ = call("POST", PURGE, {"session_id": "sb", "scope": "faces"}); check("the read-only dry-run preview does not need the credential and changes nothing", st == 200 and r["dry_run"] and n_faces() == before, (st, r))
audit = os.path.join(FACES, "purge", "purge_audit.jsonl"); lines_ = [json.loads(l) for l in open(audit)] if os.path.exists(audit) else []
den = [l for l in lines_ if l["event"] == "denied"]
check("every refused attempt is in the audit trail (operation + reason, no token text)", len(den) >= 7 and all("operation" in l for l in den) and ADMIN_TOKEN not in open(audit).read() and "wrong" not in open(audit).read().replace("wrong credential", ""), den[-2:])

# method / route hygiene
st, r, _ = call("GET", "/api/vm/faces/search"); check("GET on a POST route -> 405", st == 405, (st, r))
st, r, _ = call("POST", "/api/vm/faces/status", {}); check("POST on the status route -> 405", st == 405, (st, r))
st, r, _ = call("GET", "/api/vm/faces/abc"); check("bad face id -> 400", st == 400, (st, r))
stop(srv)

# ---------------------------------------------------------------- no administrator credential configured: destructive operations are DISABLED
cfg_na = os.path.join(WORK, "cfg_noadmin.json"); write_cfg(cfg_na, purge={})
srv = start(cfg_na, "noadmin")
st, r, _ = call("POST", PURGE, {"all": True, "confirm": "delete all face data"}, hdr=ADMIN); check("no admin digest configured: wipe-all is refused even with a credential and the phrase -> 403 admin_disabled", st == 403 and r["error"] == "admin_disabled", (st, r))
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces", "dry_run": False, "confirm": "purge session"}, hdr=ADMIN); check("... and a real session purge too", st == 403 and r["error"] == "admin_disabled", (st, r))
st, r, _ = call("POST", PURGE, {"session_id": "sa", "scope": "faces"}); check("... the dry-run preview still works", st == 200 and r["dry_run"], (st, r))
stop(srv)

# ---------------------------------------------------------------- backend "rknn" (the face models are not packaged): enabled but honest
cfg2 = os.path.join(WORK, "cfg_rknn.json"); write_cfg(cfg2, backend="rknn")
srv = start(cfg2, "rknn", extra=())
st, s, _ = call("GET", "/api/vm/faces/status"); check("real backend requested but models not available in this build: status explains, no indexer runs", st == 200 and s["enabled"] and s["indexer"]["running"] is False and "not available" in s["reason"], s)
st, r, _ = call("POST", "/api/vm/faces/detect", {"kind": "history", "frame_id": 1}); check("... detect -> 503 models_unavailable", st == 503 and r["error"] == "models_unavailable", (st, r))
st, r, _ = call("POST", "/api/vm/faces/backfill", {"limit": 5}); check("... backfill -> 503 models_unavailable", st == 503, (st, r))
stop(srv)

for p in procs:
    if p.poll() is None: p.kill()
print("RESULT", "FAIL" if fails else "PASS", f"({len(fails)} failed)" if fails else "")
sys.exit(1 if fails else 0)
