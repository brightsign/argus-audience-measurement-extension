# Search read-connection: store-mutex map, minimal design, regression plan

**NOT IMPLEMENTED. Planning only. Needs separate approval before any code change or deployment.**
Basis: source inspection (no player contact). Builds on `FACE_P2_COLD_CACHE_SEARCH_INVESTIGATION.md`. Labels: **[E]** code evidence, **[I]** inference, **[?]** not established.

## 0. Corrections and key findings (read first)

1. **vm_api_server already uses a separate, read-only SQLite connection** to `visual_memory.db` (`SqliteStore::open_readonly`, `SQLITE_OPEN_READONLY`, `busy_timeout` 3000 ms; `sqlite_store.cpp:160-169`, `reader.h:23`). The camera-store *writer* is in the **Argus process** (own connection, `synchronous=FULL`, `journal_mode=DELETE`, busy_timeout 5000 ms; `sqlite_store.cpp:100-103`). So the proposal is NOT "separate from the writer"; it is "separate from the *other readers in vm_api_server*", which all share ONE connection and ONE mutex (`App::reader`, `vm_api_server.cpp:521,576-590`).
2. **Only the full-frame/upload search scans the camera store vectors** (`handle_search` -> `search_by_jpeg/by_frame_id` -> `search_core` -> `VectorStore::knn`, `search_core.cpp:55`, `vector_store.cpp:268-`; vec0 brute force). **Object Search does NOT scan the camera store**: it brute-forces `objects.db` (`object_regions JOIN object_vectors`, in-memory dot product) on its own `ObjectIndex` connection under `ObjectIndex::mu` (`object_index.cpp:384-415,673-690`). It touches the camera-store mutex only to enrich the top-k hits with frame availability (`CameraObjectSource::get -> reader.get_frame`, `object_frame_source.cpp:31-35`, called from `object_index.cpp:~405`) and for query-by-ROI frame reads.
3. **PoP capture is not in the camera-store path.** PoP runs inside vm_api_server (`PopService`, grpc collector thread, its own `PopStore`/`pop.db`, display frames from the separate `argus_display_bridge` process ring). It never touches `VisualMemoryReader` (no `reader`/`VisualMemory` use in `pop_service.cpp`). So the camera-store mutex cannot, by itself, delay a PoP checkpoint. **But** PoP embeds each evidence frame through `run_`, a single-flight wrapper on the **`App::searching` flag** (`vm_api_server.cpp:2413-2425`; used at `pop_service.cpp:262,359`): it polls up to 200 x 50 ms = **10 s**, then gives up ("NPU busy"; frame retried or checkpoint left incomplete). Any search (cold upload search 10+ s, warm upload 1.2 s, Object Search 0.55 s) therefore competes with PoP for the NPU token. **A separate SQLite connection does not touch this.** This is a credible, code-level reason for PoP slow/failed checkpoints during search load [I], independent of the allocator.

## 1. Mutex / `with_db` map

Connections inside vm_api_server (plus Argus writer for reference):

| # | Connection / mutex | Owner | Users (file:line) |
|---|---|---|---|
| C1 | `App::reader` -> `SqliteStore::m_` (camera store, **read-only**) | request threads | status `rd->summary()` (`vm_api_server.cpp:802-806`, `reader.cpp:~120-170`: 3 `with_db` blocks + `vs->total_vector_bytes()/count()/count_failed()` -> more `with_db`, `vector_store.cpp:362-517`); `handle_frames` `list_frames` (`:878-893`, `reader.cpp:~176-200`); `handle_frame_detail/image/crop` `get_frame` (`reader.cpp:~205`); **`handle_search` knn** (`:946-1060`, holds `m_` for the whole vec0 scan, `sqlite_store.h:96-99`) and its per-result `get_frame` + `summary()`; Object Search hit enrichment (`CameraObjectSource::get`, `list_*`) |
| C2 | `ix_reader` -> its own `SqliteStore::m_` | D4 auto-index worker thread | `CameraObjectSource` via `ix_cam_src` (`:2451-2453`): list/get frames; independent of C1 |
| C3 | `ObjectIndex::mu` (`objects.db`, read-write, `FULLMUTEX`, sync FULL, busy 3000 ms; `object_index.cpp:445-457`) = `App::objects` | request threads | `objects/search` scan (**mu held for entire scan**, `:673-690`, `intr`/`cancel()` is lock-free `:466`); objects list/detail/index/delete; **`/api/vm/status` `oi->summary()` (`:840-849`, `object_index.cpp:771-815`)** |
| C4 | `ix_objects` -> `ObjectIndex::mu` (second `objects.db` connection) | auto-index worker | inserts/progress (`object_index.cpp:915-1070`); a writer on the same file as C3 (cross-connection `SQLITE_BUSY`/lock waits possible) |
| C5 | `PopStore` (`pop.db`) + `PopService::mu_/hist_mu_/hq_mu_/plan_mu_` | pop threads + request threads | `/api/pop/*`, `/api/display/*` (`route_pop` `:1593`, `route_display` `:1753`); never C1/C3 |
| C6 | `FaceIndex::mu` (`faces.db`) | face handlers | `/api/vm/faces/*` only |
| W | Argus writer `SqliteStore::m_` (read-write) | Argus process | frame insert/retention/embedding (`visual_memory.cpp:138`); separate process, no shared mutex with C1 |
| N | `App::searching` (atomic flag, not a mutex) | all searches, Object Search (`NpuGuard`), PoP `run_`, indexer | NPU single-flight + 429 semantics (`:975,1149,2418`) |

**Confirm/refute table (can it block behind a long camera-store knn on C1?)**

| Endpoint | Takes C1? | Takes other lock | Blocked by cold knn? |
|---|---|---|---|
| `/api/vm/status` | **Yes** (`summary()`) | C3 (`oi->summary`), small file reads | **Yes** (C1); also behind a running Object Search scan (C3) [E] |
| `/api/vm/frames` | **Yes** | - | **Yes** |
| `/api/vm/frames/{id}`, image, thumb, crop | Yes | - | Yes |
| `search/image`, `search/frame` | Yes (holds it) | N (429) | it is the holder |
| `objects/search` | Only for hit enrichment / ROI frame read | C3 held for scan; N | Partly: scan itself no; enrichment of top-k hits waits on C1 |
| `/api/pop/*` | **No** | C5; `run_` -> N | Not by C1. Can wait on N (up to 10 s) for embedding paths (evidence add, search_evidence, history embed) |
| `/api/display/status`, `/api/display/*` | **No** | display source mutex only | No (refuted) |

Log agreement: in arm R's cold window `poll`, `frames` and `pop_status` all stalled 9.6-20 s. `poll` and `frames` are explained by C1. **`pop_status` at 9.6 s is NOT explained by C1** (it takes only C5/`PopService::mu_`, `pop_service.cpp:1159`) [E: code]. Either the connection-thread pool was exhausted (kMaxConn=8, `:2598`: stuck handlers hold connections; new ones get 503, not a stall) or the process was starved on SD I/O / CPU [?]. This must be measured, not assumed (see section 4 instrumentation).

## 2. Cross-process locking (SQLITE_BUSY) and what a separate reader changes

* Rollback-journal mode (DELETE) is mandated (durability is frozen). A reader holds a SHARED lock for the whole statement; the Argus writer needs EXCLUSIVE to commit and waits (busy 5000 ms) for all SHARED holders to finish, with PENDING blocking new readers. A knn scan of 10 s on a cold cache therefore makes the writer's `insert.step` fail `SQLITE_BUSY` after 5 s. This matches the evidence: the SQLITE_BUSY at 14:53:05 UTC (R t+238 s) inside the cold-cache window, and the 7th error during an SD-heavy DWS pull [E for timing, I for causation].
* A second reader connection does **not** reduce this; the scan's SHARED lock duration is what matters. Only a shorter scan (warm cache: ~1 s) or a bounded scan reduces writer contention. The first connection's cache warm-up cost is also not shared (SQLite page cache is per connection; the *OS* page cache is shared and is what makes the second search fast).
* vec0: `sqlite3_vec_init` is called per connection (static registration, no runtime extension loading; `sqlite_store.cpp:109,173`), so a new connection must repeat it. The existing `open_readonly` path does this. `PRAGMA query_only` is redundant under `SQLITE_OPEN_READONLY`.
* Memory: each extra connection adds a default page cache (about 2 MB maximum) plus statement/vec0 state; the 363 MB lives in the kernel page cache, not process RSS. With the tuned allocator (arena_max 8, mmap threshold 512 KiB) expect low single-digit MB [I]; verify on host by RSS delta.
* Read-only + a writer in another process using a hot journal: a read-only connection cannot roll back a hot journal and returns BUSY/`SQLITE_READONLY_RECOVERY`; existing behaviour on C1 already; same handling needed.

## 3. Minimal change design (proposal)

Goal: a long camera-store knn must not block status/frames/detail/enrichment. Scope: libs/visual-memory + vm_api_server only; **no change to the write path, journal mode, synchronous, busy timeouts of the writer, or the NPU/`searching` semantics.**

1. `VisualMemoryReader` gets a second internal read-only `SqliteStore` (`search_db_`) with **its own mutex**, opened in `open()` beside `db` using the existing `open_readonly`. `VectorStore` is constructed over each (two instances sharing `models()` caches or reloading them; models table is tiny).
2. Only the knn path (`search_by_jpeg`, `search_by_frame_id`, `search_core` knn + result hydration for that search) uses `search_db_`. Everything else (`summary`, `list_frames`, `get_frame`, `read_jpeg`, enrichment) stays on `db_` and so is never behind a scan. `cancel_search()` (`reader.cpp:~108`) interrupts `search_db_` only (today it interrupts the shared connection, which would also cancel a status query).
3. Pool size 1 (searches are already single-flight via `searching`); no pool.
4. `busy_timeout` for `search_db_`: keep 3000 ms. Do not raise it (raising extends writer starvation).
5. Preserved semantics: 429 try-lock (`searching`), 504 on deadline, 200/"cancelled" on client gone, 500 on `DatabaseError`, result JSON, `candidates_scanned`. Hydration `get_by_id` inside `search_core` (`search_core.cpp:65`) must use the same connection as knn or be moved to `db_`; choose `db_` for hydration so `search_db_` is held only by the scan (shortest SHARED-lock window and no mutex overlap).
6. Lifecycle: `close()` closes `search_db_` first (after interrupt), then `db_`; `get_reader()` reopen logic unchanged (both open or neither). If `search_db_` fails to open, fall back to the shared connection and log once (no behaviour loss).
7. Object Search: no change in this step. Separately note (not part of the minimal change) that `ObjectIndex::mu` is held for the whole 0.5 s objects scan and `/api/vm/status` takes it via `summary()`; a later, independent fix is to take a snapshot of the counters without `mu` or serve `summary` from a short cache. Record as option, not in scope.

**What this does NOT solve (explicit):**
* Cold-search duration itself (~10 s) and the writer's `SQLITE_BUSY` during a cold scan (needs read-ahead/bounded scan, options B/C in the investigation).
* PoP delays caused by `App::searching` single-flight (needs a separate NPU arbitration design, e.g. PoP priority or reservation; not a SQLite change).
* The two warm stalls (R #19 7 s, N2 #12 13 s; no SD reads, all request classes ending simultaneously): **mechanism unidentified**. Hypotheses to instrument, not assume: (a) C3 held while `objects.db` is locked by the C4 writer (sync FULL on SD) with `status` blocked behind `oi->summary()`; (b) a stall in fsync on the shared SD; (c) connection-thread exhaustion. The C1 split would not fix (a)/(b)/(c). Note `frames` (C1) also stalled in those windows, which argues for a process-wide cause rather than C3 alone [I].
* Cross-process writer contention in general.

Recommended prerequisite instrumentation (small, additive, host- and device-safe): timestamped lock-wait logging around `with_db` (wait ms, hold ms, caller tag), `ObjectIndex::mu` wait/hold, `searching` hold time and PoP `run_` wait time, and a per-connection gauge (`g_conn`). Without it the unidentified stalls cannot be attributed.

## 4. Regression test plan

**Host (all before any device work)**
1. Unit: with a synthetic vec0 store (>=100 k vectors; throttle reads with a slow-read VFS or `pread` delay shim to emulate SD), run knn on `search_db_` while concurrently calling `summary()`, `list_frames()`, `get_frame()`; assert p99 of the three < 200 ms (today: bounded below by the scan). Repeat 500 iterations.
2. Equivalence: for 200 random queries (upload and by-frame; with/without start/end/source/min_similarity/require_image) results (ids, order, similarity, `candidates_scanned`) identical between old and new reader.
3. 429: while a search runs, a second returns 429; Object Search returns 429; after completion both succeed. Same status codes as before for 400/503/504.
4. Cancel: `cancel_search()` aborts the scan within 100 ms and does NOT abort a concurrent `summary()`; client-disconnect and deadline paths still produce 200/cancelled and 504.
5. Writer concurrency: a second process inserts frames at 5-20 /s during searches; record writer `SQLITE_BUSY` count and insert latency vs the old path (must be equal or better), reader never fails with BUSY except within busy_timeout.
6. Shutdown/reopen: close during an active scan; reopen after store disappearance; `search_db_` failure falls back cleanly.
7. Sanitizers: ASan+UBSan and TSan builds run 1-6; no new races (`search_db_` pointer handoff on reopen).
8. Mutex-order check: no code path holds C1 and `search_db_` together (static review + a TSan lock-order run).

**Host cold-cache benchmark**
`echo 3 | sudo tee /proc/sys/vm/drop_caches` before each trial (requires approval to run on the host; or `posix_fadvise(DONTNEED)` on the DB file as an unprivileged alternative), 363 MB synthetic store, report first-search latency, concurrent `/api/vm/status` and `/api/vm/frames` latency (p50/p95/max), 5 trials old vs new. Expected: status/frames max latency drops from ~scan time to < 0.5 s; first-search time unchanged.

**Device protocol (SEPARATE APPROVAL REQUIRED; not requested now)**
* Install candidate build, one service restart (cold cache) per arm, ordering fixed so the player ends on the approved baseline; document restart count in advance.
* Measure: first upload search after restart; concurrently poll `/api/vm/status`, `/api/vm/frames`, `/api/pop/status`, `/api/display/status` at 4 Hz with per-request latency; SD sector counters; vm_api_server RSS/HWM; Argus FPS; PoP synthetic sessions during the cold window (3/3 criterion, reported separately and never as a strict PASS without the waiver); Stage-1 `database_failures` delta and `objects.auto_error`; lock-wait log summary.
* Acceptance: status/frames max latency during cold search <= 1.0 s (baseline 9.6-20 s); first-search time within +-10 %; RSS delta <= 5 MB; zero new `database_failures` attributable to the change (not worse than baseline rate); Argus fps p5 >= 28; no new 5xx class; PoP result reported as observed.
* Stop on: any DB error beyond baseline, RSS growth > 10 MB, fps regression, unstable service.
* Rollback: reinstall `argus-ext-1795702389.zip` (allocator baseline) with the existing procedure; second fallback `argus-ext-1795607988.zip`; config and DB backups untouched.

## 5. Decision needed

Approve (a) the instrumentation-only build first (safe, answers the unidentified-stall question and PoP vs `searching`), then (b) the `search_db_` change. Recommendation: do (a) before (b); (b) alone is expected to fix status/frames blocking but not necessarily PoP failures or the warm stalls.
