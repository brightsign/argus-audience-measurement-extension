# XT5 memory of `vm_api_server`: what is known and a read-only sampling procedure (prepared, nothing run)

No HTTP memory-breakdown endpoint is added (decision of 25 Nov 2026). The procedure below uses `/proc/<pid>/status`, `/proc/<pid>/smaps_rollup` and selected `/proc/<pid>/smaps` snapshots only, and the
existing status API. It changes nothing on the player.

## 1. What the 24 Nov validation measured (evidence: `hw_validation_20261123_face/late_val/`, `analysis_output.txt`, `E_*` restart logs)

| fact | value |
|---|---|
| first service process (about 30 min, 6 frames/min, mock models, scenarios D1-E(a)) | RSS 63 MB at start, 100 / 105 / 112 / 114 MB at the following steps, 138 MB at the end; VmHWM 141.6 MB (read at the first approved restart) |
| steps versus face work | **not tied to face frames**: scenario C (8 minutes of excluded-only traffic, **0 frames processed**) added +24 MB |
| `smaps` of that process (at the restart) | anonymous 100.1 MB; `/dev/dri/card0` mapping 28.6 MB (shared device memory); file-backed 12.9 MB; `[heap]` 1 MB |
| processes started afterwards (restart (a), restart (b), then 24 consecutive ads, 61 frames, scenario F) | 57-66 MB, VmHWM 66-74 MB, flat; the 5 steps of the first process did not reappear |
| scheduler state | bounded and small: recent set max 23 identities, 16 sessions, queue 8, 4 pending per session |

What this does **not** show: which component owns the growth, whether it plateaus, or whether it is allocator retention (fragmentation after the models and JPEG/decode buffers were first used) rather than a
leak. 141.6 MB is a high-water mark of one process lifetime measured once; the second and third processes under comparable work stayed at 57-74 MB. **Do not call it a leak** until the criteria in
section 4 are met.

## 2. Terms (what each number means)

* **RSS** (`VmRSS`) = `RssAnon` + `RssFile` + `RssShmem`: pages resident now. **HWM** (`VmHWM`): the process's peak RSS since it started; it never decreases, so it says nothing about the present.
* **Anonymous** (`RssAnon`, `Anonymous:` in `smaps_rollup`): heap and `mmap`-ed private memory: the part a leak would grow. `Private_Dirty` is the part not shareable or reclaimable without swap.
* **Shared mappings**: `Shared_Clean/Dirty`, `RssFile` (libraries, the executable, model files if mapped) and device mappings such as `/dev/dri/card0` (display/NPU buffers the driver maps; counts in RSS but is not heap).
  `Pss` divides shared pages among the processes sharing them: compare it with RSS to see how much of the RSS is really this process's.
* **Process age**: from `starttime` (field 22 of `/proc/PID/stat`, in clock ticks) and `/proc/uptime`; always record it, because memory comparisons across processes are only valid at the same age and workload.

## 3. Procedure (read-only)

**A. Continuous series, no interruption.** `tests/api/faces_xt5_late_sampler.py status OUT.jsonl SECONDS 2` (set `XT5_API` for another address) polls the status API every 2 s and stores, per sample: the
processes' `rss_kb`, `hwm_kb`, `cpu_jiffies` (`/api/pop/system`), the face-indexer counters (`frames_processed`, `frames_discovered`, `discovery_runs`, `recent_tracked`, `sessions_tracked`, `queue_depth`,
`model_loads`/`models_loaded`, `faces_indexed`, phase timings), Argus/Weston frame rates, SD writes and bridge counters. Keep an event log next to it (`echo "$(date +%s.%N) EVENT text" >> events.log`) with the
exact start and end of every scenario, every Object Search burst, every backfill, every Proof-of-Play session batch and every restart. Process age in this series is `now - first sample of that pid` (a lower
bound); the exact age comes from the snapshots.

**B. Snapshots, only where a service restart or reboot is already approved** (a root shell stops the presentation until the player software restarts, about 40 s: never an extra interruption). Run
`scripts/face/xt5_mem_snapshot.sh LABEL` in the root shell (via the existing `bsdrive.py descend-run`), capture stdout to `memsnap_LABEL.txt`, **before** the kill. It prints identity and age,
`status` (RSS split, HWM, threads), `smaps_rollup`, `smaps` aggregated by mapping name (Rss / Pss / Private_Dirty / Shared / Anonymous), the ten largest mappings, descriptor count and `/proc/meminfo`.
Recommended points: S0 immediately after the service (re)start (age under a minute: the baseline of that build), S1 after scenario C (excluded-only, no face work), S2 after the eligible advertisement
that follows it, S3 at the end just before the final restart. Four snapshots cost no additional interruption in the proposed plan because each sits before a restart already in it.

**C. Workload to record with every snapshot** (from the series and from the event and load-generator logs): process age, frames processed and indexed, discovery runs, models loaded or unloaded since start (`model_loads`), searches served by the
vector index, Object Search queries and index size, PoP sessions completed, queue depth, SD bytes written. Also the Argus and Weston frame rates, to separate capture-side load.

## 4. Interpretation rules (what must hold before anyone says "leak")

1. Growth of **`RssAnon` / `Private_Dirty`** (not `RssFile`, not the `/dev/dri` mapping, not HWM alone) that continues at a **constant workload** for a stretch with no state change.
2. The growth **reproduces in at least two process lifetimes** at the same age and workload; a single process that stepped while the later ones did not (as here) points at allocator behaviour, a
   one-off event or a transient mode, until shown otherwise.
3. Steps are **attributed against the event log**: model load/unload (the mock models measured +10 MB at first use), the first Object Search query, a PoP session start, a backfill, a large API response.
   A step that coincides with an event is cost of that event, not a leak, unless it recurs for every repetition of the event.
4. **Controls**: (a) a process restarted with the same workload gives the age-matched baseline; (b) an idle process (no faces, no search) for the same duration shows the background drift; (c) at
   equal age, compare per-mapping Rss from two snapshots: the mapping that grew is named by the aggregated `smaps` (heap, anonymous arena, file, device).
5. A **bounded plateau** (RSS stops rising and HWM stops with it) is a working-set size, not a leak, even if it is larger than expected. Report it as a measured footprint with its composition.
6. State what was not measured: allocator internals (no `malloc_info` endpoint), per-library attribution inside the anonymous mappings (needs a heap profiler or a debug build), the `/dev/dri` owner.

Open question to settle first, without any new code: which component of `vm_api_server` maps `/dev/dri/card0` (28.6 MB), and whether it grows. The aggregated `smaps` output names the mapping; an
address-range comparison between S0 and S3 shows whether it is constant.
