// SPDX-License-Identifier: MIT
#include "face_models_rknn.h"

#include "rknn_api.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace argus_faces {
using namespace visualmemory;

namespace {
bool read_file(const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open model " + path; return false; }
    std::fseek(f, 0, SEEK_END); const long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (256L << 20)) { std::fclose(f); err = "model file size out of range"; return false; }
    out.resize(static_cast<size_t>(n));
    const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size(); std::fclose(f);
    if (!ok) err = "short read of model";
    return ok;
}
bool sha_approved(const std::vector<std::string>& list, const std::string& sha) {
    if (sha.empty()) return false;
    for (const auto& a : list) if (a.size() == sha.size() && std::equal(a.begin(), a.end(), sha.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); })) return true;
    return false;
}
bool pin(rknn_context ctx, int core, std::string& err) {
    if (core < 0) return true;
    rknn_core_mask m = RKNN_NPU_CORE_AUTO;
    switch (core) { case 0: m = RKNN_NPU_CORE_0; break; case 1: m = RKNN_NPU_CORE_1; break; case 2: m = RKNN_NPU_CORE_2; break; default: m = RKNN_NPU_CORE_0_1_2; break; }
    const int r = rknn_set_core_mask(ctx, m);
    if (r != RKNN_SUCC) { err = "rknn_set_core_mask failed: " + std::to_string(r); return false; }
    return true;
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
} // namespace

// ------------------------------------------------------------------------------------------------ RetinaFace
struct RknnRetinaRunner::Impl {
    RknnOptions opt; std::mutex mu; std::vector<uint8_t> model; rknn_context ctx = 0; bool ok = false; std::string err, sha;
    int idx_loc = 0, idx_sc = 1, idx_lm = 2; double last_ms = 0;
};
RknnRetinaRunner::RknnRetinaRunner(RknnOptions o) : impl_(std::make_unique<Impl>()) { impl_->opt = std::move(o); }
RknnRetinaRunner::~RknnRetinaRunner() { if (impl_->ctx) rknn_destroy(impl_->ctx); }

bool RknnRetinaRunner::init() {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (d.ok) return true;
    if (!read_file(d.opt.model_path, d.model, d.err)) return false;
    d.sha = face_model_sha256(d.model);
    if (!sha_approved(d.opt.approved_sha256, d.sha)) { d.err = "model file sha256 " + d.sha + " is not in the approved model list; not loaded"; d.model.clear(); d.model.shrink_to_fit(); return false; }
    int r = rknn_init(&d.ctx, d.model.data(), static_cast<uint32_t>(d.model.size()), 0, nullptr);
    d.model.clear(); d.model.shrink_to_fit();       // the runtime owns its copy after rknn_init (Rockchip's demos free the buffer here): do not hold ~19 MB of host RAM per model for the process lifetime
    if (r != RKNN_SUCC) { d.err = "rknn_init failed: " + std::to_string(r); d.ctx = 0; return false; }
    auto fail = [&](const std::string& e) { d.err = e; rknn_destroy(d.ctx); d.ctx = 0; return false; };
    if (!pin(d.ctx, d.opt.npu_core, d.err)) return fail(d.err);
    rknn_input_output_num io{};
    if (rknn_query(d.ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) != RKNN_SUCC || io.n_input != 1 || io.n_output != 3) return fail("unexpected RetinaFace I/O count (need 1 input, 3 outputs)");
    rknn_tensor_attr in{}; in.index = 0;
    if (rknn_query(d.ctx, RKNN_QUERY_INPUT_ATTR, &in, sizeof(in)) != RKNN_SUCC) return fail("rknn_query(INPUT_ATTR) failed");
    if (in.fmt != RKNN_TENSOR_NHWC || in.n_elems != 320u * 320u * 3u) return fail("RetinaFace input is not NHWC 320x320x3 (n_elems=" + std::to_string(in.n_elems) + ")");
    int found = 0;
    for (uint32_t i = 0; i < 3; ++i) {      // the three outputs are told apart by element count: loc 4200*4, scores 4200*2, landmarks 4200*10
        rknn_tensor_attr o{}; o.index = i;
        if (rknn_query(d.ctx, RKNN_QUERY_OUTPUT_ATTR, &o, sizeof(o)) != RKNN_SUCC) return fail("rknn_query(OUTPUT_ATTR) failed");
        if (o.n_elems == 4200u * 4u) { d.idx_loc = static_cast<int>(i); found |= 1; } else if (o.n_elems == 4200u * 2u) { d.idx_sc = static_cast<int>(i); found |= 2; } else if (o.n_elems == 4200u * 10u) { d.idx_lm = static_cast<int>(i); found |= 4; }
    }
    if (found != 7) return fail("RetinaFace outputs do not have the expected sizes (4200 priors: loc 16800, scores 8400, landmarks 42000)");
    d.ok = true; d.err.clear(); return true;
}
bool RknnRetinaRunner::ready() const { return impl_->ok; }
std::string RknnRetinaRunner::last_error() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->err; }
FaceModelId RknnRetinaRunner::id() const { return {"retinaface_mobile0.25_320", "argus-package-rk3588", impl_->sha}; }
double RknnRetinaRunner::last_latency_ms() const { return impl_->last_ms; }
bool RknnRetinaRunner::run(const uint8_t* rgb, std::vector<float>& loc, std::vector<float>& sc, std::vector<float>& lm) {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (!d.ok) { d.err = "RetinaFace runner not initialised"; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    rknn_input in{}; in.index = 0; in.type = RKNN_TENSOR_UINT8; in.fmt = RKNN_TENSOR_NHWC; in.size = 320 * 320 * 3; in.buf = const_cast<uint8_t*>(rgb);
    if (rknn_inputs_set(d.ctx, 1, &in) < 0) { d.err = "rknn_inputs_set failed"; return false; }
    if (rknn_run(d.ctx, nullptr) < 0) { d.err = "rknn_run failed"; return false; }
    rknn_output out[3]; std::memset(out, 0, sizeof(out)); for (int i = 0; i < 3; ++i) { out[i].index = static_cast<uint32_t>(i); out[i].want_float = 1; }
    if (rknn_outputs_get(d.ctx, 3, out, nullptr) < 0) { d.err = "rknn_outputs_get failed"; return false; }
    auto cp = [&](int idx, std::vector<float>& v, size_t n) { const float* p = static_cast<const float*>(out[idx].buf); v.assign(p, p + n); };
    cp(d.idx_loc, loc, 4200 * 4); cp(d.idx_sc, sc, 4200 * 2); cp(d.idx_lm, lm, 4200 * 10);
    rknn_outputs_release(d.ctx, 3, out);
    d.last_ms = ms_since(t0);
    return true;
}

// ------------------------------------------------------------------------------------------------ SFace
struct RknnSFaceRunner::Impl {
    RknnOptions opt; std::mutex mu; std::vector<uint8_t> model; rknn_context ctx = 0; bool ok = false; std::string err, sha; int dim = 0; double last_ms = 0;
};
RknnSFaceRunner::RknnSFaceRunner(RknnOptions o) : impl_(std::make_unique<Impl>()) { impl_->opt = std::move(o); }
RknnSFaceRunner::~RknnSFaceRunner() { if (impl_->ctx) rknn_destroy(impl_->ctx); }

bool RknnSFaceRunner::init() {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (d.ok) return true;
    if (!read_file(d.opt.model_path, d.model, d.err)) return false;
    d.sha = face_model_sha256(d.model);
    if (!sha_approved(d.opt.approved_sha256, d.sha)) { d.err = "model file sha256 " + d.sha + " is not in the approved model list; not loaded"; d.model.clear(); d.model.shrink_to_fit(); return false; }
    int r = rknn_init(&d.ctx, d.model.data(), static_cast<uint32_t>(d.model.size()), 0, nullptr);
    d.model.clear(); d.model.shrink_to_fit();       // the runtime owns its copy after rknn_init (Rockchip's demos free the buffer here): do not hold ~19 MB of host RAM per model for the process lifetime
    if (r != RKNN_SUCC) { d.err = "rknn_init failed: " + std::to_string(r); d.ctx = 0; return false; }
    auto fail = [&](const std::string& e) { d.err = e; rknn_destroy(d.ctx); d.ctx = 0; return false; };
    if (!pin(d.ctx, d.opt.npu_core, d.err)) return fail(d.err);
    rknn_input_output_num io{};
    if (rknn_query(d.ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) != RKNN_SUCC || io.n_input != 1 || io.n_output != 1) return fail("unexpected SFace I/O count (need 1 input, 1 output)");
    rknn_tensor_attr in{}; in.index = 0; rknn_tensor_attr out{}; out.index = 0;
    if (rknn_query(d.ctx, RKNN_QUERY_INPUT_ATTR, &in, sizeof(in)) != RKNN_SUCC || rknn_query(d.ctx, RKNN_QUERY_OUTPUT_ATTR, &out, sizeof(out)) != RKNN_SUCC) return fail("rknn_query failed");
    if (in.n_elems != 112u * 112u * 3u) return fail("SFace input is not 112x112x3 (n_elems=" + std::to_string(in.n_elems) + ")");
    d.dim = static_cast<int>(out.n_elems);
    if (d.dim <= 0 || d.dim > 8192) return fail("implausible SFace output dimension " + std::to_string(d.dim));
    d.ok = true; d.err.clear(); return true;
}
bool RknnSFaceRunner::ready() const { return impl_->ok; }
std::string RknnSFaceRunner::last_error() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->err; }
FaceModelId RknnSFaceRunner::id() const { return {"sface", "2021dec-fp16-rknn", impl_->sha}; }
int RknnSFaceRunner::output_dim() const { return impl_->dim; }
double RknnSFaceRunner::last_latency_ms() const { return impl_->last_ms; }
bool RknnSFaceRunner::run(const AlignedFace& f, std::vector<float>& out) {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (!d.ok) { d.err = "SFace runner not initialised"; return false; }
    if (f.width != 112 || f.height != 112 || f.rgb.size() != 112u * 112u * 3u) { d.err = "SFace needs a 112x112 RGB aligned face"; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    rknn_input in{}; in.index = 0; in.type = RKNN_TENSOR_UINT8; in.fmt = RKNN_TENSOR_NHWC; in.size = 112 * 112 * 3; in.buf = const_cast<uint8_t*>(f.rgb.data());
    if (rknn_inputs_set(d.ctx, 1, &in) < 0) { d.err = "rknn_inputs_set failed"; return false; }
    if (rknn_run(d.ctx, nullptr) < 0) { d.err = "rknn_run failed"; return false; }
    rknn_output o{}; o.index = 0; o.want_float = 1;
    if (rknn_outputs_get(d.ctx, 1, &o, nullptr) < 0) { d.err = "rknn_outputs_get failed"; return false; }
    const float* p = static_cast<const float*>(o.buf); out.assign(p, p + d.dim);
    rknn_outputs_release(d.ctx, 1, &o);
    d.last_ms = ms_since(t0);
    return true;
}

} // namespace argus_faces
