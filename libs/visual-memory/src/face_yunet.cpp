// SPDX-License-Identifier: MIT
#include "visualmemory/face_yunet.h"

#include "embedding_math.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace visualmemory {

EmbeddingCheck validate_and_normalise_embedding(std::vector<float>& v, int expected_dim) {
    std::vector<float> t = v;
    const auto r = detail::l2_normalize(t, expected_dim);
    if (r != detail::VecCheck::Ok) return {false, detail::to_string(r)};
    v.swap(t);
    return {true, {}};
}

double face_cosine(const std::vector<float>& a, const std::vector<float>& b) {
    const double nan = std::nan("");
    if (a.empty() || a.size() != b.size()) return nan;
    double d = 0, na = 0, nb = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return nan;
        d += static_cast<double>(a[i]) * b[i]; na += static_cast<double>(a[i]) * a[i]; nb += static_cast<double>(b[i]) * b[i];
    }
    if (!(na > 1e-12) || !(nb > 1e-12)) return nan;
    return std::clamp(d / (std::sqrt(na) * std::sqrt(nb)), -1.0, 1.0);
}

YuNetGeometry yunet_geometry(int sw, int sh, int iw, int ih, bool allow_upscale, YuNetPad pad) {
    YuNetGeometry g; g.src_w = sw; g.src_h = sh; g.in_w = iw; g.in_h = ih;
    if (sw < 1 || sh < 1 || iw < 1 || ih < 1) return g;
    float s = std::min(static_cast<float>(iw) / sw, static_cast<float>(ih) / sh);
    if (!allow_upscale) s = std::min(s, 1.0f);
    g.scale = s;
    g.resize_w = std::min(iw, std::max(1, static_cast<int>(std::lround(sw * s))));
    g.resize_h = std::min(ih, std::max(1, static_cast<int>(std::lround(sh * s))));
    g.pad = pad;
    if (pad == YuNetPad::Symmetric) { g.pad_x = (iw - g.resize_w) / 2; g.pad_y = (ih - g.resize_h) / 2; }
    return g;
}

bool yunet_input_nchw_bgr(const ImageView& src, const YuNetGeometry& g, std::vector<float>& out) {
    out.clear();
    if (!src.data || !g.valid() || src.format != PixelFormat::RGB24 || src.width != g.src_w || src.height != g.src_h) return false;
    const int stride = src.stride > 0 ? src.stride : src.width * 3;
    const size_t plane = static_cast<size_t>(g.in_w) * g.in_h;
    out.assign(plane * 3, 0.0f);
    const bool same = g.resize_w == src.width && g.resize_h == src.height;
    const double rx = static_cast<double>(src.width) / g.resize_w, ry = static_cast<double>(src.height) / g.resize_h;
    for (int y = 0; y < g.resize_h; ++y) {
        int y0 = y, y1 = y; double wy = 0;
        if (!same) { const double fy = (y + 0.5) * ry - 0.5; y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.height - 1); y1 = std::min(y0 + 1, src.height - 1); wy = std::clamp(fy - y0, 0.0, 1.0); }
        for (int x = 0; x < g.resize_w; ++x) {
            int x0 = x, x1 = x; double wx = 0;
            if (!same) { const double fx = (x + 0.5) * rx - 0.5; x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.width - 1); x1 = std::min(x0 + 1, src.width - 1); wx = std::clamp(fx - x0, 0.0, 1.0); }
            for (int c = 0; c < 3; ++c) {                       // RGB source channel c -> BGR plane (2 - c)
                auto px = [&](int xx, int yy) { return static_cast<double>(src.data[static_cast<size_t>(yy) * stride + xx * 3 + c]); };
                const double v = (px(x0, y0) * (1 - wx) + px(x1, y0) * wx) * (1 - wy) + (px(x0, y1) * (1 - wx) + px(x1, y1) * wx) * wy;
                out[static_cast<size_t>(2 - c) * plane + static_cast<size_t>(y + g.pad_y) * g.in_w + (x + g.pad_x)] = static_cast<float>(same ? px(x0, y0) : v);
            }
        }
    }
    return true;
}

namespace {
struct Cand { float score; float x, y, w, h; std::array<FacePoint, 5> lm; };
float iou(const Cand& a, const Cand& b) {
    const float x1 = std::max(a.x, b.x), y1 = std::max(a.y, b.y), x2 = std::min(a.x + a.w, b.x + b.w), y2 = std::min(a.y + a.h, b.y + b.h);
    const float iw = std::max(0.0f, x2 - x1), ih = std::max(0.0f, y2 - y1), inter = iw * ih, u = a.w * a.h + b.w * b.h - inter;
    return u > 0 ? inter / u : 0.0f;
}
}

bool yunet_decode(const YuNetOutputs& o, const YuNetGeometry& g, const YuNetDecodeConfig& cfg, std::vector<DetectedFace>& faces,
                  std::vector<YuNetRejection>* rej, std::string& why) {
    faces.clear(); if (rej) rej->clear(); why.clear();
    if (!g.valid()) { why = "invalid geometry"; return false; }
    static const int kStrides[3] = {8, 16, 32};
    std::vector<Cand> cands;
    for (int k = 0; k < 3; ++k) {
        const auto& so = o.s[static_cast<size_t>(k)]; const int st = kStrides[k];
        if (so.stride != st) { why = "stride " + std::to_string(k) + " mismatch"; return false; }
        const int cols = g.in_w / st, rows = g.in_h / st; const size_t A = static_cast<size_t>(cols) * rows;
        if (g.in_w % st || g.in_h % st) { why = "input size is not a multiple of stride " + std::to_string(st); return false; }
        if (so.cls.size() != A || so.obj.size() != A || so.bbox.size() != A * 4 || so.kps.size() != A * 10) {
            why = "stride " + std::to_string(st) + ": tensor sizes cls=" + std::to_string(so.cls.size()) + " obj=" + std::to_string(so.obj.size()) + " bbox=" + std::to_string(so.bbox.size()) +
                  " kps=" + std::to_string(so.kps.size()) + ", expected anchors " + std::to_string(A); return false; }
        for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c) {
            const size_t i = static_cast<size_t>(r) * cols + c;
            const float cl = std::clamp(so.cls[i], 0.0f, 1.0f), ob = std::clamp(so.obj[i], 0.0f, 1.0f);   // NaN: clamp leaves NaN, comparison below drops it
            const float score = std::sqrt(cl * ob);
            if (!(score >= cfg.score_threshold)) continue;
            const float* b = &so.bbox[i * 4]; const float* kp = &so.kps[i * 10];
            Cand cd; cd.score = score;
            const float cx = (c + b[0]) * st, cy = (r + b[1]) * st, w = std::exp(b[2]) * st, h = std::exp(b[3]) * st;
            bool finite = std::isfinite(cx) && std::isfinite(cy) && std::isfinite(w) && std::isfinite(h);
            const float px0 = static_cast<float>(g.pad_x), py0 = static_cast<float>(g.pad_y);   // input -> source: (v - pad) / scale
            cd.w = w / g.scale; cd.h = h / g.scale; cd.x = (cx - w / 2 - px0) / g.scale; cd.y = (cy - h / 2 - py0) / g.scale;
            for (int n = 0; n < 5; ++n) {
                cd.lm[static_cast<size_t>(n)].x = ((kp[2 * n] + c) * st - px0) / g.scale; cd.lm[static_cast<size_t>(n)].y = ((kp[2 * n + 1] + r) * st - py0) / g.scale;
                finite = finite && std::isfinite(cd.lm[static_cast<size_t>(n)].x) && std::isfinite(cd.lm[static_cast<size_t>(n)].y);
            }
            if (!finite) { if (rej) rej->push_back({"non_finite_output", score, 0, 0, 0, 0}); continue; }
            cands.push_back(cd);
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.score > b.score; });
    std::vector<Cand> keep;
    for (const auto& c : cands) {
        bool sup = false;
        for (const auto& k : keep) if (iou(c, k) > cfg.nms_threshold) { sup = true; break; }
        if (!sup) keep.push_back(c);
        if (static_cast<int>(keep.size()) >= cfg.max_faces) break;
    }
    for (const auto& c : keep) {
        const float x1 = std::clamp(c.x, 0.0f, static_cast<float>(g.src_w)), y1 = std::clamp(c.y, 0.0f, static_cast<float>(g.src_h));
        const float x2 = std::clamp(c.x + c.w, 0.0f, static_cast<float>(g.src_w)), y2 = std::clamp(c.y + c.h, 0.0f, static_cast<float>(g.src_h));
        const int bx = static_cast<int>(std::lround(x1)), by = static_cast<int>(std::lround(y1)), bw = static_cast<int>(std::lround(x2 - x1)), bh = static_cast<int>(std::lround(y2 - y1));
        if (x2 <= x1 || y2 <= y1) { if (rej) rej->push_back({"box_outside_image", c.score, bx, by, bw, bh}); continue; }
        if (c.w < cfg.min_box_px || c.h < cfg.min_box_px) { if (rej) rej->push_back({"box_too_small", c.score, bx, by, bw, bh}); continue; }
        DetectedFace f; f.x = bx; f.y = by; f.w = bw; f.h = bh; f.score = c.score; f.landmarks = c.lm; f.has_landmarks = true;
        faces.push_back(f);
    }
    return true;
}

YuNetFaceDetector::YuNetFaceDetector(std::shared_ptr<YuNetRunner> r, YuNetDecodeConfig cfg, bool up, YuNetPad pad) : runner_(std::move(r)), cfg_(cfg), upscale_(up), pad_(pad) {}

std::string YuNetFaceDetector::mode_tag() const {
    return "yunet-whole" + std::to_string(runner_ ? runner_->input_w() : 0) + "x" + std::to_string(runner_ ? runner_->input_h() : 0) + (upscale_ ? "-up" : "") + (pad_ == YuNetPad::Symmetric ? "-padsym" : "") + "-bgr255";
}

bool YuNetFaceDetector::detect(const ImageView& rgb, float min_score, std::vector<DetectedFace>& out) {
    out.clear(); err_.clear(); rejected_.clear(); last_ms_ = 0;
    if (!ready()) { err_ = "YuNet runner not ready"; return false; }
    const auto g = yunet_geometry(rgb.width, rgb.height, runner_->input_w(), runner_->input_h(), upscale_, pad_);
    std::vector<float> in;
    if (!yunet_input_nchw_bgr(rgb, g, in)) { err_ = "image is not a valid packed RGB24 picture"; return false; }
    YuNetOutputs o; const auto t0 = std::chrono::steady_clock::now();
    if (!runner_->run(in.data(), o)) return false;
    last_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    YuNetDecodeConfig c = cfg_; c.score_threshold = std::max(c.score_threshold, min_score);
    std::vector<DetectedFace> fs;
    if (!yunet_decode(o, g, c, fs, &rejected_, err_)) return false;
    out = std::move(fs);
    return true;
}

bool MockYuNetRunner::run(const float* in, YuNetOutputs& out) {
    ++calls;
    if (!ready_) return false;
    static const int kS[3] = {8, 16, 32};
    for (int k = 0; k < 3; ++k) {
        auto& s = out.s[static_cast<size_t>(k)]; s.stride = kS[k];
        const size_t A = static_cast<size_t>(w_ / kS[k]) * (h_ / kS[k]);
        s.cls.assign(A, 0.0f); s.obj.assign(A, 0.0f); s.bbox.assign(A * 4, 0.0f); s.kps.assign(A * 10, 0.0f);
    }
    if (!fn_) return true;
    for (const auto& f : fn_(in, calls)) {
        const float side = std::max(f.w, f.h);
        const int k = side <= 40 ? 0 : (side <= 100 ? 1 : 2);                  // anchor grid by face size (any grid decodes the same box; this keeps the strides exercised)
        auto& s = out.s[static_cast<size_t>(k)]; const int st = kS[k];
        const float cx = f.x + f.w / 2, cy = f.y + f.h / 2;
        const int col = std::clamp(static_cast<int>(cx / st), 0, w_ / st - 1), row = std::clamp(static_cast<int>(cy / st), 0, h_ / st - 1);
        const size_t i = static_cast<size_t>(row) * (w_ / st) + col;
        s.cls[i] = f.score; s.obj[i] = f.score;                                // sqrt(cls*obj) == score
        s.bbox[i * 4 + 0] = cx / st - col; s.bbox[i * 4 + 1] = cy / st - row; s.bbox[i * 4 + 2] = std::log(f.w / st); s.bbox[i * 4 + 3] = std::log(f.h / st);
        for (int n = 0; n < 5; ++n) { s.kps[i * 10 + 2 * n] = f.landmarks[static_cast<size_t>(n)].x / st - col; s.kps[i * 10 + 2 * n + 1] = f.landmarks[static_cast<size_t>(n)].y / st - row; }
    }
    return true;
}

} // namespace visualmemory
