// SPDX-License-Identifier: MIT
#include "visualmemory/face_pipeline.h"

#include "embedding_math.h"
#include "jpeg_decoder.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace visualmemory {

namespace {
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }

// Crop [x0,y0,w,h] of packed RGB, scaled so the longest side <= max_side (bilinear, never upscaled).
void crop_scaled(const detail::DecodedImage& img, int x0, int y0, int w, int h, int max_side, std::vector<uint8_t>& out, int& ow, int& oh) {
    ow = w; oh = h;
    if (max_side > 0 && std::max(w, h) > max_side) {
        const double s = static_cast<double>(max_side) / std::max(w, h);
        ow = std::max(1, static_cast<int>(std::lround(w * s))); oh = std::max(1, static_cast<int>(std::lround(h * s)));
    }
    out.assign(static_cast<size_t>(ow) * oh * 3, 0);
    for (int y = 0; y < oh; ++y) {
        const double fy = (y + 0.5) * h / oh - 0.5;
        const int ya = std::clamp(static_cast<int>(std::floor(fy)), 0, h - 1), yb = std::min(ya + 1, h - 1);
        const double wy = std::clamp(fy - ya, 0.0, 1.0);
        for (int x = 0; x < ow; ++x) {
            const double fx = (x + 0.5) * w / ow - 0.5;
            const int xa = std::clamp(static_cast<int>(std::floor(fx)), 0, w - 1), xb = std::min(xa + 1, w - 1);
            const double wx = std::clamp(fx - xa, 0.0, 1.0);
            for (int c = 0; c < 3; ++c) {
                auto px = [&](int xx, int yy) { return img.rgb[(static_cast<size_t>(y0 + yy) * img.width + x0 + xx) * 3 + c]; };
                const double v = (px(xa, ya) * (1 - wx) + px(xb, ya) * wx) * (1 - wy) + (px(xa, yb) * (1 - wx) + px(xb, yb) * wx) * wy;
                out[(static_cast<size_t>(y) * ow + x) * 3 + c] = static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
            }
        }
    }
}

ImageView view_of(const detail::DecodedImage& img) {
    ImageView v; v.data = img.rgb.data(); v.width = img.width; v.height = img.height; v.stride = img.width * 3; v.format = PixelFormat::RGB24; return v;
}

void clamp_face(DetectedFace& f, int iw, int ih) {
    const int x0 = std::clamp(f.x, 0, iw - 1), y0 = std::clamp(f.y, 0, ih - 1);
    const int x1 = std::clamp(f.x + f.w, x0 + 1, iw), y1 = std::clamp(f.y + f.h, y0 + 1, ih);
    f.x = x0; f.y = y0; f.w = x1 - x0; f.h = y1 - y0;
}

void landmark_quality(const DetectedFace& f, FaceQuality& q) {
    q.det_score = f.score; q.face_px = std::min(f.w, f.h);
    if (!f.has_landmarks) return;
    const auto& L = f.landmarks;
    const double ex = L[1].x - L[0].x, ey = L[1].y - L[0].y, eye = std::hypot(ex, ey);
    q.eye_distance_px = static_cast<float>(eye);
    if (eye > 1e-6) {
        const double mid_x = (L[0].x + L[1].x) / 2.0;
        q.yaw_proxy = static_cast<float>(std::abs(L[2].x - mid_x) / eye);
        q.roll_deg = static_cast<float>(std::atan2(ey, ex) * 180.0 / M_PI);
    }
}
} // namespace

float laplacian_variance(const std::vector<uint8_t>& rgb, int w, int h) {
    if (w < 3 || h < 3 || rgb.size() < static_cast<size_t>(w) * h * 3) return 0.0f;
    std::vector<float> g(static_cast<size_t>(w) * h);
    for (size_t i = 0; i < g.size(); ++i) g[i] = 0.299f * rgb[i * 3] + 0.587f * rgb[i * 3 + 1] + 0.114f * rgb[i * 3 + 2];
    double sum = 0, sq = 0; long n = 0;
    for (int y = 1; y < h - 1; ++y)
        for (int x = 1; x < w - 1; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const double l = 4.0 * g[i] - g[i - 1] - g[i + 1] - g[i - w] - g[i + w];
            sum += l; sq += l * l; ++n;
        }
    if (n == 0) return 0.0f;
    const double mean = sum / n;
    return static_cast<float>(std::max(0.0, sq / n - mean * mean));
}

namespace {
// Gates, aligns, embeds and crops ONE detected face (stored-image coordinates). Fills `o`. Returns the embed time spent in ms (0 if none).
struct Stage { double align_ms = 0, embed_ms = 0, crop_ms = 0; int embeds = 0, bad_embeddings = 0, bad_detections = 0; };

// A detector output is usable only if score, box and landmarks are finite and the box has an area.
bool detection_valid(const DetectedFace& f, std::string& why) {
    if (!std::isfinite(f.score)) { why = "non-finite detector score"; return false; }
    if (f.w <= 0 || f.h <= 0) { why = "empty box"; return false; }
    if (f.has_landmarks) for (const auto& p : f.landmarks) if (!std::isfinite(p.x) || !std::isfinite(p.y)) { why = "non-finite landmark"; return false; }
    return true;
}

void process_face(const FaceQualityConfig& q, FaceAligner& al, FaceEmbedder& emb, const detail::DecodedImage& img, FaceObservation& o, bool embed, Stage& st) {
    auto reject = [&](const char* code, std::string detail_text = {}) { o.accepted = false; o.reject_reason = code; o.reject_detail = std::move(detail_text); };
    { std::string dwhy; if (!detection_valid(o.face, dwhy)) { ++st.bad_detections; reject(face_reject::kInvalidDetection, dwhy); return; } }
    clamp_face(o.face, img.width, img.height);
    landmark_quality(o.face, o.quality);
    if (o.face.score < q.min_det_score) { reject(face_reject::kLowScore, "detector score " + std::to_string(o.face.score)); return; }
    if (o.quality.face_px < q.min_face_px) { reject(face_reject::kTooSmall, std::to_string(o.quality.face_px) + " px < " + std::to_string(q.min_face_px) + " px"); return; }
    const auto ta = std::chrono::steady_clock::now();
    std::string why;
    const bool aligned = al.align(view_of(img), o.face, o.aligned, why);
    st.align_ms += ms_since(ta);
    if (!aligned) { reject(face_reject::kNotAlignable, why); return; }
    o.quality.roll_deg = o.aligned.rotation_deg;
    {   // sharpness of the central half of the aligned face (eyes, nose, mouth region: the aligned crop's border is background / hair / frame edge)
        const int w = o.aligned.width, h = o.aligned.height, cx0 = w / 4, cy0 = h / 4, cw = w / 2, ch = h / 2;
        std::vector<uint8_t> centre(static_cast<size_t>(cw) * ch * 3);
        for (int y = 0; y < ch; ++y) std::copy_n(&o.aligned.rgb[(static_cast<size_t>(cy0 + y) * w + cx0) * 3], static_cast<size_t>(cw) * 3, &centre[static_cast<size_t>(y) * cw * 3]);
        o.quality.sharpness = laplacian_variance(centre, cw, ch);
    }
    if (o.quality.sharpness < q.min_sharpness) { reject(face_reject::kBlurred, "sharpness " + std::to_string(o.quality.sharpness)); return; }
    if (embed) {
        const auto te = std::chrono::steady_clock::now();
        const bool ok = emb.embed(o.aligned, o.embedding);
        st.embed_ms += emb.last_latency_ms() > 0 ? emb.last_latency_ms() : ms_since(te); ++st.embeds;
        if (!ok) { ++st.bad_embeddings; reject(face_reject::kEmbedFailed, emb.last_error()); o.embedding.clear(); return; }
        {   // the output must have the model's dimension, be finite, have a non-zero norm and normalise: the same check the index applies, made here so every consumer sees one verdict
            std::vector<float> probe = o.embedding;
            const auto chk = detail::l2_normalize(probe, emb.spec().dimension);
            if (chk != detail::VecCheck::Ok) { ++st.bad_embeddings; reject(face_reject::kEmbedFailed, std::string("embedding rejected: ") + detail::to_string(chk)); o.embedding.clear(); return; }
        }
    }
    o.accepted = true;
    if (q.make_crops) {
        const int mx = static_cast<int>(std::lround(o.face.w * q.crop_margin)), my = static_cast<int>(std::lround(o.face.h * q.crop_margin));
        const int x0 = std::max(0, o.face.x - mx), y0 = std::max(0, o.face.y - my);
        const int x1 = std::min(img.width, o.face.x + o.face.w + mx), y1 = std::min(img.height, o.face.y + o.face.h + my);
        if (x1 > x0 && y1 > y0) {
            const auto tc = std::chrono::steady_clock::now();
            std::vector<uint8_t> px; int cw = 0, ch = 0; std::string e;
            crop_scaled(img, x0, y0, x1 - x0, y1 - y0, q.crop_max_side, px, cw, ch);
            if (detail::encode_rgb_jpeg(px.data(), cw, ch, 80, o.crop_jpeg, e)) { o.crop_width = cw; o.crop_height = ch; } else o.crop_jpeg.clear();
            st.crop_ms += ms_since(tc);
        }
    }
}
} // namespace

FaceAnalyzer::Status FaceAnalyzer::analyze_jpeg(const std::vector<uint8_t>& jpeg, FaceAnalysis& out, std::string& err, bool embed) {
    out = FaceAnalysis{};
    if (!det_.ready()) { err = "face detector unavailable: " + det_.last_error(); return Status::NotReady; }
    if (embed && !emb_.ready()) { err = "face embedder unavailable: " + emb_.last_error(); return Status::NotReady; }
    const auto t0 = std::chrono::steady_clock::now();
    detail::DecodedImage img;
    if (!detail::decode_jpeg_rgb(jpeg.data(), jpeg.size(), img, err)) return Status::DecodeFailed;
    out.decode_ms = ms_since(t0); out.image_width = img.width; out.image_height = img.height;
    std::vector<DetectedFace> dets;
    const auto td = std::chrono::steady_clock::now();
    if (!det_.detect(view_of(img), q_.min_report_score, dets)) { err = "face detector failed: " + det_.last_error(); return Status::DetectorFailed; }
    out.detect_ms = det_.last_latency_ms() > 0 ? det_.last_latency_ms() : ms_since(td);
    std::stable_sort(dets.begin(), dets.end(), [](const DetectedFace& a, const DetectedFace& b) { return a.score > b.score; });
    if (static_cast<int>(dets.size()) > q_.max_faces_per_frame) dets.resize(static_cast<size_t>(q_.max_faces_per_frame));
    Stage st;
    for (const auto& d : dets) {
        FaceObservation o; o.face = d;
        process_face(q_, al_, emb_, img, o, embed, st);
        out.faces.push_back(std::move(o));
    }
    out.align_ms = st.align_ms; out.embed_ms = st.embed_ms; out.crop_ms = st.crop_ms; out.embeds = st.embeds; out.invalid_embeddings = st.bad_embeddings; out.invalid_detections = st.bad_detections;
    return Status::Ok;
}

FaceAnalyzer::Status FaceAnalyzer::analyze_roi(const std::vector<uint8_t>& jpeg, const Roi& roi, FaceObservation& out, std::string& err) {
    out = FaceObservation{};
    if (!det_.ready()) { err = "face detector unavailable: " + det_.last_error(); return Status::NotReady; }
    if (!emb_.ready()) { err = "face embedder unavailable: " + emb_.last_error(); return Status::NotReady; }
    detail::DecodedImage img;
    if (!detail::decode_jpeg_rgb(jpeg.data(), jpeg.size(), img, err)) return Status::DecodeFailed;
    out.face.x = roi.x; out.face.y = roi.y; out.face.w = roi.w; out.face.h = roi.h;
    if (validate_roi(roi, img.width, img.height, 8) != RoiCheck::Ok) {
        out.accepted = false; out.reject_reason = face_reject::kNoFaceInRoi; out.reject_detail = std::string("selection ") + to_string(validate_roi(roi, img.width, img.height, 8));
        return Status::Ok;
    }
    // Detect inside the ROI enlarged by a margin (a face may be partly outside a hand-drawn box).
    const int mx = roi.w * 3 / 10, my = roi.h * 3 / 10;
    const int x0 = std::max(0, roi.x - mx), y0 = std::max(0, roi.y - my), x1 = std::min(img.width, roi.x + roi.w + mx), y1 = std::min(img.height, roi.y + roi.h + my);
    detail::DecodedImage sub; sub.width = x1 - x0; sub.height = y1 - y0; sub.rgb.resize(static_cast<size_t>(sub.width) * sub.height * 3);
    for (int y = 0; y < sub.height; ++y)
        std::copy_n(&img.rgb[(static_cast<size_t>(y0 + y) * img.width + x0) * 3], static_cast<size_t>(sub.width) * 3, &sub.rgb[static_cast<size_t>(y) * sub.width * 3]);
    std::vector<DetectedFace> dets;
    if (!det_.detect(view_of(sub), q_.min_report_score, dets)) { err = "face detector failed: " + det_.last_error(); return Status::DetectorFailed; }
    const DetectedFace* best = nullptr;
    for (const auto& d : dets) {
        const double cx = x0 + d.x + d.w / 2.0, cy = y0 + d.y + d.h / 2.0;
        if (cx < roi.x || cx > roi.x + roi.w || cy < roi.y || cy > roi.y + roi.h) continue;     // the face must be inside the selection
        if (!best || d.score > best->score) best = &d;
    }
    if (!best) { out.accepted = false; out.reject_reason = face_reject::kNoFaceInRoi; out.reject_detail = "no face detected inside the selected region"; return Status::Ok; }
    DetectedFace f = *best;
    f.x += x0; f.y += y0;
    for (auto& p : f.landmarks) { p.x += static_cast<float>(x0); p.y += static_cast<float>(y0); }
    out.face = f;
    Stage st;
    process_face(q_, al_, emb_, img, out, true, st);
    return Status::Ok;
}

} // namespace visualmemory
