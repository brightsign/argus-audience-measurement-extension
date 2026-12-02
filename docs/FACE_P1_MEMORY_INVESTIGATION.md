# P1: boot-launched `vm_api_server` memory (~168 MB vs 58-83 MB): findings (2026-11-26, host + existing XT5 evidence)

No request was sent to the XT5 and nothing was installed or changed there. Evidence: `hw_validation_20261123_face/floor_val/` (`memsnap` blocks in `E_b_restart.log`, `E_a_restart.log`, `install_floor.log`; `samples_status.jsonl`, `events.log`), `docs/FACE_XT5_MEMORY_SAMPLING.md` (24 Nov), source reading, and the host reproduction in `hw_validation_20261123_face/p1_mem/`.

## 1. Measurements (all `smaps`/`status` of the XT5, three processes)

| | boot-launched (pid 1074) | service restart (pid 10571) | 17 h process (pid 15157, restart-launched 24 Nov) |
|---|---|---|---|
| age at snapshot | 1,481 s | 348 s | 60,691 s |
| initial RSS (first sample) / peak (HWM) | 66.8 MB / **167.8 MB** | 59.0 MB / 80.0 MB | n/a / 81.5 MB |
| RSS at snapshot | 167.8 MB | 73.4 MB | 68.0 MB |
| anonymous (`RssAnon`) | **126.6 MB** | 31.5 MB | 26.5 MB |
| file-backed (`RssFile`) | 12.9 MB | 13.2 MB | 13.1 MB |
| `/dev/dri/card0` (shared device mappings) | 28.6 MB | 28.6 MB | 28.6 MB |
| `[heap]` (main arena) | 1.2 MB | 1.3 MB | 1.2 MB |
| threads | 10 | 9 | 9 |
| arena-sized anonymous mappings (64 MiB-aligned, glibc non-main arenas) | **8: 15.4, 15.2, 15.1, 15.1, 15.1, 15.1, 15.1, 9.5 MB = 120 MB** | 3-5 MB each (5.0, 4.1, 2.9 MB) | 4.1, 3.6, 2.4 MB |
| `librknnrt.so`, executable, libs | 4.4 MB, 5.1 MB ... | identical | identical |

* **99 % of the extra memory is anonymous and sits in eight arena heaps of an almost identical size (15.1 MB each).** Every other component (device mappings, `librknnrt`, the executable, `[heap]`, libraries) is the same in all three processes. Anonymous memory differs by about 95-100 MB; it is the arenas.
* Growth profile of the boot process (`samples_status.jsonl`, 2 s samples): 66.8 -> 134.5 MB in the first 70 s (before any face frame was processed, at the start of the samplers and the first requests), 152 MB at ~220 s, 167.4 MB at ~710-750 s, then **flat at 167.4-167.8 MB for the last ~650 s** under unchanged load. The two restart-launched processes under the same samplers stayed at 58-78 MB; the 17-hour process ended at 68 MB (HWM 81 MB). Excluded-only traffic (no face work) still added +17 MB (24 Nov: +24 MB), so growth is not tied to face frames.

## 2. Hypotheses and verdicts

| # | hypothesis | verdict | evidence |
|---|---|---|---|
| 1 | launch environment (boot vs manual restart) | **not testable with existing data; not rejected** | both launches use the same command (`bsext_init: start-stop-daemon ... vm_api_server --config ... --port 20310`); `bsext_init` sets no `MALLOC_*` for it (the `ARGUS_MALLOC_CHECK` hook is only in the `attention_demo` wrapper). `/proc/PID/environ`, `limits`, cgroup, affinity were never captured. Process 1 and the restarts also differ in timing: the boot process starts together with Argus, Weston and the bridge |
| 2 | thread creation and glibc arenas | **supported (mechanism reproduced on the host)** | section 3; the server creates one detached thread per HTTP connection (`vm_api_server.cpp` accept loop, no pool; at most `kMaxConn` concurrent) and each thread runs on a glibc arena; arenas are never returned. No `mallopt`, `malloc_trim` or `MALLOC_*` setting existed in the source |
| 3 | SQLite page caches | **rejected as the cause of the difference** | no `cache_size` pragma: SQLite default (about 2 MB per connection, bounded); the excess is 8 uniform 15 MB arenas, not a connection-count pattern; the page cache is identical in kind for the restarted processes |
| 4 | RKNN / object-search model contexts | **rejected as the cause of the difference** | device mapping (28.6 MB) and `librknnrt` (4.4 MB) are identical in all processes; the 15 MB arenas appeared before any model context was loaded for faces (mock) and during excluded-only traffic |
| 5 | display buffers / shared mappings | **rejected as the cause of the difference** | `/dev/dri/card0` is 28.6 MB in all three processes and does not grow; shared mappings are the same |
| 6 | persistent allocations / first-use growth | **partly: first-use growth is real but it is the allocator that keeps it** | steps appear when concurrent requests start (first 70 s), no face frames needed; scheduler state is small and bounded (recent set <= 8,192 identities, 16 sessions, queue 8) |
| 7 | idle models / buffers released | **models yes, memory no** | `idle_unload_s` destroys the RKNN contexts, but nothing trims the arenas (`malloc_trim`/`mallopt` absent), so freed heap stays resident |

**Not established:** why the boot-launched process went into the high-retention state and the two restarted ones did not. The retention depends on the order and size of the first large buffers freed by each thread (section 3), a timing effect; no existing capture records which request or buffer triggered it. No claim is made that the boot launch itself, or a specific request, is the trigger.

## 3. Host reproduction (real `vm_api_server`, mock provider, no hardware; `p1_mem/p1_host_repro.py`)

glibc raises its mmap threshold to the size of any mmapped chunk that is freed (up to 32 MB) and its trim threshold to twice that, **dynamically and monotonically**. After that, buffers of that size come from the thread's arena and the arena keeps up to about that much free memory instead of returning it. With one thread per connection the retention multiplies by the number of concurrent threads (up to 8 x cores arenas).
Workload: 8 concurrent clients, each sending request bodies of N MB (the server reads the body into memory before replying; the same pattern as large frames or uploads) plus status polls, 6 s.

| body | default glibc: RSS at end / arena mappings | fixed mmap threshold (`MALLOC_MMAP_THRESHOLD_=256K`) | `MALLOC_ARENA_MAX=2` | `MALLOC_TRIM_THRESHOLD_=256K` |
|---|---|---|---|---|
| 2 MB | 54.8 MB / 8 x 6.2 MB | 6.8 MB / 0 | 7.8 MB / 1 | 8.1 MB / 0 |
| 5 MB | 114.1 MB / 8 x 13.3 MB | 7.0 MB / 0 | 19.2 MB / 1 | 8.4 MB / 0 |
| 8 MB | 202.4 MB / 8 x 24.6 MB | 7.1 MB / 0 | 36.1 MB / 1 | 8.2 MB / 0 |

Per-arena retention is about 2.5-3x the largest freed buffer and the number of arenas equals the concurrency. **The XT5 boot process (8 arenas x 15.1 MB) has exactly this signature**, corresponding to a trigger buffer of about 5-6 MB; transient peaks (HWM) are the same in all variants, only the retained memory differs. Candidate 5-6 MB buffers in this code: decoded display/PoP frames (1280x800 RGB/BGRA 3.1-4.1 MB, 1920x1080 RGB 6.2 MB), upload bodies (limit 8 MiB), JSON/image response assembly. Which one happened on the player is **not known**.

## 4. Is it bounded?
Evidence says yes, not proven: arena memory is capped by the number of arenas (connection threads are limited to `kMaxConn` = 8 concurrent, which matches the 8 arenas seen; glibc's own cap would be 8 x cores) times the retained size per arena (set by the largest freed buffer, capped at 32 MB by glibc); the boot process plateaued at 167.4-167.8 MB for ~650 s and the 17 h process at 68 MB. **No leak is claimed**: no sustained slope at constant workload; the memory is free-but-retained heap.

## 5. Host-only fix (finalised 2026-11-26) and regression results
`src/tools/vm_api_server.cpp`, `apply_malloc_tuning()`, the first call in `main()` (before `App`, any worker thread or large buffer): `mallopt(M_MMAP_THRESHOLD, 512 KiB)` (fixing it turns glibc's dynamic threshold off), `M_TRIM_THRESHOLD` 1 MiB, `M_ARENA_MAX` **8**.
* **Precedence** (glibc 2.31, the player's, by its source semantics; verified on the host glibc 2.39 with `p1_mem/mallopt_precedence_check.sh`, output `mallopt_precedence_check.out`): the `MALLOC_*` variables and `glibc.malloc.*` tunables are read once at malloc initialisation, a later `mallopt()` overwrites them (last write wins). Therefore each setting is skipped (and logged) when the operator set `MALLOC_MMAP_THRESHOLD_`, `MALLOC_TRIM_THRESHOLD_`, `MALLOC_ARENA_MAX` or the matching `glibc.malloc.*` tunable; `--no-malloc-tune` skips all three (A/B switch). Verified: default applies all three; each override suppresses only its own line. Not run on the device (no aarch64 emulation here): device confirmation is part of the first approved package test.
* **Return values:** every `mallopt` result is checked (1 = success) and logged to stderr (`applied` / `WARNING ... failed; glibc default kept`); a failure never aborts the service.
* **Early enough:** first statement of `main()`; the only earlier allocations are static initialisers, which run single-threaded; an in-place re-exec runs `main()` again.
* **Arena limit (4 vs 8):** the first candidate used 4. Measurements below show no significant difference in the mixed workload but measurable small-allocation contention with 4 under 8 busy threads (micro-benchmark small-allocation p99 72 us at 4 vs 1.2 us at 8), and the service never runs more than `kMaxConn` = 8 connection threads, so **8** is used: each connection thread can have its own arena, retention stays bounded by the 1 MiB trim threshold.
* **Mixed workload** (`p1_mem/mixed_bench.py`; host, real server, mock provider/detector, 150-frame store, 120 object regions; 8 concurrent clients, 25 s per run, 3 alternating repetitions per variant; 2 clients run Object Search, all run API/PoP polls, frame listings and 40 KB / 3.9 MB uploads; 429 = the endpoints' try-lock throttle, counted apart; 0 other errors):

| variant | RSS end (median) | peak RSS (HWM) | arena mappings | req/s | p50 | p95 | p99 |
|---|---|---|---|---|---|---|---|
| A glibc defaults (`--no-malloc-tune`) | **161.6 MB** | 167.0 MB | 8 | 1,561 | 0.9 ms | 2.7 ms | 12.4 ms |
| B tuned, arena max 4 | 12.5 MB | 53.6 MB | 1 | 1,312 | 1.1 ms | 4.2 ms | 14.6 ms |
| C tuned, arena max 8 (chosen) | 16.3 MB | 59.5 MB | 1 | 1,370 | 1.0 ms | 3.6 ms | 15.4 ms |
| D tuned, arena max 2 | 10.9 MB | 55.4 MB | 0 | 1,326 | 1.1 ms | 3.7 ms | 12.9 ms |

Steady RSS falls by about 90 % and peak RSS by about 65 %. Cost: median throughput -12 to -16 % (mostly cheap polls, because every MB-sized buffer is now mmapped and page-faulted) and p95 +0.9-1.5 ms; p99 differences (12.4 vs 12.9-15.4 ms) are inside the spread of 3 repetitions. This host has 24 cores, the XT5 has 8, and the host store is small: absolute numbers are not predictions for the player.
* **Allocation throughput** (`p1_mem/malloc_bench.cpp`, 8 threads, skewed 256 B-6 MB mix with page touching, 5 s x 3): default 2.39 M ops/s (RSS 309 MB) vs tuned arena 8 55 k ops/s (17 MB); allocate+touch of buffers >= 512 KiB: p50 3.6 us -> 0.5 ms, p99 0.46 ms -> 3.2 ms. This is an adversarial worst case (no work between allocations): it prices a fresh 4-6 MB buffer at about 0.5-2 ms of page faults. The service allocates such buffers a handful of times per minute, not per millisecond, but the cost is real and should be re-measured on the device.
* **Regression** (new binary, host): `vm_faces_e2e.py` 0 failures; `vm_pop_e2e.py` 0 failed; earlier Object Search/API results above; `ENABLE_FACE_MODELS=ON` aarch64 cross-build links, SHA-256 `7dd7fa1e42f0f1bdfee1adc98670a138d40387bfc35d99b40f2902e1005463b4`. Nothing installed.

## 6. RKNN contract: is freeing the model buffer after `rknn_init` safe?
* `rknn_api.h` (librknnrt 2.3.0): `rknn_init(context, void* model, uint32_t size, flag, extend)`; the header states **nothing** about the lifetime of `model` after the call. The contract is therefore not documented in the API header.
* Empirical evidence on the same runtime and device: Argus' own RetinaFace and YOLOX loaders (`src/retinaface.cc:221-223`, `src/yolox.cc:55-56`) call `rknn_init` and then `free(model)` immediately, and run at 29 fps in production; the Rockchip demo loaders do the same. The newer API's separate `RKNN_FLAG_MODEL_BUFFER_ZERO_COPY` flag (not in the 2.3.0 header) exists to let the runtime use the buffer without copying, which implies the default path copies.
* Contradiction found: `libs/visual-memory/backends/rknn/rknn_embedding_provider.cpp:33` claims "RKNN keeps no copy for rknn_init(ptr): hold until destroy" and keeps the buffer (the opposite reading). No source for that comment was found; it is conservative, not evidence against freeing. It costs about the model size (MobileNetV2 file) of RSS while loaded.
* Verdict: **safe in practice on librknnrt 2.3.0 (same call pattern as Argus' production loaders), not guaranteed by a documented contract.** The face runners now free after init; the first approved on-device load must run an inference after the free (it does: init is followed by the first frame) and the real-model checklist keeps that as an explicit check. Reverting is a one-line change if it ever failed.

## 7. Remaining unknowns and the next evidence (needs approval; none requested yet)
1. Which request or buffer first raised the threshold in the boot process (not observable now).
2. Launch environment of the boot process (`environ`, limits, cgroup, affinity) - capture them in the next approved snapshot.
3. A device A/B that confirms the fix: same package built with the new `mallopt`, boot-launched vs service-restarted, same workload, snapshots at 1, 5, 25 minutes; success: boot process RSS within 15 % of the restarted one, arena mappings <= 4 and each < 8 MB. Needs a new package, one reboot and the verified rollback: separate approval.

## 8. Device result (26 Nov 2026): the launch environment is the root cause
The XT5 allocator A/B (`docs/FACE_P1_XT5_ALLOCATOR_AB_RESULTS.md`) found `MALLOC_MMAP_THRESHOLD_=131072` exported in the root shell used for every manual restart; boot-launched processes have no such variable. With it removed, an untuned restarted process reproduces the boot behaviour (150-167 MB, 13-14 arenas, 104-115 MB retained free heap); the candidate tuning brings both launch paths to 75-81 MB (6-7 arenas, <= 5.4 MB each). Hypothesis 1 (launch environment) is therefore **confirmed**, hypothesis 2 (arenas/thresholds) is the mechanism, and the section 7 unknowns are closed: no leak, the memory was retained free heap.
