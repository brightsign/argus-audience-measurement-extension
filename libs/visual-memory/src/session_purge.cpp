// SPDX-License-Identifier: MIT
#include "visualmemory/session_purge.h"

#include "sha256.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace visualmemory {

namespace {
int64_t clock_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

bool valid_session_id(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == '"' || c == '=') return false;
    return true;
}

std::string jstr(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default: if (c < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; } else o += static_cast<char>(c);
        }
    }
    return o + "\"";
}

std::string clean_line(std::string s, size_t max) {
    if (s.size() > max) s.resize(max);
    for (char& c : s) if (c == '\n' || c == '\r' || static_cast<unsigned char>(c) < 0x20) c = ' ';
    return s;
}

bool fsync_dir(const fs::path& d) {
    const int fd = ::open(d.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

// tmp + fsync + rename + fsync(dir): the journal is on stable storage before any deletion starts.
bool write_atomic_sync(const fs::path& path, const std::string& text) {
    std::error_code ec; fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < text.size()) { const ssize_t n = ::write(fd, text.data() + off, text.size() - off); if (n <= 0) { ::close(fd); fs::remove(tmp, ec); return false; } off += static_cast<size_t>(n); }
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (!synced) { fs::remove(tmp, ec); return false; }
    fs::rename(tmp, path, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    fsync_dir(path.parent_path());
    return true;
}

std::atomic<uint64_t> g_seq{0};

struct Journal {
    std::string op, session, scope, reason, approval_ref;
    bool suppress = true;
    int64_t created_utc_ms = 0;
    std::vector<std::string> files;
};

std::string journal_text(const Journal& j) {
    std::ostringstream o;
    o << "op=" << j.op << "\nsession=" << j.session << "\nscope=" << j.scope << "\nsuppress=" << (j.suppress ? 1 : 0) << "\nreason=" << clean_line(j.reason, 200)
      << "\napproval_ref=" << clean_line(j.approval_ref, 200) << "\ncreated_utc_ms=" << j.created_utc_ms << "\n";
    for (const auto& f : j.files) o << "file=" << clean_line(f, 400) << "\n";
    return o.str();
}

bool read_journal(const fs::path& p, Journal& j) {
    std::ifstream in(p);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "op") j.op = v; else if (k == "session") j.session = v; else if (k == "scope") j.scope = v; else if (k == "reason") j.reason = v;
        else if (k == "approval_ref") j.approval_ref = v; else if (k == "suppress") j.suppress = v == "1"; else if (k == "created_utc_ms") j.created_utc_ms = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "file") j.files.push_back(v);
    }
    return !j.op.empty() && !j.session.empty();
}

PurgeDecision decide_evidence(bool requested, PopStore* pop, const SessionMediaInventory& m, const EvidencePolicy& pol, int64_t now, int64_t min_ms,
                              const std::string& approval_ref, const std::string& session) {
    PurgeDecision d;
    if (!requested) { d.code = "not_requested"; d.detail = "the requested scope does not include this evidence"; return d; }
    if (!pop) { d.code = "not_available"; d.detail = "no Proof-of-Play store is attached"; return d; }
    if (!m.open || !m.session_known) { d.code = "session_unknown"; d.detail = "the session is not in the Proof-of-Play database"; return d; }
    if (m.state != "ended") { d.code = "session_not_ended"; d.detail = "the session is '" + m.state + "': evidence of a session that has not ended is never released"; return d; }
    if (pol.holds.count(session)) { d.code = "held"; d.detail = "the session is under an explicit evidence hold"; return d; }
    if (pol.require_approval_ref && approval_ref.empty()) { d.code = "approval_required"; d.detail = "releasing Proof-of-Play evidence needs an approval reference"; return d; }
    const int64_t base = m.end_utc_ms > 0 ? m.end_utc_ms : m.start_utc_ms;
    if (min_ms > 0) {
        d.release_after_utc_ms = base + min_ms;
        if (now < d.release_after_utc_ms) { d.code = "min_retention_not_reached"; d.detail = "the approved minimum retention has not passed"; return d; }
    }
    d.allowed = true; d.code = "ok";
    return d;
}

std::string counts_json(const SessionPurgePlan& p) {
    std::ostringstream o;
    o << "\"faces\":" << p.faces.faces << ",\"vector_bytes\":" << p.faces.vector_bytes << ",\"crops\":" << p.faces.crops_retained << ",\"progress_rows\":" << p.faces.progress_rows
      << ",\"history_rows\":" << p.history_rows << ",\"history_own_images\":" << p.history_own_images << ",\"history_linked_rows\":" << p.history_linked_rows
      << ",\"checkpoint_images\":" << p.checkpoint_images << ",\"checkpoint_shared_with_retained_history\":" << p.checkpoint_shared_with_retained_history
      << ",\"decisions\":{\"faces\":" << jstr(p.faces_decision.code) << ",\"history\":" << jstr(p.history_decision.code) << ",\"checkpoints\":" << jstr(p.checkpoint_decision.code) << "}";
    return o.str();
}
} // namespace

const char* to_string(PurgeScope s) {
    switch (s) {
        case PurgeScope::Faces: return "faces";
        case PurgeScope::FacesAndHistory: return "faces+history";
        case PurgeScope::FacesHistoryAndCheckpoints: return "faces+history+checkpoints";
    }
    return "faces";
}
bool parse_scope(const std::string& t, PurgeScope& out) {
    if (t == "faces") out = PurgeScope::Faces;
    else if (t == "faces+history") out = PurgeScope::FacesAndHistory;
    else if (t == "faces+history+checkpoints") out = PurgeScope::FacesHistoryAndCheckpoints;
    else return false;
    return true;
}

SessionPurger::SessionPurger(FaceIndex* faces, PopStore* pop, std::string state_dir) : faces_(faces), pop_(pop), dir_(std::move(state_dir)) {
    std::error_code ec; fs::create_directories(fs::path(dir_) / "pending", ec);
}
std::string SessionPurger::audit_path() const { return (fs::path(dir_) / "purge_audit.jsonl").string(); }

void SessionPurger::audit(const std::string& op, const std::string& event, const SessionPurgeRequest& req, const std::string& extra) const {
    std::ostringstream o;
    o << "{\"ts_utc_ms\":" << clock_ms() << ",\"op\":" << jstr(op) << ",\"event\":" << jstr(event) << ",\"session\":" << jstr(req.session_id) << ",\"scope\":" << jstr(to_string(req.scope))
      << ",\"dry_run\":" << (req.dry_run ? "true" : "false") << ",\"suppress\":" << (req.suppress ? "true" : "false") << ",\"reason\":" << jstr(clean_line(req.reason, 200))
      << ",\"approval_ref\":" << jstr(clean_line(req.approval_ref, 200));
    if (!extra.empty()) o << "," << extra;
    o << "}\n";
    const std::string line = o.str();
    const int fd = ::open(audit_path().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);      // append-only; contains ids, counts and decisions, never vectors, crops, images or paths
    if (fd < 0) return;
    const ssize_t n = ::write(fd, line.data(), line.size());
    (void)n;
    ::fsync(fd);
    ::close(fd);
}

void SessionPurger::record_denied(const std::string& session_id, const std::string& operation, const std::string& reason) const {
    SessionPurgeRequest q; q.session_id = clean_line(session_id, 64); q.dry_run = false; q.reason = clean_line(reason, 120);
    audit("denied-" + std::to_string(clock_ms()) + "-" + std::to_string(++g_seq), "denied", q, "\"operation\":" + jstr(clean_line(operation, 60)));
}

std::vector<std::string> SessionPurger::pending_operations() const {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(dir_) / "pending", ec))
        if (e.path().extension() == ".job") out.push_back(e.path().stem().string());
    std::sort(out.begin(), out.end());
    return out;
}

SessionPurgePlan SessionPurger::plan(const SessionPurgeRequest& req, const EvidencePolicy& policy) {
    SessionPurgePlan p;
    p.session_id = req.session_id; p.scope = req.scope;
    p.valid = valid_session_id(req.session_id);
    if (!p.valid) { p.faces_decision = {false, "invalid_session", "the session id is empty, too long or contains forbidden characters", 0}; p.history_decision = p.checkpoint_decision = p.faces_decision; return p; }
    const int64_t now = policy.now_utc_ms > 0 ? policy.now_utc_ms : clock_ms();
    p.faces = faces_ ? faces_->session_inventory(req.session_id) : FaceSessionInventory{};
    p.faces_decision = faces_ && p.faces.open ? PurgeDecision{true, "ok", "face-derived data of the session is always deletable", 0} : PurgeDecision{false, "not_available", "no face index is open", 0};
    p.will_suppress = req.suppress;
    if (pop_) pop_->session_media_inventory(req.session_id, p.media);
    p.history_decision = decide_evidence(req.scope != PurgeScope::Faces, pop_, p.media, policy, now, policy.history_min_retention_ms, req.approval_ref, req.session_id);
    p.checkpoint_decision = decide_evidence(req.scope == PurgeScope::FacesHistoryAndCheckpoints, pop_, p.media, policy, now, policy.checkpoint_min_retention_ms, req.approval_ref, req.session_id);

    for (const auto& h : p.media.history) { ++p.history_rows; if (h.linked_evidence_id != 0) ++p.history_linked_rows; else if (h.image_available && !h.path.empty()) { ++p.history_own_images; p.history_bytes += h.bytes; } }
    for (const auto& c : p.media.checkpoints) if (c.image_available) { ++p.checkpoint_images; p.checkpoint_bytes += c.bytes; }
    p.foreign_history_refs = p.media.foreign_history_refs;

    // Exact preview of what the media step would do (same statements and the same reference rule, rolled back).
    if (pop_ && (p.history_decision.allowed || p.checkpoint_decision.allowed)) {
        SessionMediaPurgeOptions o; o.history_rows = p.history_decision.allowed; o.checkpoint_images = p.checkpoint_decision.allowed; o.dry_run = true;
        SessionMediaPurgeResult r;
        if (pop_->purge_session_media(req.session_id, o, r)) {
            p.candidate_files = r.files;
            p.checkpoint_shared_with_retained_history = r.checkpoint_images_kept_shared;
            if (r.checkpoint_images_kept_shared > 0) p.deferred.push_back(std::to_string(r.checkpoint_images_kept_shared) + " checkpoint image(s) kept: a retained record still uses the same JPEG (reference rule)");
        }
    }
    auto defer = [&](const char* what, const PurgeDecision& d, uint64_t n, uint64_t bytes) {
        if (d.allowed || n == 0) return;
        std::string s = std::to_string(n) + " " + what + " (" + std::to_string(bytes) + " bytes) kept: " + d.code;
        if (d.code == "not_requested") s += " (faces-derived data is purged; Proof-of-Play evidence stays until its own retention ends or a later, separately approved release)";
        else s += " - " + d.detail;
        if (d.release_after_utc_ms > 0) s += "; earliest release " + std::to_string(d.release_after_utc_ms);
        p.deferred.push_back(s);
    };
    defer("history row(s)", p.history_decision, p.history_rows, p.history_bytes);
    defer("checkpoint image(s)", p.checkpoint_decision, p.checkpoint_images, p.checkpoint_bytes);

    const bool faces_work = p.faces.faces > 0 || p.faces.progress_rows > 0 || (req.suppress && !p.faces.suppressed);
    const bool media_work = (p.history_decision.allowed && p.history_rows > 0) || (p.checkpoint_decision.allowed && !p.candidate_files.empty());
    p.nothing_to_do = !faces_work && !media_work;
    return p;
}

SessionPurgeReport SessionPurger::run_locked(const SessionPurgeRequest& req, const EvidencePolicy& policy, const std::string& op, bool from_recovery) {
    SessionPurgeReport rep; rep.dry_run = false; rep.op_id = op; rep.audit_path = audit_path();
    const fs::path jpath = fs::path(dir_) / "pending" / (op + ".job");
    Journal jr; const bool have_journal = read_journal(jpath, jr);
    rep.plan = plan(req, policy);
    if (!rep.plan.valid) { rep.state = "failed"; rep.error = "invalid session id"; audit(op, "failed", req, "\"error\":" + jstr(rep.error)); std::error_code ec; fs::remove(jpath, ec); return rep; }
    audit(op, from_recovery ? "recover_begin" : "begin", req, counts_json(rep.plan));

    // 1. faces.db: rows + vectors + progress + tombstone in ONE transaction (crop files unlinked after the commit)
    if (!faces_) { rep.state = "failed"; rep.error = "no face index"; audit(op, "failed", req, "\"error\":" + jstr(rep.error)); std::error_code ec; fs::remove(jpath, ec); return rep; }
    rep.faces = faces_->purge_session(req.session_id, req.suppress, req.reason);
    if (!rep.faces.ok) { rep.state = "failed"; rep.error = rep.faces.error; audit(op, "failed", req, "\"stage\":\"faces\",\"error\":" + jstr(rep.error) + ",\"changed\":false"); std::error_code ec; fs::remove(jpath, ec); return rep; }

    // 2. pop.db (only what the evidence policy allows)
    std::vector<std::string> to_unlink = have_journal ? jr.files : std::vector<std::string>{};
    if (pop_ && (rep.plan.history_decision.allowed || rep.plan.checkpoint_decision.allowed)) {
        SessionMediaPurgeOptions o; o.history_rows = rep.plan.history_decision.allowed; o.checkpoint_images = rep.plan.checkpoint_decision.allowed;
        if (!pop_->purge_session_media(req.session_id, o, rep.media)) {
            rep.state = "partial"; rep.error = "face data was purged but the Proof-of-Play media step failed (nothing changed there): " + rep.media.error;
            audit(op, "partial", req, "\"stage\":\"pop_media\",\"error\":" + jstr(rep.media.error) + ",\"faces_removed\":" + std::to_string(rep.faces.faces_removed));
            return rep;   // the journal stays: recover() re-runs the request
        }
        to_unlink.insert(to_unlink.end(), rep.media.files.begin(), rep.media.files.end());
    }
    // 3. unlink AFTER the commits; a file a retained row still names is never removed
    if (pop_ && !to_unlink.empty()) {
        std::sort(to_unlink.begin(), to_unlink.end()); to_unlink.erase(std::unique(to_unlink.begin(), to_unlink.end()), to_unlink.end());
        rep.pop_files_unlinked = pop_->unlink_media_files(to_unlink, &rep.pop_files_kept_referenced);
    }

    rep.crop_files_unlinked = rep.faces.crops_removed >= rep.faces.crop_unlink_failed ? rep.faces.crops_removed - rep.faces.crop_unlink_failed : 0;
    // 4. verification: re-inspect (an idempotent re-run of the same steps must find nothing left to do)
    rep.verification.checked = true;
    const FaceSessionInventory after = faces_->session_inventory(req.session_id);
    rep.verification.faces_left = after.faces; rep.verification.progress_left = after.progress_rows; rep.verification.tombstone_present = after.suppressed;
    if (after.faces) rep.verification.failures.push_back("face observations remain");
    if (after.progress_rows) rep.verification.failures.push_back("progress rows remain");
    if (rep.faces.crop_unlink_failed) rep.verification.failures.push_back("crop files could not be unlinked");
    if (req.suppress && !after.suppressed) rep.verification.failures.push_back("tombstone missing");
    if (pop_ && (rep.plan.history_decision.allowed || rep.plan.checkpoint_decision.allowed)) {
        SessionMediaPurgeOptions o; o.history_rows = rep.plan.history_decision.allowed; o.checkpoint_images = rep.plan.checkpoint_decision.allowed; o.dry_run = true;
        SessionMediaPurgeResult again;
        if (pop_->purge_session_media(req.session_id, o, again)) {
            rep.verification.history_rows_left = again.history_rows_removed; rep.verification.checkpoint_images_left = again.checkpoint_images_released;
            if (again.history_rows_removed) rep.verification.failures.push_back("history rows remain");
            if (again.checkpoint_images_released) rep.verification.failures.push_back("checkpoint images remain");
        } else rep.verification.failures.push_back("media verification failed: " + again.error);
    }
    rep.verification.ok = rep.verification.failures.empty();
    {
        uint64_t pages = 0, freep = 0, ps = 0;
        if (faces_->freelist_stats(pages, freep, ps) && pages > 0) rep.vacuum_recommended = static_cast<double>(freep) / static_cast<double>(pages) >= 0.25 && freep * ps >= (4ull << 20);
    }
    rep.ok = rep.verification.ok;
    rep.state = !rep.ok ? "partial" : (rep.plan.nothing_to_do ? "complete_nothing_to_do" : "complete");
    std::ostringstream extra;
    extra << "\"faces_removed\":" << rep.faces.faces_removed << ",\"progress_removed\":" << rep.faces.progress_removed << ",\"crops_removed\":" << rep.faces.crops_removed
          << ",\"history_rows_removed\":" << rep.media.history_rows_removed << ",\"history_images_removed\":" << rep.media.history_images_removed
          << ",\"checkpoint_images_released\":" << rep.media.checkpoint_images_released << ",\"checkpoint_images_kept_shared\":" << rep.media.checkpoint_images_kept_shared
          << ",\"crop_files_unlinked\":" << rep.crop_files_unlinked << ",\"pop_files_unlinked\":" << rep.pop_files_unlinked << ",\"pop_files_kept_referenced\":" << rep.pop_files_kept_referenced << ",\"verified\":" << (rep.verification.ok ? "true" : "false")
          << ",\"tombstone\":" << (rep.verification.tombstone_present ? "true" : "false") << ",\"vacuum_recommended\":" << (rep.vacuum_recommended ? "true" : "false")
          << ",\"decisions\":{\"history\":" << jstr(rep.plan.history_decision.code) << ",\"checkpoints\":" << jstr(rep.plan.checkpoint_decision.code) << "},\"deferred\":" << rep.plan.deferred.size();
    audit(op, rep.ok ? (from_recovery ? "recovered" : "complete") : "partial", req, extra.str());
    if (rep.ok) { std::error_code ec; fs::remove(jpath, ec); fsync_dir(fs::path(dir_) / "pending"); }
    return rep;
}

SessionPurgeReport SessionPurger::execute(const SessionPurgeRequest& req, const EvidencePolicy& policy) {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string op = "p" + std::to_string(clock_ms()) + "-" + std::to_string(++g_seq);
    if (req.dry_run) {
        SessionPurgeReport rep; rep.dry_run = true; rep.op_id = op; rep.audit_path = audit_path();
        rep.plan = plan(req, policy);
        rep.ok = rep.plan.valid; rep.state = rep.plan.valid ? "dry_run" : "failed"; if (!rep.plan.valid) rep.error = "invalid session id";
        audit(op, "dry_run", req, counts_json(rep.plan) + ",\"nothing_to_do\":" + (rep.plan.nothing_to_do ? "true" : "false") + ",\"deferred\":" + std::to_string(rep.plan.deferred.size()));
        return rep;
    }
    SessionPurgeReport rep;
    const SessionPurgePlan pl = plan(req, policy);
    if (!pl.valid) { rep.op_id = op; rep.plan = pl; rep.state = "failed"; rep.error = "invalid session id"; rep.audit_path = audit_path(); audit(op, "failed", req, "\"error\":\"invalid session id\""); return rep; }
    Journal j; j.op = op; j.session = req.session_id; j.scope = to_string(req.scope); j.suppress = req.suppress; j.reason = req.reason; j.approval_ref = req.approval_ref;
    j.created_utc_ms = clock_ms(); j.files = pl.candidate_files;
    if (!write_atomic_sync(fs::path(dir_) / "pending" / (op + ".job"), journal_text(j))) {
        rep.op_id = op; rep.plan = pl; rep.state = "failed"; rep.error = "cannot write the purge journal: nothing was changed"; rep.audit_path = audit_path(); audit(op, "failed", req, "\"error\":" + jstr(rep.error)); return rep;
    }
    return run_locked(req, policy, op, false);
}

int SessionPurger::recover(const EvidencePolicy& policy) {
    std::lock_guard<std::mutex> lk(mu_);
    int done = 0;
    std::vector<fs::path> jobs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(dir_) / "pending", ec)) {
        if (e.path().extension() == ".tmp") { fs::remove(e.path(), ec); continue; }       // a journal that never became durable: nothing was started
        if (e.path().extension() == ".job") jobs.push_back(e.path());
    }
    std::sort(jobs.begin(), jobs.end());
    for (const auto& jp : jobs) {
        Journal j;
        if (!read_journal(jp, j)) { fs::remove(jp, ec); continue; }
        SessionPurgeRequest req; req.session_id = j.session; req.dry_run = false; req.suppress = j.suppress; req.reason = j.reason; req.approval_ref = j.approval_ref;
        if (!parse_scope(j.scope, req.scope)) req.scope = PurgeScope::Faces;
        const SessionPurgeReport r = run_locked(req, policy, j.op, true);
        if (r.ok) ++done;
    }
    return done;
}

std::string admin_token_digest(const std::string& token) { return detail::sha256_hex(reinterpret_cast<const uint8_t*>(token.data()), token.size()); }
bool admin_token_matches(const std::string& presented, const std::string& expected_hex) {
    if (expected_hex.size() != 64 || presented.empty()) return false;        // no digest configured (or malformed) = no admin access, ever
    const std::string d = admin_token_digest(presented);
    unsigned diff = 0;
    for (size_t i = 0; i < 64; ++i) diff |= static_cast<unsigned char>(d[i] ^ std::tolower(static_cast<unsigned char>(expected_hex[i])));      // constant time over the fixed digest length
    return diff == 0;
}

std::vector<std::string> check_retention_consistency(const RetentionSettings& s) {
    std::vector<std::string> f;
    auto never = [](int h) { return h <= 0; };
    if (never(s.face_embedding_hours)) f.push_back("face embeddings never expire (embedding_retention_hours = 0)");
    if (never(s.face_crop_hours) && !never(s.face_embedding_hours)) f.push_back("face crops never expire although the embeddings do: a crop is an image of a face and must not outlive its embedding");
    if (!never(s.face_crop_hours) && !never(s.face_embedding_hours) && s.face_crop_hours > s.face_embedding_hours) f.push_back("face crops outlive their embeddings (crop retention > embedding retention)");
    if (!never(s.face_embedding_hours) && !never(s.pop_history_jpeg_hours) && s.face_embedding_hours > s.pop_history_jpeg_hours && s.face_max_age_from_capture_hours <= 0)
        f.push_back("face data can outlive its source JPEG: the embedding retention counts from the moment of indexing, so a frame indexed late in its life keeps its faces after the JPEG is gone "
                    "(set max_observation_age_hours, or keep embedding retention well below the history JPEG retention)");
    if (!never(s.face_max_age_from_capture_hours) && !never(s.pop_history_jpeg_hours) && s.face_max_age_from_capture_hours > s.pop_history_jpeg_hours)
        f.push_back("max_observation_age_hours exceeds the history JPEG retention: face data can outlive the frame it was derived from");
    if (never(s.pop_history_jpeg_hours)) f.push_back("display-history JPEGs never expire (they are the faces themselves)");
    if (!never(s.pop_history_jpeg_hours) && !never(s.pop_history_meta_hours) && s.pop_history_meta_hours < s.pop_history_jpeg_hours) f.push_back("history metadata expires before the history JPEGs");
    if (!never(s.tombstone_hours)) {
        const int longest = std::max({s.pop_history_meta_hours, s.pop_checkpoint_image_hours, s.pop_history_jpeg_hours});
        if (s.tombstone_hours < longest) f.push_back("purge tombstones expire before the source frames do: the indexer could re-create purged face data from a frame that is still stored");
    }
    return f;
}

} // namespace visualmemory
