// SPDX-License-Identifier: MIT
// FaceIndexer: ONE background worker that indexes faces of persisted Weston/VOP2 display JPEGs (Proof-of-Play history frames and
// verification checkpoints, including history instants that share a checkpoint JPEG):
//   stored display JPEG -> FaceDetector -> quality gate -> FaceAligner -> FaceEmbedder -> FaceIndex (faces.db) + a per-frame progress record.
// It follows the object indexer's design: bounded live queue, frames-per-minute rate limit, persisted live cursor, bounded newest-first backfill that
// skips processed and expired frames, back-off on model / database failures, clean start / stop. It reads frames only through ObjectFrameSource
// (the Proof-of-Play store); it never touches capture, Weston, Resilience gRPC or verification. The audience camera is NOT a source.
// Models are loaded lazily on a worker thread; detector, aligner and embedder are used under one mutex, shared with on-demand dashboard queries
// (analyze()), so a model context is never used by two threads at once. The feature is OFF unless the owner constructs and start()s it; real (non-mock)
// models additionally require FaceIndexConfig::allow_real_biometrics before anything is persisted (the worker then stays in state "blocked").
#ifndef VISUALMEMORY_FACE_INDEXER_H
#define VISUALMEMORY_FACE_INDEXER_H

#include "visualmemory/face_index.h"
#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_pipeline.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace visualmemory {

struct FaceIndexerConfig {
    bool   live_scan = false;              // index newly stored display frames as they arrive (else backfill only)
    // INDEXING SCOPE (fail closed). When session_filter is true, EVERY way of indexing a frame (live scan, backfill, retry, reindex, explicit frame ids) only ever
    // touches frames whose Proof-of-Play session id starts with one of session_prefixes; an empty list admits nothing. Excluded frames are never read or decoded and
    // never get an observation or a progress row. The check is made again in the single per-frame routine, so no entry point can bypass it.
    bool   session_filter = false;
    std::vector<std::string> session_prefixes;
    // Models. real_models: the factories build REAL (non-test-double) models. Nothing is then loaded (no file read, no NPU context) while allow_real_biometrics is false.
    bool   real_models = false;
    // A real model is only used when the SHA-256 of its file is listed here (per role); an empty list approves nothing. Test doubles are exempt.
    std::vector<std::string> approved_detector_sha256, approved_embedder_sha256;
    // A model that fails to load is retried at most max_model_load_attempts times, with exponential back-off from model_load_backoff_ms (capped at 5 min); then the
    // indexer stays halted ("model_load_failed") until the service is restarted.
    int    max_model_load_attempts = 3;
    int    model_load_backoff_ms = 5000;
    int    frames_per_minute = 6;          // sustained live rate (1..600)
    int    queue_depth = 8;                // bounded live queue (1..64): the TOTAL number of pending live frames over all sessions
    // FAIR LIVE SCHEDULER (see docs/FACE_SEARCH_FAIR_SCHEDULER.md). Candidates are discovered with the session scope applied in the source query (before any limit), kept in
    // bounded per-session pending lists and dispatched, one per 60/frames_per_minute seconds, from the session that has had the fewest dispatches (ties: the session seen first).
    int    max_pending_per_session = 4;    // 1..queue_depth; more frames of one session are thinned evenly in time (first and last frame are kept)
    int    max_tracked_sessions = 16;      // 1..64; bounds the scheduler's memory and the per-session status (least recently active sessions are forgotten)
    int    stale_ttl_s = 600;              // a pending frame older than this (capture time) is expired instead of indexed (1..86400)
    int    discovery_interval_ms = 500;    // how often the source is asked for new candidates (50..60000)
    int    discover_batch = 200;           // candidates fetched per discovery (1..1000)
    // When a discovery finds no eligible frame, the discovery cursor moves to (capture time of the newest frame of ANY session) minus this lag, so a long run of excluded frames is scanned
    // once instead of in every cycle. A frame is assumed to be stored within this many seconds of its capture time (1..3600).
    int    discovery_floor_lag_s = 30;
    // OVERLAPPING DISCOVERY. Proof of Play does not store frames in capture order (a checkpoint is stored about 0.4 s after its capture, the history frames just before it 1.4-2.5 s after theirs),
    // so a cursor at the newest discovered capture time would skip the late ones for good. Every cycle therefore rescans the last discovery_overlap_s seconds behind the cursor; frames
    // already seen are recognised by their identity (source type, kind, frame id) in a bounded recent set and by their progress records, and cost no pool slot and no dispatch slot.
    // A frame stored later than discovery_overlap_s behind the newest discovered capture time is still missed (documented limit). 0 = no overlap (the previous behaviour). 0..600.
    int    discovery_overlap_s = 15;
    double slow_frame_ms = 300;            // a frame slower than this is kept, with its own per-phase breakdown, in the bounded slow-frame log (1..60000)
    bool   legacy_newest_first_scan = false; // the first version's scheduler (newest queue_depth frames, scope applied afterwards). Kept for comparison and rollback only.
    int    poll_ms = 2000;
    int    backfill_pause_ms = 150;        // courtesy pause between backfill frames
    int    backoff_ms = 5000;              // after a model / database failure
    int    max_backfill_frames = 100;      // hard cap per request
    int    housekeeping_interval_s = 300;  // retention pruning + source reconciliation (0 = off)
    // Deferred space reclamation (secure_delete already zeroes deleted data; VACUUM only shrinks the file and costs ~2x the file size in card writes):
    // housekeeping vacuums at most every vacuum_min_interval_s, and only when the free pages are >= vacuum_min_free_ratio of the file and >= vacuum_min_free_bytes.
    double   vacuum_min_free_ratio = 0.25;
    uint64_t vacuum_min_free_bytes = 4ull << 20;
    int      vacuum_min_interval_s = 3600;   // 0 = never vacuum from housekeeping
    int    idle_unload_s = 120;            // release the models after this long without use (0 = keep loaded); they are reloaded lazily on the next frame or query
    int    max_attempts = 3;               // a frame that failed is retried by an explicit retry at most this many times unless it is reindexed explicitly
    int    reconcile_batch = 200;          // stored frames checked against the source per housekeeping pass
    FaceQualityConfig quality;
};

struct FaceBackfillRequest {
    int64_t start_utc_ms = 0, end_utc_ms = 0;      // frame capture time range (0 = unbounded)
    std::vector<int64_t> frame_ids;                // explicit frames of `kind` (the range is then ignored); each must belong to pop_session_id
    std::string kind = "history";                  // "history" | "checkpoint"
    std::string pop_session_id;                    // REQUIRED: the exact Proof-of-Play session whose frames may be processed (never a prefix; empty is refused, not "all")
    int    limit = 50;                             // clamped to [1, max_backfill_frames]
    // What to (re)process, always bounded by `limit`, never creating duplicate observations:
    //   new     frames with no progress record for the CURRENT model (the default; after a model change every frame is "new" again)
    //   retry   additionally frames whose last attempt for the current model failed (status error, or image_unavailable whose JPEG is back), up to max_attempts attempts
    //   reindex frames already processed for the current model: their observations for that model are replaced in one transaction
    enum class Mode { New, Retry, Reindex };
    Mode   mode = Mode::New;
    bool   retry_failed = false;                   // legacy spelling of mode == Retry
    bool   newest_first = true;
};

// Per-session view of the live scheduler (bounded: at most max_tracked_sessions entries; a forgotten session's numbers are gone). Counts since the service started.
struct FaceSessionStats {
    std::string session_id;
    uint64_t frames_discovered = 0;        // candidate frames of this session found by the scheduler
    uint64_t frames_indexed = 0;           // frames processed successfully (live or backfill), with or without faces
    uint64_t frames_with_faces = 0;        // of those: at least one face stored
    uint64_t frames_quality_rejected = 0;  // of those: faces were detected but every one failed a quality gate
    uint64_t frames_failed = 0;            // image expired / missing, decode or analysis failed
    uint64_t frames_pending = 0;           // waiting for a dispatch slot right now
    uint64_t frames_skipped_rate = 0;      // dropped or thinned because of the per-session or global pending limits (rate / queue capacity)
    uint64_t frames_expired = 0;           // dropped because they became older than stale_ttl_s
    uint64_t faces_indexed = 0, faces_rejected = 0;
    int64_t  first_seen_utc_ms = 0, last_indexed_utc_ms = 0;    // last_indexed: wall clock of the last successful index
};
// A frame whose end-to-end time exceeded slow_frame_ms, with where the time went (milliseconds per phase of THAT frame; queue waiting is not part of it). No image or biometric data.
struct FaceSlowFrame {
    int64_t utc_ms = 0; double total_ms = 0; std::string dominant_phase; double dominant_ms = 0;
    std::vector<std::pair<std::string, double>> phases;   // frame_lookup, jpeg_read, lock_wait, jpeg_decode, detect, align, embed, crop_encode, crop_write, db_statements, db_commit
};
// One phase of the per-frame pipeline: count over the service lifetime, percentiles and mean over the most recent samples (a ring of 512), maximum over the lifetime. Milliseconds.
struct FacePhaseStat {
    std::string name; uint64_t count = 0, window = 0; double p50 = 0, p95 = 0, p99 = 0, mean = 0, max = 0;
};

struct FaceIndexerStats {
    std::string state = "disabled";                // disabled|starting|idle|running|backoff|blocked|error|stopped
    std::string last_error;
    int64_t     last_error_utc_ms = 0;
    bool        biometric_blocked = false;         // real models loaded but persisting real embeddings is not approved
    bool        live_scan = false;
    int         frames_per_minute = 0, queue_depth = 0, queue_capacity = 0;
    uint64_t    frames_processed = 0, frames_with_faces = 0, faces_found = 0, faces_indexed = 0, faces_rejected = 0, faces_duplicate = 0;
    std::map<std::string, uint64_t> reject_reasons;                // this run
    uint64_t    frames_image_unavailable = 0, frames_failed = 0, skipped_stale = 0, dropped_queue_full = 0, frames_filtered = 0;   // frames_filtered: live frames outside session_prefixes (not processed, no progress row)
    uint64_t    frames_out_of_scope = 0;                           // frames refused by the per-frame scope check (backfill / explicit ids / any other route): not read, no progress row
    uint64_t    backfill_refused_scope = 0;                        // backfill requests refused (no session, invalid session, outside the configured scope)
    uint64_t    model_load_failures = 0;                           // consecutive failed model loads (reset by a success)
    bool        halted = false;                                    // approval / model allow-list / load-attempt limit: no frame is processed and no model is held
    std::string halted_kind, halted_reason;                        // approval | model_not_approved | model_load_failed
    uint64_t    detector_errors = 0, embedder_errors = 0, db_errors = 0;
    double      avg_detect_ms = 0, avg_align_ms = 0, avg_embed_ms = 0, avg_frame_total_ms = 0;   // moving averages (embed: per frame)
    int64_t     cursor_utc_ms = 0;
    std::string detector, embedder, aligner; bool synthetic = false; int dimension = 0; int64_t model_id = 0;
    std::string store_state;                       // "open" | the reason the display frame store is unavailable
    std::string backfill_state = "none";           // none|queued|running|done|cancelled|error
    int         backfill_total = 0, backfill_done = 0, backfill_indexed = 0, backfill_failed = 0;
    int64_t     backfill_started_utc_ms = 0, backfill_finished_utc_ms = 0;
    uint64_t    pruned_faces = 0, reconciled_removed_frames = 0;   // housekeeping totals
    uint64_t    pruned_progress = 0;                               // per-frame progress rows removed by retention (same horizon as the observations)
    uint64_t    frames_suppressed = 0;                             // frames skipped because their Proof-of-Play session was purged (tombstone)
    uint64_t    vacuums = 0;                                       // deferred VACUUMs run by housekeeping
    uint64_t    faces_replaced = 0, frames_reindexed = 0;            // explicit reindexing
    uint64_t    model_loads = 0, model_unloads = 0;                  // lazy loading / idle release
    bool        models_loaded = false;
    std::string detector_mode;                                       // identity of the detector application (part of the model identity)
    int64_t     last_housekeeping_utc_ms = 0;
    // fair scheduler
    uint64_t    frames_discovered = 0, frames_skipped_rate = 0, frames_expired = 0, sessions_evicted = 0, discovery_runs = 0, discovery_floor_advances = 0;
    uint64_t    frames_already_done = 0;                                // rescanned frames that already have a progress record (completed earlier, e.g. before a restart): never queued, never opened
    uint64_t    frames_shared_evidence = 0;                             // history frames that share a checkpoint's picture which was already (or is about to be) indexed: not indexed a second time
    uint64_t    discovery_rows = 0, discovery_rows_max = 0;             // rows returned by the scoped query (all cycles / the largest single cycle): the cost of the overlap rescan
    int         recent_tracked = 0;                                     // identities in the bounded recent set
    int         sessions_tracked = 0;
    std::vector<FaceSessionStats> sessions;                          // bounded, ordered by first sight
    std::vector<FacePhaseStat> phases;                               // see FaceIndexer phase names in docs/FACE_SEARCH_FAIR_SCHEDULER.md
    std::string scheduler = "fair";                                  // "fair" | "legacy"
    uint64_t    slow_frames = 0; double slow_frame_ms = 0;                       // frames over the threshold since the start; the last 16 of them with their phase breakdown
    std::vector<FaceSlowFrame> slow_log;
};

class FaceIndexer {
public:
    using DetectorFn = std::function<std::shared_ptr<FaceDetector>(std::string& why)>;
    using EmbedderFn = std::function<std::shared_ptr<FaceEmbedder>(std::string& why)>;

    // `index` and `display` must outlive the indexer. `display` must be a display (Proof-of-Play) source.
    FaceIndexer(FaceIndexerConfig cfg, FaceIndex& index, ObjectFrameSource& display, DetectorFn detector, std::shared_ptr<FaceAligner> aligner, EmbedderFn embedder);
    ~FaceIndexer();
    FaceIndexer(const FaceIndexer&) = delete;
    FaceIndexer& operator=(const FaceIndexer&) = delete;

    void start();                      // idempotent
    void stop();                       // idempotent; an in-flight frame finishes first

    bool request_backfill(const FaceBackfillRequest& r, std::string& err);
    void cancel_backfill();
    FaceIndexerStats stats() const;
    const FaceIndexerConfig& config() const { return cfg_; }

    // On-demand analysis for the dashboard (detect boxes, query embedding). Loads the models if needed and runs `fn` with the shared analyzer
    // under the same mutex as the worker. Returns false (why set) when the models are unavailable. `fn` must not block for long.
    // `refusal` (optional) is set to "approval" / "model_not_approved" / "model_load_failed" when the models are refused by policy rather than merely unavailable.
    bool with_analyzer(const std::function<void(FaceAnalyzer&)>& fn, std::string& why, std::string* refusal = nullptr);
    // True (kind and reason set) when real-model inference is refused: real models without approval, a model outside the allow-list, or too many failed loads.
    // Checked WITHOUT loading anything, so a caller can refuse before it reads a frame.
    bool halted(std::string& kind, std::string& reason) const;
    // The exact session scope check applied everywhere: true if frames of this session may be indexed under the configured scope.
    bool session_in_scope(const std::string& session_id) const;
    // Cost of the per-frame timing instrumentation: microseconds per frame to read the clock 9 times and record 14 phase samples, measured over `iterations` frames. Touches no real state.
    static double phase_recording_overhead_us(int iterations);
    // The embedding space / aligner the queries and the stored vectors must share (valid after the models loaded once).
    bool space(FaceSpace& out) const;
    int64_t model_id() const;

private:
    struct Impl;
    FaceIndexerConfig cfg_;
    std::unique_ptr<Impl> impl_;
};

} // namespace visualmemory

#endif // VISUALMEMORY_FACE_INDEXER_H
