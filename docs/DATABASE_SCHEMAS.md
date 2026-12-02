# Database schemas (Argus Visual Memory, Proof of Play, Object Search)

Schemas as of the frozen demo build (`argus-ext-1794251841.zip`). All databases live on the SD card under `/storage/sd/`
and point to their JPEG files by relative path; JPEGs are not stored inside the databases.

| Database | Path on the player | `user_version` | Holds |
|---|---|---|---|
| `visual_memory.db` | `visual-memory/visual_memory.db` | 2 | camera frames: metadata + embeddings |
| `pop.db` (live) | `pop-grpc-demo/pop.db` | 2 | Proof of Play: sessions, verdicts, display evidence, display history, ad reference frames + embeddings |
| `objects.db` | `visual-memory/objects.db` | 3 | indexed objects (camera and display): boxes, classes, crop embeddings |
| `pop.db` (old) | `visual-memory/pop.db` | 1 | earlier PoP database, preserved unchanged, not used by the demo |

Embedding model (all three): `mobilenet_v2_embedder` / `tv-imagenet1k-v1`, preprocessing `pp1`, 1280 x float32 (5,120 bytes), cosine.
Object detector (automatic indexing only): YOLOX-S, not stored in any database except as `detector` / `detector_version` text.

`PK` primary key, `FK` foreign key, `1──<` one-to-many.

## 1. `visual_memory.db` (camera frames)

Source of truth: `libs/visual-memory/src/sqlite_store.cpp`, `vector_store.cpp`.

```
┌─────────────────────────┐        ┌────────────────────────────┐
│ frames                  │ 1────< │ frame_embeddings           │
├─────────────────────────┤        ├────────────────────────────┤
│ id                 PK   │        │ frame_id   PK, FK→frames   │
│ source_id               │        │ model_id   PK, FK→models   │
│ source_type, device_id  │        │ status, created_utc_ms     │
│ capture_utc_ms          │        │ error                      │
│ pts_ns, source_sequence │        └─────────────┬──────────────┘
│ stored_width/height     │                      │ >────1
│ pixel_format            │        ┌─────────────▼──────────────┐
│ relative_jpeg_path UNIQ │        │ embedding_models           │
│ jpeg_size_bytes, sha256 │        ├────────────────────────────┤
│ created_utc_ms          │        │ model_id PK                │
│ image_available         │        │ model_name, model_version  │
└─────────────────────────┘        │ model_sha256, preprocessing│
                                   │ dimension, dtype, metric   │
┌─────────────────────────┐        │ backend, created_utc_ms    │
│ embedding_sources       │        └─────────────┬──────────────┘
│ ix PK, source_id UNIQUE │                      │ 1────< (one table per model)
└─────────────────────────┘        ┌─────────────▼──────────────┐
                                   │ vec_emb_<id> / blob_emb_<id>│
                                   │ frame_id → frames, vector   │
                                   │ (1280 x float32, ~5 KB)     │
                                   └────────────────────────────┘
```

Indexes: `idx_frames_time`, `idx_frames_source_time`, `idx_frame_embeddings_model`.
`image_available` was added in schema v2 (migration is additive). Per-model vector tables are created when a model registers.

## 2. `pop.db` (Proof of Play, display frames)

Source of truth: `libs/visual-memory/src/pop_store.cpp`. Schema 2 added `display_history_frames` and the
`capture_method` / `provenance` / `uncertainty_ms` columns of `display_capture_evidence`.

```
┌──────────────────┐ 1──< ┌────────────────────────┐
│ media_assets     │      │ media_reference_frames │ >──1 ┌────────────┐
│ media_id    PK   │      │ ref_id PK              │      │ pop_models │
│ display_name,kind│      │ media_id FK (CASCADE)  │      │ model_id PK│
│ uri, sha256,...  │      │ offset_ms, phash, path │      │ name,ver,  │
└──────────────────┘      │ model_id FK            │      │ sha256,... │
                          │ embedding BLOB         │      └─────▲──────┘
                          └────────────────────────┘            │ model_id
                                                                │ (in evidence + history)
┌──────────────────────┐ 1──< ┌──────────────────────────┐ ────┘
│ playback_sessions    │      │ display_capture_evidence │
│ session_id      PK   │      │ evidence_id PK           │
│ expected_media_id    │      │ session_id, idx  UNIQUE  │
│ played_media_id      │      │ offsets, status, path    │
│ state, end_reason    │      │ phash, sha256, w/h/bytes │
│ start/end_utc_ms     │      │ embedding BLOB, embedded │
│ actual_play_ms,slot  │      │ image_available          │
│ captures_requested   │      │ capture_method,          │
└───┬──────────┬───────┘      │ provenance, uncertainty  │
    │ 1──<     │ 1──1         └────────────▲─────────────┘
    │          │                           │ evidence_id (nullable link:
┌───▼───────────┐ ┌────────────────────┐   │  a history instant that is also
│ playback_     │ │ playback_          │ ┌─┴────────────────────────────┐
│ events        │ │ verifications      │ │ display_history_frames       │
│ event_id PK   │ │ verification_id PK │ │ frame_id PK                  │
│ session_id    │ │ session_id UNIQUE  │ │ session_id, sec_idx UNIQUE   │
│ type, mono_ms │ │ status, reason     │ │ evidence_id (NULL = own JPEG)│
│ utc_ms        │ │ frames_total/ok/   │ │ utc_ms, offsets, path, sha256│
│ detail_json   │ │ matched/mismatched │ │ embedding BLOB, embedded     │
└───────────────┘ │ mean/min sim, ...  │ │ image_available, status      │
                  └────────────────────┘ └──────────────────────────────┘
```

* `session_id` links the tables logically; it is not a declared foreign key. Declared foreign keys: `media_reference_frames` -> `media_assets` (CASCADE) and `pop_models`.
* A history instant that coincides with a verification checkpoint stores no JPEG of its own: `evidence_id` is set, `image_available = 0`, `path` is empty, and the picture is the checkpoint's.
* Indexes: `ix_pop_ev_session`, `ix_pop_evd_session`, `ix_pop_evd_time`, `ix_pop_hist_evidence` (partial, `evidence_id IS NOT NULL`), `ix_pop_hist_pending`, `ix_pop_hist_time`, `ix_pop_sess_media`, `ix_pop_sess_start`, `ix_pop_sess_time`.
* The schema-1 `visual-memory/pop.db` has the same tables except `display_history_frames`, and `display_capture_evidence` lacks `capture_method`, `provenance` and `uncertainty_ms`.

## 3. `objects.db` (object index, schema v3)

Source of truth: `libs/visual-memory/src/object_index.cpp`. Keys are source-aware: `(source_type, source_kind, id)`.
Camera frame ids, display history ids and checkpoint ids are separate counters that all start at 1, so `frame_id` is meaningful only together with `source_type` and `source_kind`.

```
┌──────────────────────┐ 1──< ┌──────────────────────────────────┐ 1──1 ┌────────────────┐
│ object_models        │      │ object_regions                   │      │ object_vectors │
│ model_id PK          │      │ region_id PK AUTOINCREMENT       │      │ region_id PK/FK│
│ name,version,sha256, │      │ source_type, source_kind         │      │ (ON DELETE     │
│ preprocessing, dim,  │      │ frame_id (logical link to the    │      │  CASCADE)      │
│ dtype, metric        │      │   frame in the source database)  │      │ embedding BLOB │
└──────────────────────┘      │ bbox x/y/w/h, image w/h          │      └────────────────┘
                              │ class_id, class_name, confidence │
┌──────────────────────┐      │ detector, detector_version       │
│ object_meta          │      │ index_origin (manual / auto)     │
│ key PK, value        │      │ crop_path, crop w/h/bytes        │
└──────────────────────┘      │ pop_session_id, expected/reported│
                              │   _media_id, playback_offset_ms, │
┌──────────────────────────┐  │   time_uncertainty_ms            │
│ object_frame_progress    │  │ model_id FK → object_models      │
│ PK (source_type,         │  │ UNIQUE(source_type, source_kind, │
│  source_kind, frame_id,  │  │  frame_id, bbox x/y/w/h, model)  │
│  detector, version)      │  └──────────────────────────────────┘
│ status, objects_found,   │
│ objects_indexed,         │  Backfill / retry bookkeeping: one row per
│ threshold, error         │  frame processed by a detector.
└──────────────────────────┘
```

* `frame_id` has no foreign key because the frame lives in another database (`visual_memory.db` or `pop.db`); it is checked at index time.
* Indexes: `ix_obj_frame`, `ix_obj_label`, `ix_obj_origin`, `ix_obj_session` (partial), `ix_obj_source`, `ix_obj_src`, `ix_obj_time`, `ix_obj_prog_time`.

## 4. `faces.db` (BrightSign display face search, host implementation only; `user_version` 2)

Disabled by default and not part of any installed package. Source of truth: `libs/visual-memory/src/face_index.cpp`. A frame is identified by `(source_type, source_kind, frame_id)`; only `display` is enabled (`camera` is reserved by the schema, never enabled). No names, no person or identity table.

```
┌──────────────────────────────┐ 1──< ┌────────────────────────────────────┐ 1──1 ┌─────────────────┐
│ face_models                  │      │ face_regions                       │      │ face_vectors    │
│ model_id PK                  │      │ face_id PK AUTOINCREMENT           │      │ face_id PK/FK   │
│ detector name/version/sha256 │      │ source_type 'display'|'camera'(reserved)    │ (ON DELETE      │
│ detector_mode (whole320 …)   │      │ source_kind 'history'|'checkpoint'|''       │  CASCADE)       │
│ embedder name/version/sha256 │      │ frame_id  (id within THAT source/kind)      │ embedding BLOB  │
│ aligner, preprocessing       │      │ CHECK(display+history|checkpoint OR camera+'')│ (dimension x 4) │
│ dimension, dtype, metric     │      │ pop_session_id, expected_/reported_media_id │ └─────────────────┘
│ synthetic, created_at        │      │ capture_utc_ms, playback_offset_ms,│
│ UNIQUE(all identity fields)  │      │  time_uncertainty_ms, frame_sha256 │
└──────────────────────────────┘      │ image_width/height, bbox x/y/w/h   │
                                      │ landmarks BLOB(10 x f32), align_params BLOB(6 x f32)
┌──────────────────────────────┐      │ det_score, face_px, sharpness,     │
│ face_frame_progress          │      │  eye_distance, roll_deg, yaw_proxy │
│ PK(source_type, source_kind, │      │ model_id FK → face_models          │
│    frame_id, model_id)       │      │ crop_path, crop_bytes/width/height, crop_removed_at
│ WITHOUT ROWID                │      │ created_at, expires_at             │
│ status ok|image_unavailable| │      │ UNIQUE(source_type, source_kind,   │
│        error                 │      │   frame_id, bbox, model_id)        │
│ faces_found/indexed/rejected │      └────────────────────────────────────┘
│ reject_reasons "reason=n;…"  │
│ error, capture_utc_ms,       │      ┌──────────────────┐
│ pop_session_id, processed_at,│      │ face_meta        │  key/value (live cursor)
│ attempts, first_attempt_at   │      └──────────────────┘
└──────────────────────────────┘
```

Indexes: `ix_face_frame(source_type, source_kind, frame_id)`, `ix_face_time`, `ix_face_session` (partial), `ix_face_expiry` (partial), `ix_face_model`, `ix_face_prog_time`, `ix_face_prog_session` (partial). Crop JPEGs: `<root>/face_crops/<face_id>.jpg`.
v1 -> v2 migration keeps every row and id and a copy `faces.db.pre-v2`. Retention (72 h data, 24 h crops, quotas), explicit reprocessing modes and deletion rules: `docs/FACE_SEARCH.md`.

## How the databases and files relate

```
 visual_memory.db  frames ──relative_jpeg_path──▶ frames/YYYY/MM/DD/HH/<source>/*.jpg
        ▲ frame_id (logical)
        │
 objects.db  object_regions (source_type=camera) ──▶ object_vectors, crop_path (small crop JPEG)
        │
        │ frame_id + source_kind (logical)
        ▼
 pop.db  display_capture_evidence ──path──▶ pop evidence JPEG
         display_history_frames   ──path──▶ pop/history/*.jpg   (or the checkpoint's JPEG via evidence_id)
         media_reference_frames   ──path──▶ reference JPEG
```

## faces.db `face_meta` keys (lifecycle addition, no schema change)
`suppressed_session:<pop_session_id>` = `"<purged_utc_ms>|<expires_utc_ms or 0>|<reason>"`: a purge tombstone; the indexer and `index_frame` skip frames of that session. Written in the same transaction as the session's deletion. No biometric content.
