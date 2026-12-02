// SPDX-License-Identifier: MIT
// ONNX runners for Face Search on a HOST (Ubuntu) build only: option ENABLE_FACE_ONNX_HOST, OFF by default, never compiled into a player package.
// They are the ONLY ONNX-specific code of the "onnx-host" backend; the YuNet decode / geometry, the aligner, SFace input handling and the gates live in libvisualmemory
// (face_yunet.h, face_models.h) and are the same code the other backends use. The ONNX call is OpenCV dnn (cv::dnn::readNetFromONNX, CPU): the same engine and the
// same graphs as the Python ONNX Runtime reference (scripts/face/host_face_pipeline.py); on non-face noise inputs both agree to ~1e-6 (docs/FACE_ONNX_HOST_BACKEND.md).
//
//   OnnxHostYuNetRunner   YuNet face detector (face_detection_yunet_2023mar.onnx: input [1,3,640,640], 12 outputs cls/obj/bbox/kps x strides 8/16/32).
//   OnnxHostSFaceRunner   SFace embedder (face_recognition_sface_2021dec.onnx: `data` [1,3,112,112] RGB 0..255 -> `fc1` [1,128]).
//
// GATE: init() reads the file, hashes the BYTES, refuses (nothing is parsed or loaded) a hash that is not in the approved list, and then builds the network from those very
// bytes (no second read: no time-of-check/time-of-use gap). An empty list approves nothing. Weights are never shipped by this code.
// STATUS: host only; the weights have not been run on a face (no approval is recorded): tests use generated stand-in graphs.
#ifndef ARGUS_TOOLS_FACE_MODELS_ONNX_HOST_H
#define ARGUS_TOOLS_FACE_MODELS_ONNX_HOST_H

#include "visualmemory/face_models.h"
#include "visualmemory/face_yunet.h"

#include <memory>
#include <string>
#include <vector>

namespace argus_faces {

struct OnnxHostOptions {
    std::string model_path;
    std::vector<std::string> approved_sha256;     // hex SHA-256 values the model file may have
    int input_w = 640, input_h = 640;             // YuNet only (a fixed-size graph must match; a dynamic graph accepts the configured size)
};

class OnnxHostYuNetRunner : public visualmemory::YuNetRunner {
public:
    explicit OnnxHostYuNetRunner(OnnxHostOptions o);
    ~OnnxHostYuNetRunner() override;
    bool init();                                   // false (last_error set) when not approved, unreadable, not an ONNX graph, or its tensors do not match YuNet's layout
    bool ready() const override;
    std::string last_error() const override;
    visualmemory::FaceModelId id() const override;
    int input_w() const override;
    int input_h() const override;
    bool run(const float* nchw_bgr, visualmemory::YuNetOutputs& out) override;
    double last_latency_ms() const override;
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};

class OnnxHostSFaceRunner : public visualmemory::FaceEmbedRunner {
public:
    explicit OnnxHostSFaceRunner(OnnxHostOptions o);
    ~OnnxHostSFaceRunner() override;
    bool init();
    bool ready() const override;
    std::string last_error() const override;
    visualmemory::FaceModelId id() const override;
    int output_dim() const override;
    bool run(const visualmemory::AlignedFace& face, std::vector<float>& out) override;
    double last_latency_ms() const override;
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};

} // namespace argus_faces

#endif
