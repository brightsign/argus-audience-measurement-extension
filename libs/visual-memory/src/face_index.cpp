// SPDX-License-Identifier: MIT
#include "visualmemory/face_index.h"

#include "embedding_math.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <queue>
#include <sstream>
#include <unordered_set>

namespace visualmemory {

namespace {
constexpr int kSchemaVersion = 2;
constexpr const char* kCropDir = "face_crops";

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
double since_ms(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
std::string col_text(sqlite3_stmt* s, int c) { const unsigned char* t = sqlite3_column_text(s, c); return t ? reinterpret_cast<const char*>(t) : std::string{}; }

struct Stmt {
    sqlite3_stmt* s = nullptr;
    Stmt(sqlite3* db, const std::string& sql) { if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) s = nullptr; }
    ~Stmt() { if (s) sqlite3_finalize(s); }
    explicit operator bool() const { return s != nullptr; }
};

float dot_product(const float* a, const float* b, int n) {
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0; int i = 0;
    for (; i + 4 <= n; i += 4) { s0 += a[i] * b[i]; s1 += a[i + 1] * b[i + 1]; s2 += a[i + 2] * b[i + 2]; s3 += a[i + 3] * b[i + 3]; }
    for (; i < n; ++i) s0 += a[i] * b[i];
    return (s0 + s1) + (s2 + s3);
}

std::string reasons_to_text(const std::map<std::string, int>& m) {
    std::string t;
    for (const auto& kv : m) { if (!t.empty()) t += ';'; t += kv.first + "=" + std::to_string(kv.second); }
    return t;
}
std::map<std::string, int> reasons_from_text(const std::string& t) {
    std::map<std::string, int> m; std::stringstream ss(t); std::string item;
    while (std::getline(ss, item, ';')) {
        const auto eq = item.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        try { m[item.substr(0, eq)] += std::stoi(item.substr(eq + 1)); } catch (...) {}
    }
    return m;
}

const char* kFaceCols =
    "r.face_id,r.source_kind,r.frame_id,r.pop_session_id,r.expected_media_id,r.reported_media_id,r.provenance,r.capture_utc_ms,"
    "r.playback_offset_ms,r.time_uncertainty_ms,r.frame_sha256,r.image_width,r.image_height,r.bbox_x,r.bbox_y,r.bbox_w,r.bbox_h,"
    "r.landmarks,r.align_params,r.det_score,r.face_px,r.sharpness,r.eye_distance,r.roll_deg,r.yaw_proxy,r.model_id,r.crop_path,"
    "r.crop_bytes,r.crop_width,r.crop_height,r.crop_removed_at,r.created_at,r.expires_at,m.synthetic,r.source_type";

FaceRegion row_face(sqlite3_stmt* s) {
    FaceRegion f;
    f.face_id = sqlite3_column_int64(s, 0); f.source_kind = col_text(s, 1); f.frame_id = sqlite3_column_int64(s, 2);
    f.pop_session_id = col_text(s, 3); f.expected_media_id = col_text(s, 4); f.reported_media_id = col_text(s, 5); f.provenance = col_text(s, 6);
    f.capture_utc_ms = sqlite3_column_int64(s, 7);
    f.playback_offset_ms = sqlite3_column_type(s, 8) == SQLITE_NULL ? -1 : sqlite3_column_int64(s, 8);
    f.time_uncertainty_ms = sqlite3_column_type(s, 9) == SQLITE_NULL ? -1 : sqlite3_column_int(s, 9);
    f.frame_sha256 = col_text(s, 10); f.image_width = sqlite3_column_int(s, 11); f.image_height = sqlite3_column_int(s, 12);
    f.box = {sqlite3_column_int(s, 13), sqlite3_column_int(s, 14), sqlite3_column_int(s, 15), sqlite3_column_int(s, 16)};
    if (const void* b = sqlite3_column_blob(s, 17); b && sqlite3_column_bytes(s, 17) == 10 * static_cast<int>(sizeof(float))) {
        const float* p = static_cast<const float*>(b); for (int i = 0; i < 5; ++i) f.landmarks[static_cast<size_t>(i)] = {p[2 * i], p[2 * i + 1]};
    }
    if (const void* b = sqlite3_column_blob(s, 18); b && sqlite3_column_bytes(s, 18) == 6 * static_cast<int>(sizeof(float))) std::memcpy(f.align.data(), b, 6 * sizeof(float));
    f.quality.det_score = static_cast<float>(sqlite3_column_double(s, 19)); f.quality.face_px = sqlite3_column_int(s, 20);
    f.quality.sharpness = static_cast<float>(sqlite3_column_double(s, 21)); f.quality.eye_distance_px = static_cast<float>(sqlite3_column_double(s, 22));
    f.quality.roll_deg = static_cast<float>(sqlite3_column_double(s, 23)); f.quality.yaw_proxy = static_cast<float>(sqlite3_column_double(s, 24));
    f.model_id = sqlite3_column_int64(s, 25);
    const bool has_path = sqlite3_column_type(s, 26) != SQLITE_NULL, removed = sqlite3_column_type(s, 30) != SQLITE_NULL;
    if (has_path) f.crop_rel = col_text(s, 26);
    f.crop_state = !has_path ? "none" : (removed ? "expired" : "retained");
    f.crop_bytes = static_cast<uint64_t>(sqlite3_column_int64(s, 27)); f.crop_width = sqlite3_column_int(s, 28); f.crop_height = sqlite3_column_int(s, 29);
    f.created_utc_ms = sqlite3_column_int64(s, 31); f.expires_utc_ms = sqlite3_column_int64(s, 32);
    f.synthetic = sqlite3_column_int(s, 33) != 0;
    f.source_type = col_text(s, 34); if (f.source_type.empty()) f.source_type = "display";
    return f;
}

bool write_file_atomic(const std::filesystem::path& p, const std::vector<uint8_t>& data) {
    std::error_code ec; std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.string() + ".tmp";
    { std::ofstream o(tmp, std::ios::binary | std::ios::trunc); if (!o) return false; o.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size())); if (!o) return false; }
    std::filesystem::rename(tmp, p, ec);
    if (ec) { std::filesystem::remove(tmp, ec); return false; }
    return true;
}
} // namespace

bool face_source_valid(const std::string& t, const std::string& k) {
    if (t == "display") return k == "history" || k == "checkpoint";
    if (t == "camera") return k.empty();
    return false;
}
bool face_source_enabled(const std::string& t) { return t == "display"; }

const char* face_source_kind_ok(const std::string& kind) {
    if (kind == "history") return "history";
    if (kind == "checkpoint") return "checkpoint";
    return nullptr;
}

struct FaceIndex::Impl {
    FaceIndexConfig cfg;
    std::mutex mu;
    sqlite3* db = nullptr;

    explicit Impl(FaceIndexConfig c) : cfg(std::move(c)) {}

    bool exec(const char* sql, std::string& err) {
        char* m = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &m) != SQLITE_OK) { err = m ? m : "sqlite error"; sqlite3_free(m); return false; }
        return true;
    }
    int user_version() { Stmt q(db, "PRAGMA user_version;"); return (q && sqlite3_step(q.s) == SQLITE_ROW) ? sqlite3_column_int(q.s, 0) : -1; }

    static const char* ddl_v2() {
        return
            "CREATE TABLE IF NOT EXISTS face_meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS face_models(model_id INTEGER PRIMARY KEY,"
            " detector_name TEXT NOT NULL,detector_version TEXT NOT NULL,detector_sha256 TEXT NOT NULL,detector_mode TEXT NOT NULL DEFAULT '',"
            " embedder_name TEXT NOT NULL,embedder_version TEXT NOT NULL,embedder_sha256 TEXT NOT NULL,aligner TEXT NOT NULL,"
            " preprocessing TEXT NOT NULL,dimension INTEGER NOT NULL,dtype TEXT NOT NULL,metric TEXT NOT NULL,"
            " synthetic INTEGER NOT NULL DEFAULT 0,created_at INTEGER NOT NULL,"
            " UNIQUE(detector_name,detector_version,detector_sha256,detector_mode,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric));"
            "CREATE TABLE IF NOT EXISTS face_regions(face_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            " source_type TEXT NOT NULL DEFAULT 'display',source_kind TEXT NOT NULL,frame_id INTEGER NOT NULL,"
            " pop_session_id TEXT NOT NULL DEFAULT '',expected_media_id TEXT NOT NULL DEFAULT '',reported_media_id TEXT NOT NULL DEFAULT '',"
            " provenance TEXT NOT NULL DEFAULT '',capture_utc_ms INTEGER NOT NULL,playback_offset_ms INTEGER,time_uncertainty_ms INTEGER,"
            " frame_sha256 TEXT NOT NULL DEFAULT '',image_width INTEGER NOT NULL,image_height INTEGER NOT NULL,"
            " bbox_x INTEGER NOT NULL,bbox_y INTEGER NOT NULL,bbox_w INTEGER NOT NULL,bbox_h INTEGER NOT NULL,"
            " landmarks BLOB,align_params BLOB,det_score REAL NOT NULL,face_px INTEGER NOT NULL,sharpness REAL NOT NULL DEFAULT 0,"
            " eye_distance REAL NOT NULL DEFAULT 0,roll_deg REAL NOT NULL DEFAULT 0,yaw_proxy REAL NOT NULL DEFAULT 0,"
            " model_id INTEGER NOT NULL REFERENCES face_models(model_id),crop_path TEXT,crop_bytes INTEGER NOT NULL DEFAULT 0,"
            " crop_width INTEGER NOT NULL DEFAULT 0,crop_height INTEGER NOT NULL DEFAULT 0,crop_removed_at INTEGER,"
            " created_at INTEGER NOT NULL,expires_at INTEGER NOT NULL DEFAULT 0,"
            " CHECK((source_type='display' AND source_kind IN ('history','checkpoint')) OR (source_type='camera' AND source_kind='')),"
            " UNIQUE(source_type,source_kind,frame_id,bbox_x,bbox_y,bbox_w,bbox_h,model_id));"
            "CREATE TABLE IF NOT EXISTS face_vectors(face_id INTEGER PRIMARY KEY REFERENCES face_regions(face_id) ON DELETE CASCADE,embedding BLOB NOT NULL);"
            "CREATE TABLE IF NOT EXISTS face_frame_progress(source_type TEXT NOT NULL DEFAULT 'display',source_kind TEXT NOT NULL,frame_id INTEGER NOT NULL,model_id INTEGER NOT NULL,"
            " status TEXT NOT NULL,faces_found INTEGER NOT NULL DEFAULT 0,faces_indexed INTEGER NOT NULL DEFAULT 0,faces_rejected INTEGER NOT NULL DEFAULT 0,"
            " reject_reasons TEXT NOT NULL DEFAULT '',error TEXT NOT NULL DEFAULT '',capture_utc_ms INTEGER NOT NULL DEFAULT 0,"
            " pop_session_id TEXT NOT NULL DEFAULT '',processed_at INTEGER NOT NULL,attempts INTEGER NOT NULL DEFAULT 1,first_attempt_at INTEGER NOT NULL DEFAULT 0,"
            " PRIMARY KEY(source_type,source_kind,frame_id,model_id)) WITHOUT ROWID;"
            "CREATE INDEX IF NOT EXISTS ix_face_frame ON face_regions(source_type,source_kind,frame_id);"
            "CREATE INDEX IF NOT EXISTS ix_face_time ON face_regions(capture_utc_ms);"
            "CREATE INDEX IF NOT EXISTS ix_face_session ON face_regions(pop_session_id) WHERE pop_session_id<>'';"
            "CREATE INDEX IF NOT EXISTS ix_face_expiry ON face_regions(expires_at) WHERE expires_at>0;"
            "CREATE INDEX IF NOT EXISTS ix_face_model ON face_regions(model_id);"
            "CREATE INDEX IF NOT EXISTS ix_face_prog_time ON face_frame_progress(capture_utc_ms);"
            "CREATE INDEX IF NOT EXISTS ix_face_prog_session ON face_frame_progress(pop_session_id) WHERE pop_session_id<>'';";
    }

    // v1 (display-only, never deployed) -> v2 (source-aware, detector mode in the model identity, attempt counters): the standard rebuild procedure
    // (foreign keys off for the rebuild so dropping the old parent does not cascade into face_vectors); every row and face_id is preserved.
    bool migrate_v1_to_v2(std::string& err) {
        if (!exec("PRAGMA foreign_keys=OFF;", err)) return false;
        bool ok = exec("BEGIN IMMEDIATE;", err);
        if (ok) {
            ok = exec(
                "ALTER TABLE face_models RENAME TO face_models_v1;"
                "ALTER TABLE face_regions RENAME TO face_regions_v1;"
                "ALTER TABLE face_frame_progress RENAME TO face_frame_progress_v1;"
                "DROP INDEX IF EXISTS ix_face_frame; DROP INDEX IF EXISTS ix_face_time; DROP INDEX IF EXISTS ix_face_session; DROP INDEX IF EXISTS ix_face_expiry;"
                "DROP INDEX IF EXISTS ix_face_prog_time; DROP INDEX IF EXISTS ix_face_prog_session;", err);
            if (ok) ok = exec(ddl_v2(), err);
            if (ok) ok = exec(
                "INSERT INTO face_models(model_id,detector_name,detector_version,detector_sha256,detector_mode,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric,synthetic,created_at)"
                " SELECT model_id,detector_name,detector_version,detector_sha256,'',embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric,synthetic,created_at FROM face_models_v1;"
                "INSERT INTO face_regions(face_id,source_type,source_kind,frame_id,pop_session_id,expected_media_id,reported_media_id,provenance,capture_utc_ms,playback_offset_ms,time_uncertainty_ms,frame_sha256,image_width,image_height,"
                " bbox_x,bbox_y,bbox_w,bbox_h,landmarks,align_params,det_score,face_px,sharpness,eye_distance,roll_deg,yaw_proxy,model_id,crop_path,crop_bytes,crop_width,crop_height,crop_removed_at,created_at,expires_at)"
                " SELECT face_id,'display',source_kind,frame_id,pop_session_id,expected_media_id,reported_media_id,provenance,capture_utc_ms,playback_offset_ms,time_uncertainty_ms,frame_sha256,image_width,image_height,"
                " bbox_x,bbox_y,bbox_w,bbox_h,landmarks,align_params,det_score,face_px,sharpness,eye_distance,roll_deg,yaw_proxy,model_id,crop_path,crop_bytes,crop_width,crop_height,crop_removed_at,created_at,expires_at FROM face_regions_v1;"
                "INSERT INTO face_frame_progress(source_type,source_kind,frame_id,model_id,status,faces_found,faces_indexed,faces_rejected,reject_reasons,error,capture_utc_ms,pop_session_id,processed_at,attempts,first_attempt_at)"
                " SELECT 'display',source_kind,frame_id,model_id,status,faces_found,faces_indexed,faces_rejected,reject_reasons,error,capture_utc_ms,pop_session_id,processed_at,1,processed_at FROM face_frame_progress_v1;"
                "DROP TABLE face_frame_progress_v1; DROP TABLE face_regions_v1; DROP TABLE face_models_v1;"
                "PRAGMA user_version=2;", err);
            if (ok) ok = exec("COMMIT;", err); else { std::string e2; exec("ROLLBACK;", e2); }
        }
        std::string e3; exec("PRAGMA foreign_keys=ON;", e3);
        return ok;
    }

    bool migrate(std::string& err) {
        const int v = user_version();
        if (v > kSchemaVersion) { err = "faces.db schema " + std::to_string(v) + " is newer than this library (" + std::to_string(kSchemaVersion) + ")"; return false; }
        if (v == 1) {
            const std::filesystem::path src = std::filesystem::path(cfg.root_directory) / "faces.db", bak = std::filesystem::path(cfg.root_directory) / "faces.db.pre-v2";
            std::error_code ec;
            if (!std::filesystem::exists(bak, ec)) { exec("PRAGMA wal_checkpoint(TRUNCATE);", err); std::filesystem::copy_file(src, bak, std::filesystem::copy_options::none, ec); if (ec) { err = "cannot keep faces.db.pre-v2: " + ec.message(); return false; } }
            return migrate_v1_to_v2(err);
        }
        if (v >= 2) return true;
        if (!exec("BEGIN IMMEDIATE;", err)) return false;
        const std::string ddl = std::string(ddl_v2()) + "PRAGMA user_version=2;";
        if (!exec(ddl.c_str(), err)) { std::string e2; exec("ROLLBACK;", e2); return false; }
        return exec("COMMIT;", err);
    }

    std::filesystem::path crop_path(const std::string& rel) const { return std::filesystem::path(cfg.root_directory) / rel; }
    void remove_crop(const std::string& rel) { if (rel.empty()) return; std::error_code ec; std::filesystem::remove(crop_path(rel), ec); }

    // Deletes face rows given by a WHERE clause; vectors go with them (ON DELETE CASCADE). Caller holds mu AND an open transaction. The crop files of the deleted rows are
    // only COLLECTED (`files`): they are unlinked by the caller after the COMMIT, so a failed or interrupted transaction never leaves a row whose file is already gone.
    FacePruneResult delete_where_tx(const std::string& where, const std::function<void(sqlite3_stmt*)>& bind, std::vector<std::string>& files, bool& ok) {
        FacePruneResult res;
        std::vector<std::pair<int64_t, std::string>> rows;
        {
            Stmt q(db, "SELECT face_id,crop_path,crop_bytes,crop_removed_at FROM face_regions r WHERE " + where);
            if (!q) { ok = false; return res; }
            bind(q.s);
            while (sqlite3_step(q.s) == SQLITE_ROW) {
                std::string p = sqlite3_column_type(q.s, 1) == SQLITE_NULL || sqlite3_column_type(q.s, 3) != SQLITE_NULL ? std::string() : col_text(q.s, 1);
                if (!p.empty()) res.bytes_freed += static_cast<uint64_t>(sqlite3_column_int64(q.s, 2));
                rows.push_back({sqlite3_column_int64(q.s, 0), p});
            }
        }
        // ONE set-based statement (vectors follow by ON DELETE CASCADE): a row-by-row delete rewrote the same pages again and again (34 MB written to delete 2,000 faces of a 21 MB file)
        if (!rows.empty()) {
            Stmt d(db, "DELETE FROM face_regions WHERE face_id IN (SELECT face_id FROM face_regions r WHERE " + where + ");");
            if (!d) { ok = false; return res; }
            bind(d.s);
            if (sqlite3_step(d.s) != SQLITE_DONE) { ok = false; return res; }
        }
        for (const auto& r : rows) {
            ++res.faces_removed;
            if (!r.second.empty()) { files.push_back(r.second); ++res.crops_removed; }
        }
        return res;
    }

    // Own transaction (used by retention and the whole-index deletions). All-or-nothing; the files go after the commit.
    FacePruneResult delete_where(const std::string& where, const std::function<void(sqlite3_stmt*)>& bind) {
        std::string e;
        if (!exec("BEGIN IMMEDIATE;", e)) return {};
        std::vector<std::string> files; bool ok = true;
        FacePruneResult res = delete_where_tx(where, bind, files, ok);
        if (!ok || !exec("COMMIT;", e)) { std::string e2; exec("ROLLBACK;", e2); return {}; }
        for (const auto& f : files) remove_crop(f);
        return res;
    }

    static constexpr const char* kSuppressPrefix = "suppressed_session:";
    bool suppression_of(const std::string& sid, std::string* info) {            // caller holds mu
        Stmt q(db, "SELECT value FROM face_meta WHERE key=?;");
        if (!q) return false;
        const std::string key = std::string(kSuppressPrefix) + sid;
        sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(q.s) != SQLITE_ROW) return false;
        if (info) *info = col_text(q.s, 0);
        return true;
    }
};

FaceIndex::FaceIndex(FaceIndexConfig cfg) : impl_(std::make_unique<Impl>(std::move(cfg))) {}
FaceIndex::~FaceIndex() { close(); }
const FaceIndexConfig& FaceIndex::config() const { return impl_->cfg; }

bool FaceIndex::open(std::string& err) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->db) return true;
    std::error_code ec; std::filesystem::create_directories(impl_->cfg.root_directory, ec);
    const std::string path = (std::filesystem::path(impl_->cfg.root_directory) / "faces.db").string();
    if (sqlite3_open_v2(path.c_str(), &impl_->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
        err = impl_->db ? sqlite3_errmsg(impl_->db) : "sqlite3_open failed";
        if (impl_->db) { sqlite3_close(impl_->db); impl_->db = nullptr; }
        return false;
    }
    sqlite3_busy_timeout(impl_->db, impl_->cfg.busy_timeout_ms);
    std::string e;
    // secure_delete: deleted rows and vectors are overwritten with zeros instead of lingering in free pages (biometric data must really go when it is purged).
    impl_->exec("PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA secure_delete=ON;", e);
    if (!impl_->migrate(err)) { sqlite3_close(impl_->db); impl_->db = nullptr; return false; }
    // Crash recovery: a crop file whose transaction never committed is an orphan (no row names it): remove those and stray .tmp files.
    {
        std::error_code ec2;
        const auto dir = std::filesystem::path(impl_->cfg.root_directory) / kCropDir;
        if (std::filesystem::exists(dir, ec2)) {
            // One query for the names the rows refer to, then a set lookup per file (a per-file query without an index on crop_path was O(files x rows): 17 s at 18,000 crops)
            std::unordered_set<std::string> live;
            { Stmt q(impl_->db, "SELECT crop_path FROM face_regions WHERE crop_path IS NOT NULL;"); while (q && sqlite3_step(q.s) == SQLITE_ROW) live.insert(col_text(q.s, 0)); }
            for (const auto& ent : std::filesystem::directory_iterator(dir, ec2)) {
                const std::string name = ent.path().filename().string();
                bool orphan = name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0;
                if (!orphan && name.size() > 4 && name.compare(name.size() - 4, 4, ".jpg") == 0) orphan = live.find(std::string(kCropDir) + "/" + name) == live.end();
                if (orphan) std::filesystem::remove(ent.path(), ec2);
            }
        }
    }
    return true;
}
bool FaceIndex::is_open() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->db != nullptr; }
void FaceIndex::close() { std::lock_guard<std::mutex> lk(impl_->mu); if (impl_->db) { sqlite3_close(impl_->db); impl_->db = nullptr; } }

bool FaceIndex::register_model(const FaceModelId& det, const std::string& det_mode, const FaceModelId& emb, const std::string& aligner, const EmbeddingSpec& sp, bool synthetic,
                               int64_t& model_id, std::string& err) {
    if (sp.dimension <= 0 || sp.dimension > 8192) { err = "invalid embedding dimension"; return false; }
    if (sp.dtype != "f32") { err = "unsupported vector dtype '" + sp.dtype + "'"; return false; }
    if (sp.metric != "cosine") { err = "unsupported metric '" + sp.metric + "'"; return false; }
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) { err = "face index not open"; return false; }
    sqlite3* db = impl_->db;
    {
        Stmt q(db, "SELECT model_id FROM face_models WHERE detector_name=? AND detector_version=? AND detector_sha256=? AND detector_mode=? AND embedder_name=? AND embedder_version=?"
                   " AND embedder_sha256=? AND aligner=? AND preprocessing=? AND dimension=? AND dtype=? AND metric=?;");
        if (!q) { err = sqlite3_errmsg(db); return false; }
        int i = 1;
        for (const std::string* s : {&det.name, &det.version, &det.sha256, &det_mode, &emb.name, &emb.version, &emb.sha256, &aligner, &sp.preprocessing}) sqlite3_bind_text(q.s, i++, s->c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(q.s, i++, sp.dimension); sqlite3_bind_text(q.s, i++, sp.dtype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, i++, sp.metric.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(q.s) == SQLITE_ROW) { model_id = sqlite3_column_int64(q.s, 0); return true; }
    }
    Stmt ins(db, "INSERT INTO face_models(detector_name,detector_version,detector_sha256,detector_mode,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric,synthetic,created_at)"
                 " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?);");
    if (!ins) { err = sqlite3_errmsg(db); return false; }
    int i = 1;
    for (const std::string* s : {&det.name, &det.version, &det.sha256, &det_mode, &emb.name, &emb.version, &emb.sha256, &aligner, &sp.preprocessing}) sqlite3_bind_text(ins.s, i++, s->c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(ins.s, i++, sp.dimension); sqlite3_bind_text(ins.s, i++, sp.dtype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(ins.s, i++, sp.metric.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(ins.s, i++, synthetic ? 1 : 0); sqlite3_bind_int64(ins.s, i++, now_ms());
    if (sqlite3_step(ins.s) != SQLITE_DONE) { err = sqlite3_errmsg(db); return false; }
    model_id = sqlite3_last_insert_rowid(db);
    return true;
}

bool FaceIndex::get_model(int64_t model_id, FaceModelInfo& m) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, "SELECT model_id,detector_name,detector_version,detector_sha256,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric,synthetic,detector_mode FROM face_models WHERE model_id=?;");
    if (!q) return false;
    sqlite3_bind_int64(q.s, 1, model_id);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    m.detector_mode = col_text(q.s, 13);
    m.model_id = sqlite3_column_int64(q.s, 0); m.detector = {col_text(q.s, 1), col_text(q.s, 2), col_text(q.s, 3)};
    m.embedder = {col_text(q.s, 4), col_text(q.s, 5), col_text(q.s, 6)}; m.aligner = col_text(q.s, 7);
    m.space.model_name = m.embedder.name; m.space.model_version = m.embedder.version; m.space.model_sha256 = m.embedder.sha256;
    m.space.preprocessing = col_text(q.s, 8); m.space.dimension = sqlite3_column_int(q.s, 9); m.space.dtype = col_text(q.s, 10); m.space.metric = col_text(q.s, 11);
    m.synthetic = sqlite3_column_int(q.s, 12) != 0;
    return true;
}

bool FaceIndex::get_meta(const std::string& key, std::string& value) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, "SELECT value FROM face_meta WHERE key=?;");
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    value = col_text(q.s, 0); return true;
}
bool FaceIndex::set_meta(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, "INSERT INTO face_meta(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(q.s) == SQLITE_DONE;
}

namespace {
bool put_progress(sqlite3* db, const FaceFrameProgress& p) {
    // Upsert: the first attempt time is kept, `attempts` counts every processing of this frame for this model (explicit retries, reindexing).
    Stmt q(db, "INSERT INTO face_frame_progress(source_type,source_kind,frame_id,model_id,status,faces_found,faces_indexed,faces_rejected,reject_reasons,error,capture_utc_ms,pop_session_id,processed_at,attempts,first_attempt_at)"
               " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,1,?)"
               " ON CONFLICT(source_type,source_kind,frame_id,model_id) DO UPDATE SET status=excluded.status,faces_found=excluded.faces_found,faces_indexed=excluded.faces_indexed,"
               " faces_rejected=excluded.faces_rejected,reject_reasons=excluded.reject_reasons,error=excluded.error,capture_utc_ms=excluded.capture_utc_ms,pop_session_id=excluded.pop_session_id,"
               " processed_at=excluded.processed_at,attempts=face_frame_progress.attempts+1;");
    if (!q) return false;
    const std::string rr = reasons_to_text(p.reject_reasons);
    const int64_t at = p.processed_utc_ms > 0 ? p.processed_utc_ms : now_ms();
    sqlite3_bind_text(q.s, 1, p.source_type.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, p.source_kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(q.s, 3, p.frame_id); sqlite3_bind_int64(q.s, 4, p.model_id);
    sqlite3_bind_text(q.s, 5, p.status.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int(q.s, 6, p.faces_found); sqlite3_bind_int(q.s, 7, p.faces_indexed);
    sqlite3_bind_int(q.s, 8, p.faces_rejected); sqlite3_bind_text(q.s, 9, rr.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 10, p.error.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(q.s, 11, p.capture_utc_ms); sqlite3_bind_text(q.s, 12, p.pop_session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(q.s, 13, at); sqlite3_bind_int64(q.s, 14, at);
    return sqlite3_step(q.s) == SQLITE_DONE;
}
} // namespace

bool FaceIndex::record_progress(const FaceFrameProgress& p) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || !face_source_valid(p.source_type, p.source_kind) || !face_source_enabled(p.source_type)) return false;
    return put_progress(impl_->db, p);
}

bool FaceIndex::frame_has_progress(const std::string& stype, const std::string& kind, int64_t frame_id) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, "SELECT 1 FROM face_frame_progress WHERE source_type=? AND source_kind=? AND frame_id=? LIMIT 1;");
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, stype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(q.s, 3, frame_id);
    return sqlite3_step(q.s) == SQLITE_ROW;
}

bool FaceIndex::get_progress(const std::string& stype, const std::string& kind, int64_t frame_id, int64_t model_id, FaceFrameProgress& out) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, "SELECT status,faces_found,faces_indexed,faces_rejected,reject_reasons,error,capture_utc_ms,pop_session_id,processed_at,attempts,first_attempt_at FROM face_frame_progress WHERE source_type=? AND source_kind=? AND frame_id=? AND model_id=?;");
    if (!q) return false;
    sqlite3_bind_text(q.s, 1, stype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(q.s, 3, frame_id); sqlite3_bind_int64(q.s, 4, model_id);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    out.attempts = sqlite3_column_int(q.s, 9); out.first_attempt_utc_ms = sqlite3_column_int64(q.s, 10);
    out.source_type = stype; out.source_kind = kind; out.frame_id = frame_id; out.model_id = model_id; out.status = col_text(q.s, 0);
    out.faces_found = sqlite3_column_int(q.s, 1); out.faces_indexed = sqlite3_column_int(q.s, 2); out.faces_rejected = sqlite3_column_int(q.s, 3);
    out.reject_reasons = reasons_from_text(col_text(q.s, 4)); out.error = col_text(q.s, 5); out.capture_utc_ms = sqlite3_column_int64(q.s, 6);
    out.pop_session_id = col_text(q.s, 7); out.processed_utc_ms = sqlite3_column_int64(q.s, 8);
    return true;
}

FaceIndexResult FaceIndex::index_frame(const ObjSrcFrame& fr, int64_t model_id, const std::vector<FaceToStore>& faces, FaceFrameProgress progress,
                                       const std::string& meta_key, const std::string& meta_value, bool replace) {
    FaceIndexResult r;
    const auto t0 = std::chrono::steady_clock::now();
    auto fin = [&](FaceIndexResult::Code c, std::string m) { r.code = c; r.message = std::move(m); r.elapsed_ms = since_ms(t0); return r; };
    if (!is_open()) return fin(FaceIndexResult::Code::NotOpen, "face index not open");
    if (!face_source_valid(fr.source_type, fr.kind) || fr.id <= 0) return fin(FaceIndexResult::Code::InvalidArgument, "invalid frame identity (source_type, source_kind, frame_id)");
    if (!face_source_enabled(fr.source_type)) return fin(FaceIndexResult::Code::SourceNotEnabled, "face indexing is not enabled for the '" + fr.source_type + "' source (display frames only)");
    if (!fr.session_id.empty() && session_suppressed(fr.session_id)) return fin(FaceIndexResult::Code::SessionSuppressed, "face data of this Proof-of-Play session was purged and the session is suppressed: nothing is written");
    FaceModelInfo model;
    if (!get_model(model_id, model)) return fin(FaceIndexResult::Code::ModelMismatch, "unknown face model");
    if (!faces.empty() && !model.synthetic && !impl_->cfg.allow_real_biometrics)
        return fin(FaceIndexResult::Code::BiometricNotApproved, "persisting real face embeddings is not approved (visual_memory.faces.allow_real_biometrics is false)");

    // Validate and normalise every vector BEFORE writing anything.
    std::vector<std::vector<float>> vecs;
    for (const auto& f : faces) {
        std::vector<float> v = f.embedding;
        const auto chk = detail::l2_normalize(v, model.space.dimension);
        if (chk != detail::VecCheck::Ok) return fin(FaceIndexResult::Code::InvalidVector, std::string("embedding rejected: ") + detail::to_string(chk));
        vecs.push_back(std::move(v));
    }

    std::lock_guard<std::mutex> lk(impl_->mu);
    sqlite3* db = impl_->db;
    std::string e;
    if (!impl_->exec("BEGIN IMMEDIATE;", e)) return fin(FaceIndexResult::Code::DatabaseError, e);
    if (!fr.session_id.empty() && impl_->suppression_of(fr.session_id, nullptr)) {        // re-checked inside the write lock: a purge that committed meanwhile wins
        std::string e2; impl_->exec("ROLLBACK;", e2);
        return fin(FaceIndexResult::Code::SessionSuppressed, "face data of this Proof-of-Play session was purged and the session is suppressed: nothing is written");
    }
    std::vector<std::string> written;            // crop files created by this call (removed again on failure)
    auto rollback = [&](const std::string& why) {
        std::string e2; impl_->exec("ROLLBACK;", e2);
        for (const auto& rel : written) impl_->remove_crop(rel);
        return fin(FaceIndexResult::Code::DatabaseError, why);
    };
    const int64_t created = now_ms();
    int64_t expires = impl_->cfg.embedding_retention_hours > 0 ? created + static_cast<int64_t>(impl_->cfg.embedding_retention_hours) * 3600000 : 0;
    if (impl_->cfg.max_observation_age_hours > 0 && fr.capture_utc_ms > 0) {     // never outlive the source evidence's own age limit (retention measured from capture)
        const int64_t by_capture = fr.capture_utc_ms + static_cast<int64_t>(impl_->cfg.max_observation_age_hours) * 3600000;
        expires = expires > 0 ? std::min(expires, by_capture) : by_capture;
        if (expires <= 0) expires = 1;                                            // 0 means "never"; an instant in the distant past must still expire
    }
    std::vector<std::string> old_crops;           // crop files of observations replaced by an explicit reindex: removed only after the commit succeeded
    if (replace) {
        {
            Stmt q(db, "SELECT crop_path FROM face_regions WHERE source_type=? AND source_kind=? AND frame_id=? AND model_id=? AND crop_path IS NOT NULL AND crop_removed_at IS NULL;");
            if (!q) return rollback(sqlite3_errmsg(db));
            sqlite3_bind_text(q.s, 1, fr.source_type.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, fr.kind.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(q.s, 3, fr.id); sqlite3_bind_int64(q.s, 4, model_id);
            while (sqlite3_step(q.s) == SQLITE_ROW) old_crops.push_back(col_text(q.s, 0));
        }
        Stmt d(db, "DELETE FROM face_regions WHERE source_type=? AND source_kind=? AND frame_id=? AND model_id=?;");      // vectors go with them (ON DELETE CASCADE)
        if (!d) return rollback(sqlite3_errmsg(db));
        sqlite3_bind_text(d.s, 1, fr.source_type.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(d.s, 2, fr.kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(d.s, 3, fr.id); sqlite3_bind_int64(d.s, 4, model_id);
        if (sqlite3_step(d.s) != SQLITE_DONE) return rollback(sqlite3_errmsg(db));
        r.replaced = sqlite3_changes(db);
    }
    for (size_t i = 0; i < faces.size(); ++i) {
        const FaceToStore& f = faces[i];
        Stmt ins(db, "INSERT OR IGNORE INTO face_regions(source_type,source_kind,frame_id,pop_session_id,expected_media_id,reported_media_id,provenance,capture_utc_ms,playback_offset_ms,time_uncertainty_ms,"
                     "frame_sha256,image_width,image_height,bbox_x,bbox_y,bbox_w,bbox_h,landmarks,align_params,det_score,face_px,sharpness,eye_distance,roll_deg,yaw_proxy,model_id,created_at,expires_at)"
                     " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);");
        if (!ins) return rollback(sqlite3_errmsg(db));
        int c = 1;
        sqlite3_bind_text(ins.s, c++, fr.source_type.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(ins.s, c++, fr.kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(ins.s, c++, fr.id);
        sqlite3_bind_text(ins.s, c++, fr.session_id.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(ins.s, c++, fr.expected_media_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(ins.s, c++, fr.reported_media_id.c_str(), -1, SQLITE_TRANSIENT);
        const std::string prov = fr.provenance.empty() ? fr.capture_method : fr.capture_method.empty() ? fr.provenance : fr.capture_method + " / " + fr.provenance;
        sqlite3_bind_text(ins.s, c++, prov.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(ins.s, c++, fr.capture_utc_ms);
        if (fr.playback_offset_ms >= 0) sqlite3_bind_int64(ins.s, c++, fr.playback_offset_ms); else sqlite3_bind_null(ins.s, c++);
        if (fr.time_uncertainty_ms >= 0) sqlite3_bind_int(ins.s, c++, fr.time_uncertainty_ms); else sqlite3_bind_null(ins.s, c++);
        sqlite3_bind_text(ins.s, c++, fr.sha256.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(ins.s, c++, fr.width); sqlite3_bind_int(ins.s, c++, fr.height);
        sqlite3_bind_int(ins.s, c++, f.face.x); sqlite3_bind_int(ins.s, c++, f.face.y); sqlite3_bind_int(ins.s, c++, f.face.w); sqlite3_bind_int(ins.s, c++, f.face.h);
        float lm[10]; for (int k = 0; k < 5; ++k) { lm[2 * k] = f.face.landmarks[static_cast<size_t>(k)].x; lm[2 * k + 1] = f.face.landmarks[static_cast<size_t>(k)].y; }
        sqlite3_bind_blob(ins.s, c++, lm, sizeof(lm), SQLITE_TRANSIENT); sqlite3_bind_blob(ins.s, c++, f.align.data(), static_cast<int>(f.align.size() * sizeof(float)), SQLITE_TRANSIENT);
        sqlite3_bind_double(ins.s, c++, f.quality.det_score); sqlite3_bind_int(ins.s, c++, f.quality.face_px); sqlite3_bind_double(ins.s, c++, f.quality.sharpness);
        sqlite3_bind_double(ins.s, c++, f.quality.eye_distance_px); sqlite3_bind_double(ins.s, c++, f.quality.roll_deg); sqlite3_bind_double(ins.s, c++, f.quality.yaw_proxy);
        sqlite3_bind_int64(ins.s, c++, model_id); sqlite3_bind_int64(ins.s, c++, created); sqlite3_bind_int64(ins.s, c++, expires);
        if (sqlite3_step(ins.s) != SQLITE_DONE) return rollback(sqlite3_errmsg(db));
        if (sqlite3_changes(db) == 0) { ++r.duplicates; continue; }                        // same frame / box / model already stored
        const int64_t face_id = sqlite3_last_insert_rowid(db);
        Stmt v(db, "INSERT INTO face_vectors(face_id,embedding) VALUES(?,?);");
        if (!v) return rollback(sqlite3_errmsg(db));
        sqlite3_bind_int64(v.s, 1, face_id); sqlite3_bind_blob(v.s, 2, vecs[i].data(), static_cast<int>(vecs[i].size() * sizeof(float)), SQLITE_TRANSIENT);
        if (sqlite3_step(v.s) != SQLITE_DONE) return rollback(sqlite3_errmsg(db));
        if (impl_->cfg.store_crops && !f.crop_jpeg.empty()) {   // best effort: a failed crop write does not fail the indexing
            const std::string rel = std::string(kCropDir) + "/" + std::to_string(face_id) + ".jpg";
            const auto tw = std::chrono::steady_clock::now();
            const bool wrote = write_file_atomic(impl_->crop_path(rel), f.crop_jpeg);
            r.crop_write_ms += since_ms(tw);
            if (wrote) {
                written.push_back(rel);
                Stmt u(db, "UPDATE face_regions SET crop_path=?,crop_bytes=?,crop_width=?,crop_height=? WHERE face_id=?;");
                if (!u) return rollback(sqlite3_errmsg(db));
                sqlite3_bind_text(u.s, 1, rel.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(u.s, 2, static_cast<int64_t>(f.crop_jpeg.size()));
                sqlite3_bind_int(u.s, 3, f.crop_width); sqlite3_bind_int(u.s, 4, f.crop_height); sqlite3_bind_int64(u.s, 5, face_id);
                if (sqlite3_step(u.s) != SQLITE_DONE) return rollback(sqlite3_errmsg(db));
            }
        }
        ++r.indexed;
    }
    progress.source_type = fr.source_type; progress.source_kind = fr.kind; progress.frame_id = fr.id; progress.model_id = model_id; progress.capture_utc_ms = fr.capture_utc_ms; progress.pop_session_id = fr.session_id;
    progress.faces_indexed = r.indexed + r.duplicates; if (progress.processed_utc_ms <= 0) progress.processed_utc_ms = created;
    if (!put_progress(db, progress)) return rollback(sqlite3_errmsg(db));
    if (!meta_key.empty()) {
        Stmt m(db, "INSERT INTO face_meta(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
        if (!m) return rollback(sqlite3_errmsg(db));
        sqlite3_bind_text(m.s, 1, meta_key.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(m.s, 2, meta_value.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(m.s) != SQLITE_DONE) return rollback(sqlite3_errmsg(db));
    }
    const auto tcm = std::chrono::steady_clock::now();
    const bool committed = impl_->exec("COMMIT;", e);
    r.commit_ms = since_ms(tcm);
    if (!committed) return rollback(e);
    for (const auto& rel : old_crops) impl_->remove_crop(rel);
    return fin(FaceIndexResult::Code::Indexed, "");
}

// ------------------------------------------------------------------------------------------------ search
namespace {
FaceSearchResult mk(FaceSearchResult::Code c, std::string m) { FaceSearchResult r; r.code = c; r.message = std::move(m); return r; }
}

FaceSearchResult FaceIndex::search_by_vector(const std::vector<float>& query, const FaceSpace& space, const FaceSearchOptions& o, ObjectFrameSource* source) {
    const auto t0 = std::chrono::steady_clock::now();
    if (!is_open()) return mk(FaceSearchResult::Code::NotOpen, "face index not open");
    if (!o.source_type.empty() && !face_source_enabled(o.source_type)) return mk(FaceSearchResult::Code::InvalidArgument, "face search is enabled for the 'display' source only");
    if (o.source_kind.size() && !face_source_kind_ok(o.source_kind)) return mk(FaceSearchResult::Code::InvalidArgument, "source_kind must be history or checkpoint");
    std::vector<float> q = query;
    if (detail::l2_normalize(q, space.embedding.dimension) != detail::VecCheck::Ok) return mk(FaceSearchResult::Code::InvalidVector, "query embedding rejected (wrong dimension, NaN or zero norm)");
    const int top_k = std::clamp(o.top_k, 1, 100);
    FaceSearchResult res;
    std::vector<std::pair<float, int64_t>> best;                          // (similarity, face_id)
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        sqlite3* db = impl_->db;
        std::vector<int64_t> models; bool any_model = false;
        {
            Stmt mq(db, "SELECT model_id,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric FROM face_models;");
            if (!mq) return mk(FaceSearchResult::Code::DatabaseError, sqlite3_errmsg(db));
            const EmbeddingSpec& s = space.embedding;
            while (sqlite3_step(mq.s) == SQLITE_ROW) {
                any_model = true;
                if (col_text(mq.s, 1) == s.model_name && col_text(mq.s, 2) == s.model_version && col_text(mq.s, 3) == s.model_sha256 && col_text(mq.s, 4) == space.aligner &&
                    col_text(mq.s, 5) == s.preprocessing && sqlite3_column_int(mq.s, 6) == s.dimension && col_text(mq.s, 7) == s.dtype && col_text(mq.s, 8) == s.metric)
                    models.push_back(sqlite3_column_int64(mq.s, 0));
            }
        }
        if (models.empty()) {
            if (any_model) return mk(FaceSearchResult::Code::NoCompatibleIndex, "faces in the index were produced by a different face model / preprocessing / dimension");
            res.code = FaceSearchResult::Code::Ok; return res;           // empty index
        }
        std::string in; for (size_t i = 0; i < models.size(); ++i) in += (i ? "," : "") + std::to_string(models[i]);
        {
            Stmt cs(db, "SELECT COUNT(*) FROM face_regions WHERE model_id IN (" + in + ");");
            if (cs && sqlite3_step(cs.s) == SQLITE_ROW) res.index_size = static_cast<uint64_t>(sqlite3_column_int64(cs.s, 0));
        }
        std::string sql = "SELECT v.face_id,v.embedding FROM face_vectors v JOIN face_regions r ON r.face_id=v.face_id WHERE r.model_id IN (" + in + ")";
        if (o.start_utc_ms > 0) sql += " AND r.capture_utc_ms>=?";
        if (o.end_utc_ms > 0) sql += " AND r.capture_utc_ms<?";
        if (!o.pop_session_id.empty()) sql += " AND r.pop_session_id=?";
        if (!o.expected_media_id.empty()) sql += " AND r.expected_media_id=?";
        sql += " AND r.source_type='display'";                       // the only enabled source: camera rows (reserved by the schema) are never searched
        if (!o.source_kind.empty()) sql += " AND r.source_kind=?";
        if (o.exclude_face_id > 0) sql += " AND r.face_id<>?";
        if (o.exclude_frame_id > 0 && !o.exclude_frame_kind.empty()) sql += " AND NOT (r.source_type=? AND r.source_kind=? AND r.frame_id=?)";
        Stmt st(db, sql);
        if (!st) return mk(FaceSearchResult::Code::DatabaseError, sqlite3_errmsg(db));
        int i = 1;
        if (o.start_utc_ms > 0) sqlite3_bind_int64(st.s, i++, o.start_utc_ms);
        if (o.end_utc_ms > 0) sqlite3_bind_int64(st.s, i++, o.end_utc_ms);
        if (!o.pop_session_id.empty()) sqlite3_bind_text(st.s, i++, o.pop_session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (!o.expected_media_id.empty()) sqlite3_bind_text(st.s, i++, o.expected_media_id.c_str(), -1, SQLITE_TRANSIENT);
        if (!o.source_kind.empty()) sqlite3_bind_text(st.s, i++, o.source_kind.c_str(), -1, SQLITE_TRANSIENT);
        if (o.exclude_face_id > 0) sqlite3_bind_int64(st.s, i++, o.exclude_face_id);
        if (o.exclude_frame_id > 0 && !o.exclude_frame_kind.empty()) { sqlite3_bind_text(st.s, i++, o.exclude_frame_source_type.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(st.s, i++, o.exclude_frame_kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(st.s, i++, o.exclude_frame_id); }
        auto cmp = [](const std::pair<float, int64_t>& a, const std::pair<float, int64_t>& b) { return a.first > b.first; };   // min-heap on similarity
        std::priority_queue<std::pair<float, int64_t>, std::vector<std::pair<float, int64_t>>, decltype(cmp)> heap(cmp);
        const size_t want = static_cast<size_t>(space.embedding.dimension) * sizeof(float);
        int rc;
        while ((rc = sqlite3_step(st.s)) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(st.s, 1);
            if (!b || static_cast<size_t>(sqlite3_column_bytes(st.s, 1)) != want) continue;
            ++res.candidates;
            const float sim = dot_product(q.data(), static_cast<const float*>(b), space.embedding.dimension);
            if (o.has_min_similarity && sim < o.min_similarity) continue;
            const int64_t id = sqlite3_column_int64(st.s, 0);
            if (heap.size() < static_cast<size_t>(top_k)) heap.push({sim, id});
            else if (sim > heap.top().first) { heap.pop(); heap.push({sim, id}); }
        }
        if (rc != SQLITE_DONE) return mk(FaceSearchResult::Code::DatabaseError, sqlite3_errmsg(db));
        while (!heap.empty()) { best.push_back(heap.top()); heap.pop(); }
        std::sort(best.begin(), best.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
        for (const auto& b : best) {
            Stmt rq(db, std::string("SELECT ") + kFaceCols + " FROM face_regions r JOIN face_models m ON m.model_id=r.model_id WHERE r.face_id=?;");
            if (!rq) continue;
            sqlite3_bind_int64(rq.s, 1, b.second);
            if (sqlite3_step(rq.s) != SQLITE_ROW) continue;
            FaceHit h; h.region = row_face(rq.s); h.similarity = b.first; h.distance = 1.0f - b.first;
            if (h.region.crop_state == "retained") { std::error_code ec; h.crop_available = std::filesystem::exists(impl_->crop_path(h.region.crop_rel), ec); }
            res.hits.push_back(std::move(h));
        }
    }
    if (source) {   // outside the lock: the parent JPEG may be on another store
        std::string e;
        const bool open = source->ensure_open(e);
        for (auto& h : res.hits) { ObjSrcFrame sf; h.frame_available = open && source->get(h.region.source_kind, h.region.frame_id, sf) && sf.image_available; }
    }
    res.code = FaceSearchResult::Code::Ok; res.elapsed_ms = since_ms(t0);
    return res;
}

FaceSearchResult FaceIndex::search_by_face(int64_t face_id, const FaceSearchOptions& o, ObjectFrameSource* source) {
    std::vector<float> v; FaceSpace sp; FaceRegion reg;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (!impl_->db) return mk(FaceSearchResult::Code::NotOpen, "face index not open");
        Stmt q(impl_->db, "SELECT v.embedding,r.model_id FROM face_vectors v JOIN face_regions r ON r.face_id=v.face_id WHERE v.face_id=?;");
        if (!q) return mk(FaceSearchResult::Code::DatabaseError, sqlite3_errmsg(impl_->db));
        sqlite3_bind_int64(q.s, 1, face_id);
        if (sqlite3_step(q.s) != SQLITE_ROW) return mk(FaceSearchResult::Code::InvalidArgument, "unknown face");
        const int n = sqlite3_column_bytes(q.s, 0) / static_cast<int>(sizeof(float));
        const float* p = static_cast<const float*>(sqlite3_column_blob(q.s, 0)); v.assign(p, p + n);
        const int64_t model_id = sqlite3_column_int64(q.s, 1);
        // model lookup (inline: get_model takes the same lock)
        Stmt mq(impl_->db, "SELECT embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric FROM face_models WHERE model_id=?;");
        if (!mq) return mk(FaceSearchResult::Code::DatabaseError, sqlite3_errmsg(impl_->db));
        sqlite3_bind_int64(mq.s, 1, model_id);
        if (sqlite3_step(mq.s) != SQLITE_ROW) return mk(FaceSearchResult::Code::DatabaseError, "face model missing");
        sp.embedding.model_name = col_text(mq.s, 0); sp.embedding.model_version = col_text(mq.s, 1); sp.embedding.model_sha256 = col_text(mq.s, 2); sp.aligner = col_text(mq.s, 3);
        sp.embedding.preprocessing = col_text(mq.s, 4); sp.embedding.dimension = sqlite3_column_int(mq.s, 5); sp.embedding.dtype = col_text(mq.s, 6); sp.embedding.metric = col_text(mq.s, 7);
    }
    FaceSearchOptions opt = o; opt.exclude_face_id = face_id;
    return search_by_vector(v, sp, opt, source);
}

// ------------------------------------------------------------------------------------------------ read
bool FaceIndex::get_face(int64_t face_id, FaceRegion& out) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    Stmt q(impl_->db, std::string("SELECT ") + kFaceCols + " FROM face_regions r JOIN face_models m ON m.model_id=r.model_id WHERE r.face_id=?;");
    if (!q) return false;
    sqlite3_bind_int64(q.s, 1, face_id);
    if (sqlite3_step(q.s) != SQLITE_ROW) return false;
    out = row_face(q.s); return true;
}

std::vector<FaceRegion> FaceIndex::list_faces(const FaceFilter& f, int limit, int offset, bool newest_first, uint64_t* total) {
    std::vector<FaceRegion> out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return out;
    std::string where = " WHERE 1=1";
    if (f.start_utc_ms > 0) where += " AND r.capture_utc_ms>=?";
    if (f.end_utc_ms > 0) where += " AND r.capture_utc_ms<?";
    if (!f.pop_session_id.empty()) where += " AND r.pop_session_id=?";
    if (!f.expected_media_id.empty()) where += " AND r.expected_media_id=?";
    where += " AND r.source_type='display'";
    if (!f.source_kind.empty()) where += " AND r.source_kind=?";
    if (f.frame_id > 0) where += " AND r.frame_id=?";
    auto bind = [&](sqlite3_stmt* s, int i) {
        if (f.start_utc_ms > 0) sqlite3_bind_int64(s, i++, f.start_utc_ms);
        if (f.end_utc_ms > 0) sqlite3_bind_int64(s, i++, f.end_utc_ms);
        if (!f.pop_session_id.empty()) sqlite3_bind_text(s, i++, f.pop_session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (!f.expected_media_id.empty()) sqlite3_bind_text(s, i++, f.expected_media_id.c_str(), -1, SQLITE_TRANSIENT);
        if (!f.source_kind.empty()) sqlite3_bind_text(s, i++, f.source_kind.c_str(), -1, SQLITE_TRANSIENT);
        if (f.frame_id > 0) sqlite3_bind_int64(s, i++, f.frame_id);
        return i;
    };
    if (total) {
        Stmt c(impl_->db, "SELECT COUNT(*) FROM face_regions r" + where);
        if (c) { bind(c.s, 1); if (sqlite3_step(c.s) == SQLITE_ROW) *total = static_cast<uint64_t>(sqlite3_column_int64(c.s, 0)); }
    }
    Stmt q(impl_->db, std::string("SELECT ") + kFaceCols + " FROM face_regions r JOIN face_models m ON m.model_id=r.model_id" + where +
                      (newest_first ? " ORDER BY r.capture_utc_ms DESC,r.face_id DESC" : " ORDER BY r.capture_utc_ms,r.face_id") + " LIMIT ? OFFSET ?;");
    if (!q) return out;
    int i = bind(q.s, 1);
    sqlite3_bind_int(q.s, i++, std::clamp(limit, 1, 500)); sqlite3_bind_int(q.s, i++, std::max(0, offset));
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(row_face(q.s));
    return out;
}

int FaceIndex::stored_crop_jpeg(int64_t face_id, std::vector<uint8_t>& out, std::string& err) {
    FaceRegion f;
    if (!get_face(face_id, f)) { err = "unknown face"; return 1; }
    if (f.crop_state != "retained") { err = f.crop_state == "expired" ? "the face crop was removed by retention" : "no crop was stored"; return 2; }
    std::ifstream in(impl_->crop_path(f.crop_rel), std::ios::binary);
    if (!in) { err = "crop file missing"; return 3; }
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (out.empty()) { err = "crop file empty"; return 3; }
    return 0;
}

FaceIndexSummary FaceIndex::summary() {
    FaceIndexSummary s;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return s;
    sqlite3* db = impl_->db;
    s.open = true; s.schema_version = impl_->user_version();
    s.embedding_retention_hours = impl_->cfg.embedding_retention_hours; s.crop_retention_hours = impl_->cfg.crop_retention_hours;
    {
        Stmt q(db, "SELECT COUNT(*),COALESCE(SUM(m.synthetic),0),MIN(r.capture_utc_ms),MAX(r.capture_utc_ms),"
                   "COALESCE(SUM(CASE WHEN r.crop_path IS NOT NULL AND r.crop_removed_at IS NULL THEN 1 ELSE 0 END),0),"
                   "COALESCE(SUM(CASE WHEN r.crop_path IS NOT NULL AND r.crop_removed_at IS NOT NULL THEN 1 ELSE 0 END),0),"
                   "COALESCE(SUM(CASE WHEN r.crop_path IS NOT NULL AND r.crop_removed_at IS NULL THEN r.crop_bytes ELSE 0 END),0)"
                   " FROM face_regions r JOIN face_models m ON m.model_id=r.model_id;");
        if (q && sqlite3_step(q.s) == SQLITE_ROW) {
            s.faces = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); s.synthetic_faces = static_cast<uint64_t>(sqlite3_column_int64(q.s, 1));
            s.oldest_capture_utc_ms = sqlite3_column_int64(q.s, 2); s.newest_capture_utc_ms = sqlite3_column_int64(q.s, 3);
            s.crops_retained = static_cast<uint64_t>(sqlite3_column_int64(q.s, 4)); s.crops_expired = static_cast<uint64_t>(sqlite3_column_int64(q.s, 5));
            s.crop_bytes = static_cast<uint64_t>(sqlite3_column_int64(q.s, 6));
        }
    }
    {
        Stmt q(db, "SELECT status,faces_found,faces_rejected,reject_reasons,faces_indexed,processed_at FROM face_frame_progress;");
        while (q && sqlite3_step(q.s) == SQLITE_ROW) {
            ++s.frames_processed;
            const std::string st = col_text(q.s, 0);
            if (st == "error") ++s.frames_failed; else if (st == "image_unavailable") ++s.frames_image_unavailable;
            if (sqlite3_column_int(q.s, 4) > 0) ++s.frames_with_faces;
            s.faces_found += static_cast<uint64_t>(sqlite3_column_int(q.s, 1)); s.faces_rejected += static_cast<uint64_t>(sqlite3_column_int(q.s, 2));
            for (const auto& kv : reasons_from_text(col_text(q.s, 3))) s.reject_reasons[kv.first] += static_cast<uint64_t>(kv.second);
            s.last_processed_utc_ms = std::max<int64_t>(s.last_processed_utc_ms, sqlite3_column_int64(q.s, 5));
        }
    }
    {
        Stmt q(db, "SELECT model_id FROM face_models ORDER BY model_id;");
        std::vector<int64_t> ids; while (q && sqlite3_step(q.s) == SQLITE_ROW) ids.push_back(sqlite3_column_int64(q.s, 0));
        for (int64_t id : ids) {
            Stmt mq(db, "SELECT detector_name,detector_version,detector_sha256,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric,synthetic,detector_mode FROM face_models WHERE model_id=?;");
            if (!mq) continue;
            sqlite3_bind_int64(mq.s, 1, id);
            if (sqlite3_step(mq.s) != SQLITE_ROW) continue;
            FaceModelInfo m; m.model_id = id; m.detector = {col_text(mq.s, 0), col_text(mq.s, 1), col_text(mq.s, 2)}; m.embedder = {col_text(mq.s, 3), col_text(mq.s, 4), col_text(mq.s, 5)};
            m.aligner = col_text(mq.s, 6); m.space.model_name = m.embedder.name; m.space.model_version = m.embedder.version; m.space.model_sha256 = m.embedder.sha256;
            m.space.preprocessing = col_text(mq.s, 7); m.space.dimension = sqlite3_column_int(mq.s, 8); m.space.dtype = col_text(mq.s, 9); m.space.metric = col_text(mq.s, 10);
            m.synthetic = sqlite3_column_int(mq.s, 11) != 0; m.detector_mode = col_text(mq.s, 12);
            s.models.push_back(std::move(m));
        }
    }
    {
        Stmt q(db, "SELECT COALESCE(SUM(LENGTH(embedding)),0) FROM face_vectors;");
        if (q && sqlite3_step(q.s) == SQLITE_ROW) s.vector_bytes = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0));
        Stmt p(db, "PRAGMA page_count;"); Stmt z(db, "PRAGMA page_size;");
        if (p && z && sqlite3_step(p.s) == SQLITE_ROW && sqlite3_step(z.s) == SQLITE_ROW) s.db_bytes = static_cast<uint64_t>(sqlite3_column_int64(p.s, 0)) * static_cast<uint64_t>(sqlite3_column_int64(z.s, 0));
    }
    return s;
}

// ------------------------------------------------------------------------------------------------ retention / deletion
FacePruneResult FaceIndex::prune(int64_t now_utc_ms) {
    FacePruneResult total;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return total;
    sqlite3* db = impl_->db;
    auto add = [&](const FacePruneResult& r) { total.faces_removed += r.faces_removed; total.crops_removed += r.crops_removed; total.bytes_freed += r.bytes_freed; };
    // 1. expired observations
    add(impl_->delete_where("r.expires_at>0 AND r.expires_at<=?", [&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, now_utc_ms); }));
    // 2. crop retention (the row and vector stay until the embedding retention)
    auto drop_crops = [&](const std::string& where, const std::function<void(sqlite3_stmt*)>& bind) {
        std::vector<std::pair<int64_t, std::pair<std::string, int64_t>>> rows;
        {
            Stmt q(db, "SELECT face_id,crop_path,crop_bytes FROM face_regions r WHERE crop_path IS NOT NULL AND crop_removed_at IS NULL AND " + where);
            if (!q) return;
            bind(q.s);
            while (sqlite3_step(q.s) == SQLITE_ROW) rows.push_back({sqlite3_column_int64(q.s, 0), {col_text(q.s, 1), sqlite3_column_int64(q.s, 2)}});
        }
        for (const auto& r : rows) {
            impl_->remove_crop(r.second.first);
            Stmt u(db, "UPDATE face_regions SET crop_removed_at=? WHERE face_id=?;");
            if (!u) continue;
            sqlite3_bind_int64(u.s, 1, now_utc_ms); sqlite3_bind_int64(u.s, 2, r.first);
            if (sqlite3_step(u.s) == SQLITE_DONE) { ++total.crops_removed; total.bytes_freed += static_cast<uint64_t>(r.second.second); }
        }
    };
    if (impl_->cfg.crop_retention_hours > 0) {
        const int64_t cutoff = now_utc_ms - static_cast<int64_t>(impl_->cfg.crop_retention_hours) * 3600000;
        drop_crops("r.created_at<=?", [&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, cutoff); });
    }
    // 3. crop byte quota: oldest first
    if (impl_->cfg.max_crop_bytes > 0) {
        for (int guard = 0; guard < 100000; ++guard) {
            uint64_t bytes = 0;
            { Stmt q(db, "SELECT COALESCE(SUM(crop_bytes),0) FROM face_regions WHERE crop_path IS NOT NULL AND crop_removed_at IS NULL;"); if (q && sqlite3_step(q.s) == SQLITE_ROW) bytes = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); }
            if (bytes <= impl_->cfg.max_crop_bytes) break;
            int64_t oldest = 0;
            { Stmt q(db, "SELECT face_id FROM face_regions WHERE crop_path IS NOT NULL AND crop_removed_at IS NULL ORDER BY created_at,face_id LIMIT 1;"); if (q && sqlite3_step(q.s) == SQLITE_ROW) oldest = sqlite3_column_int64(q.s, 0); }
            if (!oldest) break;
            drop_crops("r.face_id=?", [&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, oldest); });
        }
    }
    // 4. hard cap on observations
    if (impl_->cfg.max_faces > 0) {
        uint64_t n = 0;
        { Stmt q(db, "SELECT COUNT(*) FROM face_regions;"); if (q && sqlite3_step(q.s) == SQLITE_ROW) n = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); }
        if (n > impl_->cfg.max_faces) {
            const int64_t excess = static_cast<int64_t>(n - impl_->cfg.max_faces);
            add(impl_->delete_where("r.face_id IN (SELECT face_id FROM face_regions ORDER BY created_at,face_id LIMIT ?)", [&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, excess); }));
        }
    }
    // 5. expired tombstones (those with an expiry; the default is to keep a tombstone until it is cleared)
    {
        std::vector<std::string> expired;
        { Stmt q(db, "SELECT key,value FROM face_meta WHERE key LIKE 'suppressed_session:%';");
          while (q && sqlite3_step(q.s) == SQLITE_ROW) {
              const std::string v = col_text(q.s, 1); const size_t a = v.find('|'), b = a == std::string::npos ? a : v.find('|', a + 1);
              if (b == std::string::npos) continue;
              const int64_t exp = std::strtoll(v.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
              if (exp > 0 && exp <= now_utc_ms) expired.push_back(col_text(q.s, 0));
          } }
        for (const auto& k : expired) { Stmt d(db, "DELETE FROM face_meta WHERE key=?;"); if (d) { sqlite3_bind_text(d.s, 1, k.c_str(), -1, SQLITE_TRANSIENT); sqlite3_step(d.s); } }
    }
    // 6. progress rows are biometric-adjacent metadata (they record WHETHER a frame showed a face, with its session id and time): they expire on the same horizon as the
    //    observations they describe (indexing time + embedding retention, and capture time + max_observation_age when set). Purge tombstones live in face_meta and are NOT touched here.
    //    Consequence, by design: once a frame's progress has expired, an explicit backfill may index that frame again (new observations, new expiry); the live scan cannot (its cursor).
    if (impl_->cfg.embedding_retention_hours > 0) {
        Stmt d(db, "DELETE FROM face_frame_progress WHERE processed_at<=?;");
        if (d) { sqlite3_bind_int64(d.s, 1, now_utc_ms - static_cast<int64_t>(impl_->cfg.embedding_retention_hours) * 3600000); sqlite3_step(d.s); total.progress_removed += static_cast<uint64_t>(sqlite3_changes(db)); }
    }
    if (impl_->cfg.max_observation_age_hours > 0) {
        Stmt d(db, "DELETE FROM face_frame_progress WHERE capture_utc_ms>0 AND capture_utc_ms<=?;");
        if (d) { sqlite3_bind_int64(d.s, 1, now_utc_ms - static_cast<int64_t>(impl_->cfg.max_observation_age_hours) * 3600000); sqlite3_step(d.s); total.progress_removed += static_cast<uint64_t>(sqlite3_changes(db)); }
    }
    return total;
}

FacePruneResult FaceIndex::delete_session(const std::string& sid) {
    const FaceSessionPurgeResult r = purge_session(sid, false, std::string());      // one transaction; no tombstone (the legacy call)
    FacePruneResult out; out.faces_removed = r.faces_removed; out.crops_removed = r.crops_removed; out.bytes_freed = r.crop_bytes;
    return out;
}

FacePruneResult FaceIndex::delete_frame(const std::string& stype, const std::string& kind, int64_t frame_id) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || !face_source_valid(stype, kind)) return {};
    FacePruneResult r = impl_->delete_where("r.source_type=? AND r.source_kind=? AND r.frame_id=?", [&](sqlite3_stmt* s) {
        sqlite3_bind_text(s, 1, stype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(s, 2, kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(s, 3, frame_id); });
    Stmt d(impl_->db, "DELETE FROM face_frame_progress WHERE source_type=? AND source_kind=? AND frame_id=?;");
    if (d) { sqlite3_bind_text(d.s, 1, stype.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(d.s, 2, kind.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(d.s, 3, frame_id); sqlite3_step(d.s); }
    return r;
}

FacePruneResult FaceIndex::delete_model(int64_t model_id) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || model_id <= 0) return {};
    FacePruneResult r = impl_->delete_where("r.model_id=?", [&](sqlite3_stmt* s) { sqlite3_bind_int64(s, 1, model_id); });
    Stmt d(impl_->db, "DELETE FROM face_frame_progress WHERE model_id=?;");
    if (d) { sqlite3_bind_int64(d.s, 1, model_id); sqlite3_step(d.s); }
    return r;
}

FaceSessionInventory FaceIndex::session_inventory(const std::string& sid) {
    FaceSessionInventory inv;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || sid.empty()) return inv;
    inv.open = true;
    sqlite3* db = impl_->db;
    {
        Stmt q(db, "SELECT COUNT(*),COALESCE(SUM(CASE WHEN crop_path IS NOT NULL AND crop_removed_at IS NULL THEN 1 ELSE 0 END),0),"
                   "COALESCE(SUM(CASE WHEN crop_path IS NOT NULL AND crop_removed_at IS NULL THEN crop_bytes ELSE 0 END),0),COALESCE(MIN(capture_utc_ms),0),COALESCE(MAX(capture_utc_ms),0),"
                   "COUNT(DISTINCT source_type||'/'||source_kind||'/'||frame_id) FROM face_regions WHERE pop_session_id=?;");
        if (q) {
            sqlite3_bind_text(q.s, 1, sid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(q.s) == SQLITE_ROW) {
                inv.faces = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); inv.vectors = inv.faces; inv.crops_retained = static_cast<uint64_t>(sqlite3_column_int64(q.s, 1));
                inv.crop_bytes = static_cast<uint64_t>(sqlite3_column_int64(q.s, 2)); inv.first_capture_utc_ms = sqlite3_column_int64(q.s, 3); inv.last_capture_utc_ms = sqlite3_column_int64(q.s, 4);
                inv.frames = static_cast<uint64_t>(sqlite3_column_int64(q.s, 5));
            }
        }
    }
    {
        Stmt q(db, "SELECT COALESCE(SUM(LENGTH(v.embedding)),0) FROM face_vectors v JOIN face_regions r ON r.face_id=v.face_id WHERE r.pop_session_id=?;");
        if (q) { sqlite3_bind_text(q.s, 1, sid.c_str(), -1, SQLITE_TRANSIENT); if (sqlite3_step(q.s) == SQLITE_ROW) inv.vector_bytes = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); }
    }
    {
        Stmt q(db, "SELECT COUNT(*) FROM face_frame_progress WHERE pop_session_id=?;");
        if (q) { sqlite3_bind_text(q.s, 1, sid.c_str(), -1, SQLITE_TRANSIENT); if (sqlite3_step(q.s) == SQLITE_ROW) inv.progress_rows = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); }
    }
    {
        Stmt q(db, "SELECT DISTINCT model_id FROM face_regions WHERE pop_session_id=? UNION SELECT DISTINCT model_id FROM face_frame_progress WHERE pop_session_id=? ORDER BY 1;");
        if (q) { sqlite3_bind_text(q.s, 1, sid.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(q.s, 2, sid.c_str(), -1, SQLITE_TRANSIENT); while (sqlite3_step(q.s) == SQLITE_ROW) inv.model_ids.push_back(sqlite3_column_int64(q.s, 0)); }
    }
    inv.suppressed = impl_->suppression_of(sid, &inv.suppression);
    return inv;
}

FaceSessionPurgeResult FaceIndex::purge_session(const std::string& sid, bool suppress, const std::string& reason) {
    FaceSessionPurgeResult out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) { out.error = "face index not open"; return out; }
    if (sid.empty() || sid.size() > 64) { out.error = "invalid session id"; return out; }
    std::string e;
    if (!impl_->exec("BEGIN IMMEDIATE;", e)) { out.error = e; return out; }
    auto fail = [&](const std::string& why) { std::string e2; impl_->exec("ROLLBACK;", e2); out = FaceSessionPurgeResult{}; out.error = why; return out; };
    std::vector<std::string> files; bool ok = true;
    const FacePruneResult r = impl_->delete_where_tx("r.pop_session_id=?", [&](sqlite3_stmt* s) { sqlite3_bind_text(s, 1, sid.c_str(), -1, SQLITE_TRANSIENT); }, files, ok);
    if (!ok) return fail(std::string("deleting the session's observations failed: ") + sqlite3_errmsg(impl_->db));
    uint64_t progress = 0;
    {
        Stmt d(impl_->db, "DELETE FROM face_frame_progress WHERE pop_session_id=?;");
        if (!d) return fail(sqlite3_errmsg(impl_->db));
        sqlite3_bind_text(d.s, 1, sid.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(d.s) != SQLITE_DONE) return fail(std::string("deleting the session's progress failed: ") + sqlite3_errmsg(impl_->db));
        progress = static_cast<uint64_t>(sqlite3_changes(impl_->db));
    }
    if (suppress) {
        Stmt m(impl_->db, "INSERT INTO face_meta(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
        if (!m) return fail(sqlite3_errmsg(impl_->db));
        const std::string key = std::string(FaceIndex::Impl::kSuppressPrefix) + sid;
        std::string clean = reason.substr(0, 120); for (char& ch : clean) if (ch == '|' || ch == '\n' || ch == '\r') ch = ' ';
        const std::string val = std::to_string(now_ms()) + "|0|" + clean;
        sqlite3_bind_text(m.s, 1, key.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(m.s, 2, val.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(m.s) != SQLITE_DONE) return fail(std::string("writing the tombstone failed: ") + sqlite3_errmsg(impl_->db));
    }
    if (!impl_->exec("COMMIT;", e)) return fail(e);
    for (const auto& f : files) {
        impl_->remove_crop(f);
        std::error_code ec; if (std::filesystem::exists(impl_->crop_path(f), ec)) ++out.crop_unlink_failed;
    }
    out.ok = true; out.faces_removed = r.faces_removed; out.progress_removed = progress; out.crops_removed = r.crops_removed; out.crop_bytes = r.bytes_freed; out.suppressed = suppress;
    return out;
}

bool FaceIndex::session_suppressed(const std::string& sid, std::string* info) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || sid.empty()) return false;
    return impl_->suppression_of(sid, info);
}
bool FaceIndex::suppress_session(const std::string& sid, const std::string& reason, int64_t expires_utc_ms) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || sid.empty() || sid.size() > 64) return false;
    Stmt m(impl_->db, "INSERT INTO face_meta(key,value) VALUES(?,?) ON CONFLICT(key) DO UPDATE SET value=excluded.value;");
    if (!m) return false;
    std::string clean = reason.substr(0, 120); for (char& ch : clean) if (ch == '|' || ch == '\n' || ch == '\r') ch = ' ';
    const std::string key = std::string(Impl::kSuppressPrefix) + sid, val = std::to_string(now_ms()) + "|" + std::to_string(std::max<int64_t>(0, expires_utc_ms)) + "|" + clean;
    sqlite3_bind_text(m.s, 1, key.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_text(m.s, 2, val.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(m.s) == SQLITE_DONE;
}
bool FaceIndex::unsuppress_session(const std::string& sid) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db || sid.empty()) return false;
    Stmt d(impl_->db, "DELETE FROM face_meta WHERE key=?;");
    if (!d) return false;
    const std::string key = std::string(Impl::kSuppressPrefix) + sid;
    sqlite3_bind_text(d.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(d.s) == SQLITE_DONE && sqlite3_changes(impl_->db) > 0;
}
std::vector<std::string> FaceIndex::suppressed_sessions(int limit) {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return out;
    Stmt q(impl_->db, "SELECT key FROM face_meta WHERE key LIKE 'suppressed_session:%' ORDER BY key LIMIT ?;");
    if (!q) return out;
    sqlite3_bind_int(q.s, 1, std::clamp(limit, 1, 100000));
    const size_t n = std::strlen(Impl::kSuppressPrefix);
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back(col_text(q.s, 0).substr(n));
    return out;
}

bool FaceIndex::freelist_stats(uint64_t& pages, uint64_t& free_pages, uint64_t& page_size) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return false;
    auto one = [&](const char* sql, uint64_t& v) { Stmt q(impl_->db, sql); if (!q || sqlite3_step(q.s) != SQLITE_ROW) return false; v = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0)); return true; };
    return one("PRAGMA page_count;", pages) && one("PRAGMA freelist_count;", free_pages) && one("PRAGMA page_size;", page_size);
}
bool FaceIndex::maybe_vacuum(double min_free_ratio, uint64_t min_free_bytes, bool& vacuumed, std::string& err) {
    vacuumed = false;
    uint64_t pages = 0, freep = 0, ps = 0;
    if (!freelist_stats(pages, freep, ps)) { err = "face index not open"; return false; }
    if (pages == 0 || static_cast<double>(freep) / static_cast<double>(pages) < min_free_ratio || freep * ps < min_free_bytes) return true;
    if (!vacuum(err)) return false;
    vacuumed = true;
    return true;
}

bool FaceIndex::vacuum(std::string& err) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) { err = "face index not open"; return false; }
    return impl_->exec("VACUUM;", err);          // rebuilds the file without free pages (after secure_delete the freed bytes are zero anyway)
}

FacePruneResult FaceIndex::delete_all() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return {};
    FacePruneResult r = impl_->delete_where("1=1", [](sqlite3_stmt*) {});
    std::string e; impl_->exec("DELETE FROM face_frame_progress;", e);
    return r;
}

std::vector<FaceFrameKey> FaceIndex::stored_frames(int limit, int offset) {
    std::vector<FaceFrameKey> out;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->db) return out;
    Stmt q(impl_->db, "SELECT DISTINCT source_type,source_kind,frame_id FROM face_frame_progress ORDER BY capture_utc_ms,source_type,source_kind,frame_id LIMIT ? OFFSET ?;");
    if (!q) return out;
    sqlite3_bind_int(q.s, 1, std::clamp(limit, 1, 5000)); sqlite3_bind_int(q.s, 2, std::max(0, offset));
    while (sqlite3_step(q.s) == SQLITE_ROW) out.push_back({col_text(q.s, 0), col_text(q.s, 1), sqlite3_column_int64(q.s, 2)});
    return out;
}

} // namespace visualmemory
