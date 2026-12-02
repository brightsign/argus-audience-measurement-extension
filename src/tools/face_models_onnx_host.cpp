// SPDX-License-Identifier: MIT
#include "face_models_onnx_host.h"

#include <opencv2/core.hpp>
#include <opencv2/dnn.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <set>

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
    for (const auto& a : list)
        if (a.size() == sha.size() && std::equal(a.begin(), a.end(), sha.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); })) return true;
    return false;
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }

// The hash gate shared by both runners: read, hash the bytes, check the list, and only then build the network FROM THOSE BYTES.
bool load_net(const OnnxHostOptions& o, cv::dnn::Net& net, std::string& sha, std::string& err) {
    std::vector<uint8_t> bytes;
    if (!read_file(o.model_path, bytes, err)) return false;
    sha = face_model_sha256(bytes);
    if (!sha_approved(o.approved_sha256, sha)) { err = "model file sha256 " + sha + " is not in the approved model list; not loaded"; return false; }
    try {
        net = cv::dnn::readNetFromONNX(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        net.setPreferableBackend(cv::dnn::DNN_BACKEND_OPENCV); net.setPreferableTarget(cv::dnn::DNN_TARGET_CPU);
    } catch (const cv::Exception& e) { err = std::string("not a loadable ONNX graph: ") + e.msg; return false; }
    if (net.empty()) { err = "not a loadable ONNX graph (empty network)"; return false; }
    return true;
}
const char* const kYuNetKinds[4] = {"cls", "obj", "bbox", "kps"};
const int kYuNetStrides[3] = {8, 16, 32};
const int kYuNetWidth[4] = {1, 1, 4, 10};
} // namespace

// ------------------------------------------------------------------------------------------------ YuNet
struct OnnxHostYuNetRunner::Impl {
    OnnxHostOptions opt; std::mutex mu; cv::dnn::Net net; bool ok = false; std::string err, sha; double last_ms = 0;
    std::vector<std::string> names;       // forward() output order
    std::vector<int> slot;                // names[i] -> index into the 12 tensors (kind*3 + stride index)
};
OnnxHostYuNetRunner::OnnxHostYuNetRunner(OnnxHostOptions o) : impl_(std::make_unique<Impl>()) { impl_->opt = std::move(o); }
OnnxHostYuNetRunner::~OnnxHostYuNetRunner() = default;

bool OnnxHostYuNetRunner::init() {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (d.ok) return true;
    if (d.opt.input_w < 32 || d.opt.input_h < 32 || d.opt.input_w % 32 || d.opt.input_h % 32 || d.opt.input_w > 4096 || d.opt.input_h > 4096) { d.err = "YuNet input size must be a multiple of 32 in [32, 4096]"; return false; }
    if (!load_net(d.opt, d.net, d.sha, d.err)) return false;
    // The output tensors are matched BY NAME (cls_8 ... kps_32): any other layout is refused, never guessed.
    d.names = d.net.getUnconnectedOutLayersNames();
    std::set<std::string> have(d.names.begin(), d.names.end());
    d.slot.assign(d.names.size(), -1);
    for (int k = 0; k < 4; ++k) for (int s = 0; s < 3; ++s) {
        const std::string want = std::string(kYuNetKinds[k]) + "_" + std::to_string(kYuNetStrides[s]);
        if (!have.count(want)) { d.err = "unexpected YuNet outputs: missing tensor " + want; d.net = cv::dnn::Net(); return false; }
        for (size_t i = 0; i < d.names.size(); ++i) if (d.names[i] == want) d.slot[i] = k * 3 + s;
    }
    // One forward pass on an all-zero input (no image, no face) proves the graph runs at the configured size and that every tensor has the anchor count the decode expects.
    d.ok = true;
    std::vector<float> zero(static_cast<size_t>(3) * d.opt.input_w * d.opt.input_h, 0.0f);
    YuNetOutputs probe; d.ok = false;
    {
        const int sz[4] = {1, 3, d.opt.input_h, d.opt.input_w};
        try {
            cv::Mat blob(4, sz, CV_32F, zero.data()); d.net.setInput(blob);
            std::vector<cv::Mat> outs; d.net.forward(outs, d.names);
            for (size_t i = 0; i < outs.size(); ++i) {
                const int k = d.slot[i] / 3, s = d.slot[i] % 3; const int st = kYuNetStrides[s];
                const size_t anchors = static_cast<size_t>(d.opt.input_h / st) * static_cast<size_t>(d.opt.input_w / st);
                if (outs[i].total() != anchors * static_cast<size_t>(kYuNetWidth[k]) || outs[i].type() != CV_32F) {
                    d.err = "YuNet tensor " + d.names[i] + " has " + std::to_string(outs[i].total()) + " values, expected " + std::to_string(anchors * static_cast<size_t>(kYuNetWidth[k])) + " for a " + std::to_string(d.opt.input_w) + "x" + std::to_string(d.opt.input_h) + " input";
                    d.net = cv::dnn::Net(); return false;
                }
            }
        } catch (const cv::Exception& e) { d.err = std::string("YuNet does not run at ") + std::to_string(d.opt.input_w) + "x" + std::to_string(d.opt.input_h) + ": " + e.msg; d.net = cv::dnn::Net(); return false; }
    }
    d.ok = true; d.err.clear(); return true;
}
bool OnnxHostYuNetRunner::ready() const { return impl_->ok; }
std::string OnnxHostYuNetRunner::last_error() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->err; }
FaceModelId OnnxHostYuNetRunner::id() const { return {"yunet", "onnx-opencv-dnn", impl_->sha}; }
int OnnxHostYuNetRunner::input_w() const { return impl_->opt.input_w; }
int OnnxHostYuNetRunner::input_h() const { return impl_->opt.input_h; }
double OnnxHostYuNetRunner::last_latency_ms() const { return impl_->last_ms; }
bool OnnxHostYuNetRunner::run(const float* nchw_bgr, YuNetOutputs& out) {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (!d.ok) { d.err = "YuNet runner not initialised"; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    try {
        const int sz[4] = {1, 3, d.opt.input_h, d.opt.input_w};
        cv::Mat blob(4, sz, CV_32F, const_cast<float*>(nchw_bgr));        // read-only use: dnn copies the input
        d.net.setInput(blob);
        std::vector<cv::Mat> outs; d.net.forward(outs, d.names);
        if (outs.size() != d.names.size()) { d.err = "YuNet returned an unexpected number of tensors"; return false; }
        for (int s = 0; s < 3; ++s) out.s[static_cast<size_t>(s)].stride = kYuNetStrides[s];
        for (size_t i = 0; i < outs.size(); ++i) {
            const int k = d.slot[i] / 3, s = d.slot[i] % 3;
            cv::Mat c = outs[i].isContinuous() ? outs[i] : outs[i].clone();
            const float* p = c.ptr<float>(); const size_t n = c.total();
            YuNetStrideOutput& so = out.s[static_cast<size_t>(s)];
            std::vector<float>& dst = k == 0 ? so.cls : k == 1 ? so.obj : k == 2 ? so.bbox : so.kps;
            dst.assign(p, p + n);
        }
    } catch (const cv::Exception& e) { d.err = std::string("YuNet forward failed: ") + e.msg; return false; }
    d.last_ms = ms_since(t0);
    return true;
}

// ------------------------------------------------------------------------------------------------ SFace
struct OnnxHostSFaceRunner::Impl {
    OnnxHostOptions opt; std::mutex mu; cv::dnn::Net net; bool ok = false; std::string err, sha; int dim = 0; double last_ms = 0; std::string out_name;
};
OnnxHostSFaceRunner::OnnxHostSFaceRunner(OnnxHostOptions o) : impl_(std::make_unique<Impl>()) { impl_->opt = std::move(o); }
OnnxHostSFaceRunner::~OnnxHostSFaceRunner() = default;

bool OnnxHostSFaceRunner::init() {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (d.ok) return true;
    if (!load_net(d.opt, d.net, d.sha, d.err)) return false;
    const auto names = d.net.getUnconnectedOutLayersNames();
    if (names.size() != 1) { d.err = "unexpected SFace I/O: need exactly one output, found " + std::to_string(names.size()); d.net = cv::dnn::Net(); return false; }
    d.out_name = names[0];
    // The dimension is MEASURED with one all-zero input (no face); it is never assumed.
    try {
        std::vector<float> zero(3 * 112 * 112, 0.0f); const int sz[4] = {1, 3, 112, 112};
        cv::Mat blob(4, sz, CV_32F, zero.data()); d.net.setInput(blob);
        cv::Mat o = d.net.forward(d.out_name);
        d.dim = static_cast<int>(o.total());
        if (o.type() != CV_32F || d.dim <= 0 || d.dim > 8192) { d.err = "implausible SFace output (" + std::to_string(d.dim) + " values)"; d.net = cv::dnn::Net(); return false; }
    } catch (const cv::Exception& e) { d.err = std::string("SFace does not run at 112x112: ") + e.msg; d.net = cv::dnn::Net(); return false; }
    d.ok = true; d.err.clear(); return true;
}
bool OnnxHostSFaceRunner::ready() const { return impl_->ok; }
std::string OnnxHostSFaceRunner::last_error() const { std::lock_guard<std::mutex> lk(impl_->mu); return impl_->err; }
FaceModelId OnnxHostSFaceRunner::id() const { return {"sface", "2021dec-onnx-opencv-dnn", impl_->sha}; }
int OnnxHostSFaceRunner::output_dim() const { return impl_->dim; }
double OnnxHostSFaceRunner::last_latency_ms() const { return impl_->last_ms; }
bool OnnxHostSFaceRunner::run(const AlignedFace& f, std::vector<float>& out) {
    std::lock_guard<std::mutex> lk(impl_->mu); Impl& d = *impl_;
    if (!d.ok) { d.err = "SFace runner not initialised"; return false; }
    std::vector<float> nchw;
    if (!sface_input_nchw(f, nchw)) { d.err = "SFace needs a 112x112 RGB aligned face"; return false; }
    const auto t0 = std::chrono::steady_clock::now();
    try {
        const int sz[4] = {1, 3, 112, 112};
        cv::Mat blob(4, sz, CV_32F, nchw.data()); d.net.setInput(blob);
        cv::Mat o = d.net.forward(d.out_name);
        if (static_cast<int>(o.total()) != d.dim || o.type() != CV_32F) { d.err = "SFace output size changed"; return false; }
        cv::Mat c = o.isContinuous() ? o : o.clone();
        out.assign(c.ptr<float>(), c.ptr<float>() + d.dim);
    } catch (const cv::Exception& e) { d.err = std::string("SFace forward failed: ") + e.msg; return false; }
    d.last_ms = ms_since(t0);
    return true;
}

} // namespace argus_faces
