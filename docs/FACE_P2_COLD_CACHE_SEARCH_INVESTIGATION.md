# Cold-cache upload-search stall — investigation (read-only)

Scope: source inspection + existing A/B logs (`hw_validation_20261123_face/alloc_ab/arms/*_requests.jsonl`). Nothing was changed, nothing was run on the player.
Labels: **[E]** = evidence (code line or logged number), **[I]** = inference, **[?]** = not established.

## 1. Why ~363 MB is read per search
- [E] Camera-store embeddings are 1280 x float32 = 5,120 B/vector, cosine (`docs/DATABASE_SCHEMAS.md:13`). The store uses a sqlite-vec `vec0` virtual table with `chunk_size=128` (`libs/visual-memory/src/vector_store.cpp:52-60`).
- [E] The query is `SELECT rowid,distance FROM vec_emb_N WHERE embedding MATCH ? AND k = ? [AND capture_ms ...] ORDER BY distance` (`vector_store.cpp:288-294`). vec0 KNN is an exact brute-force scan of every chunk that passes the metadata constraints; there is no ANN index. Code comment at `vector_store.cpp:309` says the same ("vec0 scans every row passing the metadata filter").
- [E] No time or source prefilter is applied by the HTTP search: `handle_search` sets only `start/end/source` if the client passes them (`vm_api_server.cpp:951-953`); the dashboard upload search passes none. So all stored vectors are scanned.
- [I] ~363 MB / ~5.6 kB per vector in file (`docs/MEMORY_REQUIREMENTS.md:31`) ≈ 65k vectors. The 363 MB figure is the already-reported one (results doc line 51); I could not find the camera-store DB copy in the evidence folder (only faces/pop/objects were pulled), so the exact row count is **[?]**.
- [E] `search_core.cpp:49-52`: top-k only 5–100, so work is independent of k; a scan always touches all data.

## 2. SQLite page reads vs vector decoding
- [E] Warm requests (data in page cache) take median ~1.15–1.25 s in every arm for both small (160x120) and big (1600x1200) uploads (R/N1/T1/N2/T2/PA/PG: 989–1399 ms medians). Small and big are the same, so this ~1.2 s is dominated by embedding the query on the NPU (provider load/run) plus the in-memory scan, not JPEG size. **[I]** The pure scan of 363 MB of cached floats is a fraction of that (memory bandwidth order of 0.1–0.3 s on the A55/A76 cores).
- [E] Cold: arm R (first search after the reboot) — the first five small uploads (t=187–227 s) all returned **500 after ≈10.02–10.03 s**; the next upload, t=236 s, returned 200 in 9.4 s; afterwards warm (~1.2 s). Arm R's 5 failures all in this window.
- [I] Cold cost ≈ 10 s ≫ warm 1.2 s, so ~9 s is storage read: 363 MB in ~9–10 s ≈ 35–40 MB/s, consistent with SD random/sequential-in-4 KB-page reads through SQLite's pager. Decode cost (vec0 reads blobs and computes cosine directly from the page bytes, no parsing) is minor. **Page I/O dominates.** [?] No per-phase timer exists, so this split is inferred; the SD read rate during that window can be checked from `sd` fields in `R_samples.jsonl` (not extracted here).
- [I] Why 500 and not 504: the search watchdog is `search_timeout_ms` = 10000 (`vm_api_server.cpp:101,367,1003`); a cancelled search reports 504, but the observed 500 at ~10.02 s suggests SQLITE_INTERRUPT/BUSY mapped to DatabaseError (`vm_api_server.cpp:1028`, `search_core.cpp:56-58`). The exact path is **[?]**. The first two ~10 s failures also warm the cache partially, which is why subsequent attempts finish.
- [E] Later arms: N2 one 4.4 s, T2 3.6–5.6 s upload outliers at t=551/695/804 s (mid-run, after other cache pressure; page-cache eviction is **[I]**, memory is ~4 GB shared with Weston/Argus).

## 3. What the stall blocks
- [E] `VectorStore::knn` runs entirely inside `db_.with_db(...)`, which holds `SqliteStore::m_` for the whole statement (`sqlite_store.h:96-99`, `vector_store.cpp:276-`). Every other call through the same SqliteStore handle (frame listing, get_frame, status counts, `get_by_id` for results, retention, ingest) waits on that mutex.
- [E] The logs agree: during arm R's cold window other, unrelated requests stalled ~10 s too: `poll` (/api/vm/status), `pop_status`, `frames` at t=187–227 s took 9.6–10.2 s and one 20.5 s (t=198 s). Counts of >3 s non-upload requests: R poll 27, pop_status 7, frames 6.
- [E] The 429 try-lock (`a.searching`, `vm_api_server.cpp:975`) only serialises searches; it does not protect other endpoints. Object Search and uploads share the guard (`:1463`, `:1540`), so a stuck upload also yields 429 for those (429 counts in logs: ~35–40 of ~80 uploads per arm).
- [E] Each HTTP connection is its own detached thread (`:2600`, kMaxConn=8, `:2598`); with the mutex held, up to 8 threads can block, then new connections get 503 "too many connections".
- [I] Contention with the ingest writer: journal_mode=DELETE + synchronous=FULL (`sqlite_store.cpp:100-101`), reader opened separately read-only (`sqlite_store.cpp:160-169`, `open_readonly`), so reader-vs-writer SQLITE_BUSY (busy_timeout 5 s, `:103`) adds to cold stalls. Not isolated in logs. The ingest/PoP/Argus capture are other processes/threads and were not measured as blocked (Argus fps ≥28 in all arms).
- [E] The watchdog interrupts via `sqlite3_interrupt` without holding `m_` (`sqlite_store.cpp:200-205`) — good — but it fires only at 10 s (configurable 1–60 s).

## 4. Options (nothing implemented)
| Option | Expected benefit | Risk / cost | Notes |
|---|---|---|---|
| A. Release the shared mutex during KNN (give search its own read-only connection) | Removes cross-endpoint blocking (status/frames/PoP polls) — the user-visible part of the stall | Low-moderate; a second connection costs a SQLite page cache; WAL not allowed (durability setting frozen), DELETE-journal readers still block the writer briefly | Highest value / lowest risk. Does not shorten the search itself |
| B. Background read-ahead after start (one sequential read of the vec table file, `posix_fadvise(WILLNEED)` or `readahead`, low priority/nice, once) | First user search ≈ warm 1.2 s instead of ~10 s | Reads 363 MB from SD once at boot (~10 s of SD traffic competing with Argus/PoP writes); occupies ~363 MB of page cache of ~4 GB; kernel may evict under pressure (seen as 4–5 s outliers mid-run) | Needs rate limit and skip if memory low |
| C. Bounded lazy scan (default time window, e.g. last N h/days, via the existing `start`/`end` prefilter; widen on request) | Proportional reduction (e.g. 48 h of ~7 d ≈ ÷3.5) in bytes and cold time | Behaviour change: results older than window absent unless requested; product decision | No code beyond defaults; `capture_ms` is a vec0 metadata column so it prunes chunk reads **[I]**: chunks are 128 rows so pruning is chunk-granular |
| D. Async 202 + poll for upload search | UI never hangs on one request | API contract change, dashboard change, result store | Complements A |
| E. Quantisation (int8/binary vec0 columns) or smaller dim | 4x–32x less to read | Re-embed/re-index all vectors, accuracy validation; touches the stored data format | Large effort; not for this POC |
| F. Shorter `search_timeout_ms` / return 503 "cache warming" while warming | Bounds stall for callers | Hides, does not fix | Cheap stop-gap |

## 5. Recommendation and test plan
1. Do A first (own read connection / no shared mutex for KNN), then B with throttling; consider C as a configuration default if the product allows.
2. Test plan (host first, then one approved XT5 run): (i) host: `echo 3 > drop_caches`-style cold cache with a 363 MB synthetic vec0 table, measure first-search time and concurrent `/api/vm/status` latency before/after A; (ii) per-phase timing logs (prepare, step loop, result fetch) to settle the inferred I/O share; (iii) XT5 after approved restart: first search with/without read-ahead, SD MB/s and Argus fps during read-ahead, RSS/page-cache; (iv) repeat under mixed load (alloc A/B workload) to confirm no regression and no new SQLITE_BUSY (`database_failures`).
3. Not done: no change to the installed app, SQLite settings, or player.
