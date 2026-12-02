// SPDX-License-Identifier: MIT
#include "visualmemory/face_indexer.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <deque>

namespace visualmemory {

namespace {
using Clock = std::chrono::steady_clock;
int64_t utc_now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }
double ema(double prev, double v) { return prev <= 0 ? v : prev * 0.8 + v * 0.2; }
constexpr const char* kCursorKey = "live_cursor_utc_ms";
// ---- per-phase timing: a fixed ring of the last 512 samples per phase (exact percentiles on request), lifetime count and maximum. One short lock per frame.
enum Phase { kDiscovery, kLookup, kJpegRead, kLockWait, kJpegDecode, kDetect, kAlign, kEmbed, kCropEncode, kCropWrite, kDbStatements, kDbCommit, kQueueWait, kInference, kStorage, kTotal, kPhaseCount };
const char* const kPhaseNames[kPhaseCount] = {"discovery", "frame_lookup", "jpeg_read", "lock_wait", "jpeg_decode", "detect", "align", "embed", "crop_encode", "crop_write", "db_statements", "db_commit", "queue_wait", "inference", "storage", "total"};
struct PhaseRing {
    static constexpr size_t N = 512;
    double v[N] = {}; uint64_t count = 0; double max = 0;
    void add(double x) { v[count % N] = x; ++count; if (x > max) max = x; }
    FacePhaseStat snap(const char* name) const {
        FacePhaseStat o; o.name = name; o.count = count; o.max = max;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(count, N)); o.window = n;
        if (n == 0) return o;
        std::vector<double> c(v, v + n); std::sort(c.begin(), c.end());
        auto q = [&](double f) { return c[std::min(n - 1, static_cast<size_t>(f * static_cast<double>(n)))]; };   // nearest-rank
        double sum = 0; for (double x : c) sum += x;
        o.p50 = q(0.50); o.p95 = q(0.95); o.p99 = q(0.99); o.mean = sum / static_cast<double>(n);
        return o;
    }
};
bool hash_listed(const std::vector<std::string>& list, const std::string& sha) {
    if (sha.empty()) return false;
    for (const auto& a : list) if (a.size() == sha.size() && std::equal(a.begin(), a.end(), sha.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); })) return true;
    return false;
}
// A scope session id is an exact id: 1..64 characters of [A-Za-z0-9._:@-] (no wildcard, whitespace or separator characters).
bool valid_scope_session(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '_' || c == ':' || c == '@' || c == '-')) return false;
    return true;
}
}

struct FaceIndexer::Impl {
    FaceIndexerConfig cfg;
    FaceIndex& index;
    ObjectFrameSource& src;
    DetectorFn detector_fn; EmbedderFn embedder_fn;
    std::shared_ptr<FaceAligner> aligner;

    struct Job { std::string kind; int64_t id; FaceBackfillRequest::Mode mode; std::string session;       // session: the exact session a backfill job is restricted to ("" for live jobs)
                 std::string lsid; int64_t cap = 0; Clock::time_point t_in{}; };                             // live jobs: the session the frame belongs to, its capture time, when it entered the pending pool

    mutable std::mutex mu;                     // queues, flags, stats
    std::condition_variable cv;
    std::deque<Job> q, bq;
    bool started = false, stopping = false;
    std::thread th;
    FaceIndexerStats st;

    bool bf_pending = false, bf_active = false, bf_cancel = false;
    FaceBackfillRequest bf_req;
    std::vector<Job> bf_ids; size_t bf_next = 0;

    // models: guarded by model_mu (worker AND on-demand dashboard analysis)
    mutable std::mutex model_mu;
    std::shared_ptr<FaceDetector> det;
    std::shared_ptr<FaceEmbedder> emb;
    std::unique_ptr<FaceAnalyzer> analyzer;
    int64_t model_id = 0;
    FaceSpace face_space;
    std::atomic<bool> blocked{false};          // halted for any reason (see halt_kind): the worker processes nothing and holds no model
    std::string halt_kind, halt_reason;        // guarded by model_mu
    int load_failures = 0; Clock::time_point next_load_try{};

    // fair scheduler state (worker thread only; published to st under mu)
    struct Pend { std::string kind; int64_t id = 0, cap = 0; Clock::time_point t_in{}; };
    struct Sess { std::string id; std::deque<Pend> pend; FaceSessionStats s; uint64_t seq = 0, dispatched = 0; Clock::time_point last_act{}; };
    std::map<std::string, Sess> sess; uint64_t sess_seq = 0; size_t pool_total = 0;
    int64_t disc_cursor = -1; Clock::time_point next_disc{};
    int64_t fresh_floor = -1;                                    // set when the cursor was created now (no persisted cursor): the overlap never reaches back before the start
    // Identities (kind, frame id) the scheduler has already handled, for as long as they can still be returned by the overlap rescan. A frame found again is dropped here at no cost.
    enum class RS { Pending, Dispatched, Dropped, Skipped };
    struct Rec { int64_t cap = 0; RS st = RS::Pending; };
    std::map<std::pair<std::string, int64_t>, Rec> recent;
    static constexpr size_t kRecentMax = 8192;
    void mark(const std::string& kind, int64_t id, RS st) { auto it = recent.find({kind, id}); if (it != recent.end()) it->second.st = st; }
    void prune_recent(int64_t behind_ms) {
        for (auto it = recent.begin(); it != recent.end();) { if (it->second.cap < behind_ms) it = recent.erase(it); else ++it; }
        while (recent.size() > kRecentMax) {                                       // hard bound: forget the oldest
            auto old = recent.begin(); for (auto it = recent.begin(); it != recent.end(); ++it) if (it->second.cap < old->second.cap) old = it;
            recent.erase(old);
        }
    }
    mutable std::mutex tm; PhaseRing ring[kPhaseCount];

    // worker-thread only
    int64_t cursor = -1, enq_cursor = -1;
    Clock::time_point next_due{}, last_open_try{}, last_housekeeping{};
    size_t reconcile_offset = 0;
    Clock::time_point last_vacuum_check{};
    Clock::time_point last_model_use = Clock::now();
    std::map<std::pair<std::string, int64_t>, int> fail_attempts;

    Impl(FaceIndexerConfig c, FaceIndex& i, ObjectFrameSource& s, DetectorFn d, std::shared_ptr<FaceAligner> a, EmbedderFn e)
        : cfg(std::move(c)), index(i), src(s), detector_fn(std::move(d)), embedder_fn(std::move(e)), aligner(std::move(a)) {
        cfg.frames_per_minute = std::clamp(cfg.frames_per_minute, 1, 600);
        cfg.queue_depth = std::clamp(cfg.queue_depth, 1, 64);
        cfg.max_backfill_frames = std::clamp(cfg.max_backfill_frames, 1, 500);
        cfg.poll_ms = std::clamp(cfg.poll_ms, 20, 60000);
        cfg.reconcile_batch = std::clamp(cfg.reconcile_batch, 1, 2000);
        cfg.quality.max_faces_per_frame = std::clamp(cfg.quality.max_faces_per_frame, 1, 64);
        cfg.max_model_load_attempts = std::clamp(cfg.max_model_load_attempts, 1, 20);
        cfg.model_load_backoff_ms = std::clamp(cfg.model_load_backoff_ms, 1, 300000);
        cfg.max_pending_per_session = std::clamp(cfg.max_pending_per_session, 1, cfg.queue_depth);
        cfg.max_tracked_sessions = std::clamp(cfg.max_tracked_sessions, 1, 64);
        cfg.stale_ttl_s = std::clamp(cfg.stale_ttl_s, 1, 86400);
        cfg.discovery_interval_ms = std::clamp(cfg.discovery_interval_ms, 50, 60000);
        cfg.discover_batch = std::clamp(cfg.discover_batch, 1, 1000);
        cfg.discovery_floor_lag_s = std::clamp(cfg.discovery_floor_lag_s, 1, 3600);
        cfg.discovery_overlap_s = std::clamp(cfg.discovery_overlap_s, 0, 600);
        cfg.slow_frame_ms = std::clamp(cfg.slow_frame_ms, 1.0, 60000.0); st.slow_frame_ms = cfg.slow_frame_ms;
        st.scheduler = cfg.legacy_newest_first_scan ? "legacy" : "fair";
        st.live_scan = cfg.live_scan; st.frames_per_minute = cfg.frames_per_minute; st.queue_capacity = cfg.queue_depth; st.store_state = "not opened yet";
    }

    void set_state(const std::string& s) { std::lock_guard<std::mutex> lk(mu); st.state = s; }
    void fail(const std::string& what, uint64_t FaceIndexerStats::*counter) {
        std::lock_guard<std::mutex> lk(mu);
        st.last_error = what; st.last_error_utc_ms = utc_now_ms();
        if (counter) ++(st.*counter);
    }
    bool wait_ms(int ms) { std::unique_lock<std::mutex> lk(mu); cv.wait_for(lk, std::chrono::milliseconds(std::max(1, ms)), [&] { return stopping; }); return !stopping; }
    bool is_stopping() { std::lock_guard<std::mutex> lk(mu); return stopping; }

    // The single scope rule: with a configured scope a frame is admitted only when its session id starts with a listed prefix (a frame without a session never is).
    bool in_scope(const std::string& sid) const {
        if (!cfg.session_filter) return true;
        if (sid.empty()) return false;
        for (const auto& p : cfg.session_prefixes) if (!p.empty() && sid.compare(0, p.size(), p) == 0) return true;
        return false;
    }

    // Stop using models for a reason that retrying cannot fix. Caller holds model_mu. Releases every model (and its NPU context) first.
    void halt_locked(const std::string& kind, const std::string& reason) {
        const bool had = analyzer || det || emb;
        analyzer.reset(); det.reset(); emb.reset();
        halt_kind = kind; halt_reason = reason; blocked = true;
        std::lock_guard<std::mutex> lk(mu);
        if (had) ++st.model_unloads;
        st.models_loaded = false; st.halted = true; st.halted_kind = kind; st.halted_reason = reason; st.biometric_blocked = kind == "approval";
        st.last_error = reason; st.last_error_utc_ms = utc_now_ms();
    }
    // Policy that is known WITHOUT loading anything.
    bool policy_refused_locked(std::string& why) {
        if (blocked) { why = halt_reason; return true; }
        if (cfg.real_models && !index.config().allow_real_biometrics) {
            halt_locked("approval", "persisting real face embeddings is not approved (allow_real_biometrics is false); no real model is loaded and no frame is processed");
            why = halt_reason; return true;
        }
        return false;
    }
    void note_load_failure_locked(const std::string& w) {
        ++load_failures;
        const int64_t back = std::min<int64_t>(300000, static_cast<int64_t>(cfg.model_load_backoff_ms) << std::min(load_failures - 1, 10));
        next_load_try = Clock::now() + std::chrono::milliseconds(back);
        { std::lock_guard<std::mutex> lk(mu); st.model_load_failures = static_cast<uint64_t>(load_failures); }
        if (load_failures >= cfg.max_model_load_attempts)
            halt_locked("model_load_failed", "the face models failed to load " + std::to_string(load_failures) + " times (last: " + w + "); not retrying until the service is restarted");
    }

    // Caller holds model_mu. Loads the models (lazily) and registers their identity in faces.db. `attempted` is set when a load was really tried (not merely gated).
    bool ensure_models_locked(std::string& why, bool* attempted = nullptr) {
        if (attempted) *attempted = false;
        if (det && det->ready() && emb && emb->ready() && analyzer && model_id > 0) return true;
        if (policy_refused_locked(why)) return false;
        if (load_failures > 0 && Clock::now() < next_load_try) {
            why = "face models failed to load; next attempt in " + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(next_load_try - Clock::now()).count() + 1) + " s";
            return false;
        }
        if (attempted) *attempted = true;
        std::string w;
        auto load_fail = [&](const std::string& m) { why = m; analyzer.reset(); note_load_failure_locked(m); if (blocked) why = halt_reason; return false; };
        if (!det || !det->ready()) { det = detector_fn ? detector_fn(w) : nullptr; if (!det || !det->ready()) { const std::string m = "face detector unavailable: " + (det ? det->last_error() : w); det.reset(); return load_fail(m); } }
        if (!emb || !emb->ready()) { emb = embedder_fn ? embedder_fn(w) : nullptr; if (!emb || !emb->ready()) { const std::string m = "face embedder unavailable: " + (emb ? emb->last_error() : w); emb.reset(); return load_fail(m); } }
        if (!aligner) { why = "no face aligner"; return false; }
        if (emb->input_size() != aligner->output_size()) { why = "aligner output (" + std::to_string(aligner->output_size()) + " px) does not match the embedder input (" + std::to_string(emb->input_size()) + " px)"; return false; }
        const EmbeddingSpec sp = emb->spec();
        const bool synthetic = det->is_mock() || emb->is_mock();
        if (!synthetic) {      // a real model: must be on the approved list (by file hash, per role) and approved for persisting embeddings; otherwise it is released at once
            const std::string dsha = det->id().sha256;
            if (!hash_listed(cfg.approved_detector_sha256, dsha)) { halt_locked("model_not_approved", "the face detector (sha256 " + (dsha.empty() ? std::string("unknown") : dsha) + ") is not in the approved model list (visual_memory.faces.approved_detector_sha256); it was released"); why = halt_reason; return false; }
            if (!hash_listed(cfg.approved_embedder_sha256, sp.model_sha256)) { halt_locked("model_not_approved", "the face embedder (sha256 " + (sp.model_sha256.empty() ? std::string("unknown") : sp.model_sha256) + ") is not in the approved model list (visual_memory.faces.approved_embedder_sha256); it was released"); why = halt_reason; return false; }
            if (!index.config().allow_real_biometrics) { halt_locked("approval", "persisting real face embeddings is not approved (allow_real_biometrics is false); the models were released and no frame is processed"); why = halt_reason; return false; }
        }
        std::string e;
        if (!index.is_open() && !index.open(e)) { why = "faces.db unavailable: " + e; return false; }
        int64_t mid = 0;
        if (!index.register_model(det->id(), det->mode_tag(), {sp.model_name, sp.model_version, sp.model_sha256}, aligner->name(), sp, synthetic, mid, e)) { why = "face model registration failed: " + e; return false; }
        model_id = mid;
        face_space.embedding = sp; face_space.aligner = aligner->name();
        analyzer = std::make_unique<FaceAnalyzer>(*det, *aligner, *emb, cfg.quality);
        load_failures = 0;
        std::lock_guard<std::mutex> lk(mu);
        st.detector = det->id().name + " " + det->id().version; st.embedder = sp.model_name + " " + sp.model_version; st.aligner = aligner->name(); st.model_load_failures = 0;
        last_model_use = Clock::now();
        st.synthetic = synthetic; st.dimension = sp.dimension; st.model_id = mid; st.biometric_blocked = false; st.detector_mode = det->mode_tag(); st.models_loaded = true; ++st.model_loads;
        return true;
    }
    bool ensure_models() {
        std::lock_guard<std::mutex> lk(model_mu); std::string why; bool attempted = false;
        if (ensure_models_locked(why, &attempted)) return true;
        if (attempted && !blocked) fail(why, why.find("detector") != std::string::npos ? &FaceIndexerStats::detector_errors : &FaceIndexerStats::embedder_errors);
        else if (!attempted && !blocked) { std::lock_guard<std::mutex> l2(mu); st.last_error = why; st.last_error_utc_ms = utc_now_ms(); }
        return false;
    }

    // Releases the models (and their NPU contexts) but keeps the registered identity; they are reloaded lazily by the next frame or dashboard query.
    void unload_models_locked() {
        analyzer.reset(); det.reset(); emb.reset();
        std::lock_guard<std::mutex> lk(mu); st.models_loaded = false; ++st.model_unloads;
    }

    bool source_ok() {
        std::string e;
        if (src.ensure_open(e)) { std::lock_guard<std::mutex> lk(mu); st.store_state = "open"; return true; }
        if (last_open_try != Clock::time_point{} && ms_since(last_open_try) < 2000) return false;
        last_open_try = Clock::now();
        { std::lock_guard<std::mutex> lk(mu); st.store_state = e; }
        fail("display frame store unavailable: " + e, nullptr);
        return false;
    }

    void init_cursor() {
        if (cursor >= 0) return;
        std::string v;
        if (index.get_meta(kCursorKey, v)) { try { cursor = std::stoll(v); } catch (...) { cursor = -1; } }
        if (cursor < 0) { cursor = utc_now_ms(); fresh_floor = cursor; index.set_meta(kCursorKey, std::to_string(cursor)); }   // nothing older is touched automatically
        enq_cursor = cursor;
        std::lock_guard<std::mutex> lk(mu); st.cursor_utc_ms = cursor;
    }

    // ---- phase timing ----
    void rec(Phase p, double ms) { std::lock_guard<std::mutex> lk(tm); ring[p].add(ms); }
    void rec_frame(const double (&v)[kPhaseCount], uint32_t mask) {
        std::lock_guard<std::mutex> lk(tm);
        for (int i = 0; i < kPhaseCount; ++i) if (mask & (1u << i)) ring[i].add(v[i]);
    }
    void phase_snapshot(std::vector<FacePhaseStat>& out) const {
        std::lock_guard<std::mutex> lk(tm);
        out.clear(); for (int i = 0; i < kPhaseCount; ++i) out.push_back(ring[i].snap(kPhaseNames[i]));
    }

    // ---- FAIR LIVE SCHEDULER (worker thread) ----
    // Candidates come from the source ALREADY restricted to the scope, oldest first. They wait in bounded per-session pending lists (at most max_pending_per_session each, queue_depth in
    // total) and are dispatched one per 60/frames_per_minute seconds from the session with the fewest dispatches (ties: the session seen first). Memory is O(max_tracked_sessions x
    // max_pending_per_session); each decision is O(sessions).
    using Key = std::pair<size_t, uint64_t>;                                     // (pending, dispatched): how much of the pool a session holds, how much service it has had
    static Key key_of(const Sess& x) { return {x.pend.size(), x.dispatched}; }

    Sess* track(const std::string& sid) {
        auto it = sess.find(sid);
        if (it != sess.end()) return &it->second;
        if (static_cast<int>(sess.size()) >= cfg.max_tracked_sessions) {          // forget the least recently active session (one without pending frames first)
            const Sess* v = nullptr;
            for (const auto& kv : sess) {
                const Sess& x = kv.second;
                if (!v) { v = &x; continue; }
                const bool xe = x.pend.empty(), ve = v->pend.empty();
                if (xe != ve) { if (xe) v = &x; continue; }                                  // a session with nothing pending first
                const bool xs = x.dispatched > 0, vs = v->dispatched > 0;
                if (xs != vs) { if (xs) v = &x; continue; }                                  // then one that has already been served (never one that is still waiting for its first frame)
                if (x.last_act < v->last_act || (x.last_act == v->last_act && x.seq < v->seq)) v = &x;
            }
            if (v) {
                const uint64_t n = v->pend.size(); pool_total -= n; const std::string vid = v->id;
                for (const auto& pd : v->pend) mark(pd.kind, pd.id, RS::Dropped);
                { std::lock_guard<std::mutex> lk(mu); st.frames_expired += n; st.skipped_stale += n; ++st.sessions_evicted; }
                sess.erase(vid);
            }
        }
        Sess& n = sess[sid]; n.id = sid; n.s.session_id = sid; n.seq = ++sess_seq; n.s.first_seen_utc_ms = utc_now_ms(); n.last_act = Clock::now();
        return &n;
    }
    // Drops ONE pending frame of a session so that its remaining frames stay spread over the session's time: the first and the last are kept, the interior frame with the
    // smallest neighbour gap goes (with two or fewer frames the oldest goes). Counted as skipped because of the rate / queue limits.
    void drop_one(Sess& s) {
        auto& p = s.pend; if (p.empty()) return;
        size_t k = 0;
        if (p.size() > 2) { int64_t best = INT64_MAX; for (size_t i = 1; i + 1 < p.size(); ++i) { const int64_t g = p[i + 1].cap - p[i - 1].cap; if (g < best) { best = g; k = i; } } }
        mark(p[k].kind, p[k].id, RS::Dropped);
        p.erase(p.begin() + static_cast<std::ptrdiff_t>(k)); --pool_total; ++s.s.frames_skipped_rate;
        std::lock_guard<std::mutex> lk(mu); ++st.frames_skipped_rate;
    }
    bool pool_add(Sess& s, Pend pd) {                                              // false: the arrival itself was turned away
        bool own = false;
        if (static_cast<int>(pool_total) >= cfg.queue_depth) {                    // the pool is full: make room fairly, or turn the arrival away
            Sess* v = nullptr;                                                     // the session holding the most pool relative to its service; a session whose single pending frame has never been served is protected
            for (auto& kv : sess) {
                Sess& x = kv.second;
                if (x.pend.empty() || (&x != &s && x.pend.size() == 1 && x.dispatched == 0)) continue;
                if (!v || key_of(x) > key_of(*v) || (key_of(x) == key_of(*v) && x.seq < v->seq)) v = &x;
            }
            if (v == &s) own = true;                                               // thin the arriving session itself (below)
            else if (v && key_of(*v) > key_of(s)) { drop_one(*v); std::lock_guard<std::mutex> lk(mu); ++st.dropped_queue_full; }
            else { ++s.s.frames_skipped_rate; std::lock_guard<std::mutex> lk(mu); ++st.frames_skipped_rate; ++st.dropped_queue_full; return false; }
        }
        (void)own;
        s.pend.push_back(std::move(pd)); ++pool_total;
        while (s.pend.size() > static_cast<size_t>(cfg.max_pending_per_session) || static_cast<int>(pool_total) > cfg.queue_depth) drop_one(s);
        return true;
    }
    void expire_stale() {
        const int64_t cut = utc_now_ms() - static_cast<int64_t>(cfg.stale_ttl_s) * 1000;
        uint64_t n = 0;
        for (auto& kv : sess) { Sess& x = kv.second; while (!x.pend.empty() && x.pend.front().cap < cut) { mark(x.pend.front().kind, x.pend.front().id, RS::Dropped); x.pend.pop_front(); --pool_total; ++x.s.frames_expired; ++n; } }
        if (n) { std::lock_guard<std::mutex> lk(mu); st.frames_expired += n; st.skipped_stale += n; }
    }
    void publish_sessions() {
        std::vector<const Sess*> v; for (const auto& kv : sess) v.push_back(&kv.second);
        std::sort(v.begin(), v.end(), [](const Sess* a, const Sess* b) { return a->seq < b->seq; });
        std::lock_guard<std::mutex> lk(mu);
        st.sessions.clear();
        for (const Sess* x : v) { FaceSessionStats o = x->s; o.frames_pending = x->pend.size(); st.sessions.push_back(std::move(o)); }
        st.sessions_tracked = static_cast<int>(sess.size()); st.recent_tracked = static_cast<int>(recent.size());
        if (!cfg.legacy_newest_first_scan) st.queue_depth = static_cast<int>(pool_total);
    }
    // Which session gets the next slot, and its oldest pending frame. A frame that already has a progress record (e.g. indexed meanwhile by a backfill) is dropped without spending the slot.
    bool select_next(Job& out) {
        for (;;) {
            Sess* best = nullptr;
            for (auto& kv : sess) {
                Sess& x = kv.second; if (x.pend.empty()) continue;
                if (!best || x.dispatched < best->dispatched || (x.dispatched == best->dispatched && x.seq < best->seq)) best = &x;
            }
            if (!best) return false;
            Pend pd = best->pend.front(); best->pend.pop_front(); --pool_total; mark(pd.kind, pd.id, RS::Dispatched);
            FaceFrameProgress pr;
            if (model_id > 0 && index.get_progress("display", pd.kind, pd.id, model_id, pr)) continue;
            ++best->dispatched; best->last_act = Clock::now();
            out = Job{pd.kind, pd.id, FaceBackfillRequest::Mode::New, std::string(), best->id, pd.cap, pd.t_in};
            return true;
        }
    }
    void requeue_live(const Job& j) {                                              // a failed dispatch (model / database back-off): the frame goes back to the front of its session
        Sess* s = track(j.lsid); if (s->dispatched) --s->dispatched;
        s->pend.push_front({j.kind, j.id, j.cap, j.t_in}); ++pool_total; mark(j.kind, j.id, RS::Pending);
    }
    void session_note(const std::string& sid, bool ok, int found, int indexed, int rejected) {   // outcome of a processed frame (live or backfill)
        Sess* s = track(sid); s->last_act = Clock::now();
        if (!ok) { ++s->s.frames_failed; return; }
        ++s->s.frames_indexed; s->s.faces_indexed += static_cast<uint64_t>(indexed); s->s.faces_rejected += static_cast<uint64_t>(rejected);
        if (indexed > 0) ++s->s.frames_with_faces; else if (found > 0) ++s->s.frames_quality_rejected;
        s->s.last_indexed_utc_ms = utc_now_ms();
    }
    int64_t live_cursor(int64_t capture) const {                                   // the persisted cursor: everything at or before it is resolved (indexed, dropped or expired)
        if (cfg.legacy_newest_first_scan) return std::max(cursor, capture);
        int64_t c = disc_cursor >= 0 ? disc_cursor : cursor;
        for (const auto& kv : sess) if (!kv.second.pend.empty()) c = std::min(c, kv.second.pend.front().cap - 1);
        return std::max(cursor, c);
    }
    void persist_jump_if_due() {                                                   // a restart after a long excluded-only period must not rescan all of it: persist the jumped cursor once it is 60 s of capture time ahead of the stored one
        const int64_t c = live_cursor(0);                                          // never beyond a pending frame
        if (c - cursor >= 60000) { cursor = c; index.set_meta(kCursorKey, std::to_string(cursor)); std::lock_guard<std::mutex> lk(mu); st.cursor_utc_ms = cursor; }
    }
    void discover_live() {
        if (!cfg.live_scan) return;
        const auto now = Clock::now();
        if (next_disc != Clock::time_point{} && now < next_disc) return;
        next_disc = now + std::chrono::milliseconds(cfg.discovery_interval_ms);
        if (!source_ok()) return;
        init_cursor();
        if (disc_cursor < 0) disc_cursor = cursor;
        expire_stale();
        const auto t0 = Clock::now();
        const int64_t ov = static_cast<int64_t>(cfg.discovery_overlap_s) * 1000;
        int64_t lo = disc_cursor - ov;                                              // the overlap window: late-stored frames captured up to ov ms behind the newest discovered one are still found
        bool clamped = false; if (fresh_floor >= 0 && lo < fresh_floor) { lo = fresh_floor; clamped = true; }
        prune_recent(lo - 2000);
        int64_t from = (ov > 0 && !clamped) ? lo - 1 : lo;                          // strictly after `from`
        bool new_row = false, more = false; uint64_t rows = 0;                      // new_row: a row the scheduler had not handled yet; more: the window holds more than the pages read
        for (int page = 0; page < 8; ++page) {                                      // a window holding more than one batch is read in pages (bounded)
            uint64_t total = 0;
            auto recs = src.list_scoped_after(from, cfg.session_filter ? &cfg.session_prefixes : nullptr, cfg.discover_batch, &total);
            const bool full = static_cast<int>(recs.size()) >= cfg.discover_batch;
            if (full && recs.size() > 1 && recs.front().capture_utc_ms != recs.back().capture_utc_ms) {   // a full batch never ends inside one timestamp
                const int64_t last = recs.back().capture_utc_ms; size_t n = recs.size(); while (n > 1 && recs[n - 1].capture_utc_ms == last) --n; recs.resize(n);
            }
            rows += recs.size();
            for (const auto& f : recs) {
                disc_cursor = std::max(disc_cursor, f.capture_utc_ms);
                const std::pair<std::string, int64_t> key{f.kind, f.id};
                if (recent.count(key)) continue;                                                                            // already handled: costs nothing
                auto remember = [&](RS st2) { recent[key] = Rec{f.capture_utc_ms, st2}; new_row = true; };
                if (!in_scope(f.session_id)) { remember(RS::Skipped); std::lock_guard<std::mutex> lk(mu); ++st.frames_filtered; continue; }   // defensive: the source already filtered
                if (!f.image_available) continue;                                                                           // no picture (yet): not remembered, so a later rescan can still pick it up
                if (!f.session_id.empty() && index.session_suppressed(f.session_id)) { remember(RS::Skipped); std::lock_guard<std::mutex> lk(mu); ++st.frames_suppressed; continue; }
                if (index.frame_has_progress("display", f.kind, f.id)) { remember(RS::Skipped); std::lock_guard<std::mutex> lk(mu); ++st.frames_already_done; continue; }   // completed earlier (e.g. before a restart)
                if (f.kind == "history" && f.linked_evidence_id > 0) {                                                      // shares a checkpoint's picture: one observation per picture
                    const auto e = recent.find({"checkpoint", f.linked_evidence_id});
                    const bool shared = (e != recent.end() && (e->second.st == RS::Pending || e->second.st == RS::Dispatched)) || index.frame_has_progress("display", "checkpoint", f.linked_evidence_id);
                    if (shared) { remember(RS::Skipped); std::lock_guard<std::mutex> lk(mu); ++st.frames_shared_evidence; continue; }
                }
                Sess* sp = track(f.session_id); sp->last_act = now; ++sp->s.frames_discovered;
                { std::lock_guard<std::mutex> lk(mu); ++st.frames_discovered; }
                const bool admitted = pool_add(*sp, Pend{f.kind, f.id, f.capture_utc_ms, Clock::now()});
                remember(admitted ? RS::Pending : RS::Dropped);
            }
            if (!full || recs.empty()) break;
            if (page == 7) more = true;                                             // page budget exhausted with rows still to read: never jump past them
            from = recs.back().capture_utc_ms;
        }
        { std::lock_guard<std::mutex> lk(mu); st.discovery_rows += rows; st.discovery_rows_max = std::max<uint64_t>(st.discovery_rows_max, rows); }
        if (!new_row && !more) {                                                    // nothing NEW in the window (it may hold rows that were already handled): do not rescan the rows behind it in every cycle
            const int64_t nm = src.newest_capture_ms();                            // newest stored frame of any session (one index probe)
            const int64_t target = nm - static_cast<int64_t>(cfg.discovery_floor_lag_s) * 1000;
            if (nm > 0 && target > disc_cursor) {                                   // the window then starts at newest - floor lag - overlap; pending frames live in the pool and hold the persisted cursor back (live_cursor)
                disc_cursor = target; { std::lock_guard<std::mutex> lk(mu); ++st.discovery_floor_advances; }
                persist_jump_if_due();
            }
        }
        { std::lock_guard<std::mutex> lk(mu); ++st.discovery_runs; }
        rec(kDiscovery, ms_since(t0));
        publish_sessions();
    }

    // ---- queue feeding ----
    void start_backfill_if_pending() {
        FaceBackfillRequest r;
        { std::lock_guard<std::mutex> lk(mu); if (!bf_pending || bf_active) return; r = bf_req; }
        auto finish_err = [&](const std::string& why) {
            std::lock_guard<std::mutex> lk(mu);
            bf_pending = false; st.backfill_state = "error"; st.backfill_finished_utc_ms = utc_now_ms(); st.last_error = why; st.last_error_utc_ms = utc_now_ms();
        };
        if (!source_ok()) { finish_err("backfill: the display frame store is not available"); return; }
        if (!ensure_models()) { finish_err("backfill: face models unavailable (" + st.last_error + ")"); return; }
        std::vector<Job> ids;
        const std::string kind = r.kind == "checkpoint" ? "checkpoint" : "history";
        const FaceBackfillRequest::Mode mode = r.retry_failed && r.mode == FaceBackfillRequest::Mode::New ? FaceBackfillRequest::Mode::Retry : r.mode;
        if (!r.frame_ids.empty()) {
            for (int64_t id : r.frame_ids) {
                if (id <= 0 || static_cast<int>(ids.size()) >= r.limit) continue;
                ObjSrcFrame sf;                                                                 // metadata only: the picture is not opened
                if (!src.get(kind, id, sf) || sf.session_id != r.pop_session_id || !in_scope(sf.session_id)) { std::lock_guard<std::mutex> lk(mu); ++st.frames_out_of_scope; continue; }
                ids.push_back({kind, id, mode, r.pop_session_id});
            }
        } else {
            const int window = std::min(r.limit * 20 + 200, 5000);
            for (const auto& f : src.list_range(r.start_utc_ms, r.end_utc_ms, window, r.newest_first)) {
                if (static_cast<int>(ids.size()) >= r.limit) break;
                if (!f.image_available) continue;
                if (f.session_id != r.pop_session_id || !in_scope(f.session_id)) continue;      // exact session only (never a prefix); the scope is re-checked per frame
                if (!f.session_id.empty() && index.session_suppressed(f.session_id)) continue;       // purged session: never a candidate (does not consume the limit)
                FaceFrameProgress p;
                const bool seen = index.get_progress("display", f.kind, f.id, model_id, p);
                if (mode == FaceBackfillRequest::Mode::New && seen) continue;
                if (mode == FaceBackfillRequest::Mode::Retry && seen && (p.status == "ok" || p.attempts >= cfg.max_attempts)) continue;
                ids.push_back({f.kind, f.id, mode, r.pop_session_id});
            }
        }
        std::lock_guard<std::mutex> lk(mu);
        if (!bf_pending) return;
        bf_pending = false; bf_ids = std::move(ids); bf_next = 0; bf_active = true; bf_cancel = false;
        st.backfill_state = bf_ids.empty() ? "done" : "running";
        st.backfill_total = static_cast<int>(bf_ids.size()); st.backfill_done = st.backfill_indexed = st.backfill_failed = 0;
        st.backfill_started_utc_ms = utc_now_ms(); st.backfill_finished_utc_ms = bf_ids.empty() ? utc_now_ms() : 0;
        if (bf_ids.empty()) bf_active = false;
    }

    void refill_backfill() {
        std::lock_guard<std::mutex> lk(mu);
        if (!bf_active) return;
        if (bf_cancel) { bf_next = bf_ids.size(); bq.clear(); }
        while (bf_next < bf_ids.size() && static_cast<int>(bq.size()) < cfg.queue_depth) bq.push_back(bf_ids[bf_next++]);
        if (bf_next >= bf_ids.size() && bq.empty()) { bf_active = false; st.backfill_state = bf_cancel ? "cancelled" : "done"; st.backfill_finished_utc_ms = utc_now_ms(); }
    }

    void refill_live() {
        if (!cfg.live_scan) return;
        { std::lock_guard<std::mutex> lk(mu); if (!q.empty()) return; }
        if (!source_ok()) return;
        init_cursor();
        uint64_t total = 0;
        const auto recs = src.list_after(enq_cursor, cfg.queue_depth, &total);       // newest first
        std::lock_guard<std::mutex> lk(mu);
        if (recs.empty()) { st.queue_depth = 0; return; }
        if (total > recs.size()) st.skipped_stale += total - recs.size();            // behind: sampled out (the newest are taken)
        for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
            if (!in_scope(it->session_id)) { ++st.frames_filtered; enq_cursor = std::max<int64_t>(enq_cursor, it->capture_utc_ms); continue; }   // outside the scope: skipped without being read
            if (static_cast<int>(q.size()) >= cfg.queue_depth) { ++st.dropped_queue_full; continue; }
            q.push_back({it->kind, it->id, FaceBackfillRequest::Mode::New, std::string()});
            enq_cursor = std::max<int64_t>(enq_cursor, it->capture_utc_ms);
        }
        st.queue_depth = static_cast<int>(q.size());
    }

    // ---- one frame ----
    enum class Outcome { Done, Backoff };

    Outcome process(const Job& job, bool backfill) {
        const auto t0 = Clock::now();
        auto bf_done = [&](bool failed) { if (backfill) { std::lock_guard<std::mutex> lk(mu); ++st.backfill_done; if (failed) ++st.backfill_failed; } };
        FaceFrameProgress old;
        const bool seen = index.get_progress("display", job.kind, job.id, model_id, old);
        const bool reindex = job.mode == FaceBackfillRequest::Mode::Reindex;
        if (seen && !reindex) {          // already handled for this model: only an explicit retry of a failed frame (bounded by max_attempts) goes on
            const bool retry_ok = job.mode == FaceBackfillRequest::Mode::Retry && old.status != "ok" && old.attempts < cfg.max_attempts;
            if (!retry_ok) { bf_done(false); return Outcome::Done; }
        }
        FaceFrameProgress prog; prog.source_type = "display"; prog.source_kind = job.kind; prog.frame_id = job.id; prog.model_id = model_id; prog.processed_utc_ms = utc_now_ms();

        ObjSrcFrame sf;
        const bool scoped = cfg.session_filter || !job.session.empty();
        if (!src.get(job.kind, job.id, sf)) {
            if (scoped) { { std::lock_guard<std::mutex> lk(mu); ++st.frames_out_of_scope; } bf_done(false); return Outcome::Done; }   // its session is unknown: under a scope it is not recorded
            prog.status = "error"; prog.error = "unknown frame"; index.record_progress(prog);
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_failed; } bf_done(true); return Outcome::Done;
        }
        prog.capture_utc_ms = sf.capture_utc_ms; prog.pop_session_id = sf.session_id;
        auto advance_cursor = [&] {
            if (backfill) return;
            cursor = live_cursor(prog.capture_utc_ms); index.set_meta(kCursorKey, std::to_string(cursor));
            std::lock_guard<std::mutex> lk(mu); st.cursor_utc_ms = cursor;
        };
        // SCOPE, enforced here for every route (live, backfill, retry, reindex, explicit ids): a frame outside the configured scope, or outside the exact session a backfill
        // was restricted to, is neither read nor analysed and leaves no observation and no progress row.
        if (!in_scope(sf.session_id) || (!job.session.empty() && sf.session_id != job.session)) {
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_out_of_scope; }
            bf_done(false); advance_cursor(); return Outcome::Done;
        }
        // A purged session stays suppressed: its source frames may still exist (a face purge never deletes Proof-of-Play evidence), and indexing them again would
        // re-create the face data that was just deleted. Nothing is read, analysed or written (not even a progress row).
        if (!sf.session_id.empty() && index.session_suppressed(sf.session_id)) {
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_suppressed; }
            bf_done(false); advance_cursor(); return Outcome::Done;
        }
        // SHARED EVIDENCE: a history instant that reuses a checkpoint's picture has the same pixels as the checkpoint. When the checkpoint was already indexed, indexing the history frame again
        // would store a second embedding of the same picture: it is recorded as handled (no faces, no analysis) instead. An explicit reindex is exempt.
        if (job.mode != FaceBackfillRequest::Mode::Reindex && sf.kind == "history" && sf.linked_evidence_id > 0 && index.frame_has_progress("display", "checkpoint", sf.linked_evidence_id)) {
            prog.status = "ok"; prog.error = "shared evidence: this history frame uses the picture of checkpoint #" + std::to_string(sf.linked_evidence_id) + ", already indexed under that checkpoint"; index.record_progress(prog);
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_shared_evidence; } bf_done(false); advance_cursor(); return Outcome::Done;
        }
        const double t_lookup = ms_since(t0);                                        // progress + frame-metadata reads (SQLite) before the picture is opened
        std::vector<uint8_t> jpeg; std::string err;
        const auto tr = Clock::now();
        const int rc = sf.image_available ? src.read_jpeg(job.kind, job.id, jpeg, err) : 2;
        const double t_read = ms_since(tr);
        if (rc != 0) {
            prog.status = "image_unavailable"; prog.error = rc == 2 ? "frame image has expired" : "frame image missing"; index.record_progress(prog);
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_image_unavailable; } session_note(sf.session_id, false, 0, 0, 0); bf_done(true); advance_cursor(); return Outcome::Done;
        }
        FaceAnalysis an; FaceAnalyzer::Status as; double t_lock = 0;
        {
            const auto tl = Clock::now();
            std::lock_guard<std::mutex> ml(model_mu);
            t_lock = ms_since(tl);
            std::string why;
            if (!analyzer || !ensure_models_locked(why)) { if (!blocked) fail(why.empty() ? "face models unavailable" : why, &FaceIndexerStats::detector_errors); return Outcome::Backoff; }
            as = analyzer->analyze_jpeg(jpeg, an, err, true);
            last_model_use = Clock::now();
        }
        const auto fkey = std::make_pair(job.kind, job.id);
        if (as == FaceAnalyzer::Status::DecodeFailed) {
            prog.status = "error"; prog.error = "decode failed: " + err; index.record_progress(prog);
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_failed; } session_note(sf.session_id, false, 0, 0, 0); bf_done(true); advance_cursor(); return Outcome::Done;
        }
        if (as != FaceAnalyzer::Status::Ok) {
            fail(err, as == FaceAnalyzer::Status::DetectorFailed ? &FaceIndexerStats::detector_errors : &FaceIndexerStats::embedder_errors);
            if (fail_attempts.size() > 256) fail_attempts.clear();
            if (++fail_attempts[fkey] < 3) return Outcome::Backoff;       // a failing model must not poison frames; only a frame failing on its own is recorded
            fail_attempts.erase(fkey);
            prog.status = "error"; prog.error = "analysis failed after 3 attempts: " + err; index.record_progress(prog);
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_failed; } session_note(sf.session_id, false, 0, 0, 0); bf_done(true); advance_cursor(); return Outcome::Done;
        }
        fail_attempts.erase(fkey);

        if (an.invalid_embeddings > 0 || an.invalid_detections > 0) {     // refused model outputs: counted and visible, the frame is still recorded with the per-face reasons
            std::lock_guard<std::mutex> lk(mu); st.embedder_errors += static_cast<uint64_t>(an.invalid_embeddings); st.detector_errors += static_cast<uint64_t>(an.invalid_detections);
        }
        std::vector<FaceToStore> stores;
        for (const auto& o : an.faces) {
            if (!o.accepted) { ++prog.faces_rejected; ++prog.reject_reasons[o.reject_reason]; continue; }
            FaceToStore f; f.face = o.face; f.align = o.aligned.transform; f.quality = o.quality; f.embedding = o.embedding; f.crop_jpeg = o.crop_jpeg; f.crop_width = o.crop_width; f.crop_height = o.crop_height;
            stores.push_back(std::move(f));
        }
        prog.faces_found = static_cast<int>(an.faces.size()); prog.status = "ok";
        const int64_t new_cursor = backfill ? -1 : live_cursor(prog.capture_utc_ms);
        const FaceIndexResult fr = index.index_frame(sf, model_id, stores, prog, backfill ? std::string() : std::string(kCursorKey), backfill ? std::string() : std::to_string(new_cursor), reindex);
        using C = FaceIndexResult::Code;
        if (fr.code == C::BiometricNotApproved) { std::lock_guard<std::mutex> ml(model_mu); halt_locked("approval", fr.message); return Outcome::Backoff; }
        if (fr.code == C::InvalidVector) { fail("face embedding rejected: " + fr.message, &FaceIndexerStats::embedder_errors); return Outcome::Backoff; }
        if (fr.code == C::DatabaseError || fr.code == C::NotOpen || fr.code == C::ModelMismatch) { fail("face index write failed: " + fr.message, &FaceIndexerStats::db_errors); return Outcome::Backoff; }
        if (fr.code == C::SessionSuppressed) {   // a purge committed while this frame was being analysed: the refusal is the intended outcome, not an error
            { std::lock_guard<std::mutex> lk(mu); ++st.frames_suppressed; }
            bf_done(false); advance_cursor(); return Outcome::Done;
        }
        if (fr.code != C::Indexed) { fail("face index rejected the frame: " + fr.message, &FaceIndexerStats::db_errors); { std::lock_guard<std::mutex> lk(mu); ++st.frames_failed; } bf_done(true); advance_cursor(); return Outcome::Done; }
        if (!backfill) { cursor = new_cursor; std::lock_guard<std::mutex> lk(mu); st.cursor_utc_ms = cursor; }
        const double total_ms = ms_since(t0);
        {   // per-phase timings of this frame (milliseconds): inference = detect + align + embed; storage = picture read + crop write + SQLite statements + commit
            double v[kPhaseCount] = {}; const double db_stmt = std::max(0.0, fr.elapsed_ms - fr.crop_write_ms - fr.commit_ms);
            v[kLookup] = t_lookup; v[kJpegRead] = t_read; v[kLockWait] = t_lock; v[kJpegDecode] = an.decode_ms; v[kDetect] = an.detect_ms; v[kAlign] = an.align_ms; v[kEmbed] = an.embed_ms;
            v[kCropEncode] = an.crop_ms; v[kCropWrite] = fr.crop_write_ms; v[kDbStatements] = db_stmt; v[kDbCommit] = fr.commit_ms;
            v[kInference] = an.detect_ms + an.align_ms + an.embed_ms; v[kStorage] = t_read + fr.crop_write_ms + db_stmt + fr.commit_ms; v[kTotal] = total_ms;
            uint32_t mask = 0; for (int i = 0; i < kPhaseCount; ++i) if (i != kDiscovery && i != kQueueWait) mask |= 1u << i;
            if (job.t_in != Clock::time_point{}) { v[kQueueWait] = std::chrono::duration<double, std::milli>(t0 - job.t_in).count(); mask |= 1u << kQueueWait; }
            rec_frame(v, mask);
            if (total_ms >= cfg.slow_frame_ms) {          // keep this frame's own breakdown: percentiles alone cannot say which phase made a slow frame slow
                FaceSlowFrame sf2; sf2.utc_ms = utc_now_ms(); sf2.total_ms = total_ms;
                for (int i : {kLookup, kJpegRead, kLockWait, kJpegDecode, kDetect, kAlign, kEmbed, kCropEncode, kCropWrite, kDbStatements, kDbCommit}) {
                    sf2.phases.emplace_back(kPhaseNames[i], v[i]); if (v[i] > sf2.dominant_ms) { sf2.dominant_ms = v[i]; sf2.dominant_phase = kPhaseNames[i]; }
                }
                std::lock_guard<std::mutex> lk(mu); ++st.slow_frames; st.slow_log.push_back(std::move(sf2)); if (st.slow_log.size() > 16) st.slow_log.erase(st.slow_log.begin());
            }
        }
        session_note(sf.session_id, true, static_cast<int>(an.faces.size()), fr.indexed + fr.duplicates, prog.faces_rejected);
        std::lock_guard<std::mutex> lk(mu);
        ++st.frames_processed; if (reindex) { ++st.frames_reindexed; st.faces_replaced += static_cast<uint64_t>(fr.replaced); }
        if (fr.indexed + fr.duplicates > 0) ++st.frames_with_faces;
        st.faces_found += static_cast<uint64_t>(an.faces.size()); st.faces_indexed += static_cast<uint64_t>(fr.indexed); st.faces_duplicate += static_cast<uint64_t>(fr.duplicates);
        st.faces_rejected += static_cast<uint64_t>(prog.faces_rejected);
        for (const auto& kv : prog.reject_reasons) st.reject_reasons[kv.first] += static_cast<uint64_t>(kv.second);
        st.avg_detect_ms = ema(st.avg_detect_ms, an.detect_ms); st.avg_align_ms = ema(st.avg_align_ms, an.align_ms);
        if (an.embeds > 0) st.avg_embed_ms = ema(st.avg_embed_ms, an.embed_ms / an.embeds);
        st.avg_frame_total_ms = ema(st.avg_frame_total_ms, total_ms);
        if (backfill) { ++st.backfill_done; st.backfill_indexed += fr.indexed; }
        return Outcome::Done;
    }

    // Retention pruning + deletion of faces whose source frame no longer exists. Never touches any source database.
    void housekeeping() {
        if (cfg.housekeeping_interval_s <= 0) return;
        if (last_housekeeping != Clock::time_point{} && ms_since(last_housekeeping) < cfg.housekeeping_interval_s * 1000.0) return;
        last_housekeeping = Clock::now();
        const FacePruneResult pr = index.prune(utc_now_ms());
        uint64_t removed_frames = 0;
        if (source_ok()) {
            const auto frames = index.stored_frames(cfg.reconcile_batch, static_cast<int>(reconcile_offset));
            if (frames.empty()) reconcile_offset = 0;
            size_t kept = 0;
            for (const auto& f : frames) {
                ObjSrcFrame sf;
                if (f.source_type != "display") continue;                                // only the display source exists
                if (!src.get(f.source_kind, f.frame_id, sf)) { index.delete_frame(f.source_type, f.source_kind, f.frame_id); ++removed_frames; } else ++kept;
            }
            reconcile_offset = frames.empty() ? 0 : reconcile_offset + kept;      // deleted rows shift the window, kept ones advance it
        }
        bool vacuumed = false;
        if (cfg.vacuum_min_interval_s > 0 && (last_vacuum_check == Clock::time_point{} || ms_since(last_vacuum_check) >= cfg.vacuum_min_interval_s * 1000.0)) {
            last_vacuum_check = Clock::now();
            std::string ve; index.maybe_vacuum(cfg.vacuum_min_free_ratio, cfg.vacuum_min_free_bytes, vacuumed, ve);
        }
        std::lock_guard<std::mutex> lk(mu);
        st.pruned_faces += pr.faces_removed; st.pruned_progress += pr.progress_removed; st.reconciled_removed_frames += removed_frames; st.last_housekeeping_utc_ms = utc_now_ms(); if (vacuumed) ++st.vacuums;
    }

    void run() {
        set_state("starting");
        { std::lock_guard<std::mutex> ml(model_mu); std::string w; policy_refused_locked(w); }     // known policy (real models without approval) is applied at once, before any model could be loaded
        while (!is_stopping()) {
            housekeeping();
            if (blocked) {   // halted (no approval, model not approved, load failures): do nothing, hold no model, wait
                set_state(halt_kind == "model_load_failed" ? "model_load_failed" : "blocked"); if (!wait_ms(cfg.poll_ms)) break; continue;
            }
            start_backfill_if_pending();
            refill_backfill();
            if (cfg.legacy_newest_first_scan) refill_live(); else discover_live();
            Job lj{}; bool have_live = false;
            const auto now = Clock::now();
            Clock::time_point soonest = Clock::time_point::max();
            if (!cfg.legacy_newest_first_scan) {
                if (pool_total > 0) {
                    if (next_due <= now) {
                        if (!ensure_models()) { backoff(true, nullptr); continue; }
                        if (blocked) continue;
                        if (select_next(lj)) {
                            next_due = Clock::now() + std::chrono::milliseconds(60000 / cfg.frames_per_minute);
                            set_state("running"); publish_sessions();
                            if (process(lj, false) == Outcome::Backoff) { requeue_live(lj); backoff(true, nullptr); }
                            publish_sessions();
                            continue;
                        }
                        publish_sessions();
                    } else soonest = next_due;
                }
                if (cfg.live_scan && next_disc != Clock::time_point{}) soonest = std::min(soonest, next_disc);
            } else {
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!q.empty()) {
                    if (next_due <= now) { lj = q.front(); q.pop_front(); have_live = true; st.state = "running"; } else soonest = next_due;
                }
                st.queue_depth = static_cast<int>(q.size());
            }
            }
            if (have_live) {
                next_due = Clock::now() + std::chrono::milliseconds(60000 / cfg.frames_per_minute);
                if (!ensure_models()) { backoff(true, nullptr); continue; }
                if (blocked) continue;
                if (process(lj, false) == Outcome::Backoff) backoff(true, nullptr);
                continue;
            }
            Job bj{}; bool have_bf = false;
            { std::lock_guard<std::mutex> lk(mu); if (!bq.empty()) { bj = bq.front(); bq.pop_front(); have_bf = true; st.state = "running"; } }
            if (have_bf) {
                if (!ensure_models()) { backoff(false, &bj); continue; }
                if (blocked) continue;
                if (process(bj, true) == Outcome::Backoff) { backoff(false, &bj); continue; }
                publish_sessions();
                if (cfg.backfill_pause_ms > 0 && !wait_ms(cfg.backfill_pause_ms)) break;
                continue;
            }
            {
                std::unique_lock<std::mutex> lk(mu);
                st.state = "idle";
                auto until = Clock::now() + std::chrono::milliseconds(cfg.poll_ms);
                if (soonest != Clock::time_point::max()) until = std::min(until, soonest);
                cv.wait_until(lk, until, [&] { return stopping || bf_pending; });
            }
            if (cfg.idle_unload_s > 0) {   // lazy loading: release the NPU contexts and their memory when nothing used them for a while
                std::lock_guard<std::mutex> ml(model_mu);
                if (analyzer && ms_since(last_model_use) > cfg.idle_unload_s * 1000.0) unload_models_locked();
            }
        }
        { std::lock_guard<std::mutex> ml(model_mu); analyzer.reset(); det.reset(); emb.reset(); model_id = 0; }
        set_state("stopped");
    }

    void backoff(bool live, const Job* bf) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (bf) { bf_next = bf_next >= bq.size() + 1 ? bf_next - (bq.size() + 1) : 0; bq.clear(); }     // re-offer the failed job and the queued ones
            if (live && cfg.legacy_newest_first_scan) { q.clear(); st.queue_depth = 0; enq_cursor = cursor; }  // legacy scheduler: live frames are re-offered after the back-off (the fair scheduler keeps its pool)
            st.state = "backoff";
        }
        wait_ms(cfg.backoff_ms);
    }
};

FaceIndexer::FaceIndexer(FaceIndexerConfig cfg, FaceIndex& index, ObjectFrameSource& display, DetectorFn d, std::shared_ptr<FaceAligner> a, EmbedderFn e)
    : cfg_(cfg), impl_(std::make_unique<Impl>(std::move(cfg), index, display, std::move(d), std::move(a), std::move(e))) { cfg_ = impl_->cfg; }
FaceIndexer::~FaceIndexer() { stop(); }

void FaceIndexer::start() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->started) return;
    impl_->started = true; impl_->stopping = false;
    impl_->th = std::thread([this] { impl_->run(); });
}
void FaceIndexer::stop() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->started) return;
        impl_->stopping = true;
    }
    impl_->cv.notify_all();
    if (impl_->th.joinable()) impl_->th.join();
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->started = false;
}

bool FaceIndexer::request_backfill(const FaceBackfillRequest& r, std::string& err) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->started) { err = "the face indexer is not running"; return false; }
    if (impl_->blocked) {
        err = impl_->st.halted_reason.empty() ? std::string("persisting real face embeddings is not approved (allow_real_biometrics is false)") : impl_->st.halted_reason; return false;   // (mu is held: model_mu is never taken here)
    }
    if (impl_->cfg.real_models && !impl_->index.config().allow_real_biometrics) { err = "persisting real face embeddings is not approved (allow_real_biometrics is false)"; return false; }
    // FAIL CLOSED: a backfill always names ONE exact session. A missing, empty, malformed or out-of-scope session is refused; it never means "everything".
    if (!valid_scope_session(r.pop_session_id)) { ++impl_->st.backfill_refused_scope; err = "a backfill requires the exact id of one Proof-of-Play session (1..64 characters of letters, digits and . _ : @ -); none or an invalid one was given"; return false; }
    if (!impl_->in_scope(r.pop_session_id)) { ++impl_->st.backfill_refused_scope; err = "session '" + r.pop_session_id + "' is outside the configured indexing scope (visual_memory.faces.index_session_prefixes)"; return false; }
    if (r.kind != "history" && r.kind != "checkpoint") { err = "kind must be history or checkpoint"; return false; }
    if (impl_->bf_pending || impl_->bf_active) { err = "a backfill is already queued or running"; return false; }
    if (r.frame_ids.empty() && r.start_utc_ms > 0 && r.end_utc_ms > 0 && r.end_utc_ms <= r.start_utc_ms) { err = "end must be after start"; return false; }
    impl_->bf_req = r; impl_->bf_req.limit = std::clamp(r.limit, 1, impl_->cfg.max_backfill_frames);
    impl_->bf_pending = true; impl_->st.backfill_state = "queued"; impl_->st.backfill_total = impl_->st.backfill_done = impl_->st.backfill_indexed = impl_->st.backfill_failed = 0;
    impl_->cv.notify_all();
    return true;
}
void FaceIndexer::cancel_backfill() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->bf_pending) { impl_->bf_pending = false; impl_->st.backfill_state = "cancelled"; return; }
    if (impl_->bf_active) impl_->bf_cancel = true;
    impl_->cv.notify_all();
}
FaceIndexerStats FaceIndexer::stats() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    FaceIndexerStats s = impl_->st;
    if (impl_->cfg.legacy_newest_first_scan) s.queue_depth = static_cast<int>(impl_->q.size());
    if (!impl_->started && s.state != "stopped") s.state = "disabled";
    impl_->phase_snapshot(s.phases);
    return s;
}
bool FaceIndexer::halted(std::string& kind, std::string& reason) const {
    std::lock_guard<std::mutex> ml(impl_->model_mu);
    std::string why;
    if (!impl_->policy_refused_locked(why)) return false;
    kind = impl_->halt_kind; reason = impl_->halt_reason; return true;
}
bool FaceIndexer::session_in_scope(const std::string& session_id) const { return impl_->in_scope(session_id); }
double FaceIndexer::phase_recording_overhead_us(int iterations) {
    iterations = std::max(iterations, 1);
    std::mutex m; PhaseRing r[kPhaseCount]; volatile double sink = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < iterations; ++i) {
        double v[kPhaseCount] = {};
        for (int k = 0; k < 9; ++k) v[k] = ms_since(t0);                                   // the clock reads of one frame
        { std::lock_guard<std::mutex> lk(m); for (int k = 0; k < kPhaseCount - 2; ++k) r[k].add(v[k % 9] + k); }   // 14 recordings under one lock
        sink = sink + v[0];
    }
    (void)sink;
    return ms_since(t0) * 1000.0 / iterations;
}
bool FaceIndexer::with_analyzer(const std::function<void(FaceAnalyzer&)>& fn, std::string& why, std::string* refusal) {
    std::lock_guard<std::mutex> ml(impl_->model_mu);
    if (refusal) refusal->clear();
    if (!impl_->ensure_models_locked(why)) { if (refusal && impl_->blocked) *refusal = impl_->halt_kind; return false; }
    fn(*impl_->analyzer);
    impl_->last_model_use = Clock::now();
    return true;
}
bool FaceIndexer::space(FaceSpace& out) const {
    std::lock_guard<std::mutex> ml(impl_->model_mu);
    if (impl_->model_id <= 0) return false;
    out = impl_->face_space; return true;
}
int64_t FaceIndexer::model_id() const { std::lock_guard<std::mutex> ml(impl_->model_mu); return impl_->model_id; }

} // namespace visualmemory
