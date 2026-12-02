// SPDX-License-Identifier: MIT
#include "visualmemory/face_models.h"

#include "sha256.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <numeric>

namespace visualmemory {

std::string face_model_sha256(const std::vector<uint8_t>& b) { return detail::sha256_hex(b.data(), b.size()); }

// ================================================================================================ priors / letterbox
std::vector<RetinaPrior> retina_priors(int input) {
    static const int kSteps[3] = {8, 16, 32};
    static const std::vector<std::vector<int>> kMin = {{16, 32}, {64, 128}, {256, 512}};
    std::vector<RetinaPrior> p;
    if (input < 32) return p;
    for (int k = 0; k < 3; ++k) {
        const int step = kSteps[k], f = (input + step - 1) / step;
        for (int i = 0; i < f; ++i)
            for (int j = 0; j < f; ++j)
                for (int ms : kMin[static_cast<size_t>(k)]) {
                    RetinaPrior r;
                    r.w = static_cast<float>(ms) / input; r.h = static_cast<float>(ms) / input;
                    r.cx = (static_cast<float>(j) + 0.5f) * step / input; r.cy = (static_cast<float>(i) + 0.5f) * step / input;
                    p.push_back(r);
                }
    }
    return p;
}

Letterbox argus_letterbox(int sw, int sh, int dw, int dh) {
    Letterbox lb;
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return lb;
    int resize_w = dw, resize_h = dh;
    const float scale_w = static_cast<float>(dw) / sw, scale_h = static_cast<float>(dh) / sh;
    float scale = 1.0f;
    if (scale_w < scale_h) { scale = scale_w; resize_h = static_cast<int>(sh * scale); }
    else { scale = scale_h; resize_w = static_cast<int>(sw * scale); }
    if (resize_w % 4 != 0) resize_w -= resize_w % 4;           // Argus "allow_slight_change"
    if (resize_h % 2 != 0) resize_h -= resize_h % 2;
    const int padding_h = dh - resize_h, padding_w = dw - resize_w;
    int left = 0, top = 0;
    if (scale_w < scale_h) { top = padding_h / 2; if (top % 2 != 0) { top -= top % 2; if (top < 0) top = 0; } }
    else { left = padding_w / 2; if (left % 2 != 0) { left -= left % 2; if (left < 0) left = 0; } }
    lb.scale = scale; lb.x_pad = left; lb.y_pad = top; lb.resize_w = resize_w; lb.resize_h = resize_h;
    return lb;
}

bool letterbox_rgb(const ImageView& src, const Letterbox& lb, int dw, int dh, uint8_t bg, std::vector<uint8_t>& out) {
    if (!src.data || src.width < 1 || src.height < 1 || src.format != PixelFormat::RGB24 || lb.resize_w < 1 || lb.resize_h < 1) return false;
    if (lb.x_pad < 0 || lb.y_pad < 0 || lb.x_pad + lb.resize_w > dw || lb.y_pad + lb.resize_h > dh) return false;
    const int stride = src.stride > 0 ? src.stride : src.width * 3;
    out.assign(static_cast<size_t>(dw) * dh * 3, bg);
    const double rx = static_cast<double>(src.width) / lb.resize_w, ry = static_cast<double>(src.height) / lb.resize_h;
    for (int y = 0; y < lb.resize_h; ++y) {
        const double fy = (y + 0.5) * ry - 0.5;
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.height - 1), y1 = std::min(y0 + 1, src.height - 1);
        const double wy = std::clamp(fy - y0, 0.0, 1.0);
        for (int x = 0; x < lb.resize_w; ++x) {
            const double fx = (x + 0.5) * rx - 0.5;
            const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.width - 1), x1 = std::min(x0 + 1, src.width - 1);
            const double wx = std::clamp(fx - x0, 0.0, 1.0);
            uint8_t* d = &out[(static_cast<size_t>(y + lb.y_pad) * dw + x + lb.x_pad) * 3];
            for (int c = 0; c < 3; ++c) {
                auto px = [&](int xx, int yy) { return static_cast<double>(src.data[static_cast<size_t>(yy) * stride + xx * 3 + c]); };
                const double v = (px(x0, y0) * (1 - wx) + px(x1, y0) * wx) * (1 - wy) + (px(x0, y1) * (1 - wx) + px(x1, y1) * wx) * wy;
                d[c] = static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
            }
        }
    }
    return true;
}

// ================================================================================================ decode
namespace {
struct Cand { float score; float x1, y1, x2, y2; std::array<float, 10> lm; };

// Argus' CalculateOverlap (+1 pixel convention).
float overlap(float xmin0, float ymin0, float xmax0, float ymax0, float xmin1, float ymin1, float xmax1, float ymax1) {
    const float w = std::max(0.f, std::min(xmax0, xmax1) - std::max(xmin0, xmin1) + 1);
    const float h = std::max(0.f, std::min(ymax0, ymax1) - std::max(ymin0, ymin1) + 1);
    const float i = w * h;
    const float u = (xmax0 - xmin0 + 1) * (ymax0 - ymin0 + 1) + (xmax1 - xmin1 + 1) * (ymax1 - ymin1 + 1) - i;
    return u <= 0.f ? 0.f : i / u;
}
} // namespace

std::vector<DetectedFace> retina_decode(const RetinaTensors& t, const std::vector<RetinaPrior>& priors, int model_w, int model_h, const Letterbox& lb, int src_w, int src_h, const RetinaDecodeConfig& cfg) {
    std::vector<DetectedFace> out;
    if (!t.loc || !t.scores || !t.landms || t.n == 0 || t.n != priors.size() || lb.scale <= 0 || src_w < 1 || src_h < 1) return out;
    const float V0 = 0.1f, V1 = 0.2f;
    std::vector<Cand> c;
    for (size_t i = 0; i < t.n; ++i) {
        const float score = t.scores[i * 2 + 1];
        if (!(score > cfg.conf_threshold)) continue;
        const RetinaPrior& p = priors[i];
        const float xc = t.loc[i * 4 + 0] * V0 * p.w + p.cx, yc = t.loc[i * 4 + 1] * V0 * p.h + p.cy;
        const float w = std::exp(t.loc[i * 4 + 2] * V1) * p.w, h = std::exp(t.loc[i * 4 + 3] * V1) * p.h;
        Cand k; k.score = score; k.x1 = xc - w * 0.5f; k.y1 = yc - h * 0.5f; k.x2 = k.x1 + w; k.y2 = k.y1 + h;
        for (int j = 0; j < 5; ++j) { k.lm[static_cast<size_t>(2 * j)] = t.landms[i * 10 + 2 * j] * V0 * p.w + p.cx; k.lm[static_cast<size_t>(2 * j + 1)] = t.landms[i * 10 + 2 * j + 1] * V0 * p.h + p.cy; }
        c.push_back(k);
    }
    std::stable_sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) { return a.score > b.score; });
    std::vector<char> dead(c.size(), 0);
    for (size_t i = 0; i < c.size(); ++i) {                      // NMS on boxes scaled by the SOURCE size, like Argus
        if (dead[i]) continue;
        for (size_t j = i + 1; j < c.size(); ++j) {
            if (dead[j]) continue;
            if (overlap(c[i].x1 * src_w, c[i].y1 * src_h, c[i].x2 * src_w, c[i].y2 * src_h, c[j].x1 * src_w, c[j].y1 * src_h, c[j].x2 * src_w, c[j].y2 * src_h) > cfg.nms_threshold) dead[j] = 1;
        }
    }
    for (size_t i = 0; i < c.size() && static_cast<int>(out.size()) < cfg.max_faces; ++i) {
        if (dead[i] || c[i].score < cfg.vis_threshold) continue;
        const float pw = static_cast<float>(lb.resize_w), ph = static_cast<float>(lb.resize_h);
        auto cl = [](float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); };
        const float x1 = cl((c[i].x1 * model_w - lb.x_pad), 0.f, pw) / lb.scale, y1 = cl((c[i].y1 * model_h - lb.y_pad), 0.f, ph) / lb.scale;
        const float x2 = cl((c[i].x2 * model_w - lb.x_pad), 0.f, pw) / lb.scale, y2 = cl((c[i].y2 * model_h - lb.y_pad), 0.f, ph) / lb.scale;
        DetectedFace f;
        f.x = static_cast<int>(std::lround(cl(x1, 0.f, static_cast<float>(src_w)))); f.y = static_cast<int>(std::lround(cl(y1, 0.f, static_cast<float>(src_h))));
        const int rx = static_cast<int>(std::lround(cl(x2, 0.f, static_cast<float>(src_w)))), ry = static_cast<int>(std::lround(cl(y2, 0.f, static_cast<float>(src_h))));
        f.w = rx - f.x; f.h = ry - f.y;
        if (f.w < 1 || f.h < 1) continue;
        f.score = c[i].score; f.has_landmarks = true;
        for (int j = 0; j < 5; ++j) f.landmarks[static_cast<size_t>(j)] = {(c[i].lm[static_cast<size_t>(2 * j)] * model_w - lb.x_pad) / lb.scale, (c[i].lm[static_cast<size_t>(2 * j + 1)] * model_h - lb.y_pad) / lb.scale};
        out.push_back(f);
    }
    return out;
}

// ================================================================================================ detector
RetinaFaceDetector::RetinaFaceDetector(std::shared_ptr<RetinaRunner> runner, RetinaDetectorConfig cfg) : runner_(std::move(runner)), cfg_(cfg) {
    priors_ = retina_priors(runner_ ? runner_->input_size() : 320);
}

std::string RetinaFaceDetector::mode_tag() const {
    const int s = runner_ ? runner_->input_size() : 320;
    const std::string base = cfg_.mode == RetinaDetectorConfig::Mode::Tiles ? "tiles" + std::to_string(s) + "o" + std::to_string(cfg_.tile_overlap) : "whole" + std::to_string(s);
    return cfg_.swap_rb ? base + "-bgr" : base;
}

std::vector<std::pair<int, int>> RetinaFaceDetector::tile_origins(int w, int h, int tile, int overlap) {
    std::vector<std::pair<int, int>> o;
    if (tile < 1 || w < tile || h < tile) return o;
    const int step = std::max(1, tile - std::max(0, std::min(overlap, tile - 1)));
    auto axis = [&](int len) {
        std::vector<int> v;
        const int n = len == tile ? 1 : static_cast<int>(std::ceil(static_cast<double>(len - tile) / step)) + 1;
        for (int i = 0; i < n; ++i) v.push_back(n == 1 ? 0 : static_cast<int>(std::lround(static_cast<double>(i) * (len - tile) / (n - 1))));
        return v;
    };
    for (int y : axis(h)) for (int x : axis(w)) o.push_back({x, y});
    return o;
}

bool RetinaFaceDetector::detect(const ImageView& img, float min_score, std::vector<DetectedFace>& out) {
    out.clear(); last_inferences_ = 0;
    if (!ready() || !img.data || img.width < 1 || img.height < 1 || img.format != PixelFormat::RGB24) return false;
    const auto t0 = std::chrono::steady_clock::now();
    const int S = runner_->input_size();
    const size_t n = priors_.size();
    std::vector<float> loc, scores, lms;
    std::vector<uint8_t> swapped;
    auto run = [&](const std::vector<uint8_t>& buf) {
        ++last_inferences_;
        const uint8_t* in = buf.data();
        if (cfg_.swap_rb) { swapped = buf; for (size_t i = 0; i + 2 < swapped.size(); i += 3) std::swap(swapped[i], swapped[i + 2]); in = swapped.data(); }
        if (!runner_->run(in, loc, scores, lms)) return false;
        return loc.size() == n * 4 && scores.size() == n * 2 && lms.size() == n * 10;
    };
    std::vector<uint8_t> buf;
    const auto tiles = cfg_.mode == RetinaDetectorConfig::Mode::Tiles ? tile_origins(img.width, img.height, S, cfg_.tile_overlap) : std::vector<std::pair<int, int>>{};
    if (tiles.empty()) {                                         // whole frame: one letterboxed inference
        const Letterbox lb = argus_letterbox(img.width, img.height, S, S);
        if (!letterbox_rgb(img, lb, S, S, 114, buf) || !run(buf)) return false;
        out = retina_decode({loc.data(), scores.data(), lms.data(), n}, priors_, S, S, lb, img.width, img.height, cfg_.decode);
    } else {                                                     // native-scale tiles, merged
        const int stride = img.stride > 0 ? img.stride : img.width * 3;
        Letterbox id; id.scale = 1.0f; id.resize_w = id.resize_h = S;
        std::vector<DetectedFace> all;
        for (const auto& o : tiles) {
            buf.assign(static_cast<size_t>(S) * S * 3, 0);
            for (int y = 0; y < S; ++y) std::memcpy(&buf[static_cast<size_t>(y) * S * 3], img.data + static_cast<size_t>(o.second + y) * stride + static_cast<size_t>(o.first) * 3, static_cast<size_t>(S) * 3);
            if (!run(buf)) return false;
            for (DetectedFace f : retina_decode({loc.data(), scores.data(), lms.data(), n}, priors_, S, S, id, S, S, cfg_.decode)) {
                if (cfg_.drop_border_faces) {                    // a face cut by an INTERNAL tile border is detected whole by the neighbouring tile
                    const bool cut = (o.first > 0 && f.x <= 2) || (o.first + S < img.width && f.x + f.w >= S - 2) || (o.second > 0 && f.y <= 2) || (o.second + S < img.height && f.y + f.h >= S - 2);
                    if (cut) continue;
                }
                f.x += o.first; f.y += o.second;
                for (auto& p : f.landmarks) { p.x += static_cast<float>(o.first); p.y += static_cast<float>(o.second); }
                all.push_back(f);
            }
        }
        std::stable_sort(all.begin(), all.end(), [](const DetectedFace& a, const DetectedFace& b) { return a.score > b.score; });
        std::vector<char> dead(all.size(), 0);
        for (size_t i = 0; i < all.size(); ++i) {
            if (dead[i]) continue;
            for (size_t j = i + 1; j < all.size(); ++j)
                if (!dead[j] && overlap(static_cast<float>(all[i].x), static_cast<float>(all[i].y), static_cast<float>(all[i].x + all[i].w), static_cast<float>(all[i].y + all[i].h),
                                        static_cast<float>(all[j].x), static_cast<float>(all[j].y), static_cast<float>(all[j].x + all[j].w), static_cast<float>(all[j].y + all[j].h)) > cfg_.decode.nms_threshold) dead[j] = 1;
        }
        for (size_t i = 0; i < all.size() && static_cast<int>(out.size()) < cfg_.decode.max_faces; ++i) if (!dead[i]) out.push_back(all[i]);
    }
    out.erase(std::remove_if(out.begin(), out.end(), [&](const DetectedFace& f) { return f.score < min_score; }), out.end());
    last_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

// ================================================================================================ SFace
bool sface_input_nchw(const AlignedFace& f, std::vector<float>& out) {
    out.clear();
    if (f.width != kSFaceInput || f.height != kSFaceInput || f.rgb.size() != static_cast<size_t>(kSFaceInput) * kSFaceInput * 3) return false;
    const size_t plane = static_cast<size_t>(kSFaceInput) * kSFaceInput;
    out.resize(plane * 3);
    for (size_t i = 0; i < plane; ++i) for (size_t c = 0; c < 3; ++c) out[c * plane + i] = static_cast<float>(f.rgb[i * 3 + c]);
    return true;
}

EmbeddingSpec SFaceEmbedder::spec() const {
    EmbeddingSpec s; const FaceModelId id = runner_ ? runner_->id() : FaceModelId{};
    s.model_name = id.name; s.model_version = id.version; s.model_sha256 = id.sha256; s.dimension = runner_ ? runner_->output_dim() : 0;
    s.dtype = "f32"; s.preprocessing = kSFacePreprocessing; s.metric = "cosine";
    return s;
}

bool SFaceEmbedder::embed(const AlignedFace& face, std::vector<float>& out) {
    out.clear(); err_.clear();
    if (!ready()) { err_ = "SFace runner not ready"; return false; }
    if (face.width != kSFaceInput || face.height != kSFaceInput || face.rgb.size() != static_cast<size_t>(kSFaceInput) * kSFaceInput * 3) { err_ = "SFace needs a 112x112 aligned RGB face"; return false; }
    if (!runner_->run(face, out)) return false;
    if (static_cast<int>(out.size()) != runner_->output_dim()) { err_ = "SFace output has " + std::to_string(out.size()) + " values, expected " + std::to_string(runner_->output_dim()); out.clear(); return false; }
    return true;
}

// ================================================================================================ mock runner
MockRetinaRunner::MockRetinaRunner(Fn fn) : fn_(std::move(fn)), priors_(retina_priors(320)) {}

bool MockRetinaRunner::run(const uint8_t* rgb, std::vector<float>& loc, std::vector<float>& scores, std::vector<float>& landms) {
    ++calls;
    if (!ready_) return false;
    const size_t n = priors_.size();
    loc.assign(n * 4, 0.f); scores.assign(n * 2, 0.f); landms.assign(n * 10, 0.f);
    for (size_t i = 0; i < n; ++i) scores[i * 2] = 1.f;
    const int S = 320;
    if (!fn_) return true;
    for (const auto& f : fn_(rgb, calls)) {
        const float cx = (f.x + f.w / 2) / S, cy = (f.y + f.h / 2) / S, w = f.w / S, h = f.h / S;
        size_t best = 0; float best_iou = -1;
        for (size_t i = 0; i < n; ++i) {                          // the prior with the highest IoU carries the face, like a trained network
            const RetinaPrior& p = priors_[i];
            const float ix = std::max(0.f, std::min(cx + w / 2, p.cx + p.w / 2) - std::max(cx - w / 2, p.cx - p.w / 2)), iy = std::max(0.f, std::min(cy + h / 2, p.cy + p.h / 2) - std::max(cy - h / 2, p.cy - p.h / 2));
            const float inter = ix * iy, uni = w * h + p.w * p.h - inter, iou = uni > 0 ? inter / uni : 0.f;
            if (iou > best_iou) { best_iou = iou; best = i; }
        }
        const RetinaPrior& p = priors_[best];
        scores[best * 2] = 1.f - f.score; scores[best * 2 + 1] = f.score;
        loc[best * 4 + 0] = (cx - p.cx) / (0.1f * p.w); loc[best * 4 + 1] = (cy - p.cy) / (0.1f * p.h);
        loc[best * 4 + 2] = std::log(w / p.w) / 0.2f; loc[best * 4 + 3] = std::log(h / p.h) / 0.2f;
        for (int j = 0; j < 5; ++j) {
            landms[best * 10 + 2 * j] = (f.landmarks[static_cast<size_t>(j)].x / S - p.cx) / (0.1f * p.w);
            landms[best * 10 + 2 * j + 1] = (f.landmarks[static_cast<size_t>(j)].y / S - p.cy) / (0.1f * p.h);
        }
    }
    return true;
}

} // namespace visualmemory
