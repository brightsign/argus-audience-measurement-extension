// SPDX-License-Identifier: MIT
#include "visualmemory/face_interfaces.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace visualmemory {

namespace {
// Standard 112x112 five-point template (left eye, right eye, nose, left mouth corner, right mouth corner) used by ArcFace-style models.
constexpr float kTpl[5][2] = {{38.2946f, 51.6963f}, {73.5318f, 51.5014f}, {56.0252f, 71.7366f}, {41.5493f, 92.3655f}, {70.7299f, 92.2041f}};

class SimilarityAligner final : public FaceAligner {
public:
    explicit SimilarityAligner(FaceAlignerConfig c) : c_(c) { c_.output_size = std::clamp(c_.output_size, 16, 512); }
    std::string name() const override { return "similarity5_112"; }
    int output_size() const override { return c_.output_size; }

    bool align(const ImageView& img, const DetectedFace& f, AlignedFace& out, std::string& why) const override {
        if (!img.data || img.width < 1 || img.height < 1 || img.format != PixelFormat::RGB24) { why = "unsupported image"; return false; }
        if (!f.has_landmarks) { why = "no landmarks"; return false; }
        const int stride = img.stride > 0 ? img.stride : img.width * 3;
        for (const auto& p : f.landmarks)
            if (!std::isfinite(p.x) || !std::isfinite(p.y)) { why = "non-finite landmark"; return false; }
        const auto& L = f.landmarks;
        const double ex = L[1].x - L[0].x, ey = L[1].y - L[0].y, eye = std::hypot(ex, ey);
        if (!(eye >= c_.min_eye_distance_px)) { why = "eyes too close together (face too small)"; return false; }
        if (ex <= 0) { why = "landmark order implausible (eyes)"; return false; }
        const double tilt = std::abs(std::atan2(ey, ex) * 180.0 / M_PI);
        if (tilt > c_.max_eye_tilt_deg) { why = "head roll too large"; return false; }
        const double eyes_y = (L[0].y + L[1].y) / 2.0, mouth_y = (L[3].y + L[4].y) / 2.0;
        if (!(L[2].y > eyes_y && mouth_y > L[2].y - 0.05 * eye)) { why = "landmark layout implausible (nose / mouth)"; return false; }

        // Least-squares similarity transform src -> template: dst = [a -b; b a] src + t.
        double msx = 0, msy = 0, mdx = 0, mdy = 0;
        for (int i = 0; i < 5; ++i) { msx += L[i].x; msy += L[i].y; mdx += kTpl[i][0]; mdy += kTpl[i][1]; }
        msx /= 5; msy /= 5; mdx /= 5; mdy /= 5;
        double num_a = 0, num_b = 0, den = 0;
        for (int i = 0; i < 5; ++i) {
            const double sx = L[i].x - msx, sy = L[i].y - msy, dx = kTpl[i][0] - mdx, dy = kTpl[i][1] - mdy;
            num_a += sx * dx + sy * dy; num_b += sx * dy - sy * dx; den += sx * sx + sy * sy;
        }
        if (!(den > 1e-6)) { why = "degenerate landmarks"; return false; }
        const double a = num_a / den, b = num_b / den;
        const double tx = mdx - (a * msx - b * msy), ty = mdy - (b * msx + a * msy);
        double res = 0;
        for (int i = 0; i < 5; ++i) {
            const double px = a * L[i].x - b * L[i].y + tx, py = b * L[i].x + a * L[i].y + ty;
            res += std::hypot(px - kTpl[i][0], py - kTpl[i][1]);
        }
        res /= 5.0;
        const double scale = std::hypot(a, b);
        if (!(scale > 1e-6)) { why = "degenerate scale"; return false; }
        if (res / (kTpl[1][0] - kTpl[0][0]) > c_.max_fit_residual) { why = "landmark layout does not fit a face"; return false; }

        // Warp: for each aligned pixel (u, v) the source point is the inverse transform; bilinear sampling.
        const int N = c_.output_size;
        const double k = static_cast<double>(N) / 112.0;       // template is defined for 112: scale the output grid
        out.width = out.height = N; out.rgb.assign(static_cast<size_t>(N) * N * 3, 0);
        const double inv_det = 1.0 / (a * a + b * b);
        long outside = 0;
        for (int v = 0; v < N; ++v) {
            for (int u = 0; u < N; ++u) {
                const double dx = (u + 0.5) / k - 0.5 - tx, dy = (v + 0.5) / k - 0.5 - ty;
                const double sx = (a * dx + b * dy) * inv_det, sy = (-b * dx + a * dy) * inv_det;
                if (sx < 0 || sy < 0 || sx > img.width - 1 || sy > img.height - 1) { ++outside; continue; }
                const int x0 = static_cast<int>(std::floor(sx)), y0 = static_cast<int>(std::floor(sy));
                const int x1 = std::min(x0 + 1, img.width - 1), y1 = std::min(y0 + 1, img.height - 1);
                const double wx = sx - x0, wy = sy - y0;
                for (int c = 0; c < 3; ++c) {
                    auto px = [&](int xx, int yy) { return static_cast<double>(img.data[static_cast<size_t>(yy) * stride + xx * 3 + c]); };
                    const double val = (px(x0, y0) * (1 - wx) + px(x1, y0) * wx) * (1 - wy) + (px(x0, y1) * (1 - wx) + px(x1, y1) * wx) * wy;
                    out.rgb[(static_cast<size_t>(v) * N + u) * 3 + c] = static_cast<uint8_t>(std::lround(std::clamp(val, 0.0, 255.0)));
                }
            }
        }
        const double outside_frac = static_cast<double>(outside) / (static_cast<double>(N) * N);
        if (outside_frac > c_.max_outside_fraction) { why = "face cut by the image edge"; return false; }
        out.transform = {static_cast<float>(a), static_cast<float>(-b), static_cast<float>(tx),
                         static_cast<float>(b), static_cast<float>(a), static_cast<float>(ty)};
        out.scale = static_cast<float>(scale);
        out.rotation_deg = static_cast<float>(std::atan2(b, a) * 180.0 / M_PI);
        return true;
    }
private:
    FaceAlignerConfig c_;
};
} // namespace

std::unique_ptr<FaceAligner> make_similarity_aligner(const FaceAlignerConfig& cfg) { return std::make_unique<SimilarityAligner>(cfg); }

bool MockFaceEmbedder::embed(const AlignedFace& face, std::vector<float>& out) {
    ++calls;
    out.clear();
    if (fail_ || !ready_ || face.width < 8 || face.height < 8 || face.rgb.size() < static_cast<size_t>(face.width) * face.height * 3) return false;
    // 8 x 8 x 3 block means, centred and scaled.
    constexpr int G = 8;
    std::vector<float> feat(G * G * 3, 0.f);
    for (int gy = 0; gy < G; ++gy)
        for (int gx = 0; gx < G; ++gx) {
            const int x0 = gx * face.width / G, x1 = (gx + 1) * face.width / G, y0 = gy * face.height / G, y1 = (gy + 1) * face.height / G;
            for (int c = 0; c < 3; ++c) {
                double s = 0; int n = 0;
                for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) { s += face.rgb[(static_cast<size_t>(y) * face.width + x) * 3 + c]; ++n; }
                feat[(gy * G + gx) * 3 + c] = n ? static_cast<float>((s / n - 128.0) / 128.0) : 0.f;
            }
        }
    // Fixed pseudo-random projection (LCG), identical on every run and platform.
    out.assign(static_cast<size_t>(dim_), 0.f);
    uint32_t st = 0x9E3779B9u;
    for (int d = 0; d < dim_; ++d) {
        double acc = 0.01;
        for (float f : feat) {
            st = st * 1664525u + 1013904223u;
            const double r = (static_cast<double>(st >> 8) / 8388608.0) - 1.0;      // [-1, 1)
            acc += r * f;
        }
        out[static_cast<size_t>(d)] = static_cast<float>(acc);
    }
    return true;
}


bool SyntheticFaceDetector::detect(const ImageView& img, float min_score, std::vector<DetectedFace>& out) {
    out.clear();
    if (!img.data || img.width < 1 || img.height < 1 || img.format != PixelFormat::RGB24) return false;
    constexpr float kScore = 0.97f;
    if (kScore < min_score) return true;
    const int W = img.width, H = img.height, stride = img.stride > 0 ? img.stride : W * 3;
    std::vector<uint8_t> mask(static_cast<size_t>(W) * H, 0), seen(static_cast<size_t>(W) * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const uint8_t* p = img.data + static_cast<size_t>(y) * stride + x * 3;
            mask[static_cast<size_t>(y) * W + x] = (p[0] > 170 && p[2] > 170 && p[1] < 110) ? 1 : 0;
        }
    std::vector<int> stack;
    for (int y0 = 0; y0 < H; ++y0)
        for (int x0 = 0; x0 < W; ++x0) {
            const size_t i0 = static_cast<size_t>(y0) * W + x0;
            if (!mask[i0] || seen[i0]) continue;
            int minx = x0, maxx = x0, miny = y0, maxy = y0, n = 0;
            stack.assign(1, static_cast<int>(i0)); seen[i0] = 1;
            while (!stack.empty()) {
                const int i = stack.back(); stack.pop_back(); ++n;
                const int x = i % W, y = i / W;
                minx = std::min(minx, x); maxx = std::max(maxx, x); miny = std::min(miny, y); maxy = std::max(maxy, y);
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                        const size_t ni = static_cast<size_t>(ny) * W + nx;
                        if (mask[ni] && !seen[ni]) { seen[ni] = 1; stack.push_back(static_cast<int>(ni)); }
                    }
            }
            const int bw = maxx - minx + 1, bh = maxy - miny + 1;
            if (n < 20 || bw < 12 || bh < 12) continue;
            DetectedFace f; f.x = minx; f.y = miny; f.w = bw; f.h = bh; f.score = kScore; f.has_landmarks = true;
            auto pt = [&](float fx, float fy) { return FacePoint{static_cast<float>(minx) + fx * bw, static_cast<float>(miny) + fy * bh}; };
            f.landmarks = {pt(0.30f, 0.38f), pt(0.70f, 0.38f), pt(0.50f, 0.58f), pt(0.35f, 0.78f), pt(0.65f, 0.78f)};
            out.push_back(f);
        }
    std::sort(out.begin(), out.end(), [](const DetectedFace& a, const DetectedFace& b) { return a.x < b.x; });
    return true;
}

} // namespace visualmemory
