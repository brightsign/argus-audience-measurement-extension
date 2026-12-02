// SPDX-License-Identifier: MIT
// FaceAnalyzer: the stateless part of face indexing, shared by the FaceIndexer worker and the dashboard API.
//   stored JPEG -> decode -> FaceDetector -> quality gate -> FaceAligner -> sharpness gate -> FaceEmbedder -> (crop JPEG)
// Every rejected observation keeps its stable reason code, so exclusions are reported, never silently dropped. The default quality limits are
// PROVISIONAL and uncalibrated: they must be calibrated on approved evaluation media before any accuracy statement is made.
#ifndef VISUALMEMORY_FACE_PIPELINE_H
#define VISUALMEMORY_FACE_PIPELINE_H

#include "visualmemory/face_index.h"
#include "visualmemory/face_interfaces.h"

#include <cstdint>
#include <string>
#include <vector>

namespace visualmemory {

// Stable rejection reason codes (also the keys of face_frame_progress.reject_reasons).
namespace face_reject {
constexpr const char* kLowScore = "low_detection_score";
constexpr const char* kTooSmall = "face_too_small";
constexpr const char* kNotAlignable = "not_alignable";
constexpr const char* kBlurred = "too_blurred";
constexpr const char* kEmbedFailed = "embedding_failed";
constexpr const char* kNoFaceInRoi = "no_face_in_selection";
constexpr const char* kInvalidDetection = "invalid_detection";   // non-finite / degenerate box, score or landmarks from the detector
}

struct FaceQualityConfig {
    float min_det_score = 0.60f;       // faces scoring below this are rejected ("low_detection_score") and reported
    float min_report_score = 0.25f;    // detections below this are not reported at all (noise)
    int   min_face_px = 40;            // shorter side of the detector box in stored-image pixels
    float min_sharpness = 8.0f;        // variance of the Laplacian of the central half of the aligned grey face; below = "too_blurred"
    int   max_faces_per_frame = 8;     // the most confident faces are examined; the rest are ignored (not counted as rejected)
    bool  make_crops = true;
    int   crop_max_side = 160;
    float crop_margin = 0.25f;         // box enlarged by this fraction on each side for the stored crop
};

struct FaceObservation {
    DetectedFace face;                 // box + landmarks in stored-image pixels
    bool accepted = false;
    std::string reject_reason;         // stable code when !accepted
    std::string reject_detail;         // human-readable detail (e.g. why the alignment failed)
    FaceQuality quality;
    AlignedFace aligned;               // set when alignment succeeded
    std::vector<float> embedding;      // set when accepted (raw model output)
    std::vector<uint8_t> crop_jpeg; int crop_width = 0, crop_height = 0;
};

struct FaceAnalysis {
    int image_width = 0, image_height = 0;
    std::vector<FaceObservation> faces;
    double decode_ms = 0, detect_ms = 0, align_ms = 0, embed_ms = 0, crop_ms = 0;   // crop_ms: cropping + JPEG-encoding the accepted faces
    int embeds = 0;
    int invalid_embeddings = 0;        // embedder outputs refused (wrong dimension, NaN/Inf, zero norm): the face is rejected as embedding_failed, never usable or stored
    int invalid_detections = 0;        // detector outputs refused (non-finite or degenerate box / landmarks / score)
    int accepted() const { int n = 0; for (const auto& f : faces) n += f.accepted ? 1 : 0; return n; }
    int rejected() const { return static_cast<int>(faces.size()) - accepted(); }
};

class FaceAnalyzer {
public:
    // The three components must outlive the analyzer; one analyzer is used by one thread at a time.
    FaceAnalyzer(FaceDetector& det, FaceAligner& aligner, FaceEmbedder& emb, FaceQualityConfig q = {})
        : det_(det), al_(aligner), emb_(emb), q_(q) {}
    const FaceQualityConfig& quality_config() const { return q_; }

    enum class Status { Ok, DecodeFailed, DetectorFailed, NotReady };
    // Detects, gates, aligns and embeds every face of the JPEG. `embed` = false skips the embedding (box preview only).
    Status analyze_jpeg(const std::vector<uint8_t>& jpeg, FaceAnalysis& out, std::string& err, bool embed = true);
    // Query for a manually drawn ROI: the detector runs on the ROI (enlarged by a margin); a face is accepted only when a detectable,
    // alignable face of acceptable quality lies in it. Otherwise the observation carries the explicit rejection (no_face_in_selection / quality code).
    // A face the user selected from the detected boxes is queried the same way, by its box.
    Status analyze_roi(const std::vector<uint8_t>& jpeg, const Roi& roi, FaceObservation& out, std::string& err);

private:
    FaceDetector& det_; FaceAligner& al_; FaceEmbedder& emb_; FaceQualityConfig q_;
};

// Sharpness measure used by the quality gate (exposed for tests): variance of the 4-neighbour Laplacian of the grey image.
float laplacian_variance(const std::vector<uint8_t>& rgb, int w, int h);

} // namespace visualmemory

#endif // VISUALMEMORY_FACE_PIPELINE_H
