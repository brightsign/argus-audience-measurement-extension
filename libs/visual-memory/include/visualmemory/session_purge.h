// SPDX-License-Identifier: MIT
// SessionPurger: auditable, journaled, session-scoped deletion of face-derived data and (separately authorised) Proof-of-Play source media.
//
// Three different things can persist for a Proof-of-Play session, and deleting one never implies deleting another:
//   1. face-derived biometric data in faces.db (observations, embeddings, crops, progress)      -> ALWAYS deletable by this operation (the safe direction)
//   2. display-history samples (rendered frames, their JPEGs and whole-frame vectors)              -> only with the scope AND the evidence policy
//   3. D5 checkpoint images (verification evidence)                                                -> only with the scope AND the evidence policy
// A face purge does NOT authorise deleting Proof-of-Play evidence. Evidence is released only when the request names a scope that includes it, an approval
// reference is given, the session has ended, is not under hold and its approved minimum retention has passed. Otherwise it is kept and reported as deferred.
//
// Order of operations (see docs/FACE_DATA_LIFECYCLE.md):  plan (read-only) -> journal (pending/<op>.job, fsync) -> faces.db transaction (rows + progress + tombstone)
// -> pop.db transaction (history rows, checkpoint release; reference rule) -> unlink files AFTER the commits -> verify -> audit -> remove the journal.
// A crash at any point is repaired by recover(): the request is re-run (every step is idempotent) and the journaled candidate files are unlinked unless a retained
// row still names them. Nothing here VACUUMs: space reclamation is deferred to housekeeping (FaceIndex::maybe_vacuum).
//
// Host-side library code; nothing in this file runs on a player until a deployment is separately approved.
#ifndef VISUALMEMORY_SESSION_PURGE_H
#define VISUALMEMORY_SESSION_PURGE_H

#include "visualmemory/face_index.h"
#include "visualmemory/pop.h"

#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace visualmemory {

enum class PurgeScope {
    Faces,                          // faces.db only (default): embeddings, crops, metadata, progress, tombstone. Proof-of-Play evidence untouched.
    FacesAndHistory,                // + the session's display-history rows (own JPEGs, whole-frame vectors). Checkpoint evidence untouched.
    FacesHistoryAndCheckpoints      // + the session's D5 checkpoint images (verdict rows, hashes and vectors stay, as with age-based retention)
};
const char* to_string(PurgeScope s);
bool parse_scope(const std::string& text, PurgeScope& out);     // "faces" | "faces+history" | "faces+history+checkpoints"

struct EvidencePolicy {
    int64_t now_utc_ms = 0;                         // 0 = the system clock
    int64_t history_min_retention_ms = 0;           // approved minimum retention of history samples, counted from the end of the session (0 = no minimum)
    int64_t checkpoint_min_retention_ms = 0;        // the same for D5 checkpoint images
    std::set<std::string> holds;                    // sessions under an explicit hold: no evidence is released, whatever the request says
    bool require_approval_ref = true;               // releasing evidence needs a non-empty approval reference in the request
};

struct SessionPurgeRequest {
    std::string session_id;
    PurgeScope  scope = PurgeScope::Faces;
    bool        dry_run = true;                     // the default is the preview: nothing is changed unless this is explicitly false
    bool        suppress = true;                    // leave a tombstone so the indexer cannot re-create the face data from frames that remain stored
    std::string reason;                             // free text for the audit record (no personal data)
    std::string approval_ref;                       // required for any evidence release (EvidencePolicy::require_approval_ref)
};

// One decision per kind of data. `code` is stable: ok | not_requested | not_available | session_unknown | session_not_ended | held | approval_required |
// min_retention_not_reached | invalid_session.
struct PurgeDecision { bool allowed = false; std::string code; std::string detail; int64_t release_after_utc_ms = 0; };

struct SessionPurgePlan {
    std::string session_id;
    PurgeScope  scope = PurgeScope::Faces;
    bool        valid = false;
    FaceSessionInventory faces;                     // counts and sizes only (never vectors, crops or images)
    PurgeDecision faces_decision, history_decision, checkpoint_decision;
    SessionMediaInventory media;
    // what the plan would remove / keep
    uint64_t history_rows = 0, history_own_images = 0, history_linked_rows = 0, history_bytes = 0;
    uint64_t checkpoint_images = 0, checkpoint_bytes = 0, checkpoint_shared_with_retained_history = 0, foreign_history_refs = 0;
    bool        will_suppress = false;
    bool        nothing_to_do = false;
    std::vector<std::string> deferred;              // human-readable: what is kept and until when / why
    std::vector<std::string> candidate_files;       // relative paths the media step may unlink (journaled)
};

struct SessionPurgeVerification {
    bool checked = false, ok = false;
    uint64_t faces_left = 0, progress_left = 0, history_rows_left = 0, checkpoint_images_left = 0;
    bool tombstone_present = false;
    std::vector<std::string> failures;
};

struct SessionPurgeReport {
    bool        dry_run = true, ok = false;
    std::string state;                              // dry_run | complete | complete_nothing_to_do | failed | partial
    std::string op_id, error;
    SessionPurgePlan plan;
    FaceSessionPurgeResult faces;
    SessionMediaPurgeResult media;
    // Two different kinds of file, reported separately: face CROPS (face-derived biometric images in faces/face_crops) and Proof-of-Play EVIDENCE files (history / checkpoint JPEGs).
    uint64_t    crop_files_unlinked = 0;                 // face crops deleted (their rows are gone; unlinked after the faces.db commit)
    uint64_t    pop_files_unlinked = 0, pop_files_kept_referenced = 0;   // PoP evidence JPEGs unlinked / left because a retained row still names them
    SessionPurgeVerification verification;
    bool        vacuum_recommended = false;         // free pages now exceed the housekeeping threshold (informational; nothing is vacuumed here)
    std::string audit_path;
};

class SessionPurger {
public:
    // `faces` is required; `pop` may be null (faces-only deployments: any media scope then reports not_available). `state_dir` holds purge_audit.jsonl and pending/.
    SessionPurger(FaceIndex* faces, PopStore* pop, std::string state_dir);

    SessionPurgePlan   plan(const SessionPurgeRequest& req, const EvidencePolicy& policy);
    SessionPurgeReport execute(const SessionPurgeRequest& req, const EvidencePolicy& policy);       // dry_run (default) = plan + audit record only
    // Rolls forward every interrupted purge found in pending/ (call at start-up). Returns how many journals were completed.
    int recover(const EvidencePolicy& policy);
    std::vector<std::string> pending_operations() const;
    // Accountability for a refused destructive request (no session data is touched): one audit line, no credential, no token text.
    void record_denied(const std::string& session_id, const std::string& operation, const std::string& reason) const;
    std::string audit_path() const;

private:
    FaceIndex* faces_;
    PopStore*  pop_;
    std::string dir_;
    mutable std::mutex mu_;
    SessionPurgeReport run_locked(const SessionPurgeRequest& req, const EvidencePolicy& policy, const std::string& op_id, bool from_recovery);
    void audit(const std::string& op, const std::string& event, const SessionPurgeRequest& req, const std::string& extra_json) const;
};

// Administrator credential for destructive operations. The server stores only the SHA-256 of the admin token (config `visual_memory.faces.purge.admin_token_sha256`);
// a confirmation phrase is an anti-accident safeguard and is NEVER an authorisation. admin_token_matches is constant-time and false when no digest is configured.
std::string admin_token_digest(const std::string& token);
bool admin_token_matches(const std::string& presented, const std::string& expected_sha256_hex);

// Retention consistency across the stores (documentation and a start-up warning): derived biometric data must not outlive its source, crops must not outlive their
// embeddings. Returns human-readable findings (empty = consistent). Inputs are hours (0 = never expires).
struct RetentionSettings {
    int face_embedding_hours = 72, face_crop_hours = 24, face_max_age_from_capture_hours = 0;
    int pop_history_jpeg_hours = 7 * 24, pop_history_meta_hours = 30 * 24, pop_checkpoint_image_hours = 30 * 24;
    int tombstone_hours = 0;
};
std::vector<std::string> check_retention_consistency(const RetentionSettings& s);

} // namespace visualmemory

#endif // VISUALMEMORY_SESSION_PURGE_H
