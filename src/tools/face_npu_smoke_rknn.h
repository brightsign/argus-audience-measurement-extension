// SPDX-License-Identifier: MIT
// RKNN runner for the fixed-shape YuNet FP16 model used ONLY by the isolated NPU smoke test (src/tools/face_npu_smoke.cpp). It is not part of vm_api_server or any package.
//   input  : NHWC uint8, BGR, raw 0..255, 640 x 384 x 3 (the model is converted with mean 0 / std 1, so 0..255 is exactly what the graph saw in ONNX); zero padding bottom/right.
//   outputs: matched BY NAME (cls_8 cls_16 cls_32 obj_* bbox_* kps_*), each checked against the element count of the 640x384 anchor grid; a model without those names is refused.
// The SFace runner is the existing argus_faces::RknnSFaceRunner (face_models_rknn.cpp), unchanged.
#ifndef ARGUS_TOOLS_FACE_NPU_SMOKE_RKNN_H
#define ARGUS_TOOLS_FACE_NPU_SMOKE_RKNN_H

#include "face_models_rknn.h"
#include "visualmemory/face_yunet.h"

#include <memory>
#include <string>

namespace argus_faces {

class RknnYuNetRunner : public visualmemory::YuNetRunner {
public:
    explicit RknnYuNetRunner(RknnOptions o);
    ~RknnYuNetRunner() override;
    bool init();                                   // hash gate BEFORE rknn_init; core pinned; tensor names / sizes verified
    bool ready() const override;
    std::string last_error() const override;
    visualmemory::FaceModelId id() const override;
    int input_w() const override { return 640; }
    int input_h() const override { return 384; }
    bool run(const float* nchw_bgr, visualmemory::YuNetOutputs& out) override;
    double last_latency_ms() const override;
    // Text description of the loaded model's tensors (name, dims, type, format, n_elems) for the --describe step; empty before init().
    std::string describe() const;
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};

// Describes an already-initialised SFace-style model file? Not provided: SFace is validated by RknnSFaceRunner::init() itself.
} // namespace argus_faces

#endif
