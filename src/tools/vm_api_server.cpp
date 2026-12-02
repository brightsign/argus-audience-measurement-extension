// SPDX-License-Identifier: MIT
// vm_api_server — thin, read-only HTTP/JSON adapter over libvisualmemory's VisualMemoryReader.
//
// Runs as its OWN process next to Argus (never on the capture thread, never inside the inference
// process). Listens on loopback only; the dashboard-server proxies /api/vm/* to it and enforces
// method/origin/token rules. Frames are addressed by integer id: no filesystem path ever leaves
// this process. Uploaded query images live in memory for the duration of one request.
//
// API contract: docs/VISUAL_MEMORY_DASHBOARD_API.md
#include <3rdparty/nlohmann/json.hpp>

#include "visualmemory/face_index.h"
#include "visualmemory/face_indexer.h"
#include "visualmemory/search_activity.h"
#include "visualmemory/session_purge.h"
#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_models.h"
#include "visualmemory/face_pipeline.h"
#include "visualmemory/mock_embedding_provider.h"
#include "visualmemory/object_detector.h"
#include "visualmemory/object_frame_source.h"
#include "visualmemory/object_index.h"
#include "visualmemory/object_indexer.h"
#include "visualmemory/reader.h"
#include "pop_service.h"
#include "mock_colour_detector.h"
#ifdef ARGUS_OBJECT_DETECTOR
#include "yolox_detector.h"
#endif
#ifdef ARGUS_VISUAL_EMBEDDINGS
#include "rknn_embedding_provider.h"
#endif
#ifdef ARGUS_FACE_MODELS
#include "face_models_rknn.h"
#endif
#include "visualmemory/face_yunet.h"
#ifdef ARGUS_FACE_MODELS
#include "face_npu_smoke_rknn.h"      // RknnYuNetRunner (shared with the isolated NPU smoke test): backend "rknn-yunet"
#endif
#ifdef ARGUS_FACE_ONNX_HOST
#include "face_models_onnx_host.h"      // HOST-only ONNX backend (option ENABLE_FACE_ONNX_HOST): never in a player build
#include <sys/stat.h>
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <malloc.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <thread>

#include "display/bridge_client.h"
#include "display/bridge_supervisor.h"
#include "display/display_frame_source.h"

using json = nlohmann::json;
using namespace visualmemory;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxHeader = 16 * 1024;
constexpr size_t kMaxBody = 8u * 1024 * 1024;
constexpr int kMaxConn = 8;
const char* kLabel = "Image/scene similarity (whole-frame MobileNetV2 embedding). Not object detection, not identity matching.";

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::atomic<bool> g_stop{false}, g_reexec{false};
void on_signal(int) { g_stop = true; }

// ---------------------------------------------------------------- configuration
struct Cfg {
    bool        configured = false;           // visual_memory.enabled in the active config
    bool        vector_search = false;
    bool        embedding = false;
    std::string backend = "rknn";
    std::string storage_root;
    std::string model_path;
    int         npu_core = 1;                 // API process default: an idle core, away from the detectors' core 0
    uint64_t    max_storage_bytes = 0;
    int         retention_hours = 0;
    int         embedding_retention_days = 0;
    int         search_timeout_ms = 10000;
    int         idle_unload_s = 120;
    int64_t     sample_interval_ms = 5000;    // visual_memory.sample_interval_ms (library default)
    int         stored_width = 640, stored_height = 360, jpeg_quality = 75;
    bool        objects_enabled = false;      // visual_memory.objects.enabled (D4 manual-ROI object search; off by default)
    uint64_t    objects_max_regions = 10000;
    int         objects_retention_days = 30;
    int         objects_min_roi_px = 16;
    // D4 object-crop images (schema v2): own JPEG per object with their own age + quota limits
    bool        objects_store_crops = true;
    int         objects_crop_max_side = 256, objects_crop_quality = 80;
    int         objects_crop_retention_days = 30;
    uint64_t    objects_crop_max_bytes = 256ull << 20;
    // D4 automatic object indexing (visual_memory.objects.auto.*): OFF by default
    struct AutoObj {
        bool  enabled = false, live_scan = true;
        std::vector<std::string> classes = {"bottle", "cup", "wine glass", "laptop", "cell phone", "book"};
        std::vector<int> class_ids = {39, 41, 40, 63, 67, 73};
        float min_confidence = 0.30f;
        int   max_objects_per_frame = 8, min_box_px = 24, frames_per_minute = 12, queue_depth = 8, max_backfill_frames = 100, backfill_pause_ms = 150;
        std::string detector_model = "model/yolox_s.rknn";
        int   detector_npu_core = 1;
        bool  camera_enabled = true;                                    // auto.camera.enabled (default on when auto.enabled, as before)
        // BrightSign display (Weston/VOP2 frames kept by Proof of Play): OFF by default until validated
        bool  display_enabled = false, display_live_scan = false;
        int   display_frames_per_minute = 12, display_queue_depth = 8;
    } auto_objects;
    // Face Similarity Search (BrightSign display frames ONLY; OFF by default; no audience-camera faces, no names, no identity database)
    struct Faces {
        bool        enabled = false;
        std::string backend = "none";                  // none | rknn (reserved: the face models are not packaged yet) | mock (synthetic host test pipeline)
        std::string storage_root;                      // faces.db + face_crops/ ; default <visual_memory.storage_root>/faces
        bool        allow_real_biometrics = false;     // must be set explicitly before a real model's embeddings are persisted
        int         embedding_retention_hours = 72, crop_retention_hours = 24;
        uint64_t    max_faces = 20000, max_crop_mb = 64;
        int         min_face_px = 40, max_faces_per_frame = 8;
        float       min_det_score = 0.60f, min_sharpness = 8.0f;
        float       min_similarity_floor = 0.0f;       // owner-set display cut-off for face search hits (0 = none); NOT a calibrated recognition threshold
        bool        live_scan = false;
        // INDEXING SCOPE (fail closed; see FaceIndexerConfig): applies to live scan, backfill, retry, reindex, detect and search-by-box. A configured but empty / invalid list admits nothing.
        bool        session_filter = false; std::vector<std::string> session_prefixes;
        // real models: SHA-256 (hex) of the approved detector / embedder model files; an empty list approves nothing. Model-load attempts are bounded.
        std::vector<std::string> approved_detector_sha256, approved_embedder_sha256;
        int         max_model_load_attempts = 3, model_load_backoff_ms = 5000;
        int         frames_per_minute = 6, queue_depth = 8, max_backfill_frames = 100, backfill_pause_ms = 150, housekeeping_interval_s = 300;
        // fair live scheduler (see docs/FACE_SEARCH_FAIR_SCHEDULER.md)
        int         max_pending_per_session = 4, max_tracked_sessions = 16, stale_ttl_s = 600, discovery_interval_ms = 500, discover_batch = 200, discovery_floor_lag_s = 30, discovery_overlap_s = 15; double slow_frame_ms = 300;
        bool        legacy_newest_first_scan = false;
        int         idle_unload_s = 120, max_attempts = 3;
        int         mock_dimension = 128;
        // real backend ("rknn"): the RetinaFace model of the Argus package and an SFace FP16 model (NOT packaged until cleared). Relative paths resolve against the extension dir.
        std::string detector_model = "model/RetinaFace.rknn", embedder_model = "model/face/sface_fp16.rknn";
        int         detector_npu_core = 2, embedder_npu_core = 2;      // core 0: Argus detectors (about 79 % busy); core 1: MobileNetV2 + YOLOX-S of Visual Memory / object indexing; core 2 was idle in every measurement
        std::string detector_mode = "whole";       // whole | tiles (host feasibility only: whole is the default; tiles cost several inferences per frame)
        std::string detector_channel_order = "rgb"; // rgb (what Argus feeds its own RetinaFace) | bgr (the upstream training order): to be decided by measurement on approved media
        int         tile_overlap = 48;
        // lifecycle (docs/FACE_DATA_LIFECYCLE.md)
        int         max_observation_age_hours = 0;     // 0 = off; else an observation never outlives (capture time + this)
        int         vacuum_min_interval_s = 3600; double vacuum_min_free_ratio = 0.25; uint64_t vacuum_min_free_mb = 4;   // deferred VACUUM from housekeeping (never on a session purge)
        // Proof-of-Play evidence policy for a session purge that asks to release evidence (faces-only purges never need it)
        std::vector<std::string> evidence_holds;       // sessions whose evidence may never be released by a purge
        int         history_min_retention_days = 0, checkpoint_min_retention_days = 0;
        bool        purge_require_approval = true;
        std::string admin_token_sha256;                // SHA-256 (hex) of the administrator token for destructive face-data operations; EMPTY = those operations are disabled
    } faces;
    argus_pop::PopCfg pop;                    // visual_memory.pop.* (D5 Proof of Play; off by default)
    argus_display::DisplayCfg display;        // visual_memory.display.* (OS rendered-frame preview; off by default)
    std::string config_path;
    std::string read_error;
};

Cfg load_cfg(const std::string& path) {
    Cfg c; c.config_path = path;
    std::ifstream f(path);
    if (!f) { c.read_error = "config not readable"; return c; }
    try {
        json j = json::parse(f, nullptr, true, /*ignore_comments=*/true);
        const json vm = j.value("visual_memory", json::object());
        c.configured = vm.value("enabled", false);
        c.vector_search = vm.value("vector_search_enabled", false);
        c.storage_root = vm.value("storage_root", std::string("/storage/sd/visual-memory"));
        c.max_storage_bytes = vm.value("max_storage_bytes", static_cast<uint64_t>(0));
        c.retention_hours = vm.value("retention_hours", 0);
        c.sample_interval_ms = vm.value("sample_interval_ms", static_cast<int64_t>(5000));
        c.stored_width = vm.value("stored_width", 640);
        c.stored_height = vm.value("stored_height", 360);
        c.jpeg_quality = vm.value("jpeg_quality", 75);
        const json e = vm.value("embedding", json::object());
        c.embedding = e.value("enabled", false);
        c.backend = e.value("backend", std::string("rknn"));
        c.model_path = e.value("model_path", std::string("model/visual_memory/mobilenet_embedder.rknn"));
        c.embedding_retention_days = e.value("retention_days", 0);
        const json ob = vm.value("objects", json::object());
        c.objects_enabled = ob.value("enabled", false);
        c.objects_max_regions = ob.value("max_regions", static_cast<uint64_t>(10000));
        c.objects_retention_days = ob.value("retention_days", 30);
        c.objects_min_roi_px = std::max(8, std::min(256, ob.value("min_roi_px", 16)));
        {
            const json cr = ob.value("crops", json::object());
            c.objects_store_crops = cr.value("enabled", true);
            c.objects_crop_max_side = std::max(32, std::min(640, cr.value("max_side", 256)));
            c.objects_crop_quality = std::max(40, std::min(95, cr.value("quality", 80)));
            c.objects_crop_retention_days = std::max(0, cr.value("retention_days", 30));
            c.objects_crop_max_bytes = static_cast<uint64_t>(std::max<int64_t>(0, cr.value("max_mb", 256))) << 20;
            const json au = ob.value("auto", json::object());
            auto& A = c.auto_objects;
            A.enabled = au.value("enabled", false);
            A.live_scan = au.value("live_scan", true);
            A.min_confidence = static_cast<float>(std::max(0.05, std::min(0.99, au.value("min_confidence", 0.30))));
            A.max_objects_per_frame = std::max(1, std::min(32, au.value("max_objects_per_frame", 8)));
            A.min_box_px = std::max(8, std::min(256, au.value("min_box_px", 24)));
            A.frames_per_minute = std::max(1, std::min(120, au.value("frames_per_minute", 12)));
            A.queue_depth = std::max(1, std::min(32, au.value("queue_depth", 8)));
            A.max_backfill_frames = std::max(1, std::min(200, au.value("max_backfill_frames", 100)));
            A.backfill_pause_ms = std::max(0, std::min(5000, au.value("backfill_pause_ms", 150)));
            A.detector_model = au.value("detector_model", A.detector_model);
            A.detector_npu_core = std::max(-1, std::min(3, au.value("detector_npu_core", 1)));
            A.camera_enabled = au.value("camera", json::object()).value("enabled", true);
            {
                const json dp = au.value("display", json::object());
                A.display_enabled = dp.value("enabled", false);
                A.display_live_scan = dp.value("live_scan", false);
                A.display_frames_per_minute = std::max(1, std::min(120, dp.value("frames_per_minute", 12)));
                A.display_queue_depth = std::max(1, std::min(32, dp.value("queue_depth", 8)));
            }
            if (au.contains("classes") && au["classes"].is_array()) {              // names (COCO-80) or numeric ids; unknown entries are ignored
                A.classes.clear(); A.class_ids.clear();
                for (const auto& e : au["classes"]) {
                    int id = -1;
                    if (e.is_string()) id = coco80_id(e.get<std::string>());
                    else if (e.is_number_integer()) id = e.get<int>();
                    if (id < 0 || id > 79 || std::find(A.class_ids.begin(), A.class_ids.end(), id) != A.class_ids.end()) continue;
                    A.class_ids.push_back(id); A.classes.push_back(coco80_name(id));
                }
            } else { A.classes.clear(); for (int id : A.class_ids) A.classes.push_back(coco80_name(id)); }
            A.class_ids.erase(std::remove(A.class_ids.begin(), A.class_ids.end(), 0), A.class_ids.end());   // "person" is never indexed automatically
            A.classes.erase(std::remove(A.classes.begin(), A.classes.end(), std::string("person")), A.classes.end());
        }
        {
            const json fc = vm.value("faces", json::object());
            auto& F = c.faces;
            F.enabled = fc.value("enabled", false);
            F.backend = fc.value("backend", std::string("none"));
            F.storage_root = fc.value("storage_root", std::string());
            F.allow_real_biometrics = fc.value("allow_real_biometrics", false);
            F.embedding_retention_hours = std::max(0, std::min(24 * 365, fc.value("embedding_retention_hours", 72)));
            F.crop_retention_hours = std::max(0, std::min(24 * 365, fc.value("crop_retention_hours", 24)));
            F.max_observation_age_hours = std::max(0, std::min(24 * 365, fc.value("max_observation_age_hours", 0)));
            F.vacuum_min_interval_s = std::max(0, std::min(86400 * 30, fc.value("vacuum_min_interval_s", 3600)));
            F.vacuum_min_free_ratio = std::max(0.01, std::min(0.95, fc.value("vacuum_min_free_ratio", 0.25)));
            F.vacuum_min_free_mb = static_cast<uint64_t>(std::max<int64_t>(0, fc.value("vacuum_min_free_mb", 4)));
            if (fc.contains("purge") && fc["purge"].is_object()) {
                const auto& pg = fc["purge"];
                if (pg.contains("evidence_holds") && pg["evidence_holds"].is_array()) for (const auto& h : pg["evidence_holds"]) if (h.is_string()) F.evidence_holds.push_back(h.get<std::string>().substr(0, 64));
                F.history_min_retention_days = std::max(0, std::min(3650, pg.value("history_min_retention_days", 0)));
                F.checkpoint_min_retention_days = std::max(0, std::min(3650, pg.value("checkpoint_min_retention_days", 0)));
                F.purge_require_approval = pg.value("require_approval_ref", true);
                F.admin_token_sha256 = pg.value("admin_token_sha256", std::string());
            }
            F.max_faces = static_cast<uint64_t>(std::max<int64_t>(0, fc.value("max_faces", 20000)));
            F.max_crop_mb = static_cast<uint64_t>(std::max<int64_t>(0, fc.value("max_crop_mb", 64)));
            F.min_face_px = std::max(16, std::min(512, fc.value("min_face_px", 40)));
            F.max_faces_per_frame = std::max(1, std::min(32, fc.value("max_faces_per_frame", 8)));
            F.min_det_score = static_cast<float>(std::max(0.05, std::min(0.99, fc.value("min_det_score", 0.60))));
            F.min_similarity_floor = static_cast<float>(std::max(0.0, std::min(1.0, fc.value("min_similarity_floor", 0.0))));
            F.min_sharpness = static_cast<float>(std::max(0.0, std::min(10000.0, fc.value("min_sharpness", 8.0))));
            F.live_scan = fc.value("live_scan", false);
            // The scope key is `index_session_prefixes`; `live_session_prefixes` (the first version, live scan only) is read as an alias. The key being PRESENT switches the
            // scope on, whatever its value: a value that is not a list, or entries that are not usable strings, leave an empty list, which admits nothing (fail closed).
            for (const char* key : {"index_session_prefixes", "live_session_prefixes"}) {
                if (!fc.contains(key)) continue;
                F.session_filter = true;
                if (!fc[key].is_array()) { std::fprintf(stderr, "vm_api_server: faces.%s is not a list: no session is in scope\n", key); continue; }
                for (const auto& s : fc[key]) {
                    if (s.is_string() && !s.get<std::string>().empty() && s.get<std::string>().size() <= 64) F.session_prefixes.push_back(s.get<std::string>());
                    else std::fprintf(stderr, "vm_api_server: faces.%s: an unusable entry was ignored\n", key);
                }
            }
            for (const char* key : {"approved_detector_sha256", "approved_embedder_sha256"}) {
                auto& dst = std::string(key) == "approved_detector_sha256" ? F.approved_detector_sha256 : F.approved_embedder_sha256;
                if (fc.contains(key) && fc[key].is_array()) for (const auto& h : fc[key]) if (h.is_string() && h.get<std::string>().size() == 64) dst.push_back(h.get<std::string>());
            }
            F.max_model_load_attempts = std::max(1, std::min(20, fc.value("max_model_load_attempts", 3)));
            F.model_load_backoff_ms = std::max(100, std::min(300000, fc.value("model_load_backoff_ms", 5000)));
            F.frames_per_minute = std::max(1, std::min(120, fc.value("frames_per_minute", 6)));
            F.queue_depth = std::max(1, std::min(32, fc.value("queue_depth", 8)));
            F.max_backfill_frames = std::max(1, std::min(200, fc.value("max_backfill_frames", 100)));
            F.max_pending_per_session = std::max(1, std::min(F.queue_depth, fc.value("max_pending_per_session", 4)));
            F.max_tracked_sessions = std::max(1, std::min(64, fc.value("max_tracked_sessions", 16)));
            F.stale_ttl_s = std::max(1, std::min(86400, fc.value("stale_ttl_s", 600)));
            F.discovery_interval_ms = std::max(50, std::min(60000, fc.value("discovery_interval_ms", 500)));
            F.discover_batch = std::max(1, std::min(1000, fc.value("discover_batch", 200)));
            F.discovery_floor_lag_s = std::max(1, std::min(3600, fc.value("discovery_floor_lag_s", 30)));
            F.discovery_overlap_s = std::max(0, std::min(600, fc.value("discovery_overlap_s", 15)));
            F.slow_frame_ms = std::max(1.0, std::min(60000.0, fc.value("slow_frame_ms", 300.0)));
            F.legacy_newest_first_scan = fc.value("legacy_newest_first_scan", false);
            F.backfill_pause_ms = std::max(0, std::min(5000, fc.value("backfill_pause_ms", 150)));
            F.housekeeping_interval_s = std::max(0, std::min(86400, fc.value("housekeeping_interval_s", 300)));
            F.idle_unload_s = std::max(0, std::min(86400, fc.value("idle_unload_s", 120)));
            F.max_attempts = std::max(1, std::min(20, fc.value("max_attempts", 3)));
            F.mock_dimension = std::max(8, std::min(1024, fc.value("mock_dimension", 128)));
            F.detector_model = fc.value("detector_model", F.detector_model); F.embedder_model = fc.value("embedder_model", F.embedder_model);
            F.detector_npu_core = std::max(-1, std::min(3, fc.value("detector_npu_core", 2))); F.embedder_npu_core = std::max(-1, std::min(3, fc.value("embedder_npu_core", 2)));
            F.detector_mode = fc.value("detector_mode", std::string("whole")); if (F.detector_mode != "tiles") F.detector_mode = "whole";
            F.tile_overlap = std::max(0, std::min(256, fc.value("tile_overlap", 48)));
            F.detector_channel_order = fc.value("detector_channel_order", std::string("rgb")) == "bgr" ? "bgr" : "rgb";
        }
        const json pp = vm.value("pop", json::object());
        c.pop.enabled = pp.value("enabled", false);
        c.pop.events_path = pp.value("events_path", c.pop.events_path);
        c.pop.jobs_dir = pp.value("jobs_dir", c.pop.jobs_dir);
        c.pop.source_id = pp.value("source_id", c.pop.source_id);
        c.pop.sd_from = pp.value("sd_path_prefix_from", c.pop.sd_from);       // BrightScript "SD:/" -> Linux path
        c.pop.sd_to = pp.value("sd_path_prefix_to", c.pop.sd_to);
        c.pop.poll_ms = std::max(50, std::min(5000, pp.value("poll_ms", 200)));
        c.pop.evidence_max_bytes = pp.value("evidence_max_bytes", c.pop.evidence_max_bytes);
        c.pop.evidence_retention_days = pp.value("evidence_retention_days", 30);
        c.pop.allow_test_jobs = pp.value("allow_test_jobs", false);
        c.pop.device_timezone = pp.value("device_timezone", std::string()).substr(0, 64);   // IANA name, informational (the UI converts local time to UTC)
        {   // Phase 2: display history (1 FPS during registered sessions), OFF by default
            const json hp = pp.value("history", json::object());
            auto& h = c.pop.history;
            h.enabled = hp.value("enabled", false);
            h.interval_ms = std::max(250, std::min(10000, hp.value("interval_ms", h.interval_ms)));
            h.phase_ms = std::max(0, std::min(10000, hp.value("phase_ms", h.phase_ms)));
            h.window_ms = std::max(50, std::min(h.interval_ms, hp.value("window_ms", h.window_ms)));
            h.commit_delay_ms = std::max(500, std::min(10000, hp.value("commit_delay_ms", h.commit_delay_ms)));
            h.queue_capacity = std::max(2, std::min(64, hp.value("queue_capacity", h.queue_capacity)));
            h.max_frames_per_session = std::max(1, std::min(100000, hp.value("max_frames_per_session", h.max_frames_per_session)));
            h.max_bytes = hp.value("max_bytes", h.max_bytes);
            h.jpeg_retention_days = std::max(0, hp.value("jpeg_retention_days", h.jpeg_retention_days));
            h.metadata_retention_days = std::max(0, hp.value("metadata_retention_days", h.metadata_retention_days));
            h.min_free_bytes = hp.value("min_free_bytes", h.min_free_bytes);
            h.max_pending_embeddings = hp.value("max_pending_embeddings", h.max_pending_embeddings);
            h.max_rows = hp.value("max_rows", h.max_rows);
            h.embed_batch = std::max(1, std::min(16, hp.value("embed_batch", h.embed_batch)));
        }
        const json th = pp.value("thresholds", json::object());
        c.pop.thresholds.match_sim = th.value("match_sim", c.pop.thresholds.match_sim);
        c.pop.thresholds.reject_sim = th.value("reject_sim", c.pop.thresholds.reject_sim);
        c.pop.thresholds.margin = th.value("margin", c.pop.thresholds.margin);
        c.pop.thresholds.min_play_ratio = th.value("min_play_ratio", c.pop.thresholds.min_play_ratio);
        c.pop.thresholds.min_match_fraction = th.value("min_match_fraction", c.pop.thresholds.min_match_fraction);
        c.pop.allow_schema_upgrade = pp.value("allow_schema_upgrade", false);
        c.pop.storage_root = pp.value("storage_root", std::string());
        c.pop.grpc_start_guard_ms = std::max(0, std::min(5000, pp.value("grpc_start_guard_ms", c.pop.grpc_start_guard_ms)));
        c.pop.grpc_end_guard_ms = std::max(0, std::min(5000, pp.value("grpc_end_guard_ms", c.pop.grpc_end_guard_ms)));
        c.pop.grpc_ready_timeout_ms = std::max(0, std::min(30000, pp.value("grpc_ready_timeout_ms", c.pop.grpc_ready_timeout_ms)));
        c.pop.grpc_prewarm_s = std::max(5, std::min(1800, pp.value("grpc_prewarm_s", c.pop.grpc_prewarm_s)));
        c.pop.grpc_max_dense_captures = std::max(3, std::min(120, pp.value("grpc_max_dense_captures", c.pop.grpc_max_dense_captures)));
        c.pop.capture_backend = pp.value("capture_backend", c.pop.capture_backend);          // brightscript_screenshot | resilience_grpc
        c.pop.grpc_before_ms = std::max(0, std::min(5000, pp.value("grpc_window_before_ms", c.pop.grpc_before_ms)));
        c.pop.grpc_after_ms = std::max(0, std::min(10000, pp.value("grpc_window_after_ms", c.pop.grpc_after_ms)));
        c.pop.grpc_max_uncertainty_ms = std::max(0, std::min(10000, pp.value("grpc_max_uncertainty_ms", c.pop.grpc_max_uncertainty_ms)));
        const json dp = vm.value("display", json::object());
        c.display.enabled = dp.value("enabled", false);
        c.display.backend = dp.value("backend", c.display.backend);
        c.display.bridge_socket = dp.value("bridge_socket", c.display.bridge_socket);
        c.display.manage_bridge = dp.value("manage_bridge", c.display.manage_bridge);
        c.display.bridge_binary = dp.value("bridge_binary", c.display.bridge_binary);
        c.display.os_socket = dp.value("os_socket", c.display.os_socket);
        c.display.interest_file = dp.value("interest_file", c.display.interest_file);
        c.display.poll_ms = std::max(50, std::min(2000, dp.value("poll_ms", c.display.poll_ms)));
        c.display.max_age_ms = std::max(200, std::min(10000, dp.value("max_age_ms", c.display.max_age_ms)));
        c.display.ring_frames = std::max(2, std::min(64, dp.value("ring_frames", c.display.ring_frames)));
        c.display.producer_latency_ms = std::max(0, std::min(5000, dp.value("producer_latency_ms", c.display.producer_latency_ms)));
        const json a = vm.value("api", json::object());
        c.npu_core = a.value("npu_core", 1);
        c.search_timeout_ms = std::max(1000, std::min(60000, a.value("search_timeout_ms", 10000)));
        c.idle_unload_s = std::max(10, a.value("idle_unload_s", 120));
    } catch (const std::exception& ex) {
        c.read_error = std::string("config parse error: ") + ex.what();
        c.configured = false;
    }
    return c;
}

// ---------------------------------------------------------------- HTTP plumbing
struct Request {
    std::string method, path, body;
    std::map<std::string, std::string> query, headers;
};
struct Response {
    int status = 200;
    std::string ctype = "application/json";
    std::string body;
    std::string cache = "no-store";
    std::map<std::string, std::string> headers;        // extra response headers (display frame metadata)
};

std::string url_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            o += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)); i += 2;
        } else if (s[i] == '+') o += ' ';
        else o += s[i];
    }
    return o;
}

const char* reason(int s) {
    switch (s) { case 200: return "OK"; case 400: return "Bad Request"; case 404: return "Not Found"; case 405: return "Method Not Allowed";
        case 201: return "Created"; case 204: return "No Content"; case 410: return "Gone"; case 413: return "Payload Too Large"; case 429: return "Too Many Requests"; case 500: return "Internal Server Error";
        case 503: return "Service Unavailable"; case 504: return "Gateway Timeout"; default: return "Status"; }
}

bool send_all(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return false;
        p += w; n -= static_cast<size_t>(w);
    }
    return true;
}

void send_response(int fd, const Response& r, bool head_only = false) {
    std::ostringstream h;
    h << "HTTP/1.1 " << r.status << " " << reason(r.status) << "\r\nContent-Type: " << r.ctype
      << "\r\nContent-Length: " << r.body.size() << "\r\nCache-Control: " << r.cache
      << "\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n";
    for (const auto& kv : r.headers) h << kv.first << ": " << kv.second << "\r\n";
    h << "\r\n";
    std::string out = h.str();
    // One write for small bodies (avoids the Nagle/delayed-ACK 40 ms stall of header-then-body writes).
    if (!head_only && r.body.size() <= 256 * 1024) { out += r.body; send_all(fd, out.data(), out.size()); return; }
    if (!send_all(fd, out.data(), out.size())) return;
    if (!head_only) send_all(fd, r.body.data(), r.body.size());
}

Response jerr(int status, const std::string& code, const std::string& msg) {
    Response r; r.status = status; r.body = json{{"error", code}, {"message", msg}}.dump(); return r;
}
Response jok(const json& j) { Response r; r.body = j.dump(); return r; }

// Read a request. Returns 0 ok, else an HTTP status to answer with (0 => drop silently).
int read_request(int fd, Request& rq) {
    std::string buf;
    char tmp[4096];
    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) return -1;
        buf.append(tmp, static_cast<size_t>(n));
        hdr_end = buf.find("\r\n\r\n");
        if (hdr_end == std::string::npos && buf.size() > kMaxHeader) return 431;
    }
    std::istringstream hs(buf.substr(0, hdr_end));
    std::string line;
    std::getline(hs, line);
    std::istringstream rl(line);
    std::string target, ver;
    rl >> rq.method >> target >> ver;
    if (rq.method.empty() || target.empty() || target[0] != '/') return 400;
    const size_t qm = target.find('?');
    rq.path = url_decode(target.substr(0, qm));
    if (qm != std::string::npos) {
        std::istringstream qs(target.substr(qm + 1));
        std::string kv;
        while (std::getline(qs, kv, '&')) {
            const size_t eq = kv.find('=');
            rq.query[url_decode(kv.substr(0, eq))] = eq == std::string::npos ? "" : url_decode(kv.substr(eq + 1));
        }
    }
    while (std::getline(hs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string k = line.substr(0, c), v = line.substr(c + 1);
        std::transform(k.begin(), k.end(), k.begin(), [](unsigned char ch) { return std::tolower(ch); });
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        rq.headers[k] = v;
    }
    std::string rest = buf.substr(hdr_end + 4);
    auto fill = [&](size_t need) {            // ensure rest.size() >= need
        while (rest.size() < need) {
            ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
            if (n <= 0) return false;
            rest.append(tmp, static_cast<size_t>(n));
            if (rest.size() > kMaxBody + 64 * 1024) return false;
        }
        return true;
    };
    auto te = rq.headers.find("transfer-encoding");
    if (te != rq.headers.end() && te->second.find("chunked") != std::string::npos) {
        std::string body;
        for (;;) {
            size_t le;
            while ((le = rest.find("\r\n")) == std::string::npos) { if (!fill(rest.size() + 1)) return 400; }
            const size_t sz = std::strtoul(rest.substr(0, le).c_str(), nullptr, 16);
            rest.erase(0, le + 2);
            if (sz == 0) break;
            if (body.size() + sz > kMaxBody) return 413;
            if (!fill(sz + 2)) return 400;
            body.append(rest, 0, sz); rest.erase(0, sz + 2);
        }
        rq.body = std::move(body);
        return 0;
    }
    auto cl = rq.headers.find("content-length");
    if (cl != rq.headers.end()) {
        const unsigned long long n = std::strtoull(cl->second.c_str(), nullptr, 10);
        if (n > kMaxBody) return 413;
        if (!fill(static_cast<size_t>(n))) return 400;
        rq.body = rest.substr(0, static_cast<size_t>(n));
    }
    return 0;
}

// ---------------------------------------------------------------- application state
struct App {
    Cfg cfg;
    std::string base_dir;                       // extension dir (relative model_path is resolved against it)
    std::string status_file = "/tmp/argus_vm_status.json";
    std::string metrics_addr = "127.0.0.1:9101"; // Argus Prometheus exporter (current FPS)
    bool viewer = false;                        // --viewer: read-only view of a stored dataset, no live Argus writer
    std::string provider_kind = "auto";         // auto (rknn per config) | mock

    std::unique_ptr<argus_display::DisplayFrameSource> display;   // optional OS rendered-frame source (null when disabled)
    std::unique_ptr<argus_display::BridgeSupervisor> bridge;      // supervised argus_display_bridge child (display.manage_bridge)

    std::mutex rd_mu;
    std::unique_ptr<VisualMemoryReader> reader;
    int64_t last_open_try_ms = 0;
    std::string open_err;

    ObjectIndexConfig object_index_config() const {
        ObjectIndexConfig oc; oc.root_directory = cfg.storage_root; oc.min_roi_px = cfg.objects_min_roi_px;
        oc.store_crops = cfg.objects_store_crops; oc.crop_max_side = cfg.objects_crop_max_side; oc.crop_quality = cfg.objects_crop_quality;
        oc.max_crop_bytes = cfg.objects_crop_max_bytes;
        return oc;
    }
    std::string detector_kind = "auto";         // auto (RKNN YOLOX per config) | mock (dev/tests only)
    // D4 automatic indexing worker: its OWN reader and ObjectIndex connections (independent of request handling).
    std::unique_ptr<VisualMemoryReader> ix_reader;
    std::unique_ptr<ObjectIndex> ix_objects;
    std::unique_ptr<ObjectIndexer> indexer;
    // Weston/VOP2 display frames kept by Proof of Play, as an object-frame source (set in main once the PoP store is open). Used by the API
    // for manual indexing / search / crops and by the worker. Null when Proof of Play is not enabled: display objects are then unavailable.
    std::unique_ptr<DisplayObjectSource> disp_src;
    std::unique_ptr<CameraObjectSource> ix_cam_src;       // the worker's camera source (its own reader)
    // Face Similarity Search (display frames only). face_index is shared by the worker and the request handlers (it has its own lock).
    std::unique_ptr<FaceIndex> face_index;
    std::unique_ptr<FaceIndexer> face_indexer;            // null when the backend / models are unavailable (see face_reason)
    std::unique_ptr<SessionPurger> face_purger;           // session-scoped purge (dry run by default, journaled, audited); null until faces.db is open
    std::string face_backend = "none", face_reason, face_backend_override;

    std::mutex obj_mu;
    std::unique_ptr<ObjectIndex> objects;
    int64_t last_obj_try_ms = 0;
    std::string obj_err;
    // Lazily opens <storage_root>/objects.db (own file; visual_memory.db stays read-only here).
    ObjectIndex* get_objects(std::string* why = nullptr) {
        std::lock_guard<std::mutex> lk(obj_mu);
        if (!cfg.configured || !cfg.objects_enabled) { if (why) *why = "object search is not enabled (visual_memory.objects.enabled)"; return nullptr; }
        if (objects && objects->is_open()) return objects.get();
        const int64_t t = steady_ms();
        if (!objects || t - last_obj_try_ms >= 2000) {
            last_obj_try_ms = t;
            auto o = std::make_unique<ObjectIndex>(object_index_config());
            std::string e;
            if (o->open(e)) { objects = std::move(o); obj_err.clear(); }
            else { obj_err = e; objects.reset(); }
        }
        if (!objects && why) *why = "object index unavailable: " + obj_err;
        return objects.get();
    }

    std::unique_ptr<argus_pop::PopService> pop;   // D5 (null unless visual_memory.pop.enabled)

    std::mutex prov_mu;
    std::shared_ptr<EmbeddingProvider> provider;
    std::string prov_err;
    std::atomic<int64_t> last_search_ms{0};
    std::atomic<bool> searching{false};

    // Returns the reader, (re)opening lazily at most every 2 s.
    VisualMemoryReader* get_reader(std::string* why = nullptr) {
        std::lock_guard<std::mutex> lk(rd_mu);
        if (!cfg.configured) { if (why) *why = "visual memory not configured"; return nullptr; }
        if (reader && reader->is_open()) return reader.get();
        const int64_t t = steady_ms();
        if (t - last_open_try_ms >= 2000 || !reader) {
            last_open_try_ms = t;
            ReaderConfig rc; rc.root_directory = cfg.storage_root; rc.search_activity_file = visualmemory::kDefaultSearchActivityFile;
            auto r = std::make_unique<VisualMemoryReader>(rc);
            std::string e;
            if (r->open(e)) { reader = std::move(r); open_err.clear(); }
            else { open_err = e; reader.reset(); }
        }
        if (!reader && why) *why = "store unavailable: " + open_err;
        return reader.get();
    }

    // Lazy model load (first upload search). The RKNN context is released after idle_unload_s.
    std::shared_ptr<EmbeddingProvider> get_provider(std::string& why) {
        std::lock_guard<std::mutex> lk(prov_mu);
        if (provider && provider->ready()) return provider;
        provider.reset();
        if (!cfg.vector_search || !cfg.embedding) { why = "embeddings not enabled in the active configuration"; return nullptr; }
        if (provider_kind.rfind("mock", 0) == 0) {       // dev/tests only: "mock" or "mock:<dim>"
            const size_t c = provider_kind.find(':');
            provider = std::make_shared<MockEmbeddingProvider>(c == std::string::npos ? 64 : std::atoi(provider_kind.c_str() + c + 1));
            return provider;
        }
#ifdef ARGUS_VISUAL_EMBEDDINGS
        if (cfg.backend != "rknn") { why = "unsupported embedding backend '" + cfg.backend + "'"; return nullptr; }
        RknnEmbeddingProvider::Options ro;
        ro.model_path = cfg.model_path.rfind('/', 0) == 0 || base_dir.empty() ? cfg.model_path : base_dir + "/" + cfg.model_path;
        ro.npu_core = cfg.npu_core;
        auto p = std::make_shared<RknnEmbeddingProvider>(ro);
        if (!p->init()) { prov_err = p->last_error(); why = "embedding model failed to load: " + prov_err; return nullptr; }
        provider = p;
        return provider;
#else
        why = "this build has no RKNN backend";
        return nullptr;
#endif
    }
    bool provider_loaded() { std::lock_guard<std::mutex> lk(prov_mu); return provider && provider->ready(); }
    void maybe_unload() {
        std::lock_guard<std::mutex> lk(prov_mu);
        if (provider && !searching.load() && !(indexer && (cfg.auto_objects.live_scan || cfg.auto_objects.display_live_scan)) && steady_ms() - last_search_ms.load() > cfg.idle_unload_s * 1000LL) {
            provider->shutdown(); provider.reset();
        }
    }
};

json model_json(const EmbeddingSpec& s) {
    return {{"name", s.model_name}, {"version", s.model_version}, {"preprocessing", s.preprocessing},
            {"dimension", s.dimension}, {"sha256", s.model_sha256}, {"dtype", s.dtype}, {"metric", s.metric}};
}

json frame_json(const FrameRecord& r) {
    const FrameInfo& f = r.frame;
    return {{"id", f.id}, {"capture_utc_ms", f.metadata.capture_utc_ms}, {"source_id", f.metadata.source_id},
            {"width", f.width}, {"height", f.height}, {"jpeg_bytes", f.file_size_bytes},
            {"image_available", f.image_available}, {"image_exists", r.image_exists}, {"has_embedding", r.has_embedding}};
}

// ---------------------------------------------------------------- handlers
json read_status_file(const App& a, bool& have, int64_t& age) {
    have = false; age = -1;
    std::ifstream f(a.status_file);
    if (!f) return json();
    try {
        json j = json::parse(f);
        const int64_t w = j.value("written_utc_ms", static_cast<int64_t>(0));
        if (w > 0) { have = true; age = now_ms() - w; }
        return j;
    } catch (...) { return json(); }
}

// Current capture/processing FPS comes from Argus's existing Prometheus exporter (argus_fps_current), read over
// loopback with a short timeout and cached for 2 s. No new counters are added to Argus; unavailable => null.
struct CaptureStats { bool ok = false; double fps = 0, dropped = 0, width = 0, height = 0; int64_t at_ms = 0; };
CaptureStats read_capture_stats(const std::string& host_port) {
    static std::mutex mu; static CaptureStats cache; static int64_t tried_ms = 0;
    std::lock_guard<std::mutex> lk(mu);
    const int64_t t = now_ms();
    if (t - tried_ms < 2000) return cache;
    tried_ms = t;
    CaptureStats cs;
    const auto colon = host_port.rfind(':');
    const int port = colon == std::string::npos ? 9101 : std::atoi(host_port.c_str() + colon + 1);
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd >= 0) {
        sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_port = htons(static_cast<uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 || errno == EINPROGRESS;
        pollfd pf{fd, POLLOUT, 0};
        if (ok && ::poll(&pf, 1, 300) == 1 && (pf.revents & POLLOUT)) {
            static const char req[] = "GET /metrics HTTP/1.0\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            if (::send(fd, req, sizeof req - 1, MSG_NOSIGNAL) > 0) {
                std::string buf; char tmp[4096];
                const int64_t until = now_ms() + 500;
                while (buf.size() < (256u << 10) && now_ms() < until) {
                    pollfd rp{fd, POLLIN, 0};
                    if (::poll(&rp, 1, 100) <= 0) continue;
                    const ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
                    if (n <= 0) break;
                    buf.append(tmp, static_cast<size_t>(n));
                }
                auto val = [&](const char* name, double& out) {
                    const size_t p = buf.find(std::string("\n") + name);
                    if (p == std::string::npos) return false;
                    const size_t e = buf.find('\n', p + 1);
                    const size_t sp = buf.rfind(' ', e == std::string::npos ? buf.size() : e);
                    if (sp == std::string::npos || sp < p) return false;
                    out = std::atof(buf.c_str() + sp + 1); return true;
                };
                cs.ok = val("argus_fps_current", cs.fps);
                val("argus_dropped_frames_total", cs.dropped);
                val("argus_frame_width", cs.width); val("argus_frame_height", cs.height);
                cs.at_ms = now_ms();
            }
        }
        ::close(fd);
    }
    cache = cs;
    return cache;
}

// Is frame ingestion healthy? Judged from the writer's own commit clock (stage1.last_commit_utc_ms) and the newest
// stored frame, not from capture FPS: Argus can run at 29 FPS while nothing reaches the store (writer blocked, full
// queue, unwritable card). The dashboard shows `state` and `message` verbatim.
json ingest_json(const App& a, bool have, bool stale, const json& snap, int64_t newest_store_ms, int64_t now_utc_ms) {
    const int64_t interval = a.cfg.sample_interval_ms > 0 ? a.cfg.sample_interval_ms : 5000;
    json j = {{"state", "unknown"}, {"expected_interval_ms", interval}, {"message", ""},
              {"last_commit_utc_ms", nullptr}, {"newest_frame_utc_ms", newest_store_ms ? json(newest_store_ms) : json(nullptr)},
              {"age_ms", nullptr}, {"retention_pending", false}, {"queue_depth", nullptr}, {"dropped_queue_full", nullptr},
              {"dropped_invalid", nullptr}};
    if (a.viewer) { j["state"] = "viewer"; j["message"] = "dataset viewer: no live writer"; return j; }
    if (!have || stale) { j["message"] = "no live Argus runtime snapshot, so ingestion cannot be judged"; return j; }
    const json s1 = snap.contains("stage1") && snap["stage1"].is_object() ? snap["stage1"] : json::object();
    const int64_t last_commit = s1.value("last_commit_utc_ms", static_cast<int64_t>(0));
    j["last_commit_utc_ms"] = last_commit ? json(last_commit) : json(nullptr);
    j["retention_pending"] = s1.value("retention_pending", false);
    if (s1.contains("queue_depth")) j["queue_depth"] = s1["queue_depth"];
    if (s1.contains("dropped_queue_full")) j["dropped_queue_full"] = s1["dropped_queue_full"];
    if (s1.contains("dropped_invalid")) j["dropped_invalid"] = s1["dropped_invalid"];
    const int64_t ref = std::max(last_commit, newest_store_ms);
    if (ref <= 0) {
        j["state"] = s1.value("samples_seen", static_cast<uint64_t>(0)) > 0 ? "stalled" : "waiting";
        j["message"] = j["state"] == "stalled" ? "frames are being offered but none has been stored yet"
                                               : "no frame has been offered or stored yet";
        return j;
    }
    const int64_t age = std::max<int64_t>(0, now_utc_ms - ref);
    j["age_ms"] = age;
    const int64_t limit = std::max<int64_t>(3 * interval, 30000);
    if (age > limit) {
        j["state"] = "stalled";
        std::string m = "no new frame has been stored for " + std::to_string(age / 1000) + " s (expected every " +
                        std::to_string(interval / 1000) + " s)";
        if (s1.value("retention_pending", false)) m += "; the writer is still clearing expired data from an earlier run";
        else if (s1.value("dropped_queue_full", static_cast<uint64_t>(0)) > 0) m += "; samples are being dropped because the writer queue is full";
        j["message"] = m;
    } else {
        j["state"] = "ok";
        if (s1.value("retention_pending", false)) j["message"] = "clearing expired frames from an earlier run in the background";
    }
    return j;
}

// Allocator tuning report (filled once by apply_malloc_tuning() before any thread exists, read-only afterwards): lets the next hardware check verify the settings and their source without a root shell.
json g_malloc_report = json::object();

json malloc_status_json() {
    json j = g_malloc_report;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    const struct mallinfo mi = ::mallinfo();           // glibc 2.31 (the player's) has no mallinfo2; sums all arenas; int fields are fine at these sizes
#pragma GCC diagnostic pop
    j["heap_in_use_bytes"] = mi.uordblks; j["heap_free_bytes"] = mi.fordblks; j["heap_arena_bytes"] = mi.arena; j["mmapped_bytes"] = mi.hblkhd; j["trimmable_top_bytes"] = mi.keepcost;
    return j;
}

Response handle_status(App& a) {
    json out; json errors = json::array();
    out["server_time_utc_ms"] = now_ms();
    out["process_malloc"] = malloc_status_json();
    out["configured"] = a.cfg.configured;
    out["config_path"] = a.cfg.config_path;
    out["vector_search_configured"] = a.cfg.configured && a.cfg.vector_search;
    out["embedding_configured"] = a.cfg.configured && a.cfg.vector_search && a.cfg.embedding;
    if (!a.cfg.read_error.empty()) errors.push_back(a.cfg.read_error);
    if (!a.cfg.configured) {
        for (const char* k : {"runtime", "model", "store", "search", "sampling", "capture"}) out[k] = nullptr;
        out["objects"] = {{"enabled", false}};
        out["errors"] = errors;
        return jok(out);
    }
    // runtime snapshot written by Argus
    bool have; int64_t age;
    json snap = read_status_file(a, have, age);
    json rt = json::object();
    const bool stale = !have || age > 20000;
    rt["running"] = have && !stale;
    rt["snapshot_age_ms"] = have ? json(age) : json(nullptr);
    rt["stale"] = stale;
    rt["stage1"] = have && snap.contains("stage1") ? snap["stage1"] : json(nullptr);
    rt["stage2"] = have && snap.contains("stage2") ? snap["stage2"] : json(nullptr);
    if (a.viewer) {}   // dataset viewer: there is intentionally no live Argus writer behind this store
    else if (!have) errors.push_back("no runtime snapshot from Argus (Argus not running, or built without Visual Memory)");
    else if (stale) errors.push_back("runtime snapshot stale (" + std::to_string(age / 1000) + " s): Argus may be stopped");
    out["runtime"] = a.viewer ? json(nullptr) : rt;
    out["viewer"] = a.viewer;
    // Embeddings configured, Argus alive, but Stage 2 not running there (model failed to load, backend
    // unsupported, ...): say so instead of showing a silently idle pipeline.
    if (a.cfg.vector_search && a.cfg.embedding && have && !stale && !(snap.contains("stage2") && snap["stage2"].is_object()))
        errors.push_back("embeddings are configured but Stage 2 is not running in Argus (model failed to load or backend unavailable; see the Argus log)");
    else if (have && !stale && snap.contains("stage2") && snap["stage2"].is_object() &&
             snap["stage2"].value("status", std::string("active")) != "active")
        errors.push_back("Stage 2 inactive: " + snap["stage2"].value("status", std::string("unknown")));

    json model = nullptr;
    if (have && snap.contains("model") && snap["model"].is_object()) model = snap["model"];

    // store
    std::string why;
    VisualMemoryReader* rd = a.get_reader(&why);
    json store = {{"available", false}};
    json search = {{"available", false}, {"reason", ""}, {"model_loaded", a.provider_loaded()}, {"busy", a.searching.load()}};
    if (!rd) {
        errors.push_back(why);
        search["reason"] = why;
    } else {
        const StoreSummary s = rd->summary();
        store = {{"available", s.open}, {"schema_version", s.schema_version},
                 {"vec_backend", s.vec_version.empty() ? std::string("blob-cosine-fallback") : "sqlite-vec " + s.vec_version},
                 {"frames", s.frames}, {"frames_with_image", s.frames_with_image},
                 {"embeddings_ok", s.embeddings_ok}, {"embeddings_failed", s.embeddings_failed},
                 {"jpeg_bytes", s.jpeg_bytes}, {"vector_bytes", s.vector_bytes}, {"db_bytes", s.db_bytes},
                 {"quota_bytes", a.cfg.max_storage_bytes}, {"retention_hours", a.cfg.retention_hours},
                 {"embedding_retention_days", a.cfg.embedding_retention_days},
                 {"oldest_utc_ms", s.oldest_capture_utc_ms}, {"newest_utc_ms", s.newest_capture_utc_ms},
                 {"sources", s.sources}};
        std::error_code ec;
        const auto sp = fs::space(a.cfg.storage_root, ec);
        store["disk_free_bytes"] = ec ? json(nullptr) : json(static_cast<uint64_t>(sp.available));
        store["latest_embedding_utc_ms"] = s.latest_embedding_created_utc_ms ? json(s.latest_embedding_created_utc_ms) : json(nullptr);
        if (model.is_null() && !s.models.empty()) model = model_json(s.models.front().spec);
        if (s.frames_with_image > s.embeddings_ok + s.embeddings_failed + 12)
            errors.push_back(std::to_string(s.frames_with_image - s.embeddings_ok - s.embeddings_failed) +
                             " stored frames have no embedding yet (embedding paused, backlog, or Stage 2 inactive)");
        if (!a.cfg.vector_search || !a.cfg.embedding) search["reason"] = "embeddings are not enabled in the active configuration";
        else if (s.models.empty() || s.embeddings_ok == 0) search["reason"] = "no embeddings stored yet";
        else { search["available"] = true; }
    }
    out["sampling"] = {{"interval_ms", a.cfg.sample_interval_ms}, {"stored_width", a.cfg.stored_width},
                       {"stored_height", a.cfg.stored_height}, {"jpeg_quality", a.cfg.jpeg_quality}};
    {
        const CaptureStats cs = read_capture_stats(a.metrics_addr);
        if (cs.ok) out["capture"] = {{"fps", cs.fps}, {"dropped_frames", cs.dropped}, {"width", cs.width}, {"height", cs.height},
                                     {"source", "argus metrics"}};
        else out["capture"] = nullptr;
    }
    {
        json ob = {{"enabled", a.cfg.configured && a.cfg.objects_enabled}};
        if (a.cfg.configured && a.cfg.objects_enabled) {
            std::string w; ObjectIndex* oi = a.get_objects(&w);
            if (oi) { const ObjectIndexSummary os = oi->summary("camera");
                ob["available"] = true; ob["regions"] = os.regions; ob["vector_bytes"] = os.vector_bytes; ob["db_bytes"] = os.db_bytes;
                ob["schema_version"] = os.schema_version; ob["max_regions"] = a.cfg.objects_max_regions;
                ob["oldest_utc_ms"] = os.oldest_capture_utc_ms; ob["newest_utc_ms"] = os.newest_capture_utc_ms;
                ob["manual_regions"] = os.manual_regions; ob["auto_regions"] = os.auto_regions; ob["frames_processed"] = os.frames_processed;
                ob["frames_with_objects"] = os.frames_with_objects; ob["crops_retained"] = os.crops_retained; ob["crops_expired"] = os.crops_expired;
                ob["crop_bytes"] = os.crop_bytes; ob["auto_enabled"] = a.cfg.auto_objects.enabled;
                {   // BrightSign display objects (Weston/VOP2 frames of Proof of Play)
                    const ObjectIndexSummary ds = oi->summary("display");
                    ob["display"] = {{"available", a.disp_src != nullptr}, {"regions", ds.regions}, {"manual_regions", ds.manual_regions}, {"auto_regions", ds.auto_regions},
                                     {"frames_processed", ds.frames_processed}, {"frames_with_objects", ds.frames_with_objects}, {"crops_retained", ds.crops_retained},
                                     {"crops_expired", ds.crops_expired}, {"crop_bytes", ds.crop_bytes}, {"auto_enabled", a.cfg.auto_objects.enabled && a.cfg.auto_objects.display_enabled}};
                }
                if (a.indexer) { const ObjectIndexerStats is = a.indexer->stats(); ob["auto_state"] = is.state; ob["auto_error"] = is.last_error; }
                ob["models"] = json::array(); for (auto& m : os.models) ob["models"].push_back(model_json(m)); }
            else { ob["available"] = false; ob["reason"] = w; }
        }
        out["objects"] = ob;
    }
    out["storage_root"] = a.cfg.storage_root;
    out["ingest"] = ingest_json(a, have, stale, snap, store.value("newest_utc_ms", static_cast<int64_t>(0)), out["server_time_utc_ms"].get<int64_t>());
    if (out["ingest"].value("state", std::string()) == "stalled") errors.push_back(out["ingest"].value("message", std::string("frame ingestion appears stalled")));
    out["store"] = store;
    out["model"] = model;
    out["search"] = search;
    out["errors"] = errors;
    return jok(out);
}

bool parse_i64(const std::string& s, int64_t& v) {
    if (s.empty()) return false;
    char* e = nullptr; errno = 0;
    const long long x = std::strtoll(s.c_str(), &e, 10);
    if (errno || *e) return false;
    v = x; return true;
}

Response handle_frames(App& a, const Request& rq) {
    std::string why;
    VisualMemoryReader* rd = a.get_reader(&why);
    if (!rd) return jerr(503, "store_unavailable", why);
    FrameFilter f; int64_t lim = 24, off = 0, v;
    if (rq.query.count("start") && parse_i64(rq.query.at("start"), v)) f.start_utc_ms = v;
    if (rq.query.count("end") && parse_i64(rq.query.at("end"), v)) f.end_utc_ms = v;
    if (rq.query.count("source")) f.source_id = rq.query.at("source");
    if (rq.query.count("limit")) { if (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 100) return jerr(400, "invalid_argument", "limit must be 1..100"); }
    if (rq.query.count("offset")) { if (!parse_i64(rq.query.at("offset"), off) || off < 0) return jerr(400, "invalid_argument", "offset must be >= 0"); }
    const bool desc = !rq.query.count("order") || rq.query.at("order") != "asc";
    uint64_t total = 0;
    auto page = rd->list_frames(f, static_cast<int>(lim), static_cast<int>(off), desc, &total);
    json arr = json::array();
    for (const auto& r : page) arr.push_back(frame_json(r));
    return jok({{"total", total}, {"limit", lim}, {"offset", off}, {"frames", arr}});
}

Response handle_frame_detail(App& a, int64_t id) {
    std::string why;
    VisualMemoryReader* rd = a.get_reader(&why);
    if (!rd) return jerr(503, "store_unavailable", why);
    FrameDetail d;
    if (!rd->get_frame(id, d)) return jerr(404, "not_found", "no such frame");
    const FrameInfo& f = d.record.frame;
    json emb = json::array();
    for (const auto& e : d.embeddings)
        emb.push_back({{"model_name", e.model_name}, {"model_version", e.model_version}, {"preprocessing", e.preprocessing},
                       {"dimension", e.dimension}, {"status", e.ok ? "ok" : "failed"}, {"created_utc_ms", e.created_utc_ms},
                       {"error", e.error}});
    json ret = {{"jpeg_expires_utc_ms", a.cfg.retention_hours > 0 ? json(f.metadata.capture_utc_ms + a.cfg.retention_hours * 3600000LL) : json(nullptr)},
                {"embedding_expires_utc_ms", a.cfg.embedding_retention_days > 0 ? json(f.metadata.capture_utc_ms + a.cfg.embedding_retention_days * 86400000LL) : json(nullptr)}};
    return jok({{"id", f.id}, {"capture_utc_ms", f.metadata.capture_utc_ms}, {"created_utc_ms", f.created_utc_ms},
                {"source_id", f.metadata.source_id}, {"source_type", f.metadata.source_type}, {"device_id", f.metadata.device_id},
                {"width", f.width}, {"height", f.height}, {"jpeg_bytes", f.file_size_bytes}, {"sha256", f.sha256_hex},
                {"sequence", f.metadata.source_sequence}, {"image_available", f.image_available},
                {"image_exists", d.record.image_exists}, {"embeddings", emb}, {"retention", ret}});
}

Response handle_image(App& a, int64_t id, bool thumb, const Request& rq) {
    std::string why;
    VisualMemoryReader* rd = a.get_reader(&why);
    if (!rd) return jerr(503, "store_unavailable", why);
    std::vector<uint8_t> bytes; std::string err; int rc;
    if (thumb) {
        int64_t w = 240;
        if (rq.query.count("w") && (!parse_i64(rq.query.at("w"), w) || w < 64 || w > 640)) return jerr(400, "invalid_argument", "w must be 64..640");
        rc = rd->read_thumbnail(id, static_cast<int>(w), bytes, err);
    } else rc = rd->read_jpeg(id, bytes, err);
    if (rc == 1) return jerr(404, "not_found", "no such frame");
    if (rc == 2) return jerr(410, "image_expired", "JPEG expired; metadata and embedding are retained");
    if (rc == 3) return jerr(404, "image_missing", "JPEG file is missing or unreadable");
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=300";
    r.body.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return r;
}

const char* code_name(SearchStatus::Code c) {
    switch (c) {
        case SearchStatus::Code::Ok: return "ok"; case SearchStatus::Code::NotEnabled: return "not_enabled";
        case SearchStatus::Code::DimensionMismatch: return "dimension_mismatch"; case SearchStatus::Code::InvalidVector: return "invalid_vector";
        case SearchStatus::Code::ModelMismatch: return "model_mismatch"; case SearchStatus::Code::ProviderFailed: return "provider_failed";
        case SearchStatus::Code::InvalidArgument: return "invalid_argument"; case SearchStatus::Code::DatabaseError: return "database_error";
        case SearchStatus::Code::Cancelled: return "cancelled";
    }
    return "unknown";
}

Response handle_search(App& a, const Request& rq, int fd, bool by_frame) {
    std::string why;
    if (!a.cfg.configured) return jerr(503, "not_enabled", "visual memory is not configured");
    if (!a.cfg.vector_search || !a.cfg.embedding) return jerr(503, "not_enabled", "embeddings/vector search are not enabled in the active configuration");
    VisualMemoryReader* rd = a.get_reader(&why);
    if (!rd) return jerr(503, "store_unavailable", why);

    SearchOptions o; int64_t v;
    o.top_k = 5;
    if (rq.query.count("top_k")) { if (!parse_i64(rq.query.at("top_k"), v) || v < 1 || v > 50) return jerr(400, "invalid_argument", "top_k must be 1..50"); o.top_k = static_cast<int>(v); }
    if (rq.query.count("start") && parse_i64(rq.query.at("start"), v)) o.start_utc_ms = v;
    if (rq.query.count("end") && parse_i64(rq.query.at("end"), v)) o.end_utc_ms = v;
    if (rq.query.count("source")) o.source_id = rq.query.at("source");
    if (rq.query.count("min_similarity") && !rq.query.at("min_similarity").empty()) {
        char* e = nullptr; const float m = std::strtof(rq.query.at("min_similarity").c_str(), &e);
        if (*e || !std::isfinite(m) || m < -1.f || m > 1.f) return jerr(400, "invalid_argument", "min_similarity must be in [-1,1]");
        o.has_min_similarity = true; o.min_similarity = m;
    }
    o.require_image = rq.query.count("require_image") && rq.query.at("require_image") == "1";

    int64_t frame_id = 0;
    if (by_frame) {
        if (!rq.query.count("frame_id") || !parse_i64(rq.query.at("frame_id"), frame_id) || frame_id < 1) return jerr(400, "invalid_argument", "frame_id required");
    } else {
        if (rq.body.size() < 4 || static_cast<uint8_t>(rq.body[0]) != 0xFF || static_cast<uint8_t>(rq.body[1]) != 0xD8)
            return jerr(400, "invalid_argument", "body must be a JPEG image");
    }

    bool expected = false;
    if (!a.searching.compare_exchange_strong(expected, true)) return jerr(429, "busy", "another search is running");
    struct Guard { App& a; ~Guard() { a.last_search_ms = steady_ms(); a.searching = false; } } guard{a};

    // Provider: needed for uploads; for frame search it is optional (stored vector is used when present).
    std::shared_ptr<EmbeddingProvider> prov = nullptr;
    std::string pwhy;
    if (by_frame) {
        // Frame search uses the stored vector: do not load the NPU model for it. Use a provider only if
        // one is already resident (it then also pins the result space), and load lazily as a fallback.
        { std::lock_guard<std::mutex> lk(a.prov_mu); if (a.provider && a.provider->ready()) prov = a.provider; }
    } else {
        prov = a.get_provider(pwhy);
        if (!prov) return jerr(503, "provider_failed", pwhy);
    }
    rd->set_embedding_provider(prov);          // null clears a stale (unloaded) provider

    // Watchdog: deadline and client disconnect both interrupt the SQLite scan. A self-pipe wakes it the
    // instant the search ends, so a fast search is not delayed by the poll interval.
    int wake[2] = {-1, -1};
    if (::pipe(wake) != 0) return jerr(500, "internal", "pipe failed");
    std::atomic<bool> done{false}; std::atomic<int> why_cancel{0};   // 1 deadline, 2 client gone
    std::thread wd([&] {
        const int64_t t0 = steady_ms();
        while (!done.load()) {
            pollfd p[2] = {{fd, POLLRDHUP, 0}, {wake[0], POLLIN, 0}};
            const int n = ::poll(p, 2, 100);
            if (n > 0 && (p[1].revents & POLLIN)) return;
            if (n > 0 && (p[0].revents & (POLLRDHUP | POLLHUP | POLLERR))) { why_cancel = 2; rd->cancel_search(); return; }
            if (steady_ms() - t0 > a.cfg.search_timeout_ms) { why_cancel = 1; rd->cancel_search(); return; }
        }
    });

    SearchStatus st; std::vector<SearchResult> res; bool stored = false;
    if (by_frame) {
        res = rd->search_by_frame_id(frame_id, o, &st, &stored);
        if (st.code == SearchStatus::Code::NotEnabled && !prov) {        // no stored vector: need the model
            prov = a.get_provider(pwhy);
            if (prov) { rd->set_embedding_provider(prov); res = rd->search_by_frame_id(frame_id, o, &st, &stored); }
        }
    }
    else {
        std::vector<uint8_t> jpeg(rq.body.begin(), rq.body.end());
        res = rd->search_by_jpeg(jpeg, o, &st);
    }
    done = true; { const char c = 1; (void)!::write(wake[1], &c, 1); }
    wd.join();
    ::close(wake[0]); ::close(wake[1]);

    std::string code = code_name(st.code);
    int http = 200;
    if (st.code == SearchStatus::Code::Cancelled) { code = why_cancel == 1 ? "timeout" : "cancelled"; http = why_cancel == 1 ? 504 : 200; }
    else if (st.code == SearchStatus::Code::NotEnabled || st.code == SearchStatus::Code::ProviderFailed) http = 503;
    else if (st.code == SearchStatus::Code::InvalidArgument || st.code == SearchStatus::Code::DimensionMismatch ||
             st.code == SearchStatus::Code::InvalidVector || st.code == SearchStatus::Code::ModelMismatch) http = 400;
    else if (st.code == SearchStatus::Code::DatabaseError) http = 500;

    json results = json::array(); int rank = 0;
    for (const auto& r : res) {
        FrameDetail fd; int w = 0, h = 0;
        if (rd->get_frame(r.frame_id, fd)) { w = fd.record.frame.width; h = fd.record.frame.height; }
        results.push_back({{"rank", ++rank}, {"frame_id", r.frame_id}, {"similarity", r.similarity}, {"distance", r.distance},
                           {"capture_utc_ms", r.metadata.capture_utc_ms}, {"source_id", r.metadata.source_id},
                           {"width", w}, {"height", h},
                           {"image_available", r.image_available}, {"image_exists", r.image_exists}});
    }
    json model = nullptr;
    if (prov) model = model_json(prov->spec());
    else { const StoreSummary ss = rd->summary(); if (ss.models.size() == 1) model = model_json(ss.models[0].spec); }
    json out = {{"label", kLabel},
                {"query", {{"type", by_frame ? "frame" : "upload"}, {"frame_id", by_frame ? json(frame_id) : json(nullptr)},
                           {"embedded_with", by_frame && stored ? std::string("stored vector") : (prov ? prov->spec().model_name : std::string("n/a"))}}},
                {"model", model},
                {"status", {{"code", code}, {"message", st.code == SearchStatus::Code::Ok ? std::string() : st.message},
                            {"elapsed_ms", st.elapsed_ms}, {"candidates_scanned", st.candidates_scanned}}},
                {"results", results}};
    Response r = jok(out); r.status = http;
    return r;
}


// ---------------------------------------------------------------- D4: object regions (manual ROI)
const char* kObjLabel = "Object-region similarity (MobileNetV2 embedding of an object crop: manually selected or proposed by the detector). Scores are cosine similarities, not identification probabilities.";

json region_json(const ObjectRegion& r) {
    json j = {{"region_id", r.region_id}, {"frame_id", r.frame_id}, {"source_id", r.source_id}, {"capture_utc_ms", r.capture_utc_ms},
              {"bbox", {{"x", r.roi.x}, {"y", r.roi.y}, {"w", r.roi.w}, {"h", r.roi.h}}},
              {"image_width", r.image_width}, {"image_height", r.image_height}, {"label", r.label}, {"created_utc_ms", r.created_utc_ms},
              {"crop_stored", r.has_crop_file},
              {"index_origin", r.index_origin}, {"crop_state", r.crop_state}, {"crop_bytes", r.crop_bytes},
              {"crop_width", r.crop_width}, {"crop_height", r.crop_height}};
    if (r.index_origin == "auto") {                                   // detector provenance (absent for manual regions)
        j["class_id"] = r.class_id; j["class_name"] = r.class_name; j["confidence"] = r.confidence;
        j["detector"] = r.detector; j["detector_version"] = r.detector_version;
    }
    j["source_type"] = r.source_type; j["source_kind"] = r.source_kind;
    if (r.source_type == "display") {                                 // Weston/VOP2 frame of a Proof-of-Play session
        j["pop_session_id"] = r.pop_session_id;
        j["session_link"] = r.pop_session_id.empty() ? json(nullptr) : json("#pop?session=" + r.pop_session_id);
        j["expected_media_id"] = r.expected_media_id; j["reported_media_id"] = r.reported_media_id.empty() ? json(nullptr) : json(r.reported_media_id);
        j["playback_offset_ms"] = r.playback_offset_ms < 0 ? json(nullptr) : json(r.playback_offset_ms);
        j["time_uncertainty_ms"] = r.time_uncertainty_ms < 0 ? json(nullptr) : json(r.time_uncertainty_ms);
        j["provenance"] = r.provenance;
        j["frame_image_url"] = "/api/vm/display-frames/" + r.source_kind + "/" + std::to_string(r.frame_id) + "/image";
    } else j["frame_image_url"] = "/api/vm/frames/" + std::to_string(r.frame_id) + "/image";
    return j;
}
json hit_json(const ObjectHit& h, int rank) {
    json j = region_json(h.region);
    j["rank"] = rank; j["similarity"] = h.similarity; j["distance"] = h.distance;
    j["image_available"] = h.image_available; j["image_exists"] = h.image_exists;
    j["crop_available"] = h.crop_available;                           // the object's own crop JPEG is retained and present
    return j;
}

// Frame sources of one request. The camera store may be missing (a player with only Proof of Play data): then only display objects work.
struct ReqSrcs {
    std::unique_ptr<CameraObjectSource> cam;
    DisplayObjectSource* disp = nullptr;
    ReqSrcs(App& a, VisualMemoryReader* rd) { if (rd) cam = std::make_unique<CameraObjectSource>(*rd); disp = a.disp_src.get(); }
    ObjectSources all() { return ObjectSources{cam.get(), disp}; }
    ObjectFrameSource* get(const std::string& t) { return t == "display" ? static_cast<ObjectFrameSource*>(disp) : static_cast<ObjectFrameSource*>(cam.get()); }
};
// "camera" | "display" | "all" (-> "" = every source). Anything else is refused.
bool parse_scope(const std::string& v, std::string& out) {
    if (v == "camera" || v == "display") { out = v; return true; }
    if (v == "all") { out.clear(); return true; }
    return false;
}
std::string display_kind_ok(const std::string& k) { return k == "checkpoint" ? "checkpoint" : k == "history" ? "history" : ""; }

bool body_json(const Request& rq, json& j, std::string& why) {
    if (rq.body.empty() || rq.body.size() > 16 * 1024) { why = "JSON body required (max 16 KiB)"; return false; }
    j = json::parse(rq.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { why = "body must be a JSON object"; return false; }
    return true;
}
bool get_int(const json& j, const char* k, int64_t& v) {
    if (!j.contains(k)) return false;
    const json& x = j[k];
    if (x.is_number_integer()) { v = x.get<int64_t>(); return true; }
    if (x.is_number_float()) { const double d = x.get<double>(); if (std::isfinite(d) && std::floor(d) == d && std::fabs(d) < 1e9) { v = static_cast<int64_t>(d); return true; } }
    return false;
}
bool get_roi(const json& j, Roi& r, std::string& why) {
    int64_t x, y, w, h;
    if (!get_int(j, "x", x) || !get_int(j, "y", y) || !get_int(j, "w", w) || !get_int(j, "h", h)) { why = "x, y, w, h (integers) required"; return false; }
    if (std::llabs(x) > 100000 || std::llabs(y) > 100000 || std::llabs(w) > 100000 || std::llabs(h) > 100000) { why = "rectangle out of range"; return false; }
    r = {static_cast<int>(x), static_cast<int>(y), static_cast<int>(w), static_cast<int>(h)};
    return true;
}

// Runs fn() with the deadline + client-disconnect watchdog used by the full-frame search.
template <class F> int run_watched(App& a, int fd, const std::function<void()>& cancel, F&& fn) {
    int wake[2] = {-1, -1};
    if (::pipe(wake) != 0) { fn(); return 0; }
    std::atomic<bool> done{false}; std::atomic<int> why{0};
    std::thread wd([&] {
        const int64_t t0 = steady_ms();
        while (!done.load()) {
            pollfd p[2] = {{fd, POLLRDHUP, 0}, {wake[0], POLLIN, 0}};
            const int n = ::poll(p, 2, 100);
            if (n > 0 && (p[1].revents & POLLIN)) return;
            if (n > 0 && (p[0].revents & (POLLRDHUP | POLLHUP | POLLERR))) { why = 2; cancel(); return; }
            if (steady_ms() - t0 > a.cfg.search_timeout_ms) { why = 1; cancel(); return; }
        }
    });
    fn();
    done = true; { const char c = 1; (void)!::write(wake[1], &c, 1); }
    wd.join(); ::close(wake[0]); ::close(wake[1]);
    return why.load();
}

struct NpuGuard {
    App& a; bool held = false;
    explicit NpuGuard(App& app) : a(app) { bool e = false; held = a.searching.compare_exchange_strong(e, true); }
    ~NpuGuard() { if (held) { a.last_search_ms = steady_ms(); a.searching = false; } }
};

Response objects_gate(App& a, ObjectIndex*& oi, VisualMemoryReader*& rd) {
    std::string why;
    if (!a.cfg.configured) return jerr(503, "not_enabled", "visual memory is not configured");
    if (!a.cfg.objects_enabled) return jerr(503, "not_enabled", "object search is not enabled (visual_memory.objects.enabled)");
    rd = a.get_reader(&why);                                            // may stay null: display objects do not need the camera store
    oi = a.get_objects(&why); if (!oi) return jerr(503, "store_unavailable", why);
    return Response{200, "", "", ""};
}

Response handle_frame_crop(App& a, int64_t id, const Request& rq) {
    std::string why; VisualMemoryReader* rd = a.get_reader(&why);
    if (!rd) return jerr(503, "store_unavailable", why);
    int64_t x, y, w, h, mx = 240;
    auto q = [&](const char* k, int64_t& v) { return rq.query.count(k) && parse_i64(rq.query.at(k), v); };
    if (!q("x", x) || !q("y", y) || !q("w", w) || !q("h", h)) return jerr(400, "invalid_argument", "x, y, w, h required");
    if (rq.query.count("max") && (!parse_i64(rq.query.at("max"), mx) || mx < 32 || mx > 640)) return jerr(400, "invalid_argument", "max must be 32..640");
    ObjectIndex scratch({a.cfg.storage_root});              // crop generation needs no database
    std::vector<uint8_t> out; std::string err;
    const int rc = scratch.crop_jpeg(*rd, id, {static_cast<int>(std::max<int64_t>(-1, std::min<int64_t>(x, 100000))), static_cast<int>(std::max<int64_t>(-1, std::min<int64_t>(y, 100000))),
                                              static_cast<int>(std::min<int64_t>(w, 100000)), static_cast<int>(std::min<int64_t>(h, 100000))}, static_cast<int>(mx), 88, out, err);
    if (rc == 1) return jerr(404, "not_found", "no such frame");
    if (rc == 2) return jerr(410, "image_expired", "JPEG expired");
    if (rc == 3) return jerr(404, "image_missing", "JPEG file is missing or unreadable");
    if (rc == 4) return jerr(400, "invalid_roi", err);
    if (rc != 0) return jerr(500, "internal", "crop failed");
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=60";
    r.body.assign(reinterpret_cast<const char*>(out.data()), out.size());
    return r;
}


// What an object search actually covers: only the objects that were indexed (manually, or by the detector from the frames it
// processed). Never "every stored frame".
json object_scope_json(App& a, const ObjectIndexSummary& sm, const std::string& source = "camera") {
    const bool display = source == "display", both = source.empty();
    const char* what = both ? "camera and display" : display ? "display" : "camera";
    json sc = {{"source_type", both ? json("all") : json(source)}, {"indexed_objects", sm.regions}, {"manual_objects", sm.manual_regions}, {"auto_objects", sm.auto_regions},
               {"frames_processed", sm.frames_processed}, {"frames_with_objects", sm.frames_with_objects},
               {"auto_enabled", display ? a.cfg.auto_objects.enabled && a.cfg.auto_objects.display_enabled : a.cfg.auto_objects.enabled && a.cfg.auto_objects.camera_enabled},
               {"coverage", "indexed_subset"},
               {"oldest_processed_capture_utc_ms", sm.oldest_processed_capture_utc_ms}, {"newest_processed_capture_utc_ms", sm.newest_processed_capture_utc_ms}};
    std::ostringstream m;
    m << "Searches the " << sm.regions << " indexed " << what << " object" << (sm.regions == 1 ? "" : "s") << " (" << sm.manual_regions << " manually selected, "
      << sm.auto_regions << " found automatically in " << sm.frames_processed << " processed frame" << (sm.frames_processed == 1 ? "" : "s")
      << "). Stored frames that were not processed are not searched" << (display ? ": this covers indexed display objects only, not every frame ever displayed." : ".");
    sc["message"] = m.str();
    return sc;
}

// Age + quota limits for the object crop images (independent of the frame JPEG retention). Bounded work, cheap when nothing is due.
void object_crop_housekeeping(App& a, ObjectIndex& oi) {
    const int64_t cutoff = a.cfg.objects_crop_retention_days > 0 ? now_ms() - static_cast<int64_t>(a.cfg.objects_crop_retention_days) * 86400000LL : 0;
    oi.prune_crops(cutoff, a.cfg.objects_crop_max_bytes);
}
void object_housekeeping(App& a) {                                           // janitor: regions (age + count) and crops (age + bytes)
    std::string w; ObjectIndex* oi = a.get_objects(&w);
    if (!oi) return;
    const int64_t cutoff = a.cfg.objects_retention_days > 0 ? now_ms() - static_cast<int64_t>(a.cfg.objects_retention_days) * 86400000LL : 0;
    oi->prune(cutoff, a.cfg.objects_max_regions);
    object_crop_housekeeping(a, *oi);
}

// Detector used by the automatic indexer. "mock" (dev/tests): finds saturated colour blobs and names them by colour.
std::shared_ptr<ObjectDetector> make_detector(App& a, std::string& why) {
    if (a.detector_kind.rfind("mock", 0) == 0) return argus_objects::make_colour_blob_detector();
#ifdef ARGUS_OBJECT_DETECTOR
    argus_objects::YoloxDetector::Options o;
    const auto& A = a.cfg.auto_objects;
    o.model_path = A.detector_model.rfind('/', 0) == 0 || a.base_dir.empty() ? A.detector_model : a.base_dir + "/" + A.detector_model;
    o.npu_core = A.detector_npu_core;
    auto d = std::make_shared<argus_objects::YoloxDetector>(o);
    if (!d->init()) { why = "object detector failed to load: " + d->last_error(); return nullptr; }
    return d;
#else
    why = "this build has no object detector (ARGUS_OBJECT_DETECTOR)";
    return nullptr;
#endif
}

json indexer_json(App& a) {
    const auto& A = a.cfg.auto_objects;
    json j = {{"enabled", A.enabled}, {"running", a.indexer != nullptr}, {"live_scan", A.live_scan},
              {"classes", A.classes}, {"class_ids", A.class_ids}, {"min_confidence", A.min_confidence},
              {"max_objects_per_frame", A.max_objects_per_frame}, {"min_box_px", A.min_box_px}, {"frames_per_minute", A.frames_per_minute},
              {"queue_depth", A.queue_depth}, {"max_backfill_frames", A.max_backfill_frames},
              {"detector_kind", a.detector_kind}, {"detector_model", A.detector_model}, {"detector_npu_core", A.detector_npu_core}};
    if (a.indexer) {
        const ObjectIndexerStats s = a.indexer->stats();
        j["worker"] = {{"state", s.state}, {"last_error", s.last_error}, {"last_error_utc_ms", s.last_error_utc_ms},
                       {"frames_processed", s.frames_processed}, {"frames_with_objects", s.frames_with_objects}, {"objects_indexed", s.objects_indexed},
                       {"objects_duplicate", s.objects_duplicate}, {"frames_image_unavailable", s.frames_image_unavailable}, {"frames_failed", s.frames_failed},
                       {"skipped_stale", s.skipped_stale}, {"detector_errors", s.detector_errors}, {"provider_errors", s.provider_errors}, {"db_errors", s.db_errors},
                       {"queue_depth", s.queue_depth}, {"queue_capacity", s.queue_capacity}, {"dropped_queue_full", s.dropped_queue_full},
                       {"last_detect_ms", s.last_detect_ms}, {"avg_detect_ms", s.avg_detect_ms}, {"last_index_ms", s.last_index_ms}, {"avg_index_ms", s.avg_index_ms},
                       {"last_embed_ms", s.last_embed_ms}, {"avg_embed_ms", s.avg_embed_ms},
                       {"last_frame_total_ms", s.last_frame_total_ms}, {"cursor_utc_ms", s.cursor_utc_ms},
                       {"detector", s.detector}, {"detector_version", s.detector_version}};
        j["backfill"] = {{"state", s.backfill_state}, {"source", s.backfill_source}, {"total", s.backfill_total}, {"done", s.backfill_done}, {"indexed", s.backfill_indexed},
                         {"failed", s.backfill_failed}, {"started_utc_ms", s.backfill_started_utc_ms}, {"finished_utc_ms", s.backfill_finished_utc_ms}};
        json srcs = json::array();                                  // one entry per frame source served by the worker
        for (const auto& x : s.sources)
            srcs.push_back({{"type", x.type}, {"live_scan", x.live_scan}, {"frames_per_minute", x.frames_per_minute}, {"queue_depth", x.queue_depth}, {"queue_capacity", x.queue_capacity},
                            {"frames_processed", x.frames_processed}, {"frames_with_objects", x.frames_with_objects}, {"objects_indexed", x.objects_indexed},
                            {"frames_image_unavailable", x.frames_image_unavailable}, {"frames_failed", x.frames_failed}, {"skipped_stale", x.skipped_stale},
                            {"dropped_queue_full", x.dropped_queue_full}, {"cursor_utc_ms", x.cursor_utc_ms}, {"store_state", x.store_state},
                            {"avg_detect_ms", x.avg_detect_ms}, {"avg_embed_ms", x.avg_embed_ms}, {"avg_index_ms", x.avg_index_ms}, {"avg_frame_total_ms", x.avg_frame_total_ms}});
        j["sources"] = srcs;
    }
    j["source_config"] = {{"camera", {{"enabled", A.camera_enabled}, {"live_scan", A.live_scan}, {"frames_per_minute", A.frames_per_minute}, {"queue_depth", A.queue_depth}}},
                          {"display", {{"enabled", A.display_enabled}, {"live_scan", A.display_live_scan}, {"frames_per_minute", A.display_frames_per_minute},
                                       {"queue_depth", A.display_queue_depth}, {"available", a.disp_src != nullptr}}}};
    return j;
}

Response handle_auto_status(App& a, const Request& rq) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    std::string src = "camera";
    if (rq.query.count("source") && !(rq.query.at("source") == "camera" || rq.query.at("source") == "display")) return jerr(400, "invalid_argument", "source must be camera or display");
    if (rq.query.count("source")) src = rq.query.at("source");
    json j = indexer_json(a);
    j["source_type"] = src;
    const ObjectIndexSummary sm = oi->summary(src);
    j["progress"] = {{"frames_processed", sm.frames_processed}, {"frames_with_objects", sm.frames_with_objects}, {"frames_failed", sm.frames_failed},
                     {"oldest_processed_capture_utc_ms", sm.oldest_processed_capture_utc_ms}, {"newest_processed_capture_utc_ms", sm.newest_processed_capture_utc_ms},
                     {"last_processed_utc_ms", sm.last_processed_utc_ms}};
    j["objects"] = {{"total", sm.regions}, {"manual", sm.manual_regions}, {"auto", sm.auto_regions}, {"crops_retained", sm.crops_retained},
                    {"crops_expired", sm.crops_expired}, {"crop_bytes", sm.crop_bytes}};
    json bc = json::array(); for (const auto& [n, c] : sm.by_class) bc.push_back({{"class_name", n}, {"count", c}});
    j["by_class"] = bc;
    uint64_t stored = 0, with_image = 0;
    if (src == "display") { if (a.disp_src) a.disp_src->counts(stored, with_image); j["frames"] = {{"stored", stored}, {"with_retained_jpeg", with_image}, {"available", a.disp_src != nullptr}, {"note", "Weston/VOP2 frames kept by Proof of Play (newest 5000 counted)"}}; }
    else { if (rd) { const StoreSummary ss = rd->summary(); stored = ss.frames; with_image = ss.frames_with_image; } j["frames"] = {{"stored", stored}, {"with_retained_jpeg", with_image}, {"available", rd != nullptr}}; }
    j["enabled"] = src == "display" ? (a.cfg.auto_objects.enabled && a.cfg.auto_objects.display_enabled) : (a.cfg.auto_objects.enabled && a.cfg.auto_objects.camera_enabled);
    j["running"] = a.indexer != nullptr && a.indexer->has_source(src);
    j["scope"] = object_scope_json(a, sm, src);
    Response r = jok(j); r.cache = "no-store"; return r;
}

Response handle_auto_backfill(App& a, const Request& rq) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    if (!a.indexer) return jerr(503, "not_enabled", "automatic object indexing is not enabled (visual_memory.objects.auto.enabled)");
    json j; std::string why;
    if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    BackfillRequest r; int64_t v;
    if (j.contains("source")) {
        if (!j["source"].is_string() || !(j["source"].get<std::string>() == "camera" || j["source"].get<std::string>() == "display")) return jerr(400, "invalid_argument", "source must be camera or display");
        r.source = j["source"].get<std::string>();
    }
    if (!a.indexer->has_source(r.source)) return jerr(503, "not_enabled", r.source == "display" ? "automatic indexing of display frames is not enabled (visual_memory.objects.auto.display.enabled, and Proof of Play must be on)" : "automatic indexing of camera frames is not enabled");
    if (r.source == "display") { r.kind = display_kind_ok(j.contains("kind") && j["kind"].is_string() ? j["kind"].get<std::string>() : std::string("history")); if (r.kind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint"); }
    r.limit = a.cfg.auto_objects.max_backfill_frames;
    if (get_int(j, "limit", v)) { if (v < 1 || v > a.cfg.auto_objects.max_backfill_frames) return jerr(400, "invalid_argument", "limit must be 1.." + std::to_string(a.cfg.auto_objects.max_backfill_frames)); r.limit = static_cast<int>(v); }
    else r.limit = std::min(r.limit, 50);
    if (get_int(j, "start", v)) r.start_utc_ms = v;
    if (get_int(j, "end", v)) r.end_utc_ms = v;
    r.retry_failed = j.value("retry_failed", false);
    r.newest_first = j.value("newest_first", true);
    if (j.contains("frame_ids")) {
        if (!j["frame_ids"].is_array() || j["frame_ids"].size() > static_cast<size_t>(a.cfg.auto_objects.max_backfill_frames)) return jerr(400, "invalid_argument", "frame_ids must be an array of at most " + std::to_string(a.cfg.auto_objects.max_backfill_frames) + " ids");
        for (const auto& x : j["frame_ids"]) { if (!x.is_number_integer() || x.get<int64_t>() < 1) return jerr(400, "invalid_argument", "bad frame id"); r.frame_ids.push_back(x.get<int64_t>()); }
    }
    std::string err;
    if (!a.indexer->request_backfill(r, err)) return jerr(409, "busy", err);
    Response out = jok({{"status", "queued"}, {"source", r.source}, {"limit", r.limit}, {"explicit_frames", r.frame_ids.size()}, {"retry_failed", r.retry_failed},
                        {"note", "bounded backfill; poll /api/vm/objects/auto/status"}});
    out.status = 202; out.cache = "no-store"; return out;
}


// ---------------------------------------------------------------- BrightSign display frames as object sources (Weston/VOP2 frames of Proof of Play)
json display_frame_json(const ObjSrcFrame& f) {
    const std::string base = "/api/vm/display-frames/" + f.kind + "/" + std::to_string(f.id);
    return {{"source_type", "display"}, {"kind", f.kind}, {"id", f.id}, {"session_id", f.session_id}, {"session_link", f.session_id.empty() ? json(nullptr) : json("#pop?session=" + f.session_id)},
            {"capture_utc_ms", f.capture_utc_ms}, {"playback_offset_ms", f.playback_offset_ms < 0 ? json(nullptr) : json(f.playback_offset_ms)},
            {"time_uncertainty_ms", f.time_uncertainty_ms < 0 ? json(nullptr) : json(f.time_uncertainty_ms)},
            {"expected_media_id", f.expected_media_id}, {"reported_media_id", f.reported_media_id.empty() ? json(nullptr) : json(f.reported_media_id)},
            {"width", f.width}, {"height", f.height}, {"image_available", f.image_available}, {"sha256", f.sha256}, {"capture_method", f.capture_method}, {"provenance", f.provenance},
            {"image_url", f.image_available ? json(base + "/image") : json(nullptr)}};
}

Response display_gate(App& a, DisplayObjectSource*& d) {
    d = a.disp_src.get();
    if (!d) return jerr(503, "not_enabled", "Proof of Play is not enabled: there are no display frames");
    std::string e; if (!d->ensure_open(e)) return jerr(503, "store_unavailable", e);
    return Response{200, "", "", ""};
}

// GET /api/vm/display-frames?session_id=&limit=&offset=  -> stored Weston/VOP2 frames, newest first (for choosing an object on a display frame)
Response handle_display_frames(App& a, const Request& rq) {
    DisplayObjectSource* d = nullptr; Response g = display_gate(a, d); if (!d) return g;
    int64_t lim = 48, off = 0;
    if (rq.query.count("limit") && (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 200)) return jerr(400, "invalid_argument", "limit must be 1..200");
    if (rq.query.count("offset") && (!parse_i64(rq.query.at("offset"), off) || off < 0)) return jerr(400, "invalid_argument", "offset must be >= 0");
    const std::string sid = rq.query.count("session_id") ? rq.query.at("session_id").substr(0, 64) : std::string();
    std::vector<ObjSrcFrame> all = d->list_range(0, 0, 5000, true), keep;
    for (const auto& f : all) if (sid.empty() || f.session_id == sid) keep.push_back(f);
    json arr = json::array();
    for (size_t i = static_cast<size_t>(off); i < keep.size() && static_cast<int64_t>(arr.size()) < lim; ++i) arr.push_back(display_frame_json(keep[i]));
    Response r = jok({{"label", "Weston/VOP2 display frames kept by Proof of Play (composed output of the BrightSign presentation, not the audience camera)"},
                      {"total", keep.size()}, {"limit", lim}, {"offset", off}, {"frames", arr}});
    r.cache = "no-store"; return r;
}

Response handle_display_frame_image(App& a, const std::string& kind, int64_t id, const Request& rq, bool crop) {
    DisplayObjectSource* d = nullptr; Response g = display_gate(a, d); if (!d) return g;
    if (display_kind_ok(kind).empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint");
    std::vector<uint8_t> out; std::string err; int rc = 0;
    if (!crop) rc = d->read_jpeg(kind, id, out, err);
    else {
        int64_t x, y, w, h, mx = 240;
        auto q = [&](const char* k, int64_t& v) { return rq.query.count(k) && parse_i64(rq.query.at(k), v); };
        if (!q("x", x) || !q("y", y) || !q("w", w) || !q("h", h)) return jerr(400, "invalid_argument", "x, y, w, h required");
        if (rq.query.count("max") && (!parse_i64(rq.query.at("max"), mx) || mx < 32 || mx > 640)) return jerr(400, "invalid_argument", "max must be 32..640");
        ObjectIndex scratch({a.cfg.storage_root});                       // crop generation needs no database
        rc = scratch.crop_jpeg(*d, kind, id, {static_cast<int>(std::max<int64_t>(-1, std::min<int64_t>(x, 100000))), static_cast<int>(std::max<int64_t>(-1, std::min<int64_t>(y, 100000))),
                                              static_cast<int>(std::min<int64_t>(w, 100000)), static_cast<int>(std::min<int64_t>(h, 100000))}, static_cast<int>(mx), 88, out, err);
        if (rc == 4) return jerr(400, "invalid_roi", err);
    }
    if (rc == 1) return jerr(404, "not_found", "no such display frame");
    if (rc == 2) return jerr(410, "image_expired", "the display frame JPEG was removed by retention; its metadata is kept");
    if (rc == 3) return jerr(404, "image_missing", "the display frame JPEG is missing or unreadable");
    if (rc != 0) return jerr(500, "internal", "image failed");
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=300";
    r.body.assign(reinterpret_cast<const char*>(out.data()), out.size());
    return r;
}

Response handle_objects_list(App& a, const Request& rq) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    ObjectFilter f; int64_t v, lim = 24, off = 0;
    if (rq.query.count("start") && parse_i64(rq.query.at("start"), v)) f.start_utc_ms = v;
    if (rq.query.count("end") && parse_i64(rq.query.at("end"), v)) f.end_utc_ms = v;
    if (rq.query.count("source")) f.source_id = rq.query.at("source");
    if (rq.query.count("label")) f.label = rq.query.at("label");
    f.source_type = "camera";                                                // never mixes the sources by default
    if (rq.query.count("source_type") && !parse_scope(rq.query.at("source_type"), f.source_type)) return jerr(400, "invalid_argument", "source_type must be camera, display or all");
    if (rq.query.count("session_id")) f.pop_session_id = rq.query.at("session_id").substr(0, 64);
    if (rq.query.count("kind")) f.source_kind = rq.query.at("kind").substr(0, 16);
    if (rq.query.count("origin")) { f.index_origin = rq.query.at("origin"); if (f.index_origin != "manual" && f.index_origin != "auto") return jerr(400, "invalid_argument", "origin must be manual or auto"); }
    if (rq.query.count("class")) f.class_name = rq.query.at("class").substr(0, 64);
    if (rq.query.count("frame_id") && parse_i64(rq.query.at("frame_id"), v) && v > 0) f.frame_id = v;
    if (rq.query.count("limit")) { if (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 100) return jerr(400, "invalid_argument", "limit must be 1..100"); }
    if (rq.query.count("offset")) { if (!parse_i64(rq.query.at("offset"), off) || off < 0) return jerr(400, "invalid_argument", "offset must be >= 0"); }
    uint64_t total = 0;
    const auto rows = oi->list_regions(f, static_cast<int>(lim), static_cast<int>(off), true, &total);
    json arr = json::array(); for (auto& r : rows) arr.push_back(region_json(r));
    return jok({{"label", kObjLabel}, {"total", total}, {"limit", lim}, {"offset", off}, {"objects", arr}});
}

Response handle_object_detail(App& a, int64_t id) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    ObjectRegion r; if (!oi->get_region(id, r)) return jerr(404, "not_found", "no such object region");
    json j = region_json(r);
    ReqSrcs S(a, rd);
    if (ObjectFrameSource* fs = S.get(r.source_type)) {
        std::string oe; ObjSrcFrame sf;
        if (fs->ensure_open(oe) && fs->get(r.source_kind, r.frame_id, sf)) { j["image_available"] = sf.image_available; j["image_exists"] = sf.image_exists; }
    }
    return jok(j);
}

Response handle_object_image(App& a, int64_t id, const Request& rq) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    int64_t mx = 240;
    if (rq.query.count("max") && (!parse_i64(rq.query.at("max"), mx) || mx < 32 || mx > 640)) return jerr(400, "invalid_argument", "max must be 32..640");
    std::vector<uint8_t> out; std::string err;
    ObjectRegion reg; if (!oi->get_region(id, reg)) return jerr(404, "not_found", "no such object region");
    // 1. the object's OWN crop image (independent of the full-frame retention)
    int src = rq.query.count("source") && rq.query.at("source") == "frame" ? 1 : 0;
    std::string crop_err; int crc = 99;
    if (!src) { crc = oi->stored_crop_jpeg(id, out, crop_err); if (crc == 0) { Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=300"; r.body.assign(reinterpret_cast<const char*>(out.data()), out.size()); return r; } }
    // 2. otherwise regenerate it from the full frame while that is still retained
    ReqSrcs S(a, rd);
    const int rc = oi->region_crop_jpeg(S.all(), id, static_cast<int>(mx), 88, out, err);
    if (rc == 1 || rc == 2 || rc == 3) {                    // 1: the parent frame record itself has been removed by retention
        const std::string why = reg.crop_state == "expired" ? "the object crop image and the source frame JPEG have both expired"
                              : reg.crop_state == "retained" ? "the object crop image is missing and the source frame JPEG has expired"
                              : "no crop image was stored for this object and the source frame JPEG has expired";
        Response r = jerr(rc == 3 ? 404 : 410, rc == 3 ? "image_missing" : "image_expired",
                          (rc == 1 ? std::string("the source frame record no longer exists; ") + why : why) + "; the embedding, bounding box and timestamp are retained");
        return r;
    }
    if (rc != 0) return jerr(500, "internal", "crop failed");
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=300";
    r.body.assign(reinterpret_cast<const char*>(out.data()), out.size());
    return r;
}

Response handle_object_index(App& a, const Request& rq, int fd) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    if (!a.cfg.embedding) return jerr(503, "not_enabled", "embeddings are not enabled in the active configuration");
    json j; std::string why;
    if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    int64_t frame_id = 0; Roi roi;
    if (!get_int(j, "frame_id", frame_id) || frame_id < 1) return jerr(400, "invalid_argument", "frame_id required");
    if (!get_roi(j, roi, why)) return jerr(400, "invalid_argument", why);
    std::string label = j.contains("label") && j["label"].is_string() ? j["label"].get<std::string>() : std::string();
    std::string stype = j.contains("source_type") && j["source_type"].is_string() ? j["source_type"].get<std::string>() : std::string("camera");
    if (stype != "camera" && stype != "display") return jerr(400, "invalid_argument", "source_type must be camera or display");
    std::string kind = stype == "display" ? display_kind_ok(j.contains("kind") && j["kind"].is_string() ? j["kind"].get<std::string>() : std::string("history")) : std::string();
    if (stype == "display" && kind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint for a display frame");
    ReqSrcs S(a, rd); ObjectFrameSource* fsrc = S.get(stype);
    if (!fsrc) return jerr(503, "store_unavailable", stype == "display" ? "Proof of Play is not enabled: there are no display frames" : "the camera frame store is not available");
    NpuGuard ng(a);
    if (!ng.held) return jerr(429, "busy", "another search or indexing operation is running");
    auto prov = a.get_provider(why); if (!prov) return jerr(503, "provider_failed", why);
    ObjectIndexResult res;
    run_watched(a, fd, [] {}, [&] { res = oi->index_region(*fsrc, *prov, kind, frame_id, roi, label); });
    using C = ObjectIndexResult::Code;
    int http = 200; std::string code = "ok";
    switch (res.code) {
        case C::Indexed: http = 201; code = "indexed"; break;
        case C::Duplicate: code = "duplicate"; break;
        case C::FrameNotFound: http = 404; code = "not_found"; break;
        case C::ImageUnavailable: http = 410; code = "image_unavailable"; break;
        case C::InvalidRoi: http = 400; code = "invalid_roi"; break;
        case C::InvalidArgument: http = 400; code = "invalid_argument"; break;
        case C::DecodeFailed: http = 500; code = "decode_failed"; break;
        case C::ProviderFailed: http = 503; code = "provider_failed"; break;
        case C::InvalidVector: http = 500; code = "invalid_vector"; break;
        default: http = 500; code = "database_error"; break;
    }
    if (http >= 400) { Response r = jerr(http, code, res.message); return r; }
    ObjectRegion reg; oi->get_region(res.region_id, reg);
    // independent retention for the object index (bounded work: only when a region was added)
    uint64_t pruned = 0;
    if (res.code == C::Indexed) {
        const int64_t cutoff = a.cfg.objects_retention_days > 0 ? now_ms() - static_cast<int64_t>(a.cfg.objects_retention_days) * 86400000LL : 0;
        pruned = oi->prune(cutoff, a.cfg.objects_max_regions);
        object_crop_housekeeping(a, *oi);
    }
    json out = {{"label", kObjLabel}, {"status", code}, {"region", region_json(reg)}, {"elapsed_ms", res.elapsed_ms}, {"pruned", pruned},
                {"model", model_json(prov->spec())}};
    Response r = jok(out); r.status = http; return r;
}

Response handle_object_search(App& a, const Request& rq, int fd) {
    ObjectIndex* oi = nullptr; VisualMemoryReader* rd = nullptr;
    Response g = objects_gate(a, oi, rd); if (!oi) return g;
    if (!a.cfg.embedding) return jerr(503, "not_enabled", "embeddings are not enabled in the active configuration");
    json j; std::string why;
    if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    ObjectSearchOptions o; int64_t v;
    o.top_k = 5;
    if (get_int(j, "top_k", v)) { if (v < 1 || v > 50) return jerr(400, "invalid_argument", "top_k must be 1..50"); o.top_k = static_cast<int>(v); }
    if (get_int(j, "start", v)) o.start_utc_ms = v;
    if (get_int(j, "end", v)) o.end_utc_ms = v;
    if (j.contains("source") && j["source"].is_string()) o.source_id = j["source"].get<std::string>();
    if (j.contains("label") && j["label"].is_string()) o.label = j["label"].get<std::string>();
    if (j.contains("origin") && j["origin"].is_string()) {
        o.index_origin = j["origin"].get<std::string>();
        if (!o.index_origin.empty() && o.index_origin != "manual" && o.index_origin != "auto") return jerr(400, "invalid_argument", "origin must be manual or auto");
    }
    if (j.contains("class") && j["class"].is_string()) o.class_name = j["class"].get<std::string>().substr(0, 64);
    if (j.contains("min_similarity") && j["min_similarity"].is_number()) {
        const double m = j["min_similarity"].get<double>();
        if (!std::isfinite(m) || m < -1 || m > 1) return jerr(400, "invalid_argument", "min_similarity must be in [-1,1]");
        o.has_min_similarity = true; o.min_similarity = static_cast<float>(m);
    }
    o.require_image = j.value("require_image", false);
    int64_t frame_id = 0, region_id = 0; Roi roi; const bool by_region = get_int(j, "region_id", region_id);
    // The query: a stored region, or a box on a stored frame of `frame_source_type` (default camera; display frames also need `kind`).
    std::string qtype = j.contains("frame_source_type") && j["frame_source_type"].is_string() ? j["frame_source_type"].get<std::string>() : std::string("camera");
    if (qtype != "camera" && qtype != "display") return jerr(400, "invalid_argument", "frame_source_type must be camera or display");
    std::string qkind = qtype == "display" ? display_kind_ok(j.contains("kind") && j["kind"].is_string() ? j["kind"].get<std::string>() : std::string("history")) : std::string();
    if (qtype == "display" && qkind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint for a display frame");
    std::string scope;                                           // which objects are searched: never mixed unless "all" is asked for explicitly
    if (j.contains("source_type") && j["source_type"].is_string()) { if (!parse_scope(j["source_type"].get<std::string>(), scope)) return jerr(400, "invalid_argument", "source_type must be camera, display or all"); }
    else if (by_region) {                                        // default: the source of the query region
        ObjectRegion qr; if (!oi->get_region(region_id, qr)) return jerr(400, "invalid_argument", "unknown region"); scope = qr.source_type;
    } else scope = qtype;
    o.source_type = scope;
    if (by_region) { if (region_id < 1) return jerr(400, "invalid_argument", "region_id must be >= 1"); }
    else {
        if (!get_int(j, "frame_id", frame_id) || frame_id < 1) return jerr(400, "invalid_argument", "region_id, or frame_id with x,y,w,h, required");
        if (!get_roi(j, roi, why)) return jerr(400, "invalid_argument", why);
    }
    ReqSrcs S(a, rd);
    ObjectFrameSource* qsrc = by_region ? nullptr : S.get(qtype);
    if (!by_region && !qsrc) return jerr(503, "store_unavailable", qtype == "display" ? "Proof of Play is not enabled: there are no display frames" : "the camera frame store is not available");
    NpuGuard ng(a);
    if (!ng.held) return jerr(429, "busy", "another search or indexing operation is running");
    const int64_t t_start = steady_ms();
    std::shared_ptr<EmbeddingProvider> prov;
    if (!by_region) { prov = a.get_provider(why); if (!prov) return jerr(503, "provider_failed", why); }
    ObjectSearchResult res;
    const int cancelled = run_watched(a, fd, [oi] { oi->cancel(); }, [&] {
        res = by_region ? oi->search_by_region(S.all(), region_id, o) : oi->search_by_roi(*qsrc, S.all(), *prov, qkind, frame_id, roi, o);
    });
    std::string code = code_name(res.status.code); int http = 200;
    if (res.status.code == SearchStatus::Code::Cancelled) { code = cancelled == 1 ? "timeout" : "cancelled"; http = cancelled == 1 ? 504 : 200; }
    else if (res.status.code == SearchStatus::Code::NotEnabled || res.status.code == SearchStatus::Code::ProviderFailed) http = 503;
    else if (res.status.code == SearchStatus::Code::InvalidArgument || res.status.code == SearchStatus::Code::DimensionMismatch ||
             res.status.code == SearchStatus::Code::InvalidVector || res.status.code == SearchStatus::Code::ModelMismatch) http = 400;
    else if (res.status.code == SearchStatus::Code::DatabaseError) http = 500;
    json hits = json::array(); int rank = 0; for (auto& h : res.hits) hits.push_back(hit_json(h, ++rank));
    const ObjectIndexSummary sm = oi->summary(scope);
    json out = {{"label", kObjLabel},
                {"query", by_region ? json{{"type", "region"}, {"region_id", region_id}}
                                    : json{{"type", "roi"}, {"frame_source_type", qtype}, {"kind", qkind}, {"frame_id", frame_id}, {"bbox", {{"x", roi.x}, {"y", roi.y}, {"w", roi.w}, {"h", roi.h}}}}},
                {"index_regions", sm.regions},
                {"scope", object_scope_json(a, sm, scope)},
                {"status", {{"code", code}, {"message", res.status.message}, {"elapsed_ms", res.status.elapsed_ms}, {"candidates_scanned", res.index_size},
                            {"total_ms", static_cast<double>(steady_ms() - t_start)}}},
                {"results", hits}};
    if (res.status.code == SearchStatus::Code::Ok && sm.regions == 0) out["status"]["empty_index"] = true;
    Response r = jok(out); r.status = http; return r;
}

// ---------------------------------------------------------------- D5 Proof of Play (/api/pop/*)
std::vector<std::string> split_path(const std::string& s) {
    std::vector<std::string> v; std::string cur;
    for (char c : s) { if (c == '/') { if (!cur.empty()) v.push_back(cur); cur.clear(); } else cur += c; }
    if (!cur.empty()) v.push_back(cur);
    return v;
}
bool safe_id(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    return s != "." && s != "..";
}
Response jpeg_response(const std::vector<uint8_t>& b) {
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=300";
    r.body.assign(reinterpret_cast<const char*>(b.data()), b.size());
    return r;
}
json media_to_json(const MediaAsset& m) {
    return {{"media_id", m.media_id}, {"display_name", m.display_name}, {"kind", m.kind}, {"uri", m.uri}, {"sha256", m.sha256}, {"codec", m.codec},
            {"duration_s", m.duration_s}, {"slot_s", m.slot_s}, {"width", m.width}, {"height", m.height}, {"fps", m.fps},
            {"created_utc_ms", m.created_utc_ms}, {"updated_utc_ms", m.updated_utc_ms}, {"reference_frames", m.reference_frames}};
}

Response route_pop(App& a, const Request& rq) {
    const bool get = rq.method == "GET" || rq.method == "HEAD", post = rq.method == "POST";
    const std::vector<std::string> seg = split_path(rq.path.substr(8));                 // after "/api/pop"
    if (seg.empty()) return jerr(404, "not_found", "unknown route");
    if (seg[0] == "status") {
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        if (!a.pop || !a.cfg.pop.enabled) return jok({{"enabled", false}, {"message", "Proof of Play is not enabled (visual_memory.pop.enabled)"}});
        return jok(a.pop->status());
    }
    if (!a.pop || !a.cfg.pop.enabled) return jerr(503, "not_enabled", "Proof of Play is not enabled (visual_memory.pop.enabled)");
    argus_pop::PopService& ps = *a.pop;
    if (seg[0] == "system") return get ? jok(ps.system_json()) : jerr(405, "method_not_allowed", "GET only");
    PopStore& st = ps.store();

    if (seg[0] == "media") {
        if (seg.size() == 1) {
            if (get) {
                json arr = json::array();
                for (const auto& m : st.list_media()) {
                    json mj = media_to_json(m);
                    MediaAsset dm;
                    mj["display_reference_frames"] = st.get_media(m.media_id + visualmemory::kDisplayProfileSuffix(), dm) ? dm.reference_frames : 0;
                    arr.push_back(mj);
                }
                return jok({{"media", arr}});
            }
            if (!post) return jerr(405, "method_not_allowed", "GET or POST only");
            json b = json::parse(rq.body, nullptr, false);
            if (!b.is_object()) return jerr(400, "invalid_argument", "expected a JSON object");
            MediaAsset m; m.media_id = b.value("media_id", std::string()); m.display_name = b.value("display_name", std::string());
            m.kind = b.value("kind", std::string("file")); m.uri = b.value("uri", std::string()); m.sha256 = b.value("sha256", std::string());
            m.codec = b.value("codec", std::string()); m.duration_s = b.value("duration_s", 0.0); m.slot_s = b.value("slot_s", 30.0);
            m.width = b.value("width", 0); m.height = b.value("height", 0); m.fps = b.value("fps", 0.0);
            std::string err;
            if (!st.register_media(m, err)) return jerr(400, "invalid_argument", err);
            MediaAsset out; st.get_media(m.media_id, out);
            Response r = jok(media_to_json(out)); r.status = 201; return r;
        }
        if (!safe_id(seg[1])) return jerr(400, "invalid_argument", "bad media id");
        if (seg.size() == 2) {
            if (!get) return jerr(405, "method_not_allowed", "GET only");
            MediaAsset m; if (!st.get_media(seg[1], m)) return jerr(404, "not_found", "unknown media");
            return jok(media_to_json(m));
        }
        if (seg[2] == "references") {
            if (seg.size() == 3) {
                if (!get) return jerr(405, "method_not_allowed", "GET only");
                json arr = json::array();
                for (const auto& r : st.list_references(seg[1]))
                    arr.push_back({{"ref_id", r.ref_id}, {"offset_ms", r.offset_ms}, {"width", r.width}, {"height", r.height},
                                   {"image_url", "/api/pop/media/" + seg[1] + "/references/" + std::to_string(r.ref_id) + "/image"}});
                return jok({{"media_id", seg[1]}, {"references", arr}});
            }
            if (seg.size() == 4 && seg[3] == "build") {
                if (!post) return jerr(405, "method_not_allowed", "POST only");
                json out; int http = 400; std::string err;
                if (!ps.build_references(seg[1], out, http, err, rq.query.count("replace") && rq.query.at("replace") == "1",
                                         rq.query.count("profile") ? rq.query.at("profile") : std::string("screenshot"))) return jerr(http, http == 404 ? "not_found" : http == 503 ? "provider_unavailable" : "invalid_argument", err);
                return jok(out);
            }
            if (seg.size() == 5 && seg[4] == "image") {
                int64_t id; if (!get || !parse_i64(seg[3], id)) return jerr(400, "invalid_argument", "bad reference id");
                std::vector<uint8_t> b; if (!st.reference_jpeg(id, b)) return jerr(404, "not_found", "no such reference image");
                return jpeg_response(b);
            }
        }
        return jerr(404, "not_found", "unknown route");
    }

    if (seg[0] == "history") {                                                          // Phase 2 display history (read-only)
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        if (seg.size() == 2 && seg[1] == "status") { Response r = jok(ps.history_status()); r.cache = "no-store"; return r; }
        if (seg.size() == 2 && seg[1] == "frames") {
            int64_t lim = 100, off = 0;
            if (rq.query.count("limit") && (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 1000)) return jerr(400, "invalid_argument", "limit must be 1..1000");
            if (rq.query.count("offset") && (!parse_i64(rq.query.at("offset"), off) || off < 0)) return jerr(400, "invalid_argument", "bad offset");
            const std::string sid = rq.query.count("session_id") ? rq.query.at("session_id") : std::string();
            if (sid.size() > 64) return jerr(400, "invalid_argument", "bad session_id");
            Response r = jok(ps.history_frames(sid, static_cast<int>(lim), static_cast<int>(off))); r.cache = "no-store"; return r;
        }
        if (seg.size() == 3 && seg[2] == "image") {
            int64_t id; if (!parse_i64(seg[1], id)) return jerr(400, "invalid_argument", "bad frame id");
            HistoryFrame hf; if (!st.get_history(id, hf)) return jerr(404, "not_found", "no such display-history frame");
            std::vector<uint8_t> b;
            if (!st.history_jpeg(id, b)) return jerr(410, "image_expired", "the JPEG of this frame is no longer retained (its vector and metadata are)");
            return jpeg_response(b);
        }
        return jerr(404, "not_found", "unknown route");
    }
    if (seg[0] == "search" && seg.size() == 2 && seg[1] == "display") {                // Visual Search, source "BrightSign Display"
        if (get) {                                                                       // historical coverage of the searchable evidence
            const std::string m = rq.query.count("method") ? rq.query.at("method") : std::string("resilience_grpc");
            if (m != "any" && m != "resilience_grpc" && m != "brightscript_screenshot") return jerr(400, "invalid_argument", "bad method");
            const EvidenceCoverage c = st.evidence_coverage(nullptr, m == "any" ? std::string() : m);
            return jok({{"capture_method", m}, {"evidence_rows", c.rows_total}, {"searchable_rows", c.rows_searchable}, {"images_retained", c.images_retained},
                        {"sessions", c.sessions}, {"oldest_utc_ms", c.oldest_utc_ms ? json(c.oldest_utc_ms) : json(nullptr)},
                        {"newest_utc_ms", c.newest_utc_ms ? json(c.newest_utc_ms) : json(nullptr)}, {"schema_v2", st.schema_v2()},
                        {"checkpoint_rows", c.checkpoint_rows}, {"history_rows", c.history_rows}, {"history_recording", ps.history_enabled()},
                        {"min_similarity_default", ps.cfg().thresholds.match_sim}});
        }
        if (!post) return jerr(405, "method_not_allowed", "GET or POST only");
        json out; int http = 400; std::string err;
        std::map<std::string, std::string> q(rq.query.begin(), rq.query.end());
        std::vector<uint8_t> jpeg(rq.body.begin(), rq.body.end());
        if (!ps.search_display(jpeg, q, out, http, err))
            return jerr(http, http == 429 ? "busy" : http == 503 ? "provider_unavailable" : http == 504 ? "timeout" : "invalid_argument", err);
        return jok(out);
    }
    if (seg[0] == "sessions") {
        if (seg.size() == 1) {
            if (post) {
                json b = json::parse(rq.body, nullptr, false);
                json out; int http = 400; std::string err;
                if (!ps.schedule(b, out, http, err)) return jerr(http, http == 404 ? "not_found" : http == 403 ? "forbidden" : http == 409 ? "conflict" : http == 503 ? "unavailable" : "invalid_argument", err);
                Response r = jok(out); r.status = 201; return r;
            }
            if (!get) return jerr(405, "method_not_allowed", "GET or POST only");
            SessionFilter f; f.expected_media_id = rq.query.count("media_id") ? rq.query.at("media_id") : "";
            f.status = rq.query.count("status") ? rq.query.at("status") : "";
            int64_t v;
            if (rq.query.count("start_utc_ms") && parse_i64(rq.query.at("start_utc_ms"), v)) f.start_utc_ms = v;
            if (rq.query.count("end_utc_ms") && parse_i64(rq.query.at("end_utc_ms"), v)) f.end_utc_ms = v;
            if (!f.status.empty()) { PopStatus tmp; if (!parse_pop_status(f.status, tmp)) return jerr(400, "invalid_argument", "unknown status"); }
            int64_t lim = 50, off = 0;
            if (rq.query.count("limit") && (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 500)) return jerr(400, "invalid_argument", "limit must be 1..500");
            if (rq.query.count("offset") && (!parse_i64(rq.query.at("offset"), off) || off < 0)) return jerr(400, "invalid_argument", "bad offset");
            uint64_t total = 0; json arr = json::array();
            for (const auto& s : st.list_sessions(f, static_cast<int>(lim), static_cast<int>(off), &total)) arr.push_back(ps.session_json(s));
            return jok({{"total", total}, {"limit", lim}, {"offset", off}, {"now_utc_ms", static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())}, {"sessions", arr}});
        }
        if (seg[1] == "export.csv") {
            if (!get) return jerr(405, "method_not_allowed", "GET only");
            SessionFilter f; f.expected_media_id = rq.query.count("media_id") ? rq.query.at("media_id") : ""; f.status = rq.query.count("status") ? rq.query.at("status") : "";
            Response r; r.ctype = "text/csv; charset=utf-8"; r.body = ps.export_csv(f); return r;
        }
        if (!safe_id(seg[1])) return jerr(400, "invalid_argument", "bad session id");
        if (seg.size() == 2 || (seg.size() == 3 && seg[2] == "export")) {
            if (!get) return jerr(405, "method_not_allowed", "GET only");
            bool found = false; json d = ps.session_detail(seg[1], &found);
            if (!found) return jerr(404, "not_found", "unknown session");
            Response r = jok(d);
            if (seg.size() == 3) r.cache = "no-store";
            return r;
        }
        if (seg.size() == 3 && seg[2] == "verify") {
            if (!post) return jerr(405, "method_not_allowed", "POST only");
            json out; int http = 400; std::string err;
            if (!ps.verify(seg[1], out, http, err)) return jerr(http, http == 404 ? "not_found" : "internal", err);
            return jok(out);
        }
        if (seg.size() == 5 && seg[2] == "evidence" && seg[4] == "image") {
            int64_t id; if (!get || !parse_i64(seg[3], id)) return jerr(400, "invalid_argument", "bad evidence id");
            std::vector<uint8_t> b;
            bool owns = false;
            for (const auto& e : st.list_evidence(seg[1])) if (e.evidence_id == id) owns = true;
            if (!owns) return jerr(404, "not_found", "no such evidence in this session");
            if (!st.evidence_jpeg(id, b)) return jerr(410, "image_expired", "screenshot is no longer retained");
            return jpeg_response(b);
        }
    }
    return jerr(404, "not_found", "unknown route");
}

// Display output preview (OS Resilience rendered frames). GET only; a frame request is the "viewer interest" that makes the
// source poll the OS service, and the source stops polling a few seconds after the last request.
Response route_display(App& a, const Request& rq) {
    if (rq.method != "GET" && rq.method != "HEAD") return jerr(405, "method_not_allowed", "GET only");
    const std::string sub = rq.path.substr(std::string("/api/display/").size());
    if (sub.rfind("history/", 0) == 0) {                                                  // time-based lookup of stored display frames (PoP database; no display provider needed)
        if (!a.pop || !a.cfg.pop.enabled) return jerr(503, "pop_disabled", "Proof of Play is not enabled (visual_memory.pop.enabled), so there is no display history to look up");
        const std::string what = sub.substr(8);
        auto q = [&](const char* k) { auto it = rq.query.find(k); return it == rq.query.end() ? std::string() : it->second; };
        if (what == "info") { Response r = jok(a.pop->display_time_info()); r.cache = "no-store"; return r; }
        if (what != "nearest" && what != "search") return jerr(404, "not_found", "unknown route");
        int64_t t = 0; std::string err;
        if (!q("time").empty()) { if (!argus_pop::parse_iso8601_utc(q("time"), t, err)) return jerr(400, "invalid_argument", "time: " + err); }
        else if (!q("utc_ms").empty()) { if (!parse_i64(q("utc_ms"), t) || t < 0 || t > 7258118400000LL) return jerr(400, "invalid_argument", "utc_ms must be epoch milliseconds"); }
        else return jerr(400, "invalid_argument", "time is required (ISO-8601 with an explicit offset, e.g. 2026-11-07T14:30:00Z)");
        const std::string sid = q("session_id");
        if (!sid.empty() && !safe_id(sid)) return jerr(400, "invalid_argument", "bad session_id");
        Response r;
        if (what == "nearest") {
            int64_t tol = 2000;
            if (!q("max_diff_ms").empty() && (!parse_i64(q("max_diff_ms"), tol) || tol < 0 || tol > 3600000)) return jerr(400, "invalid_argument", "max_diff_ms must be 0..3600000");
            r = jok(a.pop->display_nearest(t, tol, sid));
        } else {
            int64_t w = 30, lim = 60;
            if (!q("window_s").empty() && (!parse_i64(q("window_s"), w) || w < 1 || w > 3600)) return jerr(400, "invalid_argument", "window_s must be 1..3600");
            if (!q("limit").empty() && (!parse_i64(q("limit"), lim) || lim < 1 || lim > 600)) return jerr(400, "invalid_argument", "limit must be 1..600");
            r = jok(a.pop->display_time_search(t, w * 1000, static_cast<int>(lim)));
        }
        r.cache = "no-store";
        return r;
    }
    if (!a.display) {
        if (sub == "status") return jok(json{{"enabled", false}, {"state", "disabled"},
                                             {"detail", "visual_memory.display.enabled is false in the active configuration"}});
        return jerr(404, "display_disabled", "display output is not enabled (visual_memory.display.enabled)");
    }
    if (sub == "status") {
        json st = a.display->status();
        st["bridge"] = a.bridge ? a.bridge->status() : json{{"managed", false}};
        return jok(st);
    }
    if (sub == "frame.jpg") {
        a.display->touch_preview();
        argus_display::DisplayFrame f; int64_t age = 0; std::string why;
        uint64_t after = 0; int64_t v;
        if (rq.query.count("after") && parse_i64(rq.query.at("after"), v) && v >= 0) after = static_cast<uint64_t>(v);
        const bool have = after ? a.display->newer_than(after, f, age) : a.display->latest(f, age, why);
        if (!have) {
            if (after) { Response r; r.status = 204; r.ctype = "text/plain"; return r; }      // nothing newer yet: cheap answer for the poller
            Response r = jerr(503, "no_frame", why.empty() ? "no current display frame" : why);
            return r;
        }
        Response r; r.ctype = "image/jpeg"; r.cache = "no-store"; r.body = *f.jpeg;
        r.headers["X-Display-Seq"] = std::to_string(f.seq);
        r.headers["X-Display-Capture-Utc-Ms"] = std::to_string(f.capture_utc_ms);
        r.headers["X-Display-Age-Ms"] = std::to_string(age);
        r.headers["X-Display-Uncertainty-Ms"] = std::to_string(f.uncertainty_ms);
        r.headers["X-Display-Provider"] = std::to_string(f.provider);
        r.headers["X-Display-Size"] = std::to_string(f.width) + "x" + std::to_string(f.height);
        return r;
    }
    return jerr(404, "not_found", "unknown route");
}

// ---------------------------------------------------------------- Face Similarity Search (BrightSign display frames ONLY)
// Candidate "visually similar faces" over persisted Weston/VOP2 display JPEGs. No audience-camera faces, no names, no identity database.
// The query is always a stored display frame (+ a detected face box or a drawn ROI) or an already indexed face; similarity is a cosine score,
// never a probability of identity. Real (non-mock) face models are not packaged yet: backend "mock" is the synthetic host test pipeline.
const char* const kFaceLabel = "Visually similar faces: candidate matches by face-embedding similarity. These are not verified identities and the score is not a probability of identity.";

json face_quality_json(const FaceQuality& q) {
    return {{"face_px", q.face_px}, {"det_score", q.det_score}, {"sharpness", q.sharpness}, {"eye_distance_px", q.eye_distance_px}, {"roll_deg", q.roll_deg}, {"yaw_proxy", q.yaw_proxy}};
}
json landmarks_json(const std::array<FacePoint, 5>& l) {
    json a = json::array(); for (const auto& p : l) a.push_back({p.x, p.y}); return a;
}
json face_region_json(const FaceRegion& f) {
    const std::string fbase = "/api/vm/display-frames/" + f.source_kind + "/" + std::to_string(f.frame_id);
    return {{"face_id", f.face_id}, {"source_type", f.source_type}, {"kind", f.source_kind}, {"frame_id", f.frame_id},
            {"session_id", f.pop_session_id}, {"session_link", f.pop_session_id.empty() ? json(nullptr) : json("#pop?session=" + f.pop_session_id)},
            {"expected_media_id", f.expected_media_id}, {"reported_media_id", f.reported_media_id.empty() ? json(nullptr) : json(f.reported_media_id)},
            {"capture_utc_ms", f.capture_utc_ms}, {"playback_offset_ms", f.playback_offset_ms < 0 ? json(nullptr) : json(f.playback_offset_ms)},
            {"time_uncertainty_ms", f.time_uncertainty_ms < 0 ? json(nullptr) : json(f.time_uncertainty_ms)},
            {"box", {{"x", f.box.x}, {"y", f.box.y}, {"w", f.box.w}, {"h", f.box.h}}}, {"image_width", f.image_width}, {"image_height", f.image_height},
            {"landmarks", landmarks_json(f.landmarks)}, {"quality", face_quality_json(f.quality)}, {"model_id", f.model_id}, {"synthetic", f.synthetic},
            {"crop_state", f.crop_state}, {"crop_url", f.crop_state == "retained" ? json("/api/vm/faces/" + std::to_string(f.face_id) + "/image") : json(nullptr)},
            {"frame_image_url", fbase + "/image"}, {"provenance", f.provenance}, {"frame_sha256", f.frame_sha256},
            {"created_utc_ms", f.created_utc_ms}, {"expires_utc_ms", f.expires_utc_ms == 0 ? json(nullptr) : json(f.expires_utc_ms)}};
}
json face_observation_json(const FaceObservation& o, int index) {
    json j = {{"index", index}, {"box", {{"x", o.face.x}, {"y", o.face.y}, {"w", o.face.w}, {"h", o.face.h}}}, {"score", o.face.score},
              {"landmarks", o.face.has_landmarks ? landmarks_json(o.face.landmarks) : json(nullptr)}, {"quality", face_quality_json(o.quality)},
              {"status", o.accepted ? "usable" : "rejected"}};
    if (!o.accepted) { j["reject_reason"] = o.reject_reason; j["reject_detail"] = o.reject_detail; }
    return j;
}
const char* face_reject_text(const std::string& r) {
    if (r == face_reject::kLowScore) return "the detector is not confident enough that this is a face";
    if (r == face_reject::kTooSmall) return "the face is too small in the 640x360 display frame to give a reliable embedding";
    if (r == face_reject::kNotAlignable) return "the facial landmarks are missing or implausible, so the face cannot be aligned";
    if (r == face_reject::kBlurred) return "the face is too blurred";
    if (r == face_reject::kEmbedFailed) return "the face embedding model failed";
    if (r == face_reject::kNoFaceInRoi) return "no detectable face in the selected region";
    if (r == face_reject::kInvalidDetection) return "the face detector returned an invalid box, score or landmarks";
    return "rejected";
}


EvidencePolicy face_evidence_policy(App& a) {
    EvidencePolicy p; const auto& F = a.cfg.faces;
    p.history_min_retention_ms = static_cast<int64_t>(F.history_min_retention_days) * 86400000LL;
    p.checkpoint_min_retention_ms = static_cast<int64_t>(F.checkpoint_min_retention_days) * 86400000LL;
    for (const auto& h : F.evidence_holds) p.holds.insert(h);
    p.require_approval_ref = F.purge_require_approval;
    return p;
}
json decision_json(const PurgeDecision& d) { return {{"allowed", d.allowed}, {"code", d.code}, {"detail", d.detail}, {"release_after_utc_ms", d.release_after_utc_ms > 0 ? json(d.release_after_utc_ms) : json(nullptr)}}; }
json purge_report_json(const SessionPurgeReport& r) {
    const SessionPurgePlan& p = r.plan;
    json plan = {{"session_id", p.session_id}, {"scope", to_string(p.scope)}, {"will_suppress", p.will_suppress}, {"nothing_to_do", p.nothing_to_do},
                 {"faces", {{"observations", p.faces.faces}, {"vector_bytes", p.faces.vector_bytes}, {"crops", p.faces.crops_retained}, {"crop_bytes", p.faces.crop_bytes}, {"progress_rows", p.faces.progress_rows}, {"frames", p.faces.frames}, {"suppressed", p.faces.suppressed}}},
                 {"history", {{"rows", p.history_rows}, {"own_images", p.history_own_images}, {"linked_to_checkpoint", p.history_linked_rows}, {"bytes", p.history_bytes}}},
                 {"checkpoints", {{"images", p.checkpoint_images}, {"bytes", p.checkpoint_bytes}, {"kept_shared_with_retained_history", p.checkpoint_shared_with_retained_history}, {"foreign_history_refs", p.foreign_history_refs}}},
                 {"decisions", {{"faces", decision_json(p.faces_decision)}, {"history", decision_json(p.history_decision)}, {"checkpoints", decision_json(p.checkpoint_decision)}}},
                 {"candidate_files", p.candidate_files.size()}, {"deferred", p.deferred}};
    json out = {{"status", r.ok ? "ok" : "failed"}, {"state", r.state}, {"op_id", r.op_id}, {"dry_run", r.dry_run}, {"plan", plan}};
    if (!r.error.empty()) out["error"] = r.error;
    if (!r.dry_run) {
        out["result"] = {{"faces_removed", r.faces.faces_removed}, {"progress_removed", r.faces.progress_removed}, {"crops_removed", r.faces.crops_removed}, {"history_rows_removed", r.media.history_rows_removed},
                         {"history_images_removed", r.media.history_images_removed}, {"checkpoint_images_released", r.media.checkpoint_images_released}, {"checkpoint_images_kept_shared", r.media.checkpoint_images_kept_shared},
                         {"crop_files_unlinked", r.crop_files_unlinked}, {"pop_files_unlinked", r.pop_files_unlinked}, {"pop_files_kept_referenced", r.pop_files_kept_referenced}, {"suppressed", r.faces.suppressed}};
        out["verification"] = {{"ok", r.verification.ok}, {"faces_left", r.verification.faces_left}, {"progress_left", r.verification.progress_left}, {"history_rows_left", r.verification.history_rows_left},
                               {"checkpoint_images_left", r.verification.checkpoint_images_left}, {"tombstone", r.verification.tombstone_present}, {"failures", r.verification.failures}};
        out["vacuum_recommended"] = r.vacuum_recommended;
    }
    return out;
}

#ifdef ARGUS_TEST_BACKENDS
// TEST-ONLY models (see the "fake-real" backend; compiled only with -DENABLE_TEST_BACKENDS=ON, never in a player package): synthetic behaviour, real-model identity.
class TestOnlyFakeRealDetector : public SyntheticFaceDetector {
public:
    FaceModelId id() const override { return {"fake_real_detector", "1", std::string(64, 'a')}; }
    bool is_mock() const override { return false; }
};
class TestOnlyFakeRealEmbedder : public MockFaceEmbedder {
public:
    using MockFaceEmbedder::MockFaceEmbedder;
    EmbeddingSpec spec() const override { auto s = MockFaceEmbedder::spec(); s.model_name = "fake_real_embedder"; s.model_sha256 = std::string(64, 'b'); return s; }
    bool is_mock() const override { return false; }
};
#endif

Response faces_gate(App& a, FaceIndex*& fi) {
    if (!a.cfg.configured) return jerr(503, "not_enabled", "visual memory is not configured");
    if (!a.cfg.faces.enabled) return jerr(503, "not_enabled", "face search is disabled (visual_memory.faces.enabled is false)");
    if (!a.face_index || !a.face_index->is_open()) return jerr(503, "store_unavailable", "faces.db is not available: " + (a.face_reason.empty() ? std::string("not opened") : a.face_reason));
    fi = a.face_index.get();
    return Response{200, "", "", ""};
}
// The models (detector, aligner, embedder) are needed for detect / search by box; they are loaded on first use.
// REAL-MODEL POLICY, applied before anything is read or loaded: real models without allow_real_biometrics, a model outside the approved hash list, or an exhausted load-attempt
// budget refuse every inference entry point (detect, search by box, indexing, backfill).
Response faces_models_gate(App& a) {
    if (!a.face_indexer) return jerr(503, "models_unavailable", "face models are not available: " + (a.face_reason.empty() ? std::string("backend '") + a.face_backend + "' is not usable in this build" : a.face_reason));
    std::string kind, reason;
    if (a.face_indexer->halted(kind, reason)) return kind == "approval" ? jerr(403, "biometrics_not_approved", reason) : kind == "model_not_approved" ? jerr(403, "model_not_approved", reason) : jerr(503, "models_unavailable", reason);
    return Response{200, "", "", ""};
}
Response analyzer_refused(const std::string& refusal, const std::string& why) {
    if (refusal == "approval") return jerr(403, "biometrics_not_approved", why);
    if (refusal == "model_not_approved") return jerr(403, "model_not_approved", why);
    return jerr(503, "models_unavailable", why);
}
// Strict request bodies: a field that is not listed is an error (a misspelt scope such as "pop_session_id" must never be silently ignored).
std::string first_unknown_field(const json& j, std::initializer_list<const char*> allowed) {
    for (auto it = j.begin(); it != j.end(); ++it) { bool ok = false; for (const char* k : allowed) if (it.key() == k) { ok = true; break; } if (!ok) return it.key(); }
    return std::string();
}
Response unknown_field_error(const std::string& f) { return jerr(400, "unknown_field", "unknown request field '" + f.substr(0, 40) + "': refused (a field that is not recognised is never ignored)"); }

Response handle_faces_status(App& a) {
    json j = {{"label", kFaceLabel}, {"enabled", a.cfg.configured && a.cfg.faces.enabled}, {"backend", a.face_backend}, {"scope", "BrightSign display frames only (Weston/VOP2 output kept by Proof of Play); the audience camera is never used"},
              {"reason", a.face_reason}};
    const auto& F = a.cfg.faces;
    j["config"] = {{"live_scan", F.live_scan}, {"session_scope_enabled", F.session_filter}, {"session_prefixes", F.session_prefixes}, {"live_session_filter", F.session_filter}, {"live_session_prefixes", F.session_prefixes},
                   {"approved_detector_models", F.approved_detector_sha256.size()}, {"approved_embedder_models", F.approved_embedder_sha256.size()}, {"max_model_load_attempts", F.max_model_load_attempts}, {"frames_per_minute", F.frames_per_minute}, {"queue_depth", F.queue_depth}, {"max_backfill_frames", F.max_backfill_frames},
                   {"scheduler", F.legacy_newest_first_scan ? "legacy" : "fair"}, {"max_pending_per_session", F.max_pending_per_session}, {"max_tracked_sessions", F.max_tracked_sessions}, {"stale_ttl_s", F.stale_ttl_s}, {"discovery_interval_ms", F.discovery_interval_ms}, {"discovery_floor_lag_s", F.discovery_floor_lag_s}, {"discovery_overlap_s", F.discovery_overlap_s},
                   {"min_similarity_floor", F.min_similarity_floor}, {"min_face_px", F.min_face_px}, {"min_det_score", F.min_det_score}, {"min_sharpness", F.min_sharpness}, {"max_faces_per_frame", F.max_faces_per_frame},
                   {"embedding_retention_hours", F.embedding_retention_hours}, {"crop_retention_hours", F.crop_retention_hours}, {"max_faces", F.max_faces},
                   {"allow_real_biometrics", F.allow_real_biometrics},
                   {"note", "quality limits are provisional and uncalibrated until evaluated on approved media"}};
    if (!j["enabled"].get<bool>()) return jok(j);
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi);
    if (!fi) { j["available"] = false; j["reason"] = json::parse(g.body, nullptr, false).value("message", std::string()); return jok(j); }
    const FaceIndexSummary s = fi->summary();
    j["available"] = true;
    json rr = json::object(); for (const auto& kv : s.reject_reasons) rr[kv.first] = kv.second;
    json models = json::array();
    for (const auto& m : s.models) models.push_back({{"model_id", m.model_id}, {"detector", m.detector.name + " " + m.detector.version}, {"detector_sha256", m.detector.sha256},
        {"detector_mode", m.detector_mode}, {"embedder", m.embedder.name + " " + m.embedder.version}, {"embedder_sha256", m.embedder.sha256}, {"aligner", m.aligner}, {"preprocessing", m.space.preprocessing},
        {"dimension", m.space.dimension}, {"metric", m.space.metric}, {"synthetic", m.synthetic}});
    j["index"] = {{"faces", s.faces}, {"synthetic_faces", s.synthetic_faces}, {"frames_processed", s.frames_processed}, {"frames_with_faces", s.frames_with_faces},
                  {"frames_image_unavailable", s.frames_image_unavailable}, {"frames_failed", s.frames_failed}, {"faces_found", s.faces_found}, {"faces_rejected", s.faces_rejected},
                  {"reject_reasons", rr}, {"crops_retained", s.crops_retained}, {"crops_expired", s.crops_expired}, {"crop_bytes", s.crop_bytes}, {"vector_bytes", s.vector_bytes},
                  {"db_bytes", s.db_bytes}, {"oldest_capture_utc_ms", s.oldest_capture_utc_ms}, {"newest_capture_utc_ms", s.newest_capture_utc_ms},
                  {"last_processed_utc_ms", s.last_processed_utc_ms}, {"schema_version", s.schema_version}, {"models", models}};
    uint64_t stored = 0, with_image = 0; if (a.disp_src) a.disp_src->counts(stored, with_image);
    j["display_frames"] = {{"stored", stored}, {"with_retained_jpeg", with_image}, {"available", a.disp_src != nullptr}};
    if (a.face_indexer) {
        const FaceIndexerStats st = a.face_indexer->stats();
        json ir = json::object(); for (const auto& kv : st.reject_reasons) ir[kv.first] = kv.second;
        j["indexer"] = {{"running", true}, {"state", st.state}, {"last_error", st.last_error}, {"biometric_blocked", st.biometric_blocked}, {"live_scan", st.live_scan},
            {"frames_per_minute", st.frames_per_minute}, {"queue_depth", st.queue_depth}, {"queue_capacity", st.queue_capacity},
            {"frames_processed", st.frames_processed}, {"frames_with_faces", st.frames_with_faces}, {"faces_found", st.faces_found}, {"faces_indexed", st.faces_indexed},
            {"faces_rejected", st.faces_rejected}, {"faces_duplicate", st.faces_duplicate}, {"reject_reasons", ir}, {"frames_image_unavailable", st.frames_image_unavailable},
            {"frames_failed", st.frames_failed}, {"skipped_stale", st.skipped_stale}, {"frames_filtered", st.frames_filtered}, {"dropped_queue_full", st.dropped_queue_full}, {"detector_errors", st.detector_errors},
            {"embedder_errors", st.embedder_errors}, {"db_errors", st.db_errors}, {"avg_detect_ms", st.avg_detect_ms}, {"avg_align_ms", st.avg_align_ms}, {"avg_embed_ms", st.avg_embed_ms},
            {"avg_frame_total_ms", st.avg_frame_total_ms}, {"cursor_utc_ms", st.cursor_utc_ms}, {"detector", st.detector}, {"embedder", st.embedder}, {"aligner", st.aligner},
            {"synthetic", st.synthetic}, {"dimension", st.dimension}, {"store_state", st.store_state},
            {"backfill", {{"state", st.backfill_state}, {"total", st.backfill_total}, {"done", st.backfill_done}, {"indexed", st.backfill_indexed}, {"failed", st.backfill_failed},
                          {"started_utc_ms", st.backfill_started_utc_ms}, {"finished_utc_ms", st.backfill_finished_utc_ms}}},
            {"pruned_faces", st.pruned_faces}, {"frames_suppressed", st.frames_suppressed}, {"vacuums", st.vacuums}, {"reconciled_removed_frames", st.reconciled_removed_frames}, {"last_housekeeping_utc_ms", st.last_housekeeping_utc_ms},
            {"frames_reindexed", st.frames_reindexed}, {"faces_replaced", st.faces_replaced}, {"models_loaded", st.models_loaded}, {"model_loads", st.model_loads}, {"model_unloads", st.model_unloads},
            {"detector_mode", st.detector_mode}, {"model_id", st.model_id},
            {"frames_out_of_scope", st.frames_out_of_scope}, {"backfill_refused_scope", st.backfill_refused_scope}, {"halted", st.halted}, {"halted_kind", st.halted_kind}, {"halted_reason", st.halted_reason},
            {"model_load_failures", st.model_load_failures},
            {"scheduler", st.scheduler}, {"frames_discovered", st.frames_discovered}, {"frames_skipped_rate", st.frames_skipped_rate}, {"frames_expired", st.frames_expired},
            {"sessions_tracked", st.sessions_tracked}, {"sessions_evicted", st.sessions_evicted}, {"discovery_runs", st.discovery_runs}, {"discovery_floor_advances", st.discovery_floor_advances},
            {"frames_already_done", st.frames_already_done}, {"frames_shared_evidence", st.frames_shared_evidence}, {"discovery_rows", st.discovery_rows}, {"discovery_rows_max", st.discovery_rows_max}, {"recent_tracked", st.recent_tracked}};
        // bounded per-session view (at most max_tracked_sessions entries) and per-phase timings of the last 512 frames; no image content, no biometric data
        json sj = json::array();
        for (const auto& x : st.sessions)
            sj.push_back({{"session_id", x.session_id}, {"frames_discovered", x.frames_discovered}, {"frames_indexed", x.frames_indexed}, {"frames_with_faces", x.frames_with_faces},
                          {"frames_quality_rejected", x.frames_quality_rejected}, {"frames_failed", x.frames_failed}, {"frames_pending", x.frames_pending}, {"frames_skipped_rate", x.frames_skipped_rate},
                          {"frames_expired", x.frames_expired}, {"faces_indexed", x.faces_indexed}, {"faces_rejected", x.faces_rejected}, {"first_seen_utc_ms", x.first_seen_utc_ms},
                          {"last_indexed_utc_ms", x.last_indexed_utc_ms > 0 ? json(x.last_indexed_utc_ms) : json(nullptr)}});
        j["indexer"]["sessions"] = sj;
        json pj = json::array();
        for (const auto& x : st.phases) pj.push_back({{"phase", x.name}, {"count", x.count}, {"window", x.window}, {"p50_ms", x.p50}, {"p95_ms", x.p95}, {"p99_ms", x.p99}, {"max_ms", x.max}, {"mean_ms", x.mean}});
        j["indexer"]["phases"] = pj;
        json slow = json::array();
        for (const auto& x : st.slow_log) { json ph = json::object(); for (const auto& kv : x.phases) ph[kv.first] = kv.second; slow.push_back({{"utc_ms", x.utc_ms}, {"total_ms", x.total_ms}, {"dominant_phase", x.dominant_phase}, {"dominant_ms", x.dominant_ms}, {"phases_ms", ph}}); }
        j["indexer"]["slow_frames"] = st.slow_frames; j["indexer"]["slow_frame_ms"] = st.slow_frame_ms; j["indexer"]["slow_frame_log"] = slow;
    } else j["indexer"] = {{"running", false}};
    Response r = jok(j); r.cache = "no-store"; return r;
}

// Reads the frame named in a request body into `jpeg`; on failure returns the error response.
Response face_read_frame(App& a, const json& j, std::string& kind, int64_t& id, ObjSrcFrame& sf, std::vector<uint8_t>& jpeg) {
    DisplayObjectSource* d = nullptr; Response g = display_gate(a, d); if (!d) return g;
    kind = display_kind_ok(j.contains("kind") && j["kind"].is_string() ? j["kind"].get<std::string>() : std::string("history"));
    if (kind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint");
    if (!get_int(j, "frame_id", id) || id < 1) return jerr(400, "invalid_argument", "frame_id required");
    if (!d->get(kind, id, sf)) return jerr(404, "not_found", "no such display frame");
    if (a.face_indexer && !a.face_indexer->session_in_scope(sf.session_id))       // the configured scope also bounds on-demand face detection: the picture is not read
        return jerr(403, "session_not_authorised", "this frame's session is outside the configured face-search scope (visual_memory.faces.index_session_prefixes)");
    std::string err; const int rc = d->read_jpeg(kind, id, jpeg, err);
    if (rc == 2) return jerr(410, "image_expired", "the display frame JPEG was removed by retention; its metadata is kept");
    if (rc == 3 || rc == 1) return jerr(404, "image_missing", "the display frame JPEG is missing or unreadable");
    if (rc != 0) return jerr(500, "internal", "frame image failed");
    return Response{200, "", "", ""};
}

Response analysis_failed(FaceAnalyzer::Status s, const std::string& err) {
    if (s == FaceAnalyzer::Status::DecodeFailed) return jerr(422, "decode_failed", err);
    if (s == FaceAnalyzer::Status::DetectorFailed) return jerr(503, "detector_failed", err);
    return jerr(503, "models_unavailable", err);
}

// POST /api/vm/faces/detect {kind, frame_id} -> the detected faces of one stored display frame (boxes, landmarks, quality, usable/rejected)
Response handle_faces_detect(App& a, const Request& rq) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    g = faces_models_gate(a); if (g.status != 200) return g;
    json j; std::string why; if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    { const std::string u = first_unknown_field(j, {"kind", "frame_id"}); if (!u.empty()) return unknown_field_error(u); }
    std::string kind; int64_t id = 0; ObjSrcFrame sf; std::vector<uint8_t> jpeg;
    Response fr = face_read_frame(a, j, kind, id, sf, jpeg); if (fr.status != 200) return fr;
    FaceAnalysis an; FaceAnalyzer::Status st = FaceAnalyzer::Status::Ok; std::string err;
    std::string refusal;
    if (!a.face_indexer->with_analyzer([&](FaceAnalyzer& az) { st = az.analyze_jpeg(jpeg, an, err, /*embed=*/true); }, why, &refusal)) return analyzer_refused(refusal, why);   // embed=true: "usable" means a valid embedding was produced (nothing is stored here)
    if (st != FaceAnalyzer::Status::Ok) return analysis_failed(st, err);
    json faces = json::array(); int i = 0; std::map<std::string, int> reasons;
    for (const auto& o : an.faces) { faces.push_back(face_observation_json(o, i++)); if (!o.accepted) ++reasons[o.reject_reason]; }
    json rj = json::object(); for (const auto& kv : reasons) rj[kv.first] = kv.second;
    FaceFrameProgress prog; FaceFilter ff; ff.source_kind = kind; ff.frame_id = id; uint64_t indexed = 0; fi->list_faces(ff, 1, 0, false, &indexed);
    Response r = jok({{"label", kFaceLabel}, {"frame", display_frame_json(sf)}, {"image", {{"width", an.image_width}, {"height", an.image_height}}}, {"faces", faces},
                      {"counts", {{"detected", an.faces.size()}, {"usable", an.accepted()}, {"rejected", an.rejected()}, {"reject_reasons", rj}}},
                      {"indexed_faces", indexed}, {"detect_ms", an.detect_ms},
                      {"limits", {{"min_face_px", a.cfg.faces.min_face_px}, {"min_det_score", a.cfg.faces.min_det_score}, {"min_sharpness", a.cfg.faces.min_sharpness}}},
                      {"synthetic", a.face_backend == "mock"}});
    r.cache = "no-store"; return r;
}

json face_hit_json(const FaceHit& h) {
    json j = face_region_json(h.region);
    j["similarity"] = h.similarity; j["distance"] = h.distance; j["crop_available"] = h.crop_available; j["frame_available"] = h.frame_available;
    return j;
}

bool face_search_options(const json& j, FaceSearchOptions& o, std::string& why) {
    int64_t v;
    o.top_k = 8;
    if (j.contains("top_k")) { if (!get_int(j, "top_k", v) || v < 1 || v > 50) { why = "top_k must be 1..50"; return false; } o.top_k = static_cast<int>(v); }
    if (j.contains("session_id") && j["session_id"].is_string()) o.pop_session_id = j["session_id"].get<std::string>().substr(0, 64);
    if (j.contains("expected_media_id") && j["expected_media_id"].is_string()) o.expected_media_id = j["expected_media_id"].get<std::string>().substr(0, 64);
    if (j.contains("source_type")) { const std::string t = j["source_type"].is_string() ? j["source_type"].get<std::string>() : std::string(); if (t != "display") { why = "face search is available for the display source only"; return false; } }
    if (j.contains("source_kind") && j["source_kind"].is_string()) {
        const std::string k = j["source_kind"].get<std::string>();
        if (!k.empty() && display_kind_ok(k).empty()) { why = "source_kind must be history or checkpoint"; return false; }
        o.source_kind = k;
    }
    if (j.contains("start")) { if (!get_int(j, "start", v) || v < 0) { why = "start must be UTC milliseconds"; return false; } o.start_utc_ms = v; }
    if (j.contains("end")) { if (!get_int(j, "end", v) || v < 0) { why = "end must be UTC milliseconds"; return false; } o.end_utc_ms = v; }
    if (o.start_utc_ms > 0 && o.end_utc_ms > 0 && o.end_utc_ms <= o.start_utc_ms) { why = "end must be after start"; return false; }
    if (j.contains("min_similarity")) {
        if (!j["min_similarity"].is_number()) { why = "min_similarity must be a number"; return false; }
        const double m = j["min_similarity"].get<double>(); if (!(m >= -1.0 && m <= 1.0)) { why = "min_similarity must be -1..1"; return false; }
        o.has_min_similarity = true; o.min_similarity = static_cast<float>(m);
    }
    return true;
}

// POST /api/vm/faces/search
//   {face_id, ...}                           search by an already indexed face
//   {kind, frame_id, x, y, w, h, ...}        search by a face box of a stored display frame (a detected box or a drawn ROI)
// Optional: top_k, session_id, expected_media_id, source_kind, start, end, min_similarity, exclude_query (default true: the query frame's own faces are not returned).
Response handle_faces_search(App& a, const Request& rq) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    json j; std::string why; if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    { const std::string u = first_unknown_field(j, {"face_id", "kind", "frame_id", "x", "y", "w", "h", "top_k", "session_id", "expected_media_id", "source_type", "source_kind", "start", "end", "min_similarity", "exclude_query"}); if (!u.empty()) return unknown_field_error(u); }
    FaceSearchOptions opt; if (!face_search_options(j, opt, why)) return jerr(400, "invalid_argument", why);
    // Owner-set display cut-off: hits below the floor are never returned, whatever the request asks for.
    const float sim_floor = a.cfg.faces.min_similarity_floor;
    if (sim_floor > 0.f && (!opt.has_min_similarity || opt.min_similarity < sim_floor)) { opt.has_min_similarity = true; opt.min_similarity = sim_floor; }
    const bool exclude_query = !(j.contains("exclude_query") && j["exclude_query"].is_boolean() && !j["exclude_query"].get<bool>());
    json query = json::object(); FaceSearchResult res; int64_t face_id = 0;
    if (get_int(j, "face_id", face_id) && face_id > 0) {
        FaceRegion q; if (!fi->get_face(face_id, q)) return jerr(404, "not_found", "no such indexed face");
        if (exclude_query) { opt.exclude_frame_kind = q.source_kind; opt.exclude_frame_id = q.frame_id; }
        res = fi->search_by_face(face_id, opt, a.disp_src.get());
        query = {{"type", "indexed_face"}, {"face", face_region_json(q)}};
    } else {
        g = faces_models_gate(a); if (g.status != 200) return g;
        std::string kind; int64_t id = 0; ObjSrcFrame sf; std::vector<uint8_t> jpeg;
        Response fr = face_read_frame(a, j, kind, id, sf, jpeg); if (fr.status != 200) return fr;
        Roi roi; if (!get_roi(j, roi, why)) return jerr(400, "invalid_argument", why);
        if (roi.w < 1 || roi.h < 1) return jerr(400, "invalid_argument", "the selected box must have a positive width and height");
        FaceObservation obs; FaceAnalyzer::Status st = FaceAnalyzer::Status::Ok; std::string err;
        FaceSpace space; std::string refusal;
        if (!a.face_indexer->with_analyzer([&](FaceAnalyzer& az) { st = az.analyze_roi(jpeg, roi, obs, err); }, why, &refusal)) return analyzer_refused(refusal, why);
        if (st != FaceAnalyzer::Status::Ok) return analysis_failed(st, err);
        query = {{"type", "display_frame_face"}, {"frame", display_frame_json(sf)}, {"requested_box", {{"x", roi.x}, {"y", roi.y}, {"w", roi.w}, {"h", roi.h}}},
                 {"face", face_observation_json(obs, 0)},
                 {"crop_url", "/api/vm/display-frames/" + kind + "/" + std::to_string(id) + "/crop?x=" + std::to_string(obs.face.x) + "&y=" + std::to_string(obs.face.y) +
                              "&w=" + std::to_string(obs.face.w) + "&h=" + std::to_string(obs.face.h) + "&max=160"}};
        if (!obs.accepted) {   // an explicit rejection, never a misleading match
            Response r = jok({{"label", kFaceLabel}, {"status", "rejected"}, {"reason", obs.reject_reason}, {"reason_text", face_reject_text(obs.reject_reason)}, {"detail", obs.reject_detail},
                              {"query", query}, {"hits", json::array()}, {"synthetic", a.face_backend == "mock"}});
            r.cache = "no-store"; return r;
        }
        if (!a.face_indexer->space(space)) return jerr(503, "models_unavailable", "face models are not loaded");
        if (exclude_query) { opt.exclude_frame_kind = kind; opt.exclude_frame_id = id; }
        res = fi->search_by_vector(obs.embedding, space, opt, a.disp_src.get());
    }
    if (res.code == FaceSearchResult::Code::NoCompatibleIndex) return jerr(409, "incompatible_index", res.message);
    if (res.code == FaceSearchResult::Code::InvalidVector) return jerr(422, "invalid_vector", res.message);
    if (res.code == FaceSearchResult::Code::InvalidArgument) return jerr(400, "invalid_argument", res.message);
    if (!res.ok()) return jerr(500, "internal", res.message);
    json hits = json::array(); for (const auto& h : res.hits) hits.push_back(face_hit_json(h));
    Response r = jok({{"label", kFaceLabel}, {"status", "ok"}, {"query", query}, {"hits", hits}, {"top_k", opt.top_k}, {"min_similarity_floor", sim_floor}, {"candidates", res.candidates}, {"index_size", res.index_size},
                      {"elapsed_ms", res.elapsed_ms}, {"exclude_query", exclude_query}, {"synthetic", a.face_backend == "mock"},
                      {"note", "Cosine similarity of face embeddings. A high score means the faces look alike to the model; it does not verify identity and no threshold has been calibrated."}});
    r.cache = "no-store"; return r;
}

Response handle_faces_list(App& a, const Request& rq) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    FaceFilter f; int64_t v, lim = 24, off = 0;
    if (rq.query.count("session_id")) f.pop_session_id = rq.query.at("session_id").substr(0, 64);
    if (rq.query.count("expected_media_id")) f.expected_media_id = rq.query.at("expected_media_id").substr(0, 64);
    if (rq.query.count("kind")) { f.source_kind = display_kind_ok(rq.query.at("kind")); if (f.source_kind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint"); }
    if (rq.query.count("frame_id") && parse_i64(rq.query.at("frame_id"), v) && v > 0) f.frame_id = v;
    if (rq.query.count("start") && parse_i64(rq.query.at("start"), v)) f.start_utc_ms = v;
    if (rq.query.count("end") && parse_i64(rq.query.at("end"), v)) f.end_utc_ms = v;
    if (rq.query.count("limit") && (!parse_i64(rq.query.at("limit"), lim) || lim < 1 || lim > 100)) return jerr(400, "invalid_argument", "limit must be 1..100");
    if (rq.query.count("offset") && (!parse_i64(rq.query.at("offset"), off) || off < 0)) return jerr(400, "invalid_argument", "offset must be >= 0");
    uint64_t total = 0; const auto rows = fi->list_faces(f, static_cast<int>(lim), static_cast<int>(off), true, &total);
    json arr = json::array(); for (const auto& r : rows) arr.push_back(face_region_json(r));
    Response r = jok({{"label", kFaceLabel}, {"total", total}, {"limit", lim}, {"offset", off}, {"faces", arr}}); r.cache = "no-store"; return r;
}

Response handle_face_detail(App& a, int64_t id) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    FaceRegion f; if (!fi->get_face(id, f)) return jerr(404, "not_found", "no such indexed face");
    json j = face_region_json(f); j["label"] = kFaceLabel;
    ObjSrcFrame sf; std::string e;
    if (a.disp_src && a.disp_src->ensure_open(e) && a.disp_src->get(f.source_kind, f.frame_id, sf)) j["frame_available"] = sf.image_available; else j["frame_available"] = false;
    Response r = jok(j); r.cache = "no-store"; return r;
}

Response handle_face_image(App& a, int64_t id) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    std::vector<uint8_t> out; std::string err; const int rc = fi->stored_crop_jpeg(id, out, err);
    if (rc == 1) return jerr(404, "not_found", "no such indexed face");
    if (rc == 2) return jerr(410, "image_expired", err + "; the embedding, box and timestamp are retained until the embedding retention ends");
    if (rc != 0) return jerr(404, "image_missing", err);
    Response r; r.ctype = "image/jpeg"; r.cache = "private, max-age=60"; r.body.assign(reinterpret_cast<const char*>(out.data()), out.size()); return r;
}

// POST /api/vm/faces/backfill {session_id (REQUIRED), limit, kind, mode, start, end, frame_ids, retry_failed}
// FAIL CLOSED: the request names ONE exact Proof-of-Play session; there is no "all sessions" form. A missing, empty, malformed, unknown-field or out-of-scope request is refused
// (400/403) before anything is queued; the indexer enforces the same scope again for every frame.
Response handle_faces_backfill(App& a, const Request& rq) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    g = faces_models_gate(a); if (g.status != 200) return g;
    json j; std::string why;
    if (rq.body.empty()) return jerr(400, "scope_required", "a backfill needs a JSON body naming the session: {\"session_id\": \"<exact id>\"}");
    if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    { const std::string u = first_unknown_field(j, {"session_id", "limit", "kind", "mode", "start", "end", "frame_ids", "retry_failed"}); if (!u.empty()) return unknown_field_error(u); }
    if (!j.contains("session_id") || !j["session_id"].is_string() || j["session_id"].get<std::string>().empty())
        return jerr(400, "scope_required", "session_id is required: a backfill is always limited to one exact Proof-of-Play session (there is no way to index every session)");
    FaceBackfillRequest br; int64_t v;
    br.pop_session_id = j["session_id"].get<std::string>();
    if (br.pop_session_id.size() > 64) return jerr(400, "invalid_argument", "session_id is longer than 64 characters");
    br.limit = 50;
    if (j.contains("limit")) { if (!get_int(j, "limit", v) || v < 1 || v > 500) return jerr(400, "invalid_argument", "limit must be 1..500"); br.limit = static_cast<int>(v); }
    if (j.contains("start")) { if (!get_int(j, "start", v) || v < 0) return jerr(400, "invalid_argument", "start must be UTC milliseconds"); br.start_utc_ms = v; }
    if (j.contains("end")) { if (!get_int(j, "end", v) || v < 0) return jerr(400, "invalid_argument", "end must be UTC milliseconds"); br.end_utc_ms = v; }
    if (j.contains("kind")) { br.kind = display_kind_ok(j["kind"].is_string() ? j["kind"].get<std::string>() : std::string()); if (br.kind.empty()) return jerr(400, "invalid_argument", "kind must be history or checkpoint"); }
    if (j.contains("retry_failed")) { if (!j["retry_failed"].is_boolean()) return jerr(400, "invalid_argument", "retry_failed must be true or false"); br.retry_failed = j["retry_failed"].get<bool>(); }
    if (j.contains("mode")) {     // new (default) | retry | reindex: bounded by `limit`, never creating duplicate observations
        const std::string m = j["mode"].is_string() ? j["mode"].get<std::string>() : std::string();
        if (m == "new") br.mode = FaceBackfillRequest::Mode::New; else if (m == "retry") br.mode = FaceBackfillRequest::Mode::Retry; else if (m == "reindex") br.mode = FaceBackfillRequest::Mode::Reindex;
        else return jerr(400, "invalid_argument", "mode must be new, retry or reindex");
    }
    if (j.contains("frame_ids")) {
        if (!j["frame_ids"].is_array()) return jerr(400, "invalid_argument", "frame_ids must be an array of positive integers");
        for (const auto& x : j["frame_ids"]) { if (!x.is_number_integer() || x.get<int64_t>() < 1) return jerr(400, "invalid_argument", "frame_ids must be positive integers"); br.frame_ids.push_back(x.get<int64_t>()); }
        if (br.frame_ids.size() > 500) return jerr(400, "invalid_argument", "at most 500 frame_ids");
        if (br.frame_ids.empty()) return jerr(400, "invalid_argument", "frame_ids is empty (omit it to backfill the session's unprocessed frames)");
    }
    if (a.face_indexer && !a.face_indexer->session_in_scope(br.pop_session_id))
        return jerr(403, "session_not_authorised", "session '" + br.pop_session_id.substr(0, 64) + "' is outside the configured indexing scope (visual_memory.faces.index_session_prefixes)");
    std::string err;
    if (!a.face_indexer->request_backfill(br, err)) return jerr(err.find("exact id") != std::string::npos ? 400 : err.find("outside the configured") != std::string::npos ? 403 : 409, "backfill_refused", err);
    return jok({{"status", "queued"}, {"session_id", br.pop_session_id}, {"limit", br.limit}, {"mode", br.mode == FaceBackfillRequest::Mode::Reindex ? "reindex" : br.mode == FaceBackfillRequest::Mode::Retry ? "retry" : "new"},
                {"note", "bounded backfill of the stored display frames of this one session; poll /api/vm/faces/status"}});
}

// POST /api/vm/faces/purge {session_id}  or  {all: true, confirm: "delete all face data"}  -> deletes face observations (rows, vectors, crops, progress). Never touches a source frame.
Response handle_faces_purge(App& a, const Request& rq) {
    FaceIndex* fi = nullptr; Response g = faces_gate(a, fi); if (!fi) return g;
    json j; std::string why; if (!body_json(rq, j, why)) return jerr(400, "invalid_argument", why);
    FacePruneResult r;
    // AUTHORISATION. Only the read-only preview of a session purge (lifecycle form with dry_run true, the default) is open to a dashboard user. Everything that deletes
    // (session purge, wipe-all, retire superseded models, the legacy session delete) needs the administrator credential in the X-VM-Admin-Token header: a hash of it is configured
    // in visual_memory.faces.purge.admin_token_sha256, and when no hash is configured these operations are DISABLED. The "confirm" phrase only guards against accidents; it is never
    // an authorisation, a cookie never carries the credential (so a cross-site request cannot), and the token is never logged or echoed.
    {
        const bool lifecycle_form = j.contains("session_id") && j["session_id"].is_string() && (j.contains("scope") || j.contains("dry_run") || j.contains("approval_ref") || j.contains("reason") || j.contains("suppress"));
        const bool preview_only = lifecycle_form && j.value("dry_run", true);
        if (!preview_only) {
            const std::string sid = j.contains("session_id") && j["session_id"].is_string() ? j["session_id"].get<std::string>().substr(0, 64) : std::string();
            const std::string what = j.value("all", false) ? "purge_all" : (j.value("superseded_models", false) ? "purge_superseded_models" : "purge_session");
            auto deny = [&](const char* code, const char* msg) { if (a.face_purger) a.face_purger->record_denied(sid, what, code); return jerr(403, code, msg); };
            if (a.cfg.faces.admin_token_sha256.empty()) return deny("admin_disabled", "destructive face-data operations are disabled: no administrator credential is configured (visual_memory.faces.purge.admin_token_sha256)");
            const auto it = rq.headers.find("x-vm-admin-token");
            if (it == rq.headers.end() || !admin_token_matches(it->second, a.cfg.faces.admin_token_sha256)) return deny("admin_required", "administrator credential required (X-VM-Admin-Token); the confirmation phrase is not an authorisation");
        }
    }
    // Lifecycle purge of ONE Proof-of-Play session: DRY RUN by default; scope faces | faces+history | faces+history+checkpoints; evidence is released only with an approval
    // reference and under the evidence policy; the session is tombstoned so the indexer cannot re-create the face data; journaled and audited; no VACUUM here.
    if (j.contains("session_id") && j["session_id"].is_string() && (j.contains("scope") || j.contains("dry_run") || j.contains("approval_ref") || j.contains("reason") || j.contains("suppress"))) {
        if (!a.face_purger) return jerr(503, "store_unavailable", "the session purger is not available");
        SessionPurgeRequest q; q.session_id = j["session_id"].get<std::string>().substr(0, 64);
        if (!parse_scope(j.value("scope", std::string("faces")), q.scope)) return jerr(400, "invalid_argument", "scope must be faces, faces+history or faces+history+checkpoints");
        q.dry_run = j.value("dry_run", true); q.suppress = j.value("suppress", true);
        q.reason = j.value("reason", std::string()).substr(0, 200); q.approval_ref = j.value("approval_ref", std::string()).substr(0, 200);
        if (!q.dry_run && j.value("confirm", std::string()) != "purge session") return jerr(400, "invalid_argument", "a real purge needs \"confirm\": \"purge session\" (omit dry_run or set it true for the preview)");
        const SessionPurgeReport rep = a.face_purger->execute(q, face_evidence_policy(a));
        if (rep.state == "failed" && !rep.plan.valid) return jerr(400, "invalid_argument", rep.error);
        return jok(purge_report_json(rep));
    }
    if (j.contains("session_id") && j["session_id"].is_string() && !j["session_id"].get<std::string>().empty()) r = fi->delete_session(j["session_id"].get<std::string>().substr(0, 64));
    else if (j.value("superseded_models", false)) {          // retire the faces of every model except the one currently loaded (after a model change)
        const int64_t cur = a.face_indexer ? a.face_indexer->model_id() : 0;
        FaceSpace sp; if (cur <= 0 && !(a.face_indexer && a.face_indexer->space(sp))) return jerr(409, "no_current_model", "the current face model is not known yet (nothing was loaded); nothing is deleted");
        const FaceIndexSummary sm = fi->summary();
        for (const auto& m : sm.models) if (m.model_id != cur) { const FacePruneResult x = fi->delete_model(m.model_id); r.faces_removed += x.faces_removed; r.crops_removed += x.crops_removed; r.bytes_freed += x.bytes_freed; }
    }
    else if (j.value("all", false) && j.value("confirm", std::string()) == "delete all face data") r = fi->delete_all();
    else return jerr(400, "invalid_argument", "give a session_id, {\"superseded_models\": true}, or {\"all\": true, \"confirm\": \"delete all face data\"}");
    // secure_delete has already zeroed the deleted rows in place. VACUUM only shrinks the file (it rewrites the whole database under an exclusive lock): it runs for the explicit
    // wipe-everything operations, never after a single-session deletion (housekeeping vacuums later, only when enough free pages have accumulated).
    const bool whole = j.value("all", false) || j.value("superseded_models", false);
    std::string ve; const bool vac = whole ? fi->vacuum(ve) : false;
    return jok({{"status", "deleted"}, {"faces_removed", r.faces_removed}, {"crops_removed", r.crops_removed}, {"bytes_freed", r.bytes_freed}, {"vacuumed", vac}});
}

Response route(App& a, const Request& rq, int fd) {
    const std::string& p = rq.path;
    if (p.rfind("/api/display/", 0) == 0) return route_display(a, rq);
    if (p.rfind("/api/pop/", 0) == 0) return route_pop(a, rq);
    if (p.rfind("/api/vm/", 0) != 0) return jerr(404, "not_found", "unknown route");
    const std::string sub = p.substr(8);
    const bool get = rq.method == "GET" || rq.method == "HEAD", post = rq.method == "POST";
    if (sub == "status") return get ? handle_status(a) : jerr(405, "method_not_allowed", "GET only");
    if (sub == "frames") return get ? handle_frames(a, rq) : jerr(405, "method_not_allowed", "GET only");
    if (sub == "search/image") return post ? handle_search(a, rq, fd, false) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "search/frame") return post ? handle_search(a, rq, fd, true) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "objects") {
        if (get) return handle_objects_list(a, rq);
        return post ? handle_object_index(a, rq, fd) : jerr(405, "method_not_allowed", "GET or POST only");
    }
    if (sub == "objects/search") return post ? handle_object_search(a, rq, fd) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "objects/auto/status") return get ? handle_auto_status(a, rq) : jerr(405, "method_not_allowed", "GET only");
    if (sub == "objects/auto/backfill") return post ? handle_auto_backfill(a, rq) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "objects/auto/backfill/cancel") {
        if (!post) return jerr(405, "method_not_allowed", "POST only");
        if (!a.indexer) return jerr(503, "not_enabled", "automatic object indexing is not enabled");
        a.indexer->cancel_backfill(); return jok({{"status", "cancel_requested"}});
    }
    if (sub.rfind("objects/", 0) == 0) {
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        std::string rest = sub.substr(8), tail;
        const size_t sl = rest.find('/');
        if (sl != std::string::npos) { tail = rest.substr(sl + 1); rest = rest.substr(0, sl); }
        int64_t id;
        if (!parse_i64(rest, id) || id < 1) return jerr(400, "invalid_argument", "bad object id");
        if (tail.empty()) return handle_object_detail(a, id);
        if (tail == "image") return handle_object_image(a, id, rq);
        return jerr(404, "not_found", "unknown route");
    }
    if (sub == "faces/status") return get ? handle_faces_status(a) : jerr(405, "method_not_allowed", "GET only");
    if (sub == "faces/detect") return post ? handle_faces_detect(a, rq) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "faces/search") return post ? handle_faces_search(a, rq) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "faces/backfill") return post ? handle_faces_backfill(a, rq) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "faces/purge") return post ? handle_faces_purge(a, rq) : jerr(405, "method_not_allowed", "POST only");
    if (sub == "faces/backfill/cancel") {
        if (!post) return jerr(405, "method_not_allowed", "POST only");
        if (!a.face_indexer) return jerr(503, "not_enabled", "face indexing is not running");
        a.face_indexer->cancel_backfill(); return jok({{"status", "cancel_requested"}});
    }
    if (sub == "faces") return get ? handle_faces_list(a, rq) : jerr(405, "method_not_allowed", "GET only");
    if (sub.rfind("faces/", 0) == 0) {
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        std::string rest = sub.substr(6), tail; const size_t sl = rest.find('/');
        if (sl != std::string::npos) { tail = rest.substr(sl + 1); rest = rest.substr(0, sl); }
        int64_t id; if (!parse_i64(rest, id) || id < 1) return jerr(400, "invalid_argument", "bad face id");
        if (tail.empty()) return handle_face_detail(a, id);
        if (tail == "image") return handle_face_image(a, id);
        return jerr(404, "not_found", "unknown route");
    }
    if (sub == "display-frames") return get ? handle_display_frames(a, rq) : jerr(405, "method_not_allowed", "GET only");
    if (sub.rfind("display-frames/", 0) == 0) {
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        const auto seg = split_path(sub.substr(15));                          // <kind>/<id>/(image|crop)
        int64_t id;
        if (seg.size() != 3 || !parse_i64(seg[1], id) || id < 1) return jerr(400, "invalid_argument", "expected display-frames/<kind>/<id>/image|crop");
        if (seg[2] == "image") return handle_display_frame_image(a, seg[0], id, rq, false);
        if (seg[2] == "crop") return handle_display_frame_image(a, seg[0], id, rq, true);
        return jerr(404, "not_found", "unknown route");
    }
    if (sub.rfind("frames/", 0) == 0) {
        if (!get) return jerr(405, "method_not_allowed", "GET only");
        std::string rest = sub.substr(7), tail;
        const size_t sl = rest.find('/');
        if (sl != std::string::npos) { tail = rest.substr(sl + 1); rest = rest.substr(0, sl); }
        int64_t id;
        if (!parse_i64(rest, id) || id < 1) return jerr(400, "invalid_argument", "bad frame id");
        if (tail.empty()) return handle_frame_detail(a, id);
        if (tail == "image") return handle_image(a, id, false, rq);
        if (tail == "thumb") return handle_image(a, id, true, rq);
        if (tail == "crop") return handle_frame_crop(a, id, rq);
    }
    return jerr(404, "not_found", "unknown route");
}

std::atomic<int> g_conn{0};

void serve_conn(App& a, int fd) {
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
    timeval tv{10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    Request rq;
    const int rc = read_request(fd, rq);
    if (rc > 0) send_response(fd, jerr(rc == 413 ? 413 : 400, "bad_request", "malformed or oversized request"));
    else if (rc == 0) {
        try { send_response(fd, route(a, rq, fd), rq.method == "HEAD"); }
        catch (const std::exception& e) { send_response(fd, jerr(500, "internal", "internal error")); }
    }
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
    --g_conn;
}

} // namespace

// P1 (docs/FACE_P1_MEMORY_INVESTIGATION.md): glibc's DYNAMIC mmap/trim thresholds let every per-connection thread arena keep ~3x the largest buffer it ever freed (8 arenas x 15 MB on the XT5).
// Fixing the thresholds disables the dynamic ratchet (glibc: setting M_MMAP_THRESHOLD turns dynamic adjustment off): multi-MB buffers are mmapped and returned on free, arenas are trimmed.
// Precedence (glibc 2.31, the player's): the MALLOC_* variables and the glibc.malloc.* tunables are read once at malloc initialisation; mallopt() called later overwrites them (last write wins).
// So each setting is skipped when the operator set it (MALLOC_* or glibc.malloc.* in the tunables variable), and --no-malloc-tune skips all three (diagnostic / A-B switch). Every call's result is logged.
void apply_malloc_tuning(int argc, char** argv) {
    g_malloc_report = {{"tuning", "tuned"}, {"settings", json::array()}};
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--no-malloc-tune") { g_malloc_report["tuning"] = "disabled"; std::fprintf(stderr, "vm_api_server: malloc tuning disabled by --no-malloc-tune (glibc defaults)\n"); return; }
    const char* gt = std::getenv("GLIBC_TUNABLES");
    const std::string tunables = gt ? gt : "";
    struct S { const char* env; const char* tunable; int param; int value; const char* name; };
    const S settings[] = {{"MALLOC_MMAP_THRESHOLD_", "glibc.malloc.mmap_threshold", M_MMAP_THRESHOLD, 512 * 1024, "M_MMAP_THRESHOLD"},
                          {"MALLOC_TRIM_THRESHOLD_", "glibc.malloc.trim_threshold", M_TRIM_THRESHOLD, 1024 * 1024, "M_TRIM_THRESHOLD"},
                          {"MALLOC_ARENA_MAX", "glibc.malloc.arena_max", M_ARENA_MAX, 8, "M_ARENA_MAX"}};
    for (const S& x : settings) {
        json e = {{"name", x.name}, {"candidate_value", x.value}};
        if (std::getenv(x.env) || tunables.find(x.tunable) != std::string::npos) { e["source"] = "operator"; e["applied"] = false; std::fprintf(stderr, "vm_api_server: %s left to the operator's environment setting\n", x.name); }
        else if (::mallopt(x.param, x.value) != 1) { e["source"] = "tuning"; e["applied"] = false; std::fprintf(stderr, "vm_api_server: WARNING mallopt(%s, %d) failed; glibc default kept\n", x.name, x.value); }
        else { e["source"] = "tuning"; e["applied"] = true; std::fprintf(stderr, "vm_api_server: mallopt(%s, %d) applied\n", x.name, x.value); }
        g_malloc_report["settings"].push_back(e);
    }
}

int main(int argc, char** argv) {
    ::prctl(PR_SET_NAME, "vm_api_server", 0, 0, 0);      // an in-place restart (execv of /proc/self/exe) would otherwise be called "exe" and vanish from /api/pop/system
    apply_malloc_tuning(argc, argv);                      // first thing: before App, any worker thread or large buffer exists
    App app;
    int port = 20310;
    std::string cfg_path;
    bool no_reexec = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--config") cfg_path = next();
        else if (a == "--port") port = std::atoi(next().c_str());
        else if (a == "--status-file") app.status_file = next();
        else if (a == "--metrics") app.metrics_addr = next();
        else if (a == "--viewer") app.viewer = true;
        else if (a == "--base-dir") app.base_dir = next();
        else if (a == "--provider") app.provider_kind = next();      // auto | mock (dev/tests only)
        else if (a == "--detector") app.detector_kind = next();      // auto | mock (dev/tests only)
        else if (a == "--face-backend") app.face_backend_override = next();   // mock (synthetic marker detector + mock embedder; dev/tests only)
        else if (a == "--root") { app.cfg.storage_root = next(); }   // dev: bypass config
        else if (a == "--no-reexec") no_reexec = true;               // do not restart in place when the config file changes
        else if (a == "--no-malloc-tune") {}                         // handled by apply_malloc_tuning() before anything else (diagnostic / A-B switch)
        else { std::fprintf(stderr, "usage: vm_api_server --config <argus-config.json> [--port N] [--status-file F] [--base-dir D] [--provider auto|mock]\n"); return 2; }
    }
    if (!cfg_path.empty()) { const std::string root = app.cfg.storage_root; app.cfg = load_cfg(cfg_path); if (!root.empty()) app.cfg.storage_root = root; }
    std::signal(SIGTERM, on_signal); std::signal(SIGINT, on_signal); std::signal(SIGPIPE, SIG_IGN);

    if (app.cfg.display.enabled && app.cfg.display.backend == "bridge") {  // optional: OS rendered-frame source (no polling until a viewer or a PoP session needs it)
        if (app.cfg.display.manage_bridge) {
            const std::string bin = app.cfg.display.bridge_binary.empty() ? (app.base_dir.empty() ? std::string("argus_display_bridge") : app.base_dir + "/argus_display_bridge")
                                                                          : app.cfg.display.bridge_binary;
            app.bridge = std::make_unique<argus_display::BridgeSupervisor>(bin, std::vector<std::string>{
                "--socket", app.cfg.display.bridge_socket, "--target", app.cfg.display.os_socket, "--interest-file", app.cfg.display.interest_file});
            app.bridge->start();
        }
        app.display = std::make_unique<argus_display::DisplayFrameSource>(
            app.cfg.display, std::make_unique<argus_display::BridgeClient>(app.cfg.display.bridge_socket, 1500, app.cfg.display.max_jpeg_bytes));
        app.display->start();
    }

    if (app.cfg.configured && app.cfg.pop.enabled) {                       // D5: PoP store + playback-event adapter
        auto runner = [&app](const std::function<void(EmbeddingProvider&)>& fn, std::string& why) {
            for (int i = 0; i < 200; ++i) {                                // single-flight with searches (the NPU context is shared)
                bool e = false;
                if (app.searching.compare_exchange_strong(e, true)) {
                    std::shared_ptr<EmbeddingProvider> p = app.get_provider(why);
                    bool ok = false;
                    if (p) { fn(*p); ok = true; }
                    app.last_search_ms = steady_ms(); app.searching = false;
                    return ok;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            why = "NPU busy"; return false;
        };
        // Proof of Play can keep its database, references and evidence in its own directory (visual_memory.pop.storage_root), so a test or a
        // schema upgrade never touches the Visual Memory store or an existing pop.db there.
        const std::string pop_root = app.cfg.pop.storage_root.empty() ? app.cfg.storage_root : app.cfg.pop.storage_root;
        app.pop = std::make_unique<argus_pop::PopService>(app.cfg.pop, pop_root, runner);
        if (app.display) app.pop->set_display(app.display.get());
        std::string perr;
        if (!app.pop->start(perr)) { std::fprintf(stderr, "vm_api_server: Proof of Play store unavailable: %s\n", perr.c_str()); app.pop.reset(); }
        else if (app.cfg.objects_enabled || app.cfg.faces.enabled) app.disp_src = std::make_unique<DisplayObjectSource>(app.pop->store());   // D4 / faces: Weston/VOP2 frames as a read-only frame source
    }

    if (app.cfg.configured && app.cfg.objects_enabled && app.cfg.embedding && app.cfg.auto_objects.enabled) {   // D4 automatic object indexing worker
        std::string e2;
        app.ix_objects = std::make_unique<ObjectIndex>(app.object_index_config());
        if (!app.ix_objects->open(e2)) { std::fprintf(stderr, "vm_api_server: object index unavailable for automatic indexing: %s\n", e2.c_str()); app.ix_objects.reset(); }
        else {
            const auto& A = app.cfg.auto_objects;
            ObjectIndexerConfig ic;
            ic.live_scan = A.live_scan; ic.class_ids = A.class_ids; ic.min_confidence = A.min_confidence; ic.max_objects_per_frame = A.max_objects_per_frame;
            ic.min_box_px = A.min_box_px; ic.frames_per_minute = A.frames_per_minute; ic.queue_depth = A.queue_depth;
            ic.max_backfill_frames = A.max_backfill_frames; ic.backfill_pause_ms = A.backfill_pause_ms;
            std::vector<IndexerSource> srcs;
            if (A.camera_enabled) {          // the camera store is written by Argus and may not exist yet at boot: the source opens it lazily
                app.ix_reader = std::make_unique<VisualMemoryReader>(ReaderConfig{app.cfg.storage_root});
                app.ix_cam_src = std::make_unique<CameraObjectSource>(*app.ix_reader);
                srcs.push_back(IndexerSource{app.ix_cam_src.get(), A.live_scan, A.frames_per_minute, A.queue_depth});
            }
            if (A.display_enabled && app.disp_src) srcs.push_back(IndexerSource{app.disp_src.get(), A.display_live_scan, A.display_frames_per_minute, A.display_queue_depth});
            else if (A.display_enabled) std::fprintf(stderr, "vm_api_server: display object indexing requested but Proof of Play is not enabled: skipped\n");
            if (srcs.empty()) { std::fprintf(stderr, "vm_api_server: automatic object indexing enabled but no frame source is enabled\n"); app.ix_objects.reset(); }
            else {
                // ONE worker, ONE detector context and ONE embedding provider serve every source (no duplicate models)
                app.indexer = std::make_unique<ObjectIndexer>(ic, *app.ix_objects, srcs,
                    [&app](std::string& why) -> std::shared_ptr<EmbeddingProvider> { auto p = app.get_provider(why); app.last_search_ms = steady_ms(); return p; },
                    [&app](std::string& why) { return make_detector(app, why); });
                app.indexer->start();
                std::fprintf(stderr, "vm_api_server: automatic object indexing enabled (sources=%zu classes=%zu camera_live=%d display_live=%d conf>=%.2f)\n", srcs.size(), A.class_ids.size(),
                             A.camera_enabled && A.live_scan, A.display_enabled && A.display_live_scan, A.min_confidence);
            }
        }
    }

    if (app.cfg.configured && app.cfg.faces.enabled) {                          // Face Similarity Search (display frames only; disabled unless configured)
        const auto& F = app.cfg.faces;
        app.face_backend = app.face_backend_override.empty() ? F.backend : app.face_backend_override;
        FaceIndexConfig fc;
        fc.root_directory = F.storage_root.empty() ? app.cfg.storage_root + "/faces" : F.storage_root;
        fc.embedding_retention_hours = F.embedding_retention_hours; fc.crop_retention_hours = F.crop_retention_hours; fc.max_faces = F.max_faces;
        fc.max_crop_bytes = F.max_crop_mb << 20; fc.allow_real_biometrics = F.allow_real_biometrics; fc.max_observation_age_hours = F.max_observation_age_hours;
        app.face_index = std::make_unique<FaceIndex>(fc);
        std::string fe;
        if (!app.face_index->open(fe)) { app.face_reason = "faces.db could not be opened: " + fe; std::fprintf(stderr, "vm_api_server: %s\n", app.face_reason.c_str()); app.face_index.reset(); }
        else {
            app.face_purger = std::make_unique<SessionPurger>(app.face_index.get(), app.pop ? &app.pop->store() : nullptr, fc.root_directory + "/purge");
            const int rec = app.face_purger->recover(face_evidence_policy(app));                 // roll forward a purge that a restart interrupted
            if (rec > 0) std::fprintf(stderr, "vm_api_server: face purge: completed %d interrupted session purge(s) from the journal\n", rec);
        }
        if (app.face_index) {
            RetentionSettings rs; rs.face_embedding_hours = F.embedding_retention_hours; rs.face_crop_hours = F.crop_retention_hours; rs.face_max_age_from_capture_hours = F.max_observation_age_hours;
            rs.pop_history_jpeg_hours = app.cfg.pop.history.jpeg_retention_days * 24; rs.pop_history_meta_hours = app.cfg.pop.history.metadata_retention_days * 24; rs.pop_checkpoint_image_hours = app.cfg.pop.evidence_retention_days * 24;
            for (const auto& f : check_retention_consistency(rs)) std::fprintf(stderr, "vm_api_server: face retention warning: %s\n", f.c_str());
        }
        if (!app.face_index) {}
        else if (!app.disp_src) { app.face_reason = "Proof of Play is not enabled: there are no display frames to index"; std::fprintf(stderr, "vm_api_server: face search: %s\n", app.face_reason.c_str()); }
#ifdef ARGUS_TEST_BACKENDS
        // "fake-real" is a TEST-ONLY backend (only in a build with ENABLE_TEST_BACKENDS, reachable only through the --face-backend command-line option, never from the configuration file):
        // synthetic models that identify themselves as REAL (is_mock false, a file hash), so the approval / hash-allow-list / release behaviour of the real path can be tested on a host. It reads no model file.
        else if (app.face_backend == "mock" || (app.face_backend == "fake-real" && !app.face_backend_override.empty())) {
            const bool fake_real = app.face_backend == "fake-real";
#else
        else if (app.face_backend == "mock") {
            const bool fake_real = false;
#endif
            FaceIndexerConfig xc; xc.live_scan = F.live_scan; xc.session_filter = F.session_filter; xc.session_prefixes = F.session_prefixes; xc.approved_detector_sha256 = F.approved_detector_sha256; xc.approved_embedder_sha256 = F.approved_embedder_sha256; xc.max_model_load_attempts = F.max_model_load_attempts; xc.model_load_backoff_ms = F.model_load_backoff_ms; xc.frames_per_minute = F.frames_per_minute; xc.queue_depth = F.queue_depth; xc.max_backfill_frames = F.max_backfill_frames; xc.max_pending_per_session = F.max_pending_per_session; xc.max_tracked_sessions = F.max_tracked_sessions; xc.stale_ttl_s = F.stale_ttl_s; xc.discovery_interval_ms = F.discovery_interval_ms; xc.discover_batch = F.discover_batch; xc.legacy_newest_first_scan = F.legacy_newest_first_scan; xc.slow_frame_ms = F.slow_frame_ms; xc.discovery_floor_lag_s = F.discovery_floor_lag_s; xc.discovery_overlap_s = F.discovery_overlap_s;
            xc.backfill_pause_ms = F.backfill_pause_ms; xc.housekeeping_interval_s = F.housekeeping_interval_s; xc.idle_unload_s = F.idle_unload_s; xc.max_attempts = F.max_attempts; xc.vacuum_min_interval_s = F.vacuum_min_interval_s; xc.vacuum_min_free_ratio = F.vacuum_min_free_ratio; xc.vacuum_min_free_bytes = F.vacuum_min_free_mb << 20;
            xc.quality.min_face_px = F.min_face_px; xc.quality.min_det_score = F.min_det_score; xc.quality.min_sharpness = F.min_sharpness; xc.quality.max_faces_per_frame = F.max_faces_per_frame;
            const int dim = F.mock_dimension;
            xc.real_models = fake_real;
            app.face_indexer = std::make_unique<FaceIndexer>(xc, *app.face_index, *app.disp_src,
                [fake_real](std::string&) {
#ifdef ARGUS_TEST_BACKENDS
                    if (fake_real) return std::shared_ptr<FaceDetector>(std::make_shared<TestOnlyFakeRealDetector>());
#endif
                    (void)fake_real; return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); },
                std::shared_ptr<FaceAligner>(make_similarity_aligner()),
                [dim, fake_real](std::string&) {
#ifdef ARGUS_TEST_BACKENDS
                    if (fake_real) return std::shared_ptr<FaceEmbedder>(std::make_shared<TestOnlyFakeRealEmbedder>(dim));
#endif
                    (void)fake_real; return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(dim)); });
            app.face_indexer->start();
            app.face_reason = fake_real ? "TEST-ONLY fake-real backend (synthetic models that identify as real; for the approval tests)" : "SYNTHETIC test pipeline (marker-frame detector + mock embedder): not a face-recognition model";
            std::fprintf(stderr, "vm_api_server: face search enabled with the SYNTHETIC mock backend (live_scan=%d)\n", F.live_scan);
        }
#ifdef ARGUS_FACE_MODELS
        else if (app.face_backend == "rknn" || app.face_backend == "rknn-yunet") {     // real models: loaded lazily on first use / first frame, own RKNN contexts, never Argus' context. "rknn-yunet" = YuNet 2026may FP16 (640x384, symmetric 12 px padding of 640x360 display frames) + SFace FP16; "rknn" = RetinaFace + SFace
            FaceIndexerConfig xc; xc.live_scan = F.live_scan; xc.session_filter = F.session_filter; xc.session_prefixes = F.session_prefixes; xc.approved_detector_sha256 = F.approved_detector_sha256; xc.approved_embedder_sha256 = F.approved_embedder_sha256; xc.max_model_load_attempts = F.max_model_load_attempts; xc.model_load_backoff_ms = F.model_load_backoff_ms; xc.frames_per_minute = F.frames_per_minute; xc.queue_depth = F.queue_depth; xc.max_backfill_frames = F.max_backfill_frames; xc.max_pending_per_session = F.max_pending_per_session; xc.max_tracked_sessions = F.max_tracked_sessions; xc.stale_ttl_s = F.stale_ttl_s; xc.discovery_interval_ms = F.discovery_interval_ms; xc.discover_batch = F.discover_batch; xc.legacy_newest_first_scan = F.legacy_newest_first_scan; xc.slow_frame_ms = F.slow_frame_ms; xc.discovery_floor_lag_s = F.discovery_floor_lag_s; xc.discovery_overlap_s = F.discovery_overlap_s;
            xc.backfill_pause_ms = F.backfill_pause_ms; xc.housekeeping_interval_s = F.housekeeping_interval_s; xc.idle_unload_s = F.idle_unload_s; xc.max_attempts = F.max_attempts; xc.vacuum_min_interval_s = F.vacuum_min_interval_s; xc.vacuum_min_free_ratio = F.vacuum_min_free_ratio; xc.vacuum_min_free_bytes = F.vacuum_min_free_mb << 20;
            xc.quality.min_face_px = F.min_face_px; xc.quality.min_det_score = F.min_det_score; xc.quality.min_sharpness = F.min_sharpness; xc.quality.max_faces_per_frame = F.max_faces_per_frame;
            xc.real_models = true;                       // nothing is read or loaded while allow_real_biometrics is false
            const std::string base = app.base_dir;
            auto resolve = [base](const std::string& p) { return p.rfind('/', 0) == 0 || base.empty() ? p : base + "/" + p; };
            const std::string dpath = resolve(F.detector_model), epath = resolve(F.embedder_model);
            const int dcore = F.detector_npu_core, ecore = F.embedder_npu_core;
            const auto dappr = F.approved_detector_sha256, eappr = F.approved_embedder_sha256;
            const bool use_yunet = app.face_backend == "rknn-yunet";
            RetinaDetectorConfig rc; rc.mode = F.detector_mode == "tiles" ? RetinaDetectorConfig::Mode::Tiles : RetinaDetectorConfig::Mode::Whole; rc.tile_overlap = F.tile_overlap; rc.swap_rb = F.detector_channel_order == "bgr";
            app.face_indexer = std::make_unique<FaceIndexer>(xc, *app.face_index, *app.disp_src,
                [dpath, dcore, dappr, rc, use_yunet](std::string& why) -> std::shared_ptr<FaceDetector> {
                    if (use_yunet) {       // same hash gate (before rknn_init), same NPU core pinning, fixed 640x384 model; Weston 640x360 frames are centred with 12 px zero bars as validated in Stage B
                        auto y = std::make_shared<argus_faces::RknnYuNetRunner>(argus_faces::RknnOptions{dpath, dcore, dappr});
                        if (!y->init()) { why = "YuNet failed to load: " + y->last_error(); return nullptr; }
                        return std::make_shared<YuNetFaceDetector>(y, YuNetDecodeConfig{}, false, YuNetPad::Symmetric);
                    }
                    auto r = std::make_shared<argus_faces::RknnRetinaRunner>(argus_faces::RknnOptions{dpath, dcore, dappr});
                    if (!r->init()) { why = "RetinaFace failed to load: " + r->last_error(); return nullptr; }
                    return std::make_shared<RetinaFaceDetector>(r, rc);
                },
                std::shared_ptr<FaceAligner>(make_similarity_aligner()),
                [epath, ecore, eappr](std::string& why) -> std::shared_ptr<FaceEmbedder> {
                    auto r = std::make_shared<argus_faces::RknnSFaceRunner>(argus_faces::RknnOptions{epath, ecore, eappr});
                    if (!r->init()) { why = "SFace failed to load: " + r->last_error(); return nullptr; }
                    return std::make_shared<SFaceEmbedder>(r);
                });
            app.face_indexer->start();
            app.face_reason = use_yunet ? "real RKNN backend (YuNet 2026may + SFace 2021dec, FP16); models are loaded lazily; real face embeddings are persisted only if allow_real_biometrics is true and both file hashes are approved" : "real RKNN backend (RetinaFace + SFace); models are loaded lazily; real face embeddings are persisted only if allow_real_biometrics is true";
            std::fprintf(stderr, "vm_api_server: face search enabled with the RKNN backend (detector=%s embedder=%s mode=%s allow_real_biometrics=%d)\n", dpath.c_str(), epath.c_str(), F.detector_mode.c_str(), F.allow_real_biometrics);
        }
#endif
#ifdef ARGUS_FACE_ONNX_HOST
        // HOST-ONLY real-model backend (option ENABLE_FACE_ONNX_HOST, never in a player package): YuNet + SFace ONNX graphs through OpenCV dnn. Same gates as "rknn": nothing is read or loaded while
        // allow_real_biometrics is false, the file hash is checked against approved_*_sha256 BEFORE the graph is parsed, real and mock embeddings live in different model spaces (faces.db).
        else if (app.face_backend == "onnx-host") {
            FaceIndexerConfig xc; xc.live_scan = F.live_scan; xc.session_filter = F.session_filter; xc.session_prefixes = F.session_prefixes; xc.approved_detector_sha256 = F.approved_detector_sha256; xc.approved_embedder_sha256 = F.approved_embedder_sha256; xc.max_model_load_attempts = F.max_model_load_attempts; xc.model_load_backoff_ms = F.model_load_backoff_ms; xc.frames_per_minute = F.frames_per_minute; xc.queue_depth = F.queue_depth; xc.max_backfill_frames = F.max_backfill_frames; xc.max_pending_per_session = F.max_pending_per_session; xc.max_tracked_sessions = F.max_tracked_sessions; xc.stale_ttl_s = F.stale_ttl_s; xc.discovery_interval_ms = F.discovery_interval_ms; xc.discover_batch = F.discover_batch; xc.legacy_newest_first_scan = F.legacy_newest_first_scan; xc.slow_frame_ms = F.slow_frame_ms; xc.discovery_floor_lag_s = F.discovery_floor_lag_s; xc.discovery_overlap_s = F.discovery_overlap_s;
            xc.backfill_pause_ms = F.backfill_pause_ms; xc.housekeeping_interval_s = F.housekeeping_interval_s; xc.idle_unload_s = F.idle_unload_s; xc.max_attempts = F.max_attempts; xc.vacuum_min_interval_s = F.vacuum_min_interval_s; xc.vacuum_min_free_ratio = F.vacuum_min_free_ratio; xc.vacuum_min_free_bytes = F.vacuum_min_free_mb << 20;
            xc.quality.min_face_px = F.min_face_px; xc.quality.min_det_score = F.min_det_score; xc.quality.min_sharpness = F.min_sharpness; xc.quality.max_faces_per_frame = F.max_faces_per_frame;
            xc.real_models = true;
            const std::string base = app.base_dir;
            auto resolve = [base](const std::string& p) { return p.rfind('/', 0) == 0 || base.empty() ? p : base + "/" + p; };
            const std::string dpath = resolve(F.detector_model), epath = resolve(F.embedder_model);
            auto ends_onnx = [](const std::string& p) { return p.size() > 5 && p.compare(p.size() - 5, 5, ".onnx") == 0; };
            struct stat sd{}, se{};
            if (!ends_onnx(dpath) || !ends_onnx(epath)) {
                app.face_reason = "onnx-host backend refused: visual_memory.faces.detector_model and embedder_model must name .onnx files (the defaults are the RKNN models); no model is loaded";
                std::fprintf(stderr, "vm_api_server: face search: %s\n", app.face_reason.c_str());
            } else if (::stat(dpath.c_str(), &sd) != 0 || ::stat(epath.c_str(), &se) != 0) {
                app.face_reason = std::string("onnx-host backend refused: model file not found (") + (::stat(dpath.c_str(), &sd) != 0 ? dpath : epath) + "); no model is loaded";
                std::fprintf(stderr, "vm_api_server: face search: %s\n", app.face_reason.c_str());
            } else {
                const auto dappr = F.approved_detector_sha256, eappr = F.approved_embedder_sha256;
                app.face_indexer = std::make_unique<FaceIndexer>(xc, *app.face_index, *app.disp_src,
                    [dpath, dappr](std::string& why) -> std::shared_ptr<FaceDetector> {
                        auto r = std::make_shared<argus_faces::OnnxHostYuNetRunner>(argus_faces::OnnxHostOptions{dpath, dappr, 640, 640});
                        if (!r->init()) { why = "YuNet failed to load: " + r->last_error(); return nullptr; }
                        return std::make_shared<YuNetFaceDetector>(r);
                    },
                    std::shared_ptr<FaceAligner>(make_similarity_aligner()),
                    [epath, eappr](std::string& why) -> std::shared_ptr<FaceEmbedder> {
                        auto r = std::make_shared<argus_faces::OnnxHostSFaceRunner>(argus_faces::OnnxHostOptions{epath, eappr, 112, 112});
                        if (!r->init()) { why = "SFace failed to load: " + r->last_error(); return nullptr; }
                        return std::make_shared<SFaceEmbedder>(r);
                    });
                app.face_indexer->start();
                app.face_reason = "HOST real ONNX backend (YuNet + SFace through OpenCV dnn); models are loaded lazily; real face embeddings are persisted only if allow_real_biometrics is true and both file hashes are approved";
                std::fprintf(stderr, "vm_api_server: face search enabled with the HOST ONNX backend (detector=%s embedder=%s allow_real_biometrics=%d)\n", dpath.c_str(), epath.c_str(), F.allow_real_biometrics);
            }
        }
#endif
        else {
            app.face_reason = "face models are not available in this build (backend '" + app.face_backend + "'; the real backend needs ENABLE_FACE_MODELS and an approved SFace model; 'onnx-host' needs a host build with ENABLE_FACE_ONNX_HOST); see docs/FACE_SEARCH_MODELS.md";
            std::fprintf(stderr, "vm_api_server: face search: %s\n", app.face_reason.c_str());
        }
    }

    int ls = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);                       // loopback ONLY
    if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(ls, 16) != 0) {
        std::perror("vm_api_server: bind/listen"); return 1;
    }
    std::fprintf(stderr, "vm_api_server: 127.0.0.1:%d configured=%d search=%d config=%s\n", port,
                 app.cfg.configured, app.cfg.vector_search && app.cfg.embedding, app.cfg.config_path.c_str());

    // Config changes need no root shell: when the config file changes (and is valid JSON) this process finishes its work and re-executes itself in
    // place (same PID, so the start script's pidfile stays valid). The bridge child is stopped first. A half-written or invalid file is ignored.
    struct stat st0{}; const bool have_cfg = !cfg_path.empty() && ::stat(cfg_path.c_str(), &st0) == 0;
    int64_t seen_mtime_ns = have_cfg ? st0.st_mtim.tv_sec * 1000000000LL + st0.st_mtim.tv_nsec : 0; off_t seen_size = have_cfg ? st0.st_size : 0;
    std::thread janitor([&] {
        int tick = 0;
        while (!g_stop) {
            for (int i = 0; i < 10 && !g_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (++tick % 5 == 0) app.maybe_unload();
            if (tick % 300 == 150 && app.cfg.configured && app.cfg.objects_enabled) object_housekeeping(app);          // every ~5 min
            if (!no_reexec && have_cfg && tick % 2 == 0) {                              // every 2 s
                struct stat st{};
                if (::stat(cfg_path.c_str(), &st) == 0 && (st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec != seen_mtime_ns || st.st_size != seen_size)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1500));      // let a copy finish
                    struct stat st2{};
                    if (::stat(cfg_path.c_str(), &st2) == 0 && st2.st_size == st.st_size) {
                        bool valid = false;
                        try { std::ifstream f(cfg_path); json::parse(f, nullptr, true, true); valid = true; } catch (...) {}
                        seen_mtime_ns = st2.st_mtim.tv_sec * 1000000000LL + st2.st_mtim.tv_nsec; seen_size = st2.st_size;
                        if (valid) { std::fprintf(stderr, "vm_api_server: configuration changed, restarting in place\n"); g_reexec = true; g_stop = true; }
                        else std::fprintf(stderr, "vm_api_server: configuration changed but is not valid JSON yet; keeping the running configuration\n");
                    }
                }
            }
        }
    });
    while (!g_stop) {
        pollfd p{ls, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0) continue;
        int fd = ::accept(ls, nullptr, nullptr);
        if (fd < 0) continue;
        if (g_conn.load() >= kMaxConn) { send_response(fd, jerr(503, "busy", "too many connections")); ::close(fd); continue; }
        ++g_conn;
        std::thread([&app, fd] { serve_conn(app, fd); }).detach();
    }
    ::close(ls);
    janitor.join();
    if (app.indexer) app.indexer->stop();                                   // an in-flight frame finishes; nothing is left half-written
    if (app.face_indexer) app.face_indexer->stop();
    if (app.pop) app.pop->stop();
    if (app.display) app.display->stop();
    if (app.bridge) app.bridge->stop();
    for (int i = 0; i < 50 && g_conn.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (g_reexec.load()) {                                                  // new configuration: start again from scratch with the same arguments
        app.face_indexer.reset(); app.face_index.reset(); app.indexer.reset(); app.ix_cam_src.reset(); app.disp_src.reset(); app.ix_objects.reset(); app.ix_reader.reset(); app.pop.reset(); app.display.reset(); app.bridge.reset();
        std::vector<char*> av; for (int i = 0; i < argc; ++i) av.push_back(argv[i]); av.push_back(nullptr);
        ::execv("/proc/self/exe", av.data());
        std::perror("vm_api_server: re-exec failed");
        return 1;
    }
    return 0;
}
