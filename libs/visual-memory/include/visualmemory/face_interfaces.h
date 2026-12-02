// SPDX-License-Identifier: MIT
// Face Similarity Search (BrightSign display frames only): the model-independent interfaces.
//
//   stored display JPEG -> FaceDetector (boxes + 5 landmarks) -> FaceAligner (similarity transform to a fixed template)
//                       -> FaceEmbedder (identity vector) -> FaceIndex (faces.db)
//
// libvisualmemory contains NO model code and NO third-party weights. The intended detector is the RetinaFace RKNN model already used
// by Argus and the provisional embedder is OpenCV SFace; both would live in the Argus tree behind these interfaces (like YoloxDetector),
// exactly as the object detector does. Tests use the mock implementations below. The embedding dimension is NEVER assumed: it comes
// from FaceEmbedder::spec(), is stored with the model identity and is checked against every vector.
//
// A detector / embedder is used by ONE thread (the indexer worker or one API request at a time, serialised by the owner): the
// implementations need not be thread safe, but must not block for longer than one inference.
#ifndef VISUALMEMORY_FACE_INTERFACES_H
#define VISUALMEMORY_FACE_INTERFACES_H

#include "visualmemory/embedding_provider.h"
#include "visualmemory/types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace visualmemory {

struct FacePoint { float x = 0, y = 0; };

// One detected face in the pixels of the image given to detect(), origin top-left.
struct DetectedFace {
    int   x = 0, y = 0, w = 0, h = 0;
    float score = 0.0f;                            // detector score, NOT an identification probability
    std::array<FacePoint, 5> landmarks{};          // left eye, right eye, nose tip, left mouth corner, right mouth corner (image's left/right)
    bool  has_landmarks = false;
};

// Identity of a model used for provenance and compatibility (never assumed from a file name).
struct FaceModelId {
    std::string name, version, sha256;
};

class FaceDetector {
public:
    virtual ~FaceDetector() = default;
    virtual bool ready() const = 0;
    virtual std::string last_error() const = 0;
    virtual FaceModelId id() const = 0;
    // How the detector is applied (input geometry / tiling), part of the model identity stored with every face: e.g. "whole320" or "tiles320o48".
    // A different mode produces different boxes and landmarks, so it is a different (incompatible) pipeline version.
    virtual std::string mode_tag() const { return {}; }
    // True for test doubles: their output is synthetic and is never real biometric data.
    virtual bool is_mock() const { return false; }
    // Detects faces in a packed RGB24 image. `min_score` is applied by the detector; output is sorted by descending score.
    virtual bool detect(const ImageView& rgb, float min_score, std::vector<DetectedFace>& out) = 0;
    virtual double last_latency_ms() const { return 0.0; }
};

// Result of aligning one face to the embedder's input geometry.
struct AlignedFace {
    int width = 0, height = 0;                     // e.g. 112 x 112
    std::vector<uint8_t> rgb;                      // packed RGB24, width*height*3
    std::array<float, 6> transform{};              // 2x3 similarity transform source image -> aligned image: [a b tx; c d ty] row-major
    float scale = 0.0f;                            // transform scale (aligned pixels per source pixel)
    float rotation_deg = 0.0f;                     // rotation the alignment removed
};

class FaceAligner {
public:
    virtual ~FaceAligner() = default;
    virtual std::string name() const = 0;
    // Aligned image geometry (the embedder's input).
    virtual int output_size() const = 0;
    // false (reason set) when the landmarks are missing, degenerate or implausible: such a face is rejected, never guessed.
    virtual bool align(const ImageView& rgb, const DetectedFace& face, AlignedFace& out, std::string& why) const = 0;
};

class FaceEmbedder {
public:
    virtual ~FaceEmbedder() = default;
    virtual bool ready() const = 0;
    virtual std::string last_error() const = 0;
    // Model identity, preprocessing id and embedding dimension of the produced vectors (compatibility key).
    virtual EmbeddingSpec spec() const = 0;
    // Side of the square aligned image the model expects (e.g. 112).
    virtual int input_size() const = 0;
    virtual bool is_mock() const { return false; }
    // Embeds ONE aligned face (packed RGB24, input_size() x input_size()). Output may be un-normalised: the index normalises.
    virtual bool embed(const AlignedFace& face, std::vector<float>& out) = 0;
    virtual double last_latency_ms() const { return 0.0; }
};

// ---- real aligner (pure C++, no model): 5-point similarity transform onto the standard 112x112 template -------------------------
struct FaceAlignerConfig {
    int   output_size = 112;
    // Landmark plausibility (all rejections report their reason):
    float min_eye_distance_px = 8.0f;              // inter-ocular distance in source pixels
    float max_eye_tilt_deg = 60.0f;                // in-plane roll beyond which alignment is refused
    float max_outside_fraction = 0.35f;            // share of aligned pixels that fall outside the source image (face cut by the frame edge)
    float max_fit_residual = 0.35f;                // landmark fit error / eye distance: larger means an implausible landmark layout
};
std::unique_ptr<FaceAligner> make_similarity_aligner(const FaceAlignerConfig& cfg = {});

// ---- test doubles --------------------------------------------------------------------------------------------------------------
// Detector whose output is produced by a callback (default: no faces).
class MockFaceDetector : public FaceDetector {
public:
    using Fn = std::function<std::vector<DetectedFace>(const ImageView&)>;
    explicit MockFaceDetector(Fn fn = {}) : fn_(std::move(fn)) {}
    void set_ready(bool r) { ready_ = r; }
    void set_fail(bool f) { fail_ = f; }
    bool ready() const override { return ready_; }
    std::string last_error() const override { return fail_ ? "mock face detector failure" : std::string{}; }
    FaceModelId id() const override { return {"mock_face_detector", "1", "mock"}; }
    bool is_mock() const override { return true; }
    bool detect(const ImageView& img, float min_score, std::vector<DetectedFace>& out) override {
        out.clear(); ++calls;
        if (fail_ || !ready_) return false;
        if (fn_) for (const auto& f : fn_(img)) if (f.score >= min_score) out.push_back(f);
        return true;
    }
    int calls = 0;
private:
    Fn fn_; bool ready_ = true, fail_ = false;
};

// Embedder producing a deterministic vector of `dimension` from the aligned pixels (fixed pseudo-random projection of a
// downsampled copy). Visually similar aligned crops give similar vectors, which is enough to test storage, search and API code.
// IT IS NOT A FACE-RECOGNITION MODEL: similarities it produces say nothing about real face-recognition accuracy.
class MockFaceEmbedder : public FaceEmbedder {
public:
    explicit MockFaceEmbedder(int dimension = 128, int input_size = 112) : dim_(dimension), in_(input_size) {}
    void set_ready(bool r) { ready_ = r; }
    void set_fail(bool f) { fail_ = f; }
    bool ready() const override { return ready_; }
    std::string last_error() const override { return fail_ ? "mock face embedder failure" : std::string{}; }
    EmbeddingSpec spec() const override {
        EmbeddingSpec s; s.model_name = "mock_face_embedder"; s.model_version = "1"; s.dimension = dim_; s.dtype = "f32";
        s.preprocessing = "mock-pp1"; s.model_sha256 = "mock"; s.metric = "cosine"; return s;
    }
    int input_size() const override { return in_; }
    bool is_mock() const override { return true; }
    bool embed(const AlignedFace& face, std::vector<float>& out) override;
    int calls = 0;
private:
    int dim_, in_; bool ready_ = true, fail_ = false;
};

// Detector for SYNTHETIC test images only: a "face" is a square drawn with a 4 px magenta frame (R,B high, G low); the box is the frame's bounding
// box and the five landmarks sit at fixed fractions of it (eyes 0.30/0.70 x 0.38, nose 0.50 x 0.58, mouth corners 0.35/0.65 x 0.78). It lets the host
// pipeline, API and dashboard be exercised end to end without any real face. It is NOT a face detector and never sees a real face.
class SyntheticFaceDetector : public FaceDetector {
public:
    bool ready() const override { return true; }
    std::string last_error() const override { return {}; }
    FaceModelId id() const override { return {"synthetic_marker_detector", "1", "mock"}; }
    bool is_mock() const override { return true; }
    bool detect(const ImageView& img, float min_score, std::vector<DetectedFace>& out) override;
};

} // namespace visualmemory

#endif // VISUALMEMORY_FACE_INTERFACES_H
