// SPDX-License-Identifier: MIT
// Isolated XT5 NPU smoke test for Face Search: the model-independent CORE (no RKNN call in this file, so it is unit-tested on the host with stub runners).
//
//   approved static JPEG (640x360 composite) -> YuNetFaceDetector (fixed 640x384 RKNN) -> FaceAligner -> SFace RKNN -> validate/normalise
//   compared against a reference produced on the host by scripts/face/make_npu_reference.py from the approved ONNX models.
//
// It reads NO database, writes NO database, never opens faces.db / pop.db / the camera and never touches an Argus RKNN context. Its only output is one JSON report.
// Everything numeric that is compared is reported; the pass/fail thresholds are PROPOSED (docs/FACE_RKNN_CONVERSION_READINESS.md) and are for owner confirmation.
#ifndef ARGUS_TOOLS_FACE_NPU_SMOKE_CORE_H
#define ARGUS_TOOLS_FACE_NPU_SMOKE_CORE_H

#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_models.h"
#include "visualmemory/face_pipeline.h"
#include "visualmemory/face_yunet.h"

#include <3rdparty/nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace argus_npu_smoke {

constexpr int kYuNetInW = 640, kYuNetInH = 384;     // fixed RKNN geometry for 640x360 display frames (symmetric placement: 12 px zero padding top and bottom, identical to the host reference make_npu_reference.py)

struct Thresholds {                                 // PROPOSED, owner to confirm
    double box_iou_min = 0.90;
    double landmark_px_max = 2.0;
    double score_delta_max = 0.05;
    double embedding_cosine_min = 0.999;            // device embedding vs ONNX embedding of the same face
    double pair_delta_max = 0.02;                   // |cosine(device_i,device_j) - cosine(onnx_i,onnx_j)|
    double kendall_tau_min = 0.98;                  // ranking agreement of the pairwise similarities
    float  match_iou = 0.30f;                       // a device face and a reference face are "the same face" above this IoU
    float  must_match_score = 0.60f;                // an unmatched face scoring at least this is a failure (below it: reported only)
};

struct ManifestModel { std::string path, sha256, onnx_source_sha256; };
struct Manifest {
    ManifestModel yunet, sface;
    std::string images_dir, reference_path, report_path;
    std::string approval_reference;                 // text identifying the written model-use / media approval (copied into the report, never interpreted)
    int npu_core = 2;                               // Face Search core; anything else is refused by the tool
    int repeat = 5;                                 // timed runs per image after one warm-up run
    bool load(const std::string& path, std::string& err);
};

struct RefFace {
    int box[4] = {0, 0, 0, 0}; float score = 0; float lm[5][2] = {};
    bool accepted = false; std::string reject_reason; std::vector<float> embedding;     // normalised, only when accepted
};
struct RefImage { std::string file, sha256; int width = 0, height = 0; std::vector<RefFace> faces; };
struct Reference {
    std::string yunet_onnx_sha256, sface_onnx_sha256; int dim = 0;
    std::vector<RefImage> images;
    bool load(const std::string& path, std::string& err);
};

struct Stat { double p50 = 0, p95 = 0, max = 0; size_t n = 0; };
Stat stat_of(std::vector<double> v);
double box_iou(const int a[4], const int b[4]);
// Kendall tau-a over paired values (ties count 0); 1 when fewer than 2 pairs (nothing to rank).
double kendall_tau(const std::vector<double>& a, const std::vector<double>& b);

struct ImageBytes { std::string file, sha256; std::vector<uint8_t> jpeg; };

struct RunResult {
    bool pass = false; std::vector<std::string> failures;       // empty when pass
    nlohmann::json report;
};

// Runs the whole comparison. `det_runner` / `emb_runner` are the RKNN (or stub) runners already initialised and hash-gated by the caller. `images` are the approved files
// (their SHA-256 must equal the reference's, else that image fails). The report contains models, thresholds, per-image faces with device-vs-ONNX numbers, latency per stage,
// pairwise matrix agreement and the verdict.
RunResult run_smoke(const Manifest& m, const Reference& ref, const Thresholds& th, const std::vector<ImageBytes>& images,
                    std::shared_ptr<visualmemory::YuNetRunner> det_runner, std::shared_ptr<visualmemory::FaceEmbedRunner> emb_runner);

// Generated self-test (NO file, NO face, NO weights): analytic YuNet tensors + a deterministic embedder; proves the comparison logic and the non-finite / mismatch rejection.
RunResult run_self_test();

} // namespace argus_npu_smoke

#endif
