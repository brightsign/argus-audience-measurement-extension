// SPDX-License-Identifier: MIT
// Real-model adapters for Face Search, written so that EVERYTHING except the NPU call is plain C++ that runs and is tested on the host:
//
//   RetinaFace (the RK3588 model already packaged for Argus, 320x320 input, 4,200 priors, 5 landmarks)
//     letterbox (Argus-identical geometry) -> RetinaRunner (the NPU call) -> decode (priors, variances, NMS, un-letterbox) -> DetectedFace list
//   SFace (OpenCV Zoo, MobileFaceNet trained with the SFace loss; 112x112 aligned RGB 0..255 in, 128-d float out)
//     AlignedFace -> FaceEmbedRunner (the NPU call) -> L2-normalised by FaceIndex
//
// The runners are the only RKNN-specific part (src/tools/face_models_rknn.cpp, compiled only for the player build, off by default). libvisualmemory never
// links RKNN and contains no third-party weights. Argus' own RetinaFace context, model and configuration are NOT touched: vm_api_server would create its
// own context from the same model file, exactly like its YOLOX-S and MobileNetV2 contexts.
#ifndef VISUALMEMORY_FACE_MODELS_H
#define VISUALMEMORY_FACE_MODELS_H

#include "visualmemory/face_interfaces.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace visualmemory {

// SHA-256 (hex) of a model file's bytes: the provenance recorded with every face model (faces.db) and checked against the approved file.
std::string face_model_sha256(const std::vector<uint8_t>& bytes);

// ================================================================================================ RetinaFace
struct RetinaPrior { float cx = 0, cy = 0, w = 0, h = 0; };      // normalised to the model input (the layout of Argus' BOX_PRIORS_320)
// Anchors of RetinaFace-MobileNet0.25: strides {8,16,32}, min sizes {{16,32},{64,128},{256,512}}, no clipping. 4,200 for a 320x320 input.
std::vector<RetinaPrior> retina_priors(int input_size);

// Letterbox geometry, identical to Argus' convert_image_with_letterbox(): scale = min(dst/src), resized width forced to a multiple of 4 and height to an even
// number, the picture centred with an even offset. For a 640x360 Weston frame into 320x320: scale 0.5, resized 320x180, y_pad 70, x_pad 0.
struct Letterbox { float scale = 1.0f; int x_pad = 0, y_pad = 0, resize_w = 0, resize_h = 0; };
Letterbox argus_letterbox(int src_w, int src_h, int dst_w, int dst_h);
// Bilinear resize of `src` into the letterbox of a dst_w x dst_h RGB buffer filled with `bg` (Argus uses 114). The resampling filter is not bit-identical to Argus'
// RGA / C resize (documented difference); the geometry is.
bool letterbox_rgb(const ImageView& src, const Letterbox& lb, int dst_w, int dst_h, uint8_t bg, std::vector<uint8_t>& out);

struct RetinaDecodeConfig {
    float conf_threshold = 0.10f;      // Argus CONF_THRESHOLD: candidates below this are dropped before NMS
    float nms_threshold = 0.50f;       // Argus NMS_THRESHOLD
    float vis_threshold = 0.25f;       // Argus VIS_THRESHOLD: final minimum score
    int   max_faces = 128;
};
// Raw network outputs, as Argus reads them: loc [n,4], scores [n,2] (index 1 = face), landms [n,10]; n = number of priors.
struct RetinaTensors { const float* loc = nullptr; const float* scores = nullptr; const float* landms = nullptr; size_t n = 0; };
// Decodes boxes and landmarks like Argus' post_process_retinaface (variances 0.1 / 0.2, NMS with the +1 pixel convention on source-scaled boxes), then maps
// them from the letterboxed input back into the SOURCE image: (x * model_w - x_pad) / scale, boxes clamped to the picture area of the letterbox and then to
// the source image (Argus clamps to the whole 320x320 input), landmarks kept as unclamped floats (clamping would distort the face geometry). Sorted by score.
std::vector<DetectedFace> retina_decode(const RetinaTensors& t, const std::vector<RetinaPrior>& priors, int model_w, int model_h, const Letterbox& lb,
                                        int src_w, int src_h, const RetinaDecodeConfig& cfg);

// The NPU call: one 320x320 RGB NHWC uint8 input in, the three float outputs out. Implemented over RKNN on the player; mocked on the host.
class RetinaRunner {
public:
    virtual ~RetinaRunner() = default;
    virtual bool ready() const = 0;
    virtual std::string last_error() const = 0;
    virtual FaceModelId id() const = 0;                    // model name, version and the SHA-256 of the model file actually loaded
    virtual int input_size() const { return 320; }
    virtual bool is_mock() const { return false; }
    virtual bool run(const uint8_t* rgb_nhwc, std::vector<float>& loc, std::vector<float>& scores, std::vector<float>& landms) = 0;
    virtual double last_latency_ms() const { return 0.0; }
};

struct RetinaDetectorConfig {
    enum class Mode { Whole, Tiles };
    Mode  mode = Mode::Whole;                               // whole: one letterboxed inference per frame (default); tiles: native-scale windows, several inferences
    int   tile_overlap = 48;                                // pixels shared by neighbouring tiles
    bool  drop_border_faces = true;                         // tiles: faces touching an internal tile border are cut and are left to the neighbour tile
    // Channel order fed to the network. false = RGB, exactly what Argus feeds its own RetinaFace. The upstream model was trained on BGR images with a (104,117,123) mean (baked into
    // the RKNN), so BGR may match the training better: which order detects better is a measurement to make on approved media (docs/FACE_VALIDATION_PROCEDURES.md), not an assumption.
    bool  swap_rb = false;
    RetinaDecodeConfig decode;
};

class RetinaFaceDetector : public FaceDetector {
public:
    RetinaFaceDetector(std::shared_ptr<RetinaRunner> runner, RetinaDetectorConfig cfg = {});
    bool ready() const override { return runner_ && runner_->ready(); }
    std::string last_error() const override { return runner_ ? runner_->last_error() : std::string("no runner"); }
    FaceModelId id() const override { return runner_ ? runner_->id() : FaceModelId{}; }
    std::string mode_tag() const override;
    bool is_mock() const override { return runner_ && runner_->is_mock(); }
    bool detect(const ImageView& rgb, float min_score, std::vector<DetectedFace>& out) override;
    double last_latency_ms() const override { return last_ms_; }
    int last_inference_count() const { return last_inferences_; }
    // Tile origins (x, y) for an image, exposed for tests and for the feasibility study. Empty when tiling does not apply (image smaller than one tile).
    static std::vector<std::pair<int, int>> tile_origins(int w, int h, int tile, int overlap);

private:
    std::shared_ptr<RetinaRunner> runner_;
    RetinaDetectorConfig cfg_;
    std::vector<RetinaPrior> priors_;
    double last_ms_ = 0; int last_inferences_ = 0;
};

// ================================================================================================ SFace
// Input of the SFace ONNX graph, established by inspecting the graph (scripts/face/inspect_onnx_interface.py): `data` float32 [1,3,112,112], RGB, raw pixel values
// 0..255 (the graph subtracts 127.5 and multiplies by 1/128 itself), output `fc1` [1,128] float32 that is NOT L2-normalised (FaceIndex normalises it).
// Returns the NCHW float tensor (RGB channel order) of an aligned face: the reference form used for numerical comparisons against ONNX Runtime.
// The RKNN runner feeds the same pixels as uint8 NHWC (identical values, different layout).
bool sface_input_nchw(const AlignedFace& f, std::vector<float>& out);
constexpr int kSFaceInput = 112;
constexpr const char* kSFacePreprocessing = "sface-rgb-0to255-nchw112-v1";

class FaceEmbedRunner {
public:
    virtual ~FaceEmbedRunner() = default;
    virtual bool ready() const = 0;
    virtual std::string last_error() const = 0;
    virtual FaceModelId id() const = 0;                     // e.g. {"sface", "2021dec-fp16-rknn", sha256 of the .rknn file}
    virtual int output_dim() const = 0;                     // 128 for SFace
    virtual bool is_mock() const { return false; }
    virtual bool run(const AlignedFace& face, std::vector<float>& out) = 0;     // raw (un-normalised) feature
    virtual double last_latency_ms() const { return 0.0; }
};

class SFaceEmbedder : public FaceEmbedder {
public:
    explicit SFaceEmbedder(std::shared_ptr<FaceEmbedRunner> runner) : runner_(std::move(runner)) {}
    bool ready() const override { return runner_ && runner_->ready(); }
    std::string last_error() const override { return err_.empty() && runner_ ? runner_->last_error() : err_; }
    EmbeddingSpec spec() const override;
    int input_size() const override { return kSFaceInput; }
    bool is_mock() const override { return runner_ && runner_->is_mock(); }
    bool embed(const AlignedFace& face, std::vector<float>& out) override;
    double last_latency_ms() const override { return runner_ ? runner_->last_latency_ms() : 0.0; }

private:
    std::shared_ptr<FaceEmbedRunner> runner_;
    std::string err_;
};

// ---- test doubles for the runners (host) --------------------------------------------------------------------------------------------------
// Produces the three RetinaFace output tensors for a list of known faces (the inverse of retina_decode): lets the whole detector, the letterbox and the tiling be
// tested with analytic ground truth. Faces are given in the coordinates of the 320x320 input the runner receives.
struct SyntheticRetinaFace { float x = 0, y = 0, w = 0, h = 0, score = 0.9f; std::array<FacePoint, 5> landmarks{}; };
class MockRetinaRunner : public RetinaRunner {
public:
    using Fn = std::function<std::vector<SyntheticRetinaFace>(const uint8_t* rgb_nhwc, int calls)>;     // faces in the INPUT's pixel coordinates
    explicit MockRetinaRunner(Fn fn = {});
    bool ready() const override { return ready_; }
    std::string last_error() const override { return ready_ ? std::string{} : "mock runner not ready"; }
    FaceModelId id() const override { return {"mock_retinaface_runner", "1", "mock"}; }
    bool is_mock() const override { return true; }
    bool run(const uint8_t* rgb_nhwc, std::vector<float>& loc, std::vector<float>& scores, std::vector<float>& landms) override;
    void set_ready(bool r) { ready_ = r; }
    int calls = 0;
private:
    Fn fn_; bool ready_ = true; std::vector<RetinaPrior> priors_;
};

} // namespace visualmemory

#endif // VISUALMEMORY_FACE_MODELS_H
