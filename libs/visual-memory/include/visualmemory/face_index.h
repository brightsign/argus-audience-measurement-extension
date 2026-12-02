// SPDX-License-Identifier: MIT
// FaceIndex: faces.db, the store of the BrightSign-display Face Similarity Search proof of concept.
//
// Own SQLite file next to objects.db / pop.db (PRAGMA user_version, own migrations); it never touches any other database.
// Schema v2 is SOURCE-AWARE: a stored frame is identified by (source_type, source_kind, frame_id), never by the id alone, so camera and
// Proof-of-Play ids (separate counters that all start at 1) can never collide:
//   source_type "display", source_kind "history"    frame_id = display_history_frames.frame_id (also when the history instant shares a checkpoint JPEG)
//   source_type "display", source_kind "checkpoint" frame_id = display_capture_evidence.evidence_id of a checkpoint that has no history row
//   source_type "camera",  source_kind ""           frame_id = Visual Memory frames.id   (RESERVED by the schema; NOT implemented and NOT enabled: every
//                                                   write path refuses it, see face_source_enabled())
// There is NO person/identity table: no names, no clusters, no enrolment. Results are candidate "visually similar faces", never verified identities.
//
// The embedding dimension is not fixed: each model row stores identity (detector + embedder + aligner), preprocessing and dimension, every vector
// is validated against its model and a search only compares vectors of a compatible embedding space.
//
// Biometric safeguard: embeddings produced by a REAL (non-mock) detector/embedder are refused unless the configuration explicitly approves persisting
// them (allow_real_biometrics). Synthetic (mock) data is always accepted, flagged `synthetic` in its model row. Retention is short and configurable.
//
// Independent of Argus. Standard library + the other libvisualmemory headers only.
#ifndef VISUALMEMORY_FACE_INDEX_H
#define VISUALMEMORY_FACE_INDEX_H

#include "visualmemory/embedding_provider.h"
#include "visualmemory/face_interfaces.h"
#include "visualmemory/object_frame_source.h"
#include "visualmemory/object_index.h"   // Roi

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace visualmemory {

struct FaceIndexConfig {
    std::string root_directory;                    // faces.db and face_crops/ live here
    int         busy_timeout_ms = 3000;
    // ---- retention (short on purpose; 0 disables that rule) ----
    int         embedding_retention_hours = 72;    // a face observation (row, vector, crop) is deleted this long after it was indexed
    int         crop_retention_hours = 24;         // the crop JPEG is deleted earlier; the row and vector stay until the embedding retention
    uint64_t    max_faces = 20000;                 // hard cap: the oldest observations beyond it are deleted
    uint64_t    max_crop_bytes = 64ull << 20;      // quota for retained crop JPEGs (oldest removed first), 0 = none
    // Retention measured from the CAPTURE time of the source frame (0 = off). The embedding retention above counts from the moment of indexing, so a late backfill of
    // an old frame would otherwise keep its face data longer than the source evidence lives. With a value set, an observation expires at the EARLIER of
    // (indexing time + embedding_retention_hours) and (capture time + max_observation_age_hours); one already past that point is removed by the next prune.
    int         max_observation_age_hours = 0;
    // ---- storage ----
    bool        store_crops = true;
    int         crop_max_side = 160;
    // ---- biometric safeguard ----
    bool        allow_real_biometrics = false;     // must be set explicitly (and approved) before a real model's embeddings are persisted
};

// Quality facts of one face observation (all measured on the stored 640x360 display image).
struct FaceQuality {
    int   face_px = 0;                             // shorter side of the detector box, stored-image pixels
    float det_score = 0.0f;
    float sharpness = 0.0f;                        // variance of the Laplacian of the central half of the aligned grey face (higher = sharper)
    float eye_distance_px = 0.0f;
    float roll_deg = 0.0f;                         // in-plane rotation removed by the alignment
    float yaw_proxy = 0.0f;                        // |nose offset from the eye midpoint| / eye distance (0 = frontal); NOT a pose estimate
};

struct FaceRegion {
    int64_t     face_id = 0;
    std::string source_type = "display";           // "display" (the only enabled source) | "camera" (reserved, never enabled)
    std::string source_kind;                       // display: "history" | "checkpoint"; camera: ""
    int64_t     frame_id = 0;
    std::string pop_session_id, expected_media_id, reported_media_id, provenance;
    int64_t     capture_utc_ms = 0;
    int64_t     playback_offset_ms = -1;           // -1: unknown
    int         time_uncertainty_ms = -1;          // -1: no stated bound
    std::string frame_sha256;                      // hash of the source JPEG at indexing time
    int         image_width = 0, image_height = 0;
    Roi         box;                               // detector box, stored-image pixels
    std::array<FacePoint, 5> landmarks{};
    std::array<float, 6> align{};                  // source -> aligned 2x3 similarity transform
    FaceQuality quality;
    int64_t     model_id = 0;
    bool        synthetic = false;                 // produced by a mock detector/embedder (test data, not biometric)
    std::string crop_state = "none";               // "retained" | "expired" | "none"
    uint64_t    crop_bytes = 0;
    int         crop_width = 0, crop_height = 0;
    std::string crop_rel;                          // internal, never exposed
    int64_t     created_utc_ms = 0, expires_utc_ms = 0;   // expires 0 = never
};

struct FaceModelInfo {
    int64_t     model_id = 0;
    FaceModelId detector;
    std::string detector_mode;                     // how the detector is applied, e.g. "whole320" or "tiles320o48" (part of the model identity)
    FaceModelId embedder;
    std::string aligner;
    EmbeddingSpec space;                           // embedder identity, preprocessing, dimension, dtype, metric
    bool        synthetic = false;
};

// The identity of an embedding space a query belongs to (compatibility key; the detector is not part of it).
struct FaceSpace { EmbeddingSpec embedding; std::string aligner; };

struct FaceToStore {
    DetectedFace face;                             // box + landmarks + score (stored-image pixels)
    std::array<float, 6> align{};
    FaceQuality quality;
    std::vector<float> embedding;                  // raw or normalised; the index validates (dimension, NaN, norm) and L2-normalises
    std::vector<uint8_t> crop_jpeg;                // optional (empty = none)
    int crop_width = 0, crop_height = 0;
};

// Per-frame record: prevents duplicate work, survives a restart and carries the rejection report.
struct FaceFrameProgress {
    std::string source_type = "display";
    std::string source_kind;
    int64_t     frame_id = 0;
    int64_t     model_id = 0;
    std::string status;                            // "ok" | "image_unavailable" | "error"
    int         faces_found = 0, faces_indexed = 0, faces_rejected = 0;
    std::map<std::string, int> reject_reasons;     // stable reason code -> count
    std::string error;
    int64_t     capture_utc_ms = 0;
    std::string pop_session_id;
    int64_t     processed_utc_ms = 0;                 // last attempt
    int         attempts = 1;                         // how many times this frame was processed for this model (explicit retries / reindexing)
    int64_t     first_attempt_utc_ms = 0;
};

struct FaceIndexResult {
    enum class Code { Indexed, FrameNotFound, InvalidArgument, ModelMismatch, InvalidVector, DatabaseError, NotOpen, BiometricNotApproved, SourceNotEnabled, SessionSuppressed };
    Code        code = Code::NotOpen;
    std::string message;
    int         indexed = 0, duplicates = 0, invalid = 0;
    int         replaced = 0;                         // observations of this frame and model removed by an explicit reindex before the new ones were stored
    double      elapsed_ms = 0;
    double      crop_write_ms = 0, commit_ms = 0;   // of elapsed_ms: writing the crop files, and the SQLite COMMIT (journal sync); the rest is statements
    bool ok() const { return code == Code::Indexed; }
};

struct FaceSearchOptions {
    int         top_k = 5;                         // [1, 100]
    int64_t     start_utc_ms = 0, end_utc_ms = 0;  // capture time window (0 = unbounded)
    std::string pop_session_id;                    // restrict to one Proof-of-Play session
    std::string expected_media_id;                 // restrict to one advertisement
    std::string source_type;                       // "display" (default and only enabled source); anything else is refused
    std::string source_kind;                       // "history" | "checkpoint" | "" = both
    // Excluding the query observation: the same face row, and/or every face of the query frame.
    int64_t     exclude_face_id = 0;
    std::string exclude_frame_source_type = "display";   // with exclude_frame_id: drop every face observed in that frame (source_type, kind, id)
    std::string exclude_frame_kind;
    int64_t     exclude_frame_id = 0;
    bool        has_min_similarity = false;        // opt-in; there is no calibrated default
    float       min_similarity = 0.0f;
};

struct FaceHit {
    FaceRegion region;
    float similarity = 0.0f, distance = 0.0f;      // cosine; NOT a probability of identity
    bool  crop_available = false;
    bool  frame_available = false;                 // the source display JPEG is still retained (looked up by the caller's source)
};

struct FaceSearchResult {
    enum class Code { Ok, NoCompatibleIndex, InvalidVector, InvalidArgument, DatabaseError, NotOpen };
    Code        code = Code::NotOpen;
    std::string message;
    std::vector<FaceHit> hits;
    uint64_t    candidates = 0;                    // vectors compared (exact scan)
    uint64_t    index_size = 0;                    // compatible vectors in the index (before filters)
    double      elapsed_ms = 0;
    bool ok() const { return code == Code::Ok; }
};

struct FaceFilter { int64_t start_utc_ms = 0, end_utc_ms = 0; std::string pop_session_id, expected_media_id, source_type, source_kind; int64_t frame_id = 0; };
struct FaceFrameKey { std::string source_type, source_kind; int64_t frame_id = 0; };

struct FaceIndexSummary {
    bool open = false;
    int  schema_version = 0;
    uint64_t faces = 0, synthetic_faces = 0, vector_bytes = 0, db_bytes = 0;
    uint64_t frames_processed = 0, frames_with_faces = 0, frames_failed = 0, frames_image_unavailable = 0;
    uint64_t faces_found = 0, faces_rejected = 0;
    std::map<std::string, uint64_t> reject_reasons;            // totals over all processed frames
    uint64_t crops_retained = 0, crops_expired = 0, crop_bytes = 0;
    int64_t  oldest_capture_utc_ms = 0, newest_capture_utc_ms = 0, last_processed_utc_ms = 0;
    std::vector<FaceModelInfo> models;
    int      embedding_retention_hours = 0, crop_retention_hours = 0;
};

struct FacePruneResult { uint64_t faces_removed = 0, crops_removed = 0, bytes_freed = 0, progress_removed = 0; };

// ---- session-scoped lifecycle (see docs/FACE_DATA_LIFECYCLE.md) ----
// What faces.db holds for one Proof-of-Play session (read-only; the dry run of a purge). No vector, crop or image content: counts and sizes only.
struct FaceSessionInventory {
    bool        open = false;
    uint64_t    faces = 0, vectors = 0, vector_bytes = 0, crops_retained = 0, crop_bytes = 0, progress_rows = 0, frames = 0;
    int64_t     first_capture_utc_ms = 0, last_capture_utc_ms = 0;
    std::vector<int64_t> model_ids;
    bool        suppressed = false;                // a tombstone exists: the indexer will not process this session's frames
    std::string suppression;                       // "utc_ms|expires_utc_ms|reason" of the tombstone
};
// One-transaction result. On failure (ok == false) NOTHING was changed: rows, vectors, progress, tombstone and crop files are as before.
struct FaceSessionPurgeResult {
    bool        ok = false;
    std::string error;
    uint64_t    faces_removed = 0, progress_removed = 0, crops_removed = 0, crop_bytes = 0;
    bool        suppressed = false;                // the tombstone was written in the same transaction
    uint64_t    crop_unlink_failed = 0;            // files still present after the commit (the next open() sweeps any file no row names)
};

class FaceIndex {
public:
    explicit FaceIndex(FaceIndexConfig cfg);
    ~FaceIndex();
    FaceIndex(const FaceIndex&) = delete;
    FaceIndex& operator=(const FaceIndex&) = delete;

    bool open(std::string& err);
    bool is_open() const;
    void close();
    const FaceIndexConfig& config() const;

    // Registers (or finds) the model identity row. `synthetic` marks a mock pipeline.
    // The identity is detector (name, version, sha256) + detector mode + aligner + embedder (name, version, sha256) + preprocessing + dimension + dtype + metric:
    // any change is a new model row, a separate embedding space, and its own per-frame progress (see FaceFrameProgress).
    bool register_model(const FaceModelId& detector, const std::string& detector_mode, const FaceModelId& embedder, const std::string& aligner, const EmbeddingSpec& space,
                        bool synthetic, int64_t& model_id, std::string& err);

    // One frame's result in ONE short transaction: its accepted faces (+ vectors + crops), the progress record and an optional meta key/value
    // (the live cursor). Faces already stored for this frame/box/model are left untouched and counted as duplicates. On any failure nothing is
    // written (new crop files are removed). `frame` supplies the Proof-of-Play provenance of the source frame. Only enabled sources are accepted
    // (face_source_enabled(): display); anything else returns SourceNotEnabled and writes nothing.
    // `replace` = explicit reindex of this frame for THIS model: its existing observations (rows, vectors, crops) are deleted in the same transaction
    // before the new ones are stored, so a reprocessed frame never produces duplicates; observations of other models are untouched.
    FaceIndexResult index_frame(const ObjSrcFrame& frame, int64_t model_id, const std::vector<FaceToStore>& faces, FaceFrameProgress progress,
                                const std::string& meta_key = {}, const std::string& meta_value = {}, bool replace = false);

    // Progress / meta
    bool get_progress(const std::string& source_type, const std::string& source_kind, int64_t frame_id, int64_t model_id, FaceFrameProgress& out);
    // True when ANY model has a progress record for the frame identity (source_type, source_kind, frame_id): one primary-key prefix lookup. Used by live discovery, which never re-indexes a frame it has seen.
    bool frame_has_progress(const std::string& source_type, const std::string& source_kind, int64_t frame_id);
    // Upsert (frames with no faces, errors, expired JPEGs). `attempts` counts the processings of the frame for the model and is incremented on every upsert.
    bool record_progress(const FaceFrameProgress& p);
    bool get_meta(const std::string& key, std::string& value);
    bool set_meta(const std::string& key, const std::string& value);

    // Search (exact cosine over the bounded dataset). `source` (optional) is used to report whether the parent JPEG is still retained.
    FaceSearchResult search_by_vector(const std::vector<float>& query, const FaceSpace& space, const FaceSearchOptions& o, ObjectFrameSource* source = nullptr);
    FaceSearchResult search_by_face(int64_t face_id, const FaceSearchOptions& o, ObjectFrameSource* source = nullptr);

    bool get_face(int64_t face_id, FaceRegion& out);
    std::vector<FaceRegion> list_faces(const FaceFilter& f, int limit, int offset, bool newest_first, uint64_t* total = nullptr);
    bool get_model(int64_t model_id, FaceModelInfo& out);
    // 0 ok, 1 unknown face, 2 no crop stored / removed by retention, 3 crop file missing.
    int stored_crop_jpeg(int64_t face_id, std::vector<uint8_t>& out, std::string& err);
    FaceIndexSummary summary();

    // ---- retention and deletion (never touches source frames) ----
    FacePruneResult prune(int64_t now_utc_ms);                          // expiry, crop retention, crop quota, max_faces
    FacePruneResult delete_session(const std::string& pop_session_id);  // all faces + progress of a Proof-of-Play session
    FacePruneResult delete_frame(const std::string& source_type, const std::string& source_kind, int64_t frame_id);   // the source frame was removed
    FacePruneResult delete_model(int64_t model_id);                     // retire one embedding space: its faces, vectors, crops and progress (e.g. after a model change)
    FacePruneResult delete_all();

    // Session-scoped purge in ONE transaction: the session's observations (rows + vectors), its progress rows and, when `suppress` is set, a tombstone that stops the
    // indexer (live scan, backfill) and index_frame() from re-creating face data from the session's source frames that remain stored (a face purge does NOT
    // delete Proof-of-Play evidence, so the frames may well still exist). Crop files are unlinked only AFTER the commit: a crash in between leaves orphan files that
    // open() sweeps, never a row whose file is gone. Idempotent: a repeated call finds nothing to remove and still succeeds.
    FaceSessionPurgeResult purge_session(const std::string& pop_session_id, bool suppress, const std::string& reason);
    FaceSessionInventory session_inventory(const std::string& pop_session_id);
    // Tombstones (face_meta rows "suppressed_session:<id>"; no schema change). expires 0 = kept until cleared.
    bool session_suppressed(const std::string& pop_session_id, std::string* info = nullptr);
    bool suppress_session(const std::string& pop_session_id, const std::string& reason, int64_t expires_utc_ms = 0);
    bool unsuppress_session(const std::string& pop_session_id);
    std::vector<std::string> suppressed_sessions(int limit = 1000);
    // Deferred space reclamation: secure_delete has already zeroed deleted data in place, so VACUUM only shrinks the file. It rewrites the whole database, takes an exclusive
    // lock and writes about 2x the file size to the card, so it must not run on every deletion: call this from housekeeping. Vacuums only when the free pages are at least
    // min_free_ratio of the file AND at least min_free_bytes.
    bool freelist_stats(uint64_t& page_count, uint64_t& free_pages, uint64_t& page_size);
    bool maybe_vacuum(double min_free_ratio, uint64_t min_free_bytes, bool& vacuumed, std::string& err);
    // Rebuilds faces.db without free pages. The connection runs with PRAGMA secure_delete=ON, so deleted observations and vectors are zeroed in place; vacuum() additionally
    // shrinks the file. Crop JPEGs are unlinked (a flash card may keep the blocks until reused: the retention is short and the storage should be access-controlled / encrypted).
    bool vacuum(std::string& err);
    // Distinct processed frames (type, kind, id), oldest first, for source reconciliation.
    std::vector<FaceFrameKey> stored_frames(int limit, int offset);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The sources the schema can describe, and the ones this build processes. The camera is reserved by the schema only: face_source_enabled("camera") is false and
// nothing in the library, the API or the dashboard can index, search or list audience-camera faces.
bool face_source_valid(const std::string& source_type, const std::string& source_kind);     // display+history|checkpoint, or camera+""
bool face_source_enabled(const std::string& source_type);                                   // display only
const char* face_source_kind_ok(const std::string& kind);   // "history" / "checkpoint" -> itself, else nullptr (display kinds)

} // namespace visualmemory

#endif // VISUALMEMORY_FACE_INDEX_H
