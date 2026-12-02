// SPDX-License-Identifier: MIT
// YuNet (OpenCV Zoo face detector) adapter for Face Search: model-free C++ that is tested on the host with ANALYTIC tensors. The ONNX call itself is behind
// YuNetRunner (a host implementation over ONNX Runtime / OpenCV dnn is a separate, approval-gated piece). No weights, no third-party code here.
//
// Facts this file is built on (each verified from the OpenCV 4.x FaceDetectorYN source semantics and from a STATIC inspection of the ONNX graphs; the weights have never been run
// on a face, see docs/FACE_HOST_REAL_PIPELINE.md):
//   * face_detection_yunet_2023mar.onnx: input `input` float32 [1,3,640,640] (FIXED size); face_detection_yunet_2026may.onnx: [1,3,height,width] (dynamic). Neither graph contains a
//     mean/scale node at its start (first nodes are Conv/Relu): the network takes RAW 0..255 pixel values.
//   * Channel order: OpenCV feeds cv::dnn::blobFromImage(image_BGR, 1.0, size, mean 0, swapRB=false): the network input is BGR, 0..255, NCHW. Our ImageView is RGB, so it is swapped.
//   * Outputs per stride s in {8,16,32}: cls_s [1,A,1], obj_s [1,A,1], bbox_s [1,A,4], kps_s [1,A,10], A = (in_h/s)*(in_w/s), anchor index = row*cols + col.
//     score = sqrt(clamp(cls,0,1)*clamp(obj,0,1)); cx=(col+bbox0)*s; cy=(row+bbox1)*s; w=exp(bbox2)*s; h=exp(bbox3)*s; landmark n = ((kps[2n]+col)*s, (kps[2n+1]+row)*s).
//   * Landmark order = OpenCV's FaceDetectorYN order [right eye, left eye, nose, right mouth corner, left mouth corner]: the names are the SUBJECT's sides, so landmark 0 is the eye at the
//     IMAGE's left and landmark 1 the eye at the image's right. That is exactly our DetectedFace order (image's left/right) and the first row of the ArcFace/SFace template
//     (38.29, 51.70): no re-ordering is applied (OpenCV's FaceRecognizerSF::alignCrop feeds the same order into the same template). Tests assert this on analytic faces.
//   * Geometry: OpenCV keeps the native scale and pads the right/bottom with zeros (no centring; zero is the OpenCV padding value: its canvas is zero-initialised, verified in the Zoo demo and the 4.x source semantics). The NPU smoke path uses the explicit YuNetPad::Symmetric mode instead (12 px top and bottom for 640x360 in 640x384). With a fixed 640x640 graph the frame is placed top-left in the 640x640 input; an image
//     larger than the input is scaled down (never up unless allow_upscale).
#ifndef VISUALMEMORY_FACE_YUNET_H
#define VISUALMEMORY_FACE_YUNET_H

#include "visualmemory/face_interfaces.h"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace visualmemory {

// ---- embedding validation (model independent; used by the host pipeline and tests) ----------------------------------------------
struct EmbeddingCheck { bool ok = false; std::string why; };
// Rejects wrong dimension, NaN/Inf and (near) zero norm; on success `v` is L2-normalised in place. On failure `v` is unchanged.
EmbeddingCheck validate_and_normalise_embedding(std::vector<float>& v, int expected_dim);
// Cosine similarity of two vectors of equal length (computed with the norms, so it also works for un-normalised input). NaN when invalid (size mismatch, empty, zero norm, non-finite).
double face_cosine(const std::vector<float>& a, const std::vector<float>& b);

// ---- YuNet geometry ---------------------------------------------------------------------------------------------------------
// Where the (scaled) source sits in the fixed input canvas. TopLeft = OpenCV FaceDetectorYN's own placement (zero padding right/bottom). Symmetric = centred: floor((in-resized)/2) zero
// pixels before the picture on each axis (640x360 into 640x384: 12 px top and 12 px bottom). The padding value is 0 in both modes (raw BGR 0..255 black), as OpenCV's zero-filled canvas.
// Coordinate mapping (decode): source = (input - pad) / scale, per axis; landmarks may fall in the padding and are mapped back the same way, boxes are then clipped to the source.
enum class YuNetPad { TopLeft, Symmetric };
struct YuNetGeometry {
    int   src_w = 0, src_h = 0, in_w = 0, in_h = 0;
    float scale = 1.0f;                 // input pixels per source pixel
    int   resize_w = 0, resize_h = 0;   // size of the source after scaling
    int   pad_x = 0, pad_y = 0;         // input-pixel offset of the picture's top-left corner (0,0 for TopLeft)
    YuNetPad pad = YuNetPad::TopLeft;
    bool  valid() const { return resize_w > 0 && resize_h > 0; }
};
YuNetGeometry yunet_geometry(int src_w, int src_h, int in_w, int in_h, bool allow_upscale = false, YuNetPad pad = YuNetPad::TopLeft);
// Source RGB -> network input: float32 NCHW, BGR channel order, raw 0..255, resized (bilinear, no scaling if scale == 1) into an in_w x in_h zero-filled canvas at (pad_x, pad_y).
bool yunet_input_nchw_bgr(const ImageView& rgb, const YuNetGeometry& g, std::vector<float>& out);

// ---- decode -------------------------------------------------------------------------------------------------------------------
struct YuNetStrideOutput {
    int stride = 0;
    std::vector<float> cls, obj, bbox, kps;          // sizes A, A, A*4, A*10
};
struct YuNetOutputs { std::array<YuNetStrideOutput, 3> s; };   // strides 8, 16, 32 in this order
struct YuNetDecodeConfig {
    float score_threshold = 0.25f;      // = FaceQualityConfig::min_report_score: weaker candidates are noise; the 0.60 gate (low_detection_score) is applied by the pipeline so that such faces are REPORTED, not hidden (OpenCV demo default 0.9)
    float nms_threshold = 0.3f;         // OpenCV FaceDetectorYN default
    int   max_faces = 128;
    float min_box_px = 4.0f;            // boxes smaller than this (source pixels) are degenerate
};
// Why a candidate that passed the score threshold was dropped (surfaced to callers, never silent).
struct YuNetRejection { std::string reason; float score = 0; int x = 0, y = 0, w = 0, h = 0; };
// Decodes the three strides. Returns false (why set) on shape mismatches. Boxes are clamped to the source image, landmarks are kept as unclamped floats; sorted by score.
bool yunet_decode(const YuNetOutputs& out, const YuNetGeometry& g, const YuNetDecodeConfig& cfg, std::vector<DetectedFace>& faces,
                  std::vector<YuNetRejection>* rejected, std::string& why);

// ---- the ONNX call + detector ----------------------------------------------------------------------------------------------
class YuNetRunner {
public:
    virtual ~YuNetRunner() = default;
    virtual bool ready() const = 0;
    virtual std::string last_error() const = 0;
    virtual FaceModelId id() const = 0;                         // name, version and the SHA-256 of the model file actually loaded
    virtual int input_w() const { return 640; }
    virtual int input_h() const { return 640; }
    virtual bool is_mock() const { return false; }
    // `nchw_bgr` = float32 [1,3,input_h,input_w], BGR, 0..255. Fills the 12 output tensors (strides 8,16,32).
    virtual bool run(const float* nchw_bgr, YuNetOutputs& out) = 0;
    virtual double last_latency_ms() const { return 0.0; }
};

class YuNetFaceDetector : public FaceDetector {
public:
    explicit YuNetFaceDetector(std::shared_ptr<YuNetRunner> runner, YuNetDecodeConfig cfg = {}, bool allow_upscale = false, YuNetPad pad = YuNetPad::TopLeft);
    bool ready() const override { return runner_ && runner_->ready(); }
    std::string last_error() const override { return err_.empty() && runner_ ? runner_->last_error() : err_; }
    FaceModelId id() const override { return runner_ ? runner_->id() : FaceModelId{}; }
    std::string mode_tag() const override;
    bool is_mock() const override { return runner_ && runner_->is_mock(); }
    bool detect(const ImageView& rgb, float min_score, std::vector<DetectedFace>& out) override;
    double last_latency_ms() const override { return last_ms_; }
    const std::vector<YuNetRejection>& last_rejections() const { return rejected_; }
private:
    std::shared_ptr<YuNetRunner> runner_;
    YuNetDecodeConfig cfg_; bool upscale_; YuNetPad pad_;
    std::string err_; std::vector<YuNetRejection> rejected_; double last_ms_ = 0;
};

// ---- test double (analytic ground truth): emits the tensors that decode back to known faces in INPUT coordinates ------------------
struct SyntheticYuNetFace { float x = 0, y = 0, w = 0, h = 0, score = 0.9f; std::array<FacePoint, 5> landmarks{}; };
class MockYuNetRunner : public YuNetRunner {
public:
    using Fn = std::function<std::vector<SyntheticYuNetFace>(const float* nchw_bgr, int calls)>;
    explicit MockYuNetRunner(Fn fn = {}, int in_w = 640, int in_h = 640) : fn_(std::move(fn)), w_(in_w), h_(in_h) {}
    bool ready() const override { return ready_; }
    std::string last_error() const override { return ready_ ? std::string{} : "mock runner not ready"; }
    FaceModelId id() const override { return {"mock_yunet_runner", "1", "mock"}; }
    int input_w() const override { return w_; }
    int input_h() const override { return h_; }
    bool is_mock() const override { return true; }
    bool run(const float* nchw_bgr, YuNetOutputs& out) override;
    void set_ready(bool r) { ready_ = r; }
    int calls = 0;
private:
    Fn fn_; int w_, h_; bool ready_ = true;
};

} // namespace visualmemory
#endif
