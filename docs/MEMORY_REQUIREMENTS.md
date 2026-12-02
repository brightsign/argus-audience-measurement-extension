# Memory (RAM) requirements: Visual Memory, Proof of Play, Object Search

Target: XT5 (BrightSignOS 9.1.x), about 2.7-2.9 GiB MemAvailable during the demo. All figures are resident set size (RSS) read from `/proc/<pid>/status`
or `/api/pop/system`. **PSS (which excludes shared pages) was not measured**, nor was peak memory of an individual search. No per-operation breakdown exists; the
figures below are for groups of features, each from the source named in the table.

## 1. Summary

| Feature group | RAM | Kind | Source |
|---|---|---|---|
| Stage 1: sampling frames, JPEG encode, SQLite metadata writes | 69.5 MiB mean / 73.3 MiB peak RSS of the measured process (see note A) | measured (earlier work, not re-run) | `libs/visual-memory/STAGE2_RESULTS.md` section 3 |
| Stage 2: embeddings (MobileNetV2 on NPU), vector store, Visual Search | __+17.1 MiB__ over Stage 1 (86.6 vs 69.5 MiB mean, 90.4 vs 73.3 MiB peak; 3 alternating 10-minute pairs) | measured (earlier work, not re-run) | same |
| `vm_api_server` with Proof of Play, display history and dashboard API | 29.9 MB idle, 30.9 MB during three back-to-back PoP sessions (34 MB in the D1-D5 final run) | measured | `docs/VISUAL_MEMORY_PROOF_OF_PLAY.md`, `docs/ARGUS_D1_D5_FINAL_LIVE_DEMO.md` |
| Automatic object indexing (YOLOX-S detector + MobileNetV2 per crop) and object search | `vm_api_server`: 40.2 MB (indexing off) to 70.4 MB (camera only), 76.1 MB (display only), 74.8 MB (both): __+30.2 / +35.9 / +34.6 MB, mean about +33 MB__ | measured, this work (bright scene, 5 min per mode) | `hw_validation_20261109/perf2/`, `docs/VISUAL_MEMORY_DISPLAY_OBJECTS_HW_RESULTS.md` |
| Object search over stored objects, no detector running | about 29 MB resident after a run with 10,000 stored objects (host test, not XT5) | measured on host | `docs/VISUAL_MEMORY_OBJECT_SEARCH.md` |
| Other processes touched by the PoP/display path | `argus_display_bridge` 7.5 MB, OS frame producer 11 MB, `weston` 71 MB (it was already running) | measured | `docs/ARGUS_D1_D5_FINAL_LIVE_DEMO.md` |

Note A: `STAGE2_RESULTS.md` reports 69.5 MiB as the RSS of the process under test with Stage 1 enabled; it does not state that this is an increment over a
no-Visual-Memory baseline. The design document's 64 MiB figure is a budget (target) for the Stage 1 increment, and its 628 MiB figure is the Argus process RSS at
planning time. Treat 69.5 MiB as "the Stage 1 process size", not as a proven increment, until a Visual-Memory-off baseline is measured the same way.

The groups overlap, so they must not be added together mechanically. A rough upper estimate for Visual Memory, Proof of Play and automatic object indexing running
together is on the order of 100 MB beyond the base Argus pipeline; this is an estimate, not a measurement.

## 2. What the memory is used for

| Component | Drivers | Bounded by |
|---|---|---|
| Frame sampling and JPEG encode | one 640x360 NV12 frame is 0.33 MiB (345,600 bytes); encoder scratch; SQLite page cache | bounded queue (drops frames when full), sampling interval |
| Embedding worker | MobileNetV2 runtime buffers (loaded once, serialised), preprocessing buffers | one worker, one model |
| Vector store | `sqlite-vec` tables read through SQLite, 1280 x float32 = 5,120 bytes per vector (about 5.6 kB per vector in the file) | search reads from the database; the whole history is not held in RAM |
| Proof of Play | evidence and history JPEG decode buffers, verification comparisons | 3 checkpoints per play, one history frame per second |
| Object indexing | YOLOX-S model + input tensors, per-crop MobileNetV2 inference, crop JPEG buffers, per-source frame queues | one `ObjectIndexer` worker, queue depth 8 per source, frames/min limit |
| Object search | exact scan of the object vectors in `objects.db` (BLOB per object), top-k heap | number of indexed objects (about 5.7 KB each in the file) |

RAM does not grow with the number of stored frames: the databases and JPEGs are on the SD card. Storage growth is separate (see `docs/DATABASE_SCHEMAS.md`).

## 2a. Database file sizes on the SD card (disk, not RAM)

Live sizes read from the player's file listing (read-only) on 2026-11-15, on the development XT5. They grow with use; the databases are on the SD card, not in RAM.

| Database | Path | Size | Earlier reference |
|---|---|---|---|
| `visual_memory.db` (camera frame metadata and embeddings) | `/storage/sd/visual-memory/` | 903 MiB (946,429,952 bytes) | not backed up on 2026-11-09 |
| `objects.db` (object index) | `/storage/sd/visual-memory/` | 65 MiB (68,173,824 bytes) | 15.8 MiB (16,539,648 bytes) in the 2026-11-09 frozen copy |
| `pop.db` (Proof of Play, live) | `/storage/sd/pop-grpc-demo/` | 19.9 MiB (20,873,216 bytes) | 18.1 MiB (18,960,384 bytes) in the 2026-11-09 frozen copy |
| `pop.db` (old schema 1, unused) | `/storage/sd/visual-memory/` | 88 KiB (90,112 bytes) | unchanged |

The JPEG files and the `objects.db.pre-v2` / `objects.db.pre-v3` backups are not included. The cause of the `objects.db` growth since 2026-11-09 was not investigated (row counts were not read).
`visual_memory.db` is well below the 4 GB storage quota in the design. Per-vector size is about 5.6 kB in the file; per-object about 5.7 KB in `objects.db`.

## 3. Object indexing measurements in detail (`vm_api_server`)

Bright scene, same advertisement looping in every mode, camera at 29 FPS, no change in Argus FPS or Proof of Play verdicts.

| Mode | RSS | Delta vs indexing off |
|---|---|---|
| Indexing off | 40.2 MB | - |
| Camera only | 70.4 MB | +30.2 MB |
| Display only | 76.1 MB | +35.9 MB |
| Camera and display | 74.8 MB | +34.6 MB |

Most of the increase appears to be the loaded YOLOX-S model and runtime rather than per-source state: the camera-only increase is nearly as large as with both
sources. This is an inference from these four runs; the model and queue memory were not measured separately.

Related measurements (same runs): system CPU 14.6 % to 15.6 %, NPU core 1 up to 5-6 %, SD writes 127 to 188 KB/s, Weston preview about 0.2-0.45 FPS lower with both
sources indexing, queues peak at 8/8 periodically with zero dropped frames.

## 4. Not measured

* PSS, and RSS per thread or per operation.
* Peak RSS during one search or one backfill burst (only mean and sampled values were recorded).
* Stage 1 with Visual Memory fully disabled, measured the same way as note A.
* Behaviour with far more than the demo's roughly 2,700 camera and 400 display indexed objects, on the XT5 (the 10,000-object figure is a host test).
* Long-duration leak slope beyond the 5-10 minute runs.

How to measure these without changing the player: read `/proc/<pid>/status` (`VmRSS`, `VmHWM`) and `/proc/<pid>/smaps_rollup` (PSS) at 1 Hz for `vm_api_server` and the
Argus process while the operation runs (the repository's `scripts/visual_memory/measure_object_indexing.py` already samples RSS read-only through `/api/pop/system`).

## 5. Sources

* `libs/visual-memory/STAGE2_RESULTS.md`: Stage 1 vs Stage 1+2.
* `docs/ARGUS_VISUAL_MEMORY_DESIGN.md` section 7: RAM budgets (64 MiB Stage 1, 256 MiB Stage 2 total, targets).
* `docs/VISUAL_MEMORY_PROOF_OF_PLAY.md`, `docs/ARGUS_D1_D5_FINAL_LIVE_DEMO.md`: PoP process sizes.
* `docs/VISUAL_MEMORY_OBJECT_SEARCH.md`: host object-search memory.
* `/home/sree/bs/sqlite_argus/hw_validation_20261109/perf2/` (outside Git): CSV and JSON of the four-mode run.
