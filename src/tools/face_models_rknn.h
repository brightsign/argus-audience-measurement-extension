// SPDX-License-Identifier: MIT
// RKNN runners for Face Search (player build only, option ENABLE_FACE_MODELS, OFF by default). They are the ONLY RKNN-specific code of the feature:
// the letterbox, decode, tiling, alignment and SFace input handling live in libvisualmemory and are tested on the host.
//
//   RknnRetinaRunner   the RetinaFace RK3588 model already in the package (model/RetinaFace.rknn): its OWN rknn_context in vm_api_server (Argus' context, model file and
//                      configuration are untouched). Input NHWC uint8 320x320x3 RGB; outputs loc / scores / landms (matched by element count: 16800 / 8400 / 42000).
//   RknnSFaceRunner    an FP16 SFace .rknn (NOT packaged: its licence / provenance are not cleared): input NHWC uint8 112x112x3 RGB (values 0..255, the graph normalises itself),
//                      output 128 floats.
// STATUS: written and compiled in the cross build, NOT executed on an NPU (no hardware validation yet).
#ifndef ARGUS_TOOLS_FACE_MODELS_RKNN_H
#define ARGUS_TOOLS_FACE_MODELS_RKNN_H

#include "visualmemory/face_models.h"

#include <memory>
#include <string>
#include <vector>

namespace argus_faces {

// approved_sha256: the SHA-256 (hex) values the model file may have. init() hashes the file BEFORE creating any NPU context and refuses (no rknn_init) a file whose hash is not
// listed; an empty list approves nothing.
struct RknnOptions { std::string model_path; int npu_core = 1; std::vector<std::string> approved_sha256; };

class RknnRetinaRunner : public visualmemory::RetinaRunner {
public:
    explicit RknnRetinaRunner(RknnOptions o);
    ~RknnRetinaRunner() override;
    bool init();                                   // loads the model once; false (last_error set) on any mismatch with the expected tensors
    bool ready() const override;
    std::string last_error() const override;
    visualmemory::FaceModelId id() const override;
    bool run(const uint8_t* rgb_nhwc, std::vector<float>& loc, std::vector<float>& scores, std::vector<float>& landms) override;
    double last_latency_ms() const override;
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};

class RknnSFaceRunner : public visualmemory::FaceEmbedRunner {
public:
    explicit RknnSFaceRunner(RknnOptions o);
    ~RknnSFaceRunner() override;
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
