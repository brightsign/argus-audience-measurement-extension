// SPDX-License-Identifier: MIT
// Synthetic mode of the isolated NPU smoke test: the exported YuNet / SFace RKNN files run on GENERATED NON-FACE tensors (no image, no camera, no database), the raw outputs are dumped to an
// .npz for the host comparison against ONNX Runtime (scripts/face/compare_device_dump.py). RKNN-independent (uses the runner interfaces), so it is unit-tested on the host with stub runners.
//
// Input file ("NPUSYN01", written by scripts/face/make_synthetic_inputs.py): 8-byte magic, u32 LE ny, u32 LE ns, then ny * [3,384,640] uint8 NCHW BGR (YuNet) and ns * [3,112,112] uint8 NCHW RGB
// (SFace). The values are the EXACT integers the ONNX reference receives (as float32), and the integers the RKNN runners feed (uint8 NHWC): no rounding difference between the two sides.
#ifndef ARGUS_TOOLS_FACE_NPU_SMOKE_SYNTH_H
#define ARGUS_TOOLS_FACE_NPU_SMOKE_SYNTH_H

#include "face_npu_smoke_core.h"
#include "face_npu_smoke_guard.h"

#include <functional>

namespace argus_npu_smoke {

struct ApprovalRec { std::string approved_by, reference, date; std::vector<std::string> scope; };
// Complete = approved_by, reference, date all non-empty; none contains "__", PENDING, UNSIGNED, REPLACE_ME, TODO (case-insensitive); date is ISO yyyy-mm-dd, a real day, not in the future;
// when `required_scope` is non-empty it must be listed in `scope`. `why` names the first defect.
bool approval_complete(const ApprovalRec& a, const std::string& required_scope, std::string& why);

struct SynthManifest {
    ManifestModel yunet, sface;                        // onnx_source_sha256 is informational here
    std::string inputs_path, inputs_sha256, report_path, dump_path;
    ApprovalRec model_approval, hardware_approval;     // BOTH must be complete: model use (scope xt5_smoke_test_standalone) and the explicit hardware-test approval
    int npu_core = 2, repeat = 5, api_port = 20300;
    bool real_face = false;                            // Stage B: set only by RealFaceManifest::load (never by the Stage A loader); changes the report labels, nothing else
    bool load(const std::string& path, std::string& err);
};

struct SynthInputs {
    int ny = 0, ns = 0; std::vector<uint8_t> yunet, sface;
    // `magic` is the 8-byte file magic the caller accepts: "NPUSYN01" (Stage A generated tensors, the default) or "NPUFAC01" (Stage B real-face tensors written by scripts/face/stage_b_host_run.py).
    bool parse(const std::vector<uint8_t>& file, std::string& err, const char* magic = "NPUSYN01");
};

// ---- Stage B (real-face) gates. Nothing here is used by --synthetic. -------------------------------------------------------------------------------------------------------------------------
// Approval scopes are explicit strings in the manifest; the tool refuses an approval that lacks the scope even when it is otherwise complete.
constexpr const char* kRealFaceModelScope = "xt5_realface_evaluation";     // model-use approval covering real faces on the XT5 (the Stage A scope xt5_smoke_test_standalone does NOT cover it)
constexpr const char* kRealFaceMediaScope = "xt5_realface_media";          // media / privacy permission naming the media manifest
constexpr const char* kSdStorageScope = "realface_sd_storage";             // specific approval to keep real-face data on the unencrypted VFAT card

struct RealFaceManifest : SynthManifest {
    std::string media_manifest_path, media_manifest_sha256;   // the completed, authorised media manifest (stage B host manifest JSON) and its hash
    ApprovalRec media_approval;                               // scope must include xt5_realface_media
    ApprovalRec sd_storage_approval;                          // optional; only consulted when a data path is outside /usr/local and /tmp
    bool load(const std::string& path, std::string& err);     // runs every gate below; any defect = refusal, nothing is read from the inputs file
};
// Pure checks (unit-tested):
//  path_is_ram_scratch: absolute, no "..", under /usr/local/ or /tmp/ (exec-capable tmpfs: RAM-backed, never written to the VFAT card or flash, gone after a reboot; NOT encrypted memory).
bool path_is_ram_scratch(const std::string& p);
//  media_manifest_check: the JSON text of the host media manifest. Refuses synthetic:true, kind != smoke_functional, any empty/placeholder approval field, encrypted_storage != true, empty access_list,
//  permitted_use without "evaluation", missing/withdrawn/non-adult participants, delete_by in the past, a name/email/phone key on a participant. `today_iso` is injectable for tests ("" = now, UTC).
// Stage B file gate, in this order, all BEFORE any model or NPU context: media manifest hash, media manifest content (media_manifest_check), inputs hash, NPUFAC01 parse. Returns 0 ok,
// 2 media manifest refused, 4 inputs refused; `err` names the defect (never prints a face path's content).
int realface_gate(const RealFaceManifest& m, SynthInputs& in, std::string& err);
// Model gate shared by Stage A and Stage B: both RKNN files must exist and match their manifest SHA-256 before rknn_init. Returns 0 ok, 3 refused.
int verify_model_hashes(const SynthManifest& m, std::string& err);
bool media_manifest_check(const nlohmann::json& m, const std::string& today_iso, std::string& why);

struct NpyArray { std::string name; std::vector<long> shape; std::vector<float> data; };
// Uncompressed .npz (zip "stored") with float32 little-endian C-order arrays: readable by numpy.load.
bool write_npz(const std::string& path, const std::vector<NpyArray>& arrays, std::string& err);

struct SynthHooks {
    std::function<GuardAction()> check;                     // polled before every inference; Stop = finish gracefully, Abort = leave at once
    std::function<void(const std::string&)> npu_error;      // called when a runner reports a failure
};
struct SynthResult { bool pass = false, stopped = false; std::vector<std::string> failures; nlohmann::json report; std::vector<NpyArray> dump; };

SynthResult run_synthetic(const SynthManifest& m, const SynthInputs& in, visualmemory::YuNetRunner& det, visualmemory::FaceEmbedRunner& emb, const SynthHooks& hooks);

} // namespace argus_npu_smoke
#endif
