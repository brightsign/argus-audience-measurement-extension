// SPDX-License-Identifier: MIT
#include "face_npu_smoke_rknn.h"

#include "rknn_api.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>

namespace argus_faces {
using namespace visualmemory;

namespace {
bool read_all(const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb"); if (!f) { err = "cannot open model " + path; return false; }
    std::fseek(f, 0, SEEK_END); const long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (256L << 20)) { std::fclose(f); err = "model file size out of range"; return false; }
    out.resize(static_cast<size_t>(n)); const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size(); std::fclose(f);
    if (!ok) err = "short read of model"; return ok;
}
bool approved(const std::vector<std::string>& list, const std::string& sha) {
    if (sha.empty()) return false;
    for (const auto& a : list) if (a.size() == sha.size() && std::equal(a.begin(), a.end(), sha.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); })) return true;
    return false;
}
const int kStrides[3] = {8, 16, 32};
constexpr int kW = 640, kH = 384;
}

struct RknnYuNetRunner::Impl {
    RknnOptions opt; std::mutex mu; std::vector<uint8_t> model; rknn_context ctx = 0; bool ok = false; std::string err, sha, desc;
    int idx[4][3] = {};              // [cls,obj,bbox,kps][stride]
    double last_ms = 0; std::vector<uint8_t> in_u8;
};
RknnYuNetRunner::RknnYuNetRunner(RknnOptions o) : impl_(std::make_unique<Impl>()) { impl_->opt = std::move(o); }
RknnYuNetRunner::~RknnYuNetRunner() { if (impl_->ctx) rknn_destroy(impl_->ctx); }

bool RknnYuNetRunner::init() {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (d.ok) return true;
    if (!read_all(d.opt.model_path, d.model, d.err)) return false;
    d.sha = face_model_sha256(d.model);
    if (!approved(d.opt.approved_sha256, d.sha)) { d.err = "model file sha256 " + d.sha + " is not in the approved model list; not loaded"; d.model.clear(); d.model.shrink_to_fit(); return false; }
    const int r = rknn_init(&d.ctx, d.model.data(), static_cast<uint32_t>(d.model.size()), 0, nullptr);
    d.model.clear(); d.model.shrink_to_fit();
    if (r != RKNN_SUCC) { d.err = "rknn_init failed: " + std::to_string(r); d.ctx = 0; return false; }
    auto fail = [&](const std::string& e) { d.err = e; rknn_destroy(d.ctx); d.ctx = 0; return false; };
    if (d.opt.npu_core >= 0) {
        rknn_core_mask m = RKNN_NPU_CORE_AUTO;
        switch (d.opt.npu_core) { case 0: m = RKNN_NPU_CORE_0; break; case 1: m = RKNN_NPU_CORE_1; break; case 2: m = RKNN_NPU_CORE_2; break; default: m = RKNN_NPU_CORE_0_1_2; break; }
        const int c = rknn_set_core_mask(d.ctx, m); if (c != RKNN_SUCC) return fail("rknn_set_core_mask failed: " + std::to_string(c));
    }
    rknn_input_output_num io{};
    if (rknn_query(d.ctx, RKNN_QUERY_IN_OUT_NUM, &io, sizeof(io)) != RKNN_SUCC || io.n_input != 1 || io.n_output != 12) return fail("unexpected YuNet I/O count (need 1 input, 12 outputs)");
    rknn_tensor_attr in{}; in.index = 0;
    if (rknn_query(d.ctx, RKNN_QUERY_INPUT_ATTR, &in, sizeof(in)) != RKNN_SUCC) return fail("rknn_query(INPUT_ATTR) failed");
    if (in.fmt != RKNN_TENSOR_NHWC || in.n_elems != static_cast<uint32_t>(kW) * kH * 3u) return fail("YuNet input is not NHWC 640x384x3 (n_elems=" + std::to_string(in.n_elems) + "): a fixed 640x384 conversion is required");
    std::ostringstream ds; ds << "input fmt=" << static_cast<int>(in.fmt) << " type=" << static_cast<int>(in.type) << " n_elems=" << in.n_elems << "\n";
    const char* kinds[4] = {"cls", "obj", "bbox", "kps"}; const int width[4] = {1, 1, 4, 10}; int found = 0;
    for (uint32_t i = 0; i < 12; ++i) {
        rknn_tensor_attr o{}; o.index = i;
        if (rknn_query(d.ctx, RKNN_QUERY_OUTPUT_ATTR, &o, sizeof(o)) != RKNN_SUCC) return fail("rknn_query(OUTPUT_ATTR) failed");
        const std::string nm(o.name, strnlen(o.name, RKNN_MAX_NAME_LEN));
        ds << "output " << i << " name='" << nm << "' n_elems=" << o.n_elems << " type=" << static_cast<int>(o.type) << "\n";
        for (int k = 0; k < 4; ++k) for (int s = 0; s < 3; ++s)
            if (nm == std::string(kinds[k]) + "_" + std::to_string(kStrides[s])) {
                const uint32_t A = static_cast<uint32_t>((kH / kStrides[s]) * (kW / kStrides[s]));
                if (o.n_elems != A * static_cast<uint32_t>(width[k])) return fail("YuNet output " + nm + " has " + std::to_string(o.n_elems) + " elements, expected " + std::to_string(A * width[k]) + " for 640x384");
                d.idx[k][s] = static_cast<int>(i); found |= 1 << (k * 3 + s);
            }
    }
    d.desc = ds.str();
    if (found != 0xFFF) return fail("YuNet outputs are not named cls_/obj_/bbox_/kps_ x {8,16,32}; run --describe and reconvert keeping the ONNX output names");
    d.in_u8.assign(static_cast<size_t>(kW) * kH * 3, 0);
    d.ok = true; d.err.clear(); return true;
}
bool RknnYuNetRunner::ready() const { return impl_->ok; }
std::string RknnYuNetRunner::last_error() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->err; }
FaceModelId RknnYuNetRunner::id() const { return {"yunet", "2026may-fp16-rknn-640x384", impl_->sha}; }
double RknnYuNetRunner::last_latency_ms() const { return impl_->last_ms; }
std::string RknnYuNetRunner::describe() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->desc; }

bool RknnYuNetRunner::run(const float* nchw, YuNetOutputs& out) {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (!d.ok) { d.err = "YuNet runner not initialised"; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    const size_t plane = static_cast<size_t>(kW) * kH;
    for (size_t p = 0; p < plane; ++p) for (int c = 0; c < 3; ++c) {          // NCHW float BGR 0..255 -> NHWC uint8 BGR
        const float v = nchw[c * plane + p]; d.in_u8[p * 3 + c] = static_cast<uint8_t>(std::lround(std::min(255.0f, std::max(0.0f, std::isfinite(v) ? v : 0.0f))));
    }
    rknn_input in{}; in.index = 0; in.type = RKNN_TENSOR_UINT8; in.fmt = RKNN_TENSOR_NHWC; in.size = static_cast<uint32_t>(d.in_u8.size()); in.buf = d.in_u8.data();
    if (rknn_inputs_set(d.ctx, 1, &in) < 0) { d.err = "rknn_inputs_set failed"; return false; }
    if (rknn_run(d.ctx, nullptr) < 0) { d.err = "rknn_run failed"; return false; }
    rknn_output o[12]; std::memset(o, 0, sizeof(o)); for (int i = 0; i < 12; ++i) { o[i].index = static_cast<uint32_t>(i); o[i].want_float = 1; }
    if (rknn_outputs_get(d.ctx, 12, o, nullptr) < 0) { d.err = "rknn_outputs_get failed"; return false; }
    const int width[4] = {1, 1, 4, 10};
    for (int s = 0; s < 3; ++s) {
        YuNetStrideOutput& so = out.s[s]; so.stride = kStrides[s];
        const size_t A = static_cast<size_t>((kH / kStrides[s]) * (kW / kStrides[s]));
        std::vector<float>* dst[4] = {&so.cls, &so.obj, &so.bbox, &so.kps};
        for (int k = 0; k < 4; ++k) { const float* p = static_cast<const float*>(o[d.idx[k][s]].buf); dst[k]->assign(p, p + A * width[k]); }
    }
    rknn_outputs_release(d.ctx, 12, o);
    d.last_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

} // namespace argus_faces
