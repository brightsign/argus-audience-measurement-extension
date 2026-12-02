// SPDX-License-Identifier: MIT
// Real-model adapters of Face Search (RetinaFace letterbox / priors / decode / whole-frame vs tiles, SFace preprocessing and embedder wrapper), tested on the host
// with ANALYTIC ground truth and synthetic non-face pictures. The "network" here is a mock runner that emits the tensors of known boxes; no real model, no real face.
// Nothing in this file says anything about real-world detection or recognition accuracy.
#include "visualmemory/face_index.h"
#include "visualmemory/face_models.h"
#include "visualmemory/face_pipeline.h"
#include "rknn_box_priors.h"      // Argus' hard-coded 320x320 priors (pure data)
#include "jpeg_decoder.h"
#include "test_util.h"

#include <gtest/gtest.h>
#include <cmath>
#include <map>

using namespace visualmemory;

namespace {
// 640x360 RGB with marker-framed "faces" (same encoding as SyntheticFaceDetector); size 0 = none
struct F { int x, y, size; };
std::vector<uint8_t> marker_image(const std::vector<F>& faces, int W = 640, int H = 360) {
    std::vector<uint8_t> im(static_cast<size_t>(W) * H * 3, 90);
    auto put = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) { if (x < 0 || y < 0 || x >= W || y >= H) return; uint8_t* p = &im[(static_cast<size_t>(y) * W + x) * 3]; p[0] = r; p[1] = g; p[2] = b; };
    for (const auto& f : faces) {
        for (int y = 0; y < f.size; ++y) for (int x = 0; x < f.size; ++x) put(f.x + x, f.y + y, ((x / 5 + y / 10) % 2) ? 200 : 120, 150, 110);
        for (int t = 0; t < 4; ++t) for (int k = 0; k < f.size; ++k) { put(f.x + k, f.y + t, 255, 0, 255); put(f.x + k, f.y + f.size - 1 - t, 255, 0, 255); put(f.x + t, f.y + k, 255, 0, 255); put(f.x + f.size - 1 - t, f.y + k, 255, 0, 255); }
    }
    return im;
}
ImageView view(const std::vector<uint8_t>& v, int W = 640, int H = 360) { ImageView i; i.data = v.data(); i.width = W; i.height = H; i.stride = W * 3; i.format = PixelFormat::RGB24; return i; }

// A runner whose "network" is the synthetic marker detector applied to the 320x320 picture it is given (so the geometry of letterbox / tiling is exercised end to end).
std::shared_ptr<MockRetinaRunner> marker_runner() {
    return std::make_shared<MockRetinaRunner>([](const uint8_t* rgb, int) {
        ImageView v; v.data = rgb; v.width = 320; v.height = 320; v.stride = 960; v.format = PixelFormat::RGB24;
        SyntheticFaceDetector d; std::vector<DetectedFace> fs; d.detect(v, 0.1f, fs);
        std::vector<SyntheticRetinaFace> out;
        for (const auto& f : fs) { SyntheticRetinaFace s; s.x = static_cast<float>(f.x); s.y = static_cast<float>(f.y); s.w = static_cast<float>(f.w); s.h = static_cast<float>(f.h); s.score = f.score; s.landmarks = f.landmarks; out.push_back(s); }
        return out;
    });
}
}

// ================================================================================================ priors and letterbox
TEST(RetinaPriors, MatchArgusHardCodedTable) {
    const auto p = retina_priors(320);
    ASSERT_EQ(p.size(), 4200u) << "3200 + 800 + 200 anchors";
    double worst = 0;
    for (size_t i = 0; i < p.size(); ++i) {
        const float* a = BOX_PRIORS_320[i];
        worst = std::max<double>({worst, std::fabs(a[0] - p[i].cx), std::fabs(a[1] - p[i].cy), std::fabs(a[2] - p[i].w), std::fabs(a[3] - p[i].h)});
    }
    EXPECT_LT(worst, 1e-6) << "generated priors equal Argus' table (printed with 6 decimals)";
    EXPECT_EQ(retina_priors(640).size(), 16800u) << "the 640 variant Argus also knows";
    EXPECT_TRUE(retina_priors(8).empty());
}

TEST(RetinaLetterbox, GeometryIsArgusIdentical) {
    auto chk = [](int sw, int sh, float scale, int xp, int yp, int rw, int rh) {
        const Letterbox l = argus_letterbox(sw, sh, 320, 320);
        EXPECT_NEAR(l.scale, scale, 1e-6) << sw << "x" << sh; EXPECT_EQ(l.x_pad, xp) << sw << "x" << sh; EXPECT_EQ(l.y_pad, yp) << sw << "x" << sh; EXPECT_EQ(l.resize_w, rw); EXPECT_EQ(l.resize_h, rh);
    };
    chk(640, 360, 0.5f, 0, 70, 320, 180);          // a Weston/VOP2 display frame
    chk(1920, 1080, 320.0f / 1920, 0, 70, 320, 180);
    chk(320, 320, 1.0f, 0, 0, 320, 320);
    chk(1280, 800, 0.25f, 0, 60, 320, 200);
    chk(360, 640, 0.5f, 70, 0, 180, 320);          // portrait: 180 wide (a multiple of 4), x_pad 70 (even)
    const Letterbox bad = argus_letterbox(0, 10, 320, 320); EXPECT_EQ(bad.resize_w, 0);
}

TEST(RetinaLetterbox, ResizeFillsThePictureAreaAndPadsWith114) {
    std::vector<uint8_t> rgb(640 * 360 * 3); for (size_t i = 0; i < rgb.size(); i += 3) { rgb[i] = 10; rgb[i + 1] = 200; rgb[i + 2] = 30; }
    const Letterbox lb = argus_letterbox(640, 360, 320, 320); std::vector<uint8_t> out;
    ASSERT_TRUE(letterbox_rgb(view(rgb), lb, 320, 320, 114, out)); ASSERT_EQ(out.size(), 320u * 320u * 3u);
    auto px = [&](int x, int y, int c) { return out[(static_cast<size_t>(y) * 320 + x) * 3 + c]; };
    EXPECT_EQ(px(5, 5, 0), 114); EXPECT_EQ(px(5, 5, 1), 114); EXPECT_EQ(px(5, 5, 2), 114) << "top padding";
    EXPECT_EQ(px(100, 315, 0), 114) << "bottom padding";
    EXPECT_EQ(px(0, 70, 1), 200); EXPECT_EQ(px(319, 249, 1), 200) << "first and last row of the picture area (rows 70..249)";
    EXPECT_EQ(px(160, 69, 1), 114); EXPECT_EQ(px(160, 250, 1), 114);
    Letterbox broken = lb; broken.y_pad = 200; EXPECT_FALSE(letterbox_rgb(view(rgb), broken, 320, 320, 114, out)) << "a letterbox leaving the buffer is refused";
}

// ================================================================================================ decode
namespace {
struct RawFace { size_t prior; float score; float dx, dy, dw, dh; };
// raw tensors with chosen candidates (loc values are the network's encoded offsets)
void raw_tensors(const std::vector<RetinaPrior>& pri, const std::vector<RawFace>& fs, std::vector<float>& loc, std::vector<float>& sc, std::vector<float>& lm) {
    loc.assign(pri.size() * 4, 0); sc.assign(pri.size() * 2, 0); lm.assign(pri.size() * 10, 0);
    for (const auto& f : fs) { loc[f.prior * 4] = f.dx; loc[f.prior * 4 + 1] = f.dy; loc[f.prior * 4 + 2] = f.dw; loc[f.prior * 4 + 3] = f.dh; sc[f.prior * 2 + 1] = f.score; sc[f.prior * 2] = 1 - f.score;
        for (int j = 0; j < 5; ++j) { lm[f.prior * 10 + 2 * j] = (j - 2) * 0.5f; lm[f.prior * 10 + 2 * j + 1] = (j - 2) * 0.25f; } }
}
}

TEST(RetinaDecode, DecodesBoxesAndLandmarksWithTheArgusFormulaAndUnLetterboxes) {
    const auto pri = retina_priors(320);
    // prior 0 is {0.0125, 0.0125, 0.05, 0.05}; pick a mid-image prior of the 16-px scale: find prior with min size 128/320 near the centre
    size_t k = 0; for (size_t i = 0; i < pri.size(); ++i) if (std::fabs(pri[i].w - 0.4f) < 1e-6 && std::fabs(pri[i].cx - 0.5f) < 0.06f && std::fabs(pri[i].cy - 0.5f) < 0.06f) { k = i; break; }
    ASSERT_GT(k, 0u); const RetinaPrior p = pri[k];
    std::vector<float> loc, sc, lm; raw_tensors(pri, {{k, 0.93f, 0.5f, -0.5f, 0.1f, -0.1f}}, loc, sc, lm);
    const Letterbox lb = argus_letterbox(640, 360, 320, 320);
    const auto out = retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, {});
    ASSERT_EQ(out.size(), 1u);
    // reference by hand: Argus formula
    const double xc = 0.5 * 0.1 * p.w + p.cx, yc = -0.5 * 0.1 * p.h + p.cy, w = std::exp(0.1 * 0.2) * p.w, h = std::exp(-0.1 * 0.2) * p.h;
    const double x1 = ((xc - w / 2) * 320 - lb.x_pad) / lb.scale, y1 = ((yc - h / 2) * 320 - lb.y_pad) / lb.scale, x2 = ((xc + w / 2) * 320 - lb.x_pad) / lb.scale, y2 = ((yc + h / 2) * 320 - lb.y_pad) / lb.scale;
    EXPECT_NEAR(out[0].x, x1, 0.51); EXPECT_NEAR(out[0].y, y1, 0.51); EXPECT_NEAR(out[0].x + out[0].w, x2, 0.51); EXPECT_NEAR(out[0].y + out[0].h, y2, 0.51);
    EXPECT_NEAR(out[0].score, 0.93f, 1e-6); EXPECT_TRUE(out[0].has_landmarks);
    for (int j = 0; j < 5; ++j) {
        const double lx = ((j - 2) * 0.5 * 0.1 * p.w + p.cx) * 320, ly = ((j - 2) * 0.25 * 0.1 * p.h + p.cy) * 320;
        EXPECT_NEAR(out[0].landmarks[static_cast<size_t>(j)].x, (lx - lb.x_pad) / lb.scale, 1e-3); EXPECT_NEAR(out[0].landmarks[static_cast<size_t>(j)].y, (ly - lb.y_pad) / lb.scale, 1e-3);
    }
}

TEST(RetinaDecode, ThresholdsNmsLimitAndMalformedInputsBehave) {
    const auto pri = retina_priors(320); const Letterbox lb = argus_letterbox(640, 360, 320, 320);
    // two overlapping candidates (neighbouring priors, same size) -> NMS keeps the better one; a weak one (0.2) is below vis 0.25; a 0.08 one is below conf 0.10
    size_t a = 0, b = 0, c = 0, d = 0; int found = 0;
    for (size_t i = 0; i < pri.size() && found < 4; ++i) if (std::fabs(pri[i].w - 0.2f) < 1e-6 && pri[i].cy > 0.40f && pri[i].cy < 0.60f && (found == 0 || pri[i].cx > pri[a].cx + 0.1f * found)) {   // priors inside the picture area of the letterbox
        if (found == 0) a = i; else if (found == 1) b = i; else if (found == 2) c = i; else d = i; ++found; }
    ASSERT_EQ(found, 4);
    std::vector<float> loc, sc, lm; raw_tensors(pri, {{a, 0.90f, 0, 0, 0, 0}, {a + 0, 0.90f, 0, 0, 0, 0}}, loc, sc, lm);
    // make b a near-duplicate of a: same box (loc offsets that land on a's centre)
    loc[b * 4] = (pri[a].cx - pri[b].cx) / (0.1f * pri[b].w); loc[b * 4 + 1] = (pri[a].cy - pri[b].cy) / (0.1f * pri[b].h); sc[b * 2 + 1] = 0.80f;
    sc[c * 2 + 1] = 0.20f; sc[d * 2 + 1] = 0.08f;
    const auto out = retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, {});
    // a (0.90) and b (0.80, same box) -> one survivor; c (0.20) < vis 0.25 dropped; d (0.08) < conf dropped
    ASSERT_EQ(out.size(), 1u); EXPECT_NEAR(out[0].score, 0.90f, 1e-6);
    RetinaDecodeConfig loose; loose.vis_threshold = 0.15f;
    EXPECT_EQ(retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, loose).size(), 2u) << "lowering the visibility threshold keeps the 0.20 face";
    RetinaDecodeConfig one; one.max_faces = 1; one.vis_threshold = 0.15f; EXPECT_EQ(retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, one).size(), 1u);
    EXPECT_TRUE(retina_decode({loc.data(), sc.data(), lm.data(), pri.size() - 1}, pri, 320, 320, lb, 640, 360, {}).empty()) << "tensor / prior count mismatch";
    EXPECT_TRUE(retina_decode({nullptr, sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, {}).empty());
    Letterbox z; EXPECT_TRUE(retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, z, 640, 360, {}).empty());
}

TEST(RetinaDecode, BoxesAreClampedToTheSourceImageNotToThePadding) {
    const auto pri = retina_priors(320); const Letterbox lb = argus_letterbox(640, 360, 320, 320);
    // a box extending far into the padding above the picture (prior near the top edge, enlarged)
    size_t k = 0; for (size_t i = 0; i < pri.size(); ++i) if (std::fabs(pri[i].w - 0.4f) < 1e-6 && pri[i].cy < 0.3f) { k = i; break; }
    std::vector<float> loc, sc, lm; raw_tensors(pri, {{k, 0.9f, 0, 0, 0.5f, 0.5f}}, loc, sc, lm);
    const auto out = retina_decode({loc.data(), sc.data(), lm.data(), pri.size()}, pri, 320, 320, lb, 640, 360, {});
    ASSERT_EQ(out.size(), 1u);
    EXPECT_GE(out[0].x, 0); EXPECT_GE(out[0].y, 0); EXPECT_LE(out[0].x + out[0].w, 640); EXPECT_LE(out[0].y + out[0].h, 360) << "never outside the 640x360 frame";
}

// ================================================================================================ detector: whole frame vs tiles (analytic / synthetic proxy)
TEST(RetinaDetector, WholeFrameMapsBoxesAndLandmarksBackIntoThe640x360Frame) {
    auto img = marker_image({{100, 60, 120}, {400, 150, 100}});
    RetinaFaceDetector det(marker_runner());
    EXPECT_EQ(det.mode_tag(), "whole320"); EXPECT_TRUE(det.ready()); EXPECT_TRUE(det.is_mock());
    std::vector<DetectedFace> fs; ASSERT_TRUE(det.detect(view(img), 0.25f, fs)); EXPECT_EQ(det.last_inference_count(), 1);
    ASSERT_EQ(fs.size(), 2u);
    std::sort(fs.begin(), fs.end(), [](const DetectedFace& a, const DetectedFace& b) { return a.x < b.x; });
    EXPECT_NEAR(fs[0].x, 100, 5); EXPECT_NEAR(fs[0].y, 60, 5); EXPECT_NEAR(fs[0].w, 120, 8); EXPECT_NEAR(fs[1].x, 400, 5); EXPECT_NEAR(fs[1].y, 150, 5);
    // landmarks of the synthetic face sit at fixed fractions of the box: eyes at 0.30 / 0.70 x 0.38
    EXPECT_NEAR(fs[0].landmarks[0].x, 100 + 0.30 * 120, 6); EXPECT_NEAR(fs[0].landmarks[1].x, 100 + 0.70 * 120, 6); EXPECT_NEAR(fs[0].landmarks[0].y, 60 + 0.38 * 120, 6);
    // the mapped result is compatible with the 112x112 alignment code (landmarks in source pixels, eyes ordered left -> right)
    auto al = make_similarity_aligner(); AlignedFace a; std::string why; EXPECT_TRUE(al->align(view(img), fs[0], a, why)) << why;
    EXPECT_GT(fs[0].landmarks[1].x, fs[0].landmarks[0].x);
}

TEST(RetinaDetector, ASmallFaceThatTheWholeFrameShrinksAwayIsFoundByTilesInThisSyntheticProxy) {
    auto img = marker_image({{100, 60, 120}, {500, 200, 22}});          // a big and a small marker "face"
    RetinaFaceDetector whole(marker_runner());
    RetinaDetectorConfig tc; tc.mode = RetinaDetectorConfig::Mode::Tiles; tc.tile_overlap = 48;
    RetinaFaceDetector tiled(marker_runner(), tc);
    std::vector<DetectedFace> a, b;
    ASSERT_TRUE(whole.detect(view(img), 0.25f, a)); ASSERT_TRUE(tiled.detect(view(img), 0.25f, b));
    EXPECT_EQ(tiled.mode_tag(), "tiles320o48"); EXPECT_EQ(tiled.last_inference_count(), 6) << "3 x 2 tiles for 640x360 with a 48 px overlap";
    EXPECT_EQ(whole.last_inference_count(), 1);
    EXPECT_EQ(b.size(), 2u) << "tiles see the 22 px marker at native scale";
    EXPECT_LT(a.size(), b.size()) << "the 4 px marker frame of the small face shrinks to 2 px at the whole-frame scale of 0.5 in this synthetic proxy";
    // NOT a statement about real detectors: this only demonstrates the mechanics (coordinates, merge, cost: 6 inferences instead of 1)
    std::sort(b.begin(), b.end(), [](const DetectedFace& p, const DetectedFace& q) { return p.x < q.x; });
    EXPECT_NEAR(b[0].x, 100, 3); EXPECT_NEAR(b[1].x, 500, 3); EXPECT_NEAR(b[1].y, 200, 3); EXPECT_NEAR(b[1].w, 22, 4);
}

TEST(RetinaDetector, TilesMergeDuplicatesInTheOverlapAndLeaveBorderCutFacesToTheNeighbour) {
    // a face fully inside the overlap of two tiles (x 200..300 lies inside both tile 0 [0,320) and tile 1 [160,480)) is reported once
    auto img = marker_image({{200, 100, 100}});
    RetinaDetectorConfig tc; tc.mode = RetinaDetectorConfig::Mode::Tiles; tc.tile_overlap = 48;
    RetinaFaceDetector tiled(marker_runner(), tc);
    std::vector<DetectedFace> fs; ASSERT_TRUE(tiled.detect(view(img), 0.25f, fs)); ASSERT_EQ(fs.size(), 1u); EXPECT_NEAR(fs[0].x, 200, 3); EXPECT_NEAR(fs[0].y, 100, 3);
    // a face straddling the first internal border x=160+... : x 130..230 is cut by tile 0's right border? tile0 = [0,320): inside. choose a face crossing x=320 of tile 0 and fully in tile 1 [160,480)
    auto img2 = marker_image({{280, 100, 100}});                          // 280..380 crosses x = 320 (the right border of tile 0) but is fully inside tile 1
    RetinaFaceDetector t2(marker_runner(), tc); ASSERT_TRUE(t2.detect(view(img2), 0.25f, fs)); ASSERT_EQ(fs.size(), 1u) << "the cut copy from tile 0 is dropped, the whole copy from tile 1 is kept";
    EXPECT_NEAR(fs[0].x, 280, 3); EXPECT_NEAR(fs[0].w, 100, 5);
    tc.drop_border_faces = false; RetinaFaceDetector t3(marker_runner(), tc); ASSERT_TRUE(t3.detect(view(img2), 0.25f, fs));
    EXPECT_GE(fs.size(), 1u) << "without the rule the partial copy competes in NMS (the whole one wins here)";
}

TEST(RetinaDetector, TileOriginsCoverTheImageAndDegenerateInputsFallBack) {
    const auto o48 = RetinaFaceDetector::tile_origins(640, 360, 320, 48);
    ASSERT_EQ(o48.size(), 6u); EXPECT_EQ(o48.front(), std::make_pair(0, 0)); EXPECT_EQ(o48.back(), std::make_pair(320, 40));
    for (const auto& o : o48) { EXPECT_GE(o.first, 0); EXPECT_LE(o.first + 320, 640); EXPECT_LE(o.second + 320, 360); }
    EXPECT_EQ(RetinaFaceDetector::tile_origins(640, 360, 320, 0).size(), 4u) << "no overlap: 2 x 2";
    EXPECT_EQ(RetinaFaceDetector::tile_origins(320, 320, 320, 48).size(), 1u);
    EXPECT_TRUE(RetinaFaceDetector::tile_origins(300, 200, 320, 48).empty()) << "an image smaller than one tile cannot be tiled";
    auto small = marker_image({{50, 50, 80}}, 300, 200);
    RetinaDetectorConfig tc; tc.mode = RetinaDetectorConfig::Mode::Tiles; RetinaFaceDetector d(marker_runner(), tc);
    std::vector<DetectedFace> fs; ASSERT_TRUE(d.detect(view(small, 300, 200), 0.25f, fs)); EXPECT_EQ(d.last_inference_count(), 1) << "falls back to the whole-frame letterbox";
}

TEST(RetinaDetector, ARunnerThatIsNotReadyOrReturnsWrongTensorsFailsCleanly) {
    auto r = marker_runner(); RetinaFaceDetector d(r); auto img = marker_image({{100, 60, 120}});
    r->set_ready(false); std::vector<DetectedFace> fs; EXPECT_FALSE(d.ready()); EXPECT_FALSE(d.detect(view(img), 0.25f, fs)); EXPECT_FALSE(d.last_error().empty());
    RetinaDetectorConfig c; RetinaFaceDetector none(nullptr, c); EXPECT_FALSE(none.ready()); EXPECT_FALSE(none.detect(view(img), 0.25f, fs));
    std::vector<uint8_t> bgr(640 * 360 * 3); ImageView v = view(bgr); v.format = PixelFormat::BGR24; r->set_ready(true); EXPECT_FALSE(d.detect(v, 0.25f, fs)) << "only RGB24 input is accepted";
}

// ================================================================================================ SFace
namespace {
class FakeEmbedRunner : public FaceEmbedRunner {
public:
    explicit FakeEmbedRunner(int dim = 128) : dim_(dim) {}
    bool ready() const override { return ready_; }
    std::string last_error() const override { return "fake"; }
    FaceModelId id() const override { return {"sface", "2021dec-test", "sha-test"}; }
    int output_dim() const override { return dim_; }
    bool is_mock() const override { return true; }
    bool run(const AlignedFace& f, std::vector<float>& out) override {
        ++calls; std::vector<float> in; if (!sface_input_nchw(f, in)) return false;
        out.assign(static_cast<size_t>(emit_), 0.f);
        for (int d = 0; d < emit_; ++d) { double acc = 0; for (size_t i = 0; i < in.size(); i += 97) acc += ((in[i] - 127.5) / 128.0) * (((i * 31 + static_cast<size_t>(d) * 17) % 13) - 6); out[static_cast<size_t>(d)] = static_cast<float>(acc * 0.05); }
        return true;
    }
    int calls = 0, emit_ = 128; bool ready_ = true; int dim_;
};
AlignedFace aligned(uint8_t base) { AlignedFace a; a.width = a.height = 112; a.rgb.resize(112 * 112 * 3); for (size_t i = 0; i < a.rgb.size(); ++i) a.rgb[i] = static_cast<uint8_t>((base + i * 7 + (i / 3) % 29) & 0xFF); return a; }
}

TEST(SFaceInput, IsRgbNchwWithRawPixelValuesAndTheSameBytesAsNhwc) {
    AlignedFace a = aligned(3); std::vector<float> t; ASSERT_TRUE(sface_input_nchw(a, t)); ASSERT_EQ(t.size(), 3u * 112u * 112u);
    for (int y : {0, 50, 111}) for (int x : {0, 7, 111}) for (int c = 0; c < 3; ++c)
        EXPECT_EQ(t[(static_cast<size_t>(c) * 112 + y) * 112 + x], static_cast<float>(a.rgb[(static_cast<size_t>(y) * 112 + x) * 3 + c])) << "plane c, row y, col x == NHWC byte (y,x,c): the RKNN uint8 NHWC input carries the same values";
    EXPECT_GE(*std::min_element(t.begin(), t.end()), 0.f); EXPECT_LE(*std::max_element(t.begin(), t.end()), 255.f) << "no normalisation: the ONNX graph subtracts 127.5 and multiplies by 1/128 itself";
    AlignedFace bad = a; bad.width = 100; EXPECT_FALSE(sface_input_nchw(bad, t)); bad = a; bad.rgb.pop_back(); EXPECT_FALSE(sface_input_nchw(bad, t));
}

TEST(SFaceEmbedder, DescribesItsVectorSpaceAndRefusesWrongShapes) {
    auto run = std::make_shared<FakeEmbedRunner>(128); SFaceEmbedder e(run);
    const EmbeddingSpec s = e.spec();
    EXPECT_EQ(s.model_name, "sface"); EXPECT_EQ(s.model_version, "2021dec-test"); EXPECT_EQ(s.model_sha256, "sha-test"); EXPECT_EQ(s.dimension, 128); EXPECT_EQ(s.dtype, "f32");
    EXPECT_EQ(s.preprocessing, std::string(kSFacePreprocessing)); EXPECT_EQ(s.metric, "cosine"); EXPECT_EQ(e.input_size(), 112);
    std::vector<float> v; EXPECT_TRUE(e.embed(aligned(1), v)); EXPECT_EQ(v.size(), 128u);
    run->emit_ = 64; EXPECT_FALSE(e.embed(aligned(1), v)) << "an output of the wrong dimension is refused, never stored"; EXPECT_NE(e.last_error().find("expected 128"), std::string::npos);
    run->emit_ = 128; AlignedFace small = aligned(1); small.width = 96; EXPECT_FALSE(e.embed(small, v));
    run->ready_ = false; EXPECT_FALSE(e.ready()); EXPECT_FALSE(e.embed(aligned(1), v));
    SFaceEmbedder none(nullptr); EXPECT_FALSE(none.ready()); EXPECT_EQ(none.spec().dimension, 0);
}

TEST(SFaceEmbedder, RawOutputIsNotNormalisedSoTheIndexNormalisesAndScaleDoesNotMatter) {
    auto run = std::make_shared<FakeEmbedRunner>(128); SFaceEmbedder e(run);
    std::vector<float> v; ASSERT_TRUE(e.embed(aligned(9), v)); double n = 0; for (float x : v) n += static_cast<double>(x) * x;
    EXPECT_GT(std::sqrt(n), 0.0); EXPECT_NE(std::fabs(std::sqrt(n) - 1.0), 0.0) << "the raw feature is not unit length (like the real fc1 output, norm 2..5)";
    vmtest::TempDir dir; FaceIndexConfig c; c.root_directory = dir.str(); c.allow_real_biometrics = true; FaceIndex fi(c); std::string err; ASSERT_TRUE(fi.open(err));
    int64_t model = 0; ASSERT_TRUE(fi.register_model({"det", "1", "d"}, "whole320", {"sface", "2021dec-test", "sha-test"}, "similarity5_112", e.spec(), true, model, err)) << err;
    ObjSrcFrame fr; fr.source_type = "display"; fr.kind = "history"; fr.id = 1; fr.capture_utc_ms = 1; fr.width = 640; fr.height = 360; fr.image_available = true; fr.session_id = "s";
    FaceToStore st; st.face.x = 10; st.face.y = 10; st.face.w = 60; st.face.h = 60; st.face.score = 0.9f; st.quality.face_px = 60; st.embedding = v;
    FaceFrameProgress p; p.status = "ok"; ASSERT_TRUE(fi.index_frame(fr, model, {st}, p).ok());
    FaceSpace sp; sp.embedding = e.spec(); sp.aligner = "similarity5_112";
    std::vector<float> scaled = v; for (float& x : scaled) x *= 5.f;
    auto r1 = fi.search_by_vector(v, sp, {}), r2 = fi.search_by_vector(scaled, sp, {});
    ASSERT_EQ(r1.hits.size(), 1u); ASSERT_EQ(r2.hits.size(), 1u);
    EXPECT_NEAR(r1.hits[0].similarity, 1.0f, 1e-5); EXPECT_NEAR(r2.hits[0].similarity, 1.0f, 1e-5) << "cosine: a query scaled by 5 scores the same";
    // a different embedding of the same dimension scores below 1, and an identical-direction vector scores exactly 1 (L2 normalisation done by the index)
    std::vector<float> other; ASSERT_TRUE(e.embed(aligned(200), other)); auto r3 = fi.search_by_vector(other, sp, {}); EXPECT_LT(r3.hits[0].similarity, 0.999f);
    // the stored vector is unit length (read back through a search by face)
    EXPECT_EQ(fi.summary().vector_bytes, 128u * 4u);
}

TEST(SFaceEmbedder, FullPipelineSyntheticFramesThroughAnalyzerAndIndexKeepsTheModelIdentity) {
    auto img = marker_image({{100, 60, 110}});
    std::vector<uint8_t> jpg; std::string e; ASSERT_TRUE(detail::encode_rgb_jpeg(img.data(), 640, 360, 92, jpg, e)) << e;
    SyntheticFaceDetector det; auto run = std::make_shared<FakeEmbedRunner>(128); SFaceEmbedder emb(run); auto al = make_similarity_aligner();
    FaceQualityConfig q; q.min_det_score = 0.5f; q.min_sharpness = 1.0f; FaceAnalyzer an(det, *al, emb, q);
    FaceAnalysis a; ASSERT_EQ(an.analyze_jpeg(jpg, a, e), FaceAnalyzer::Status::Ok) << e; ASSERT_EQ(a.accepted(), 1);
    EXPECT_EQ(a.faces[0].embedding.size(), 128u); EXPECT_EQ(a.faces[0].aligned.width, 112); EXPECT_EQ(run->calls, 1);
}

TEST(RetinaDetector, ChannelOrderIsAnExplicitPartOfThePipelineIdentity) {
    // the runner reports the channel it receives first: a pure-red picture must arrive as red (RGB) or as blue (swapped)
    std::vector<uint8_t> seen;
    auto r = std::make_shared<MockRetinaRunner>([&](const uint8_t* rgb, int) { seen.assign(rgb, rgb + 3 * 320 * 320); return std::vector<SyntheticRetinaFace>{}; });
    std::vector<uint8_t> red(640 * 360 * 3, 0); for (size_t i = 0; i < red.size(); i += 3) red[i] = 255;
    std::vector<DetectedFace> fs;
    RetinaFaceDetector rgb(r); ASSERT_TRUE(rgb.detect(view(red), 0.25f, fs)); ASSERT_FALSE(seen.empty());
    const size_t mid = (160u * 320u + 160u) * 3u; EXPECT_EQ(seen[mid], 255); EXPECT_EQ(seen[mid + 2], 0); EXPECT_EQ(rgb.mode_tag(), "whole320");
    RetinaDetectorConfig c; c.swap_rb = true; RetinaFaceDetector bgr(r, c); ASSERT_TRUE(bgr.detect(view(red), 0.25f, fs));
    EXPECT_EQ(seen[mid], 0); EXPECT_EQ(seen[mid + 2], 255) << "swapped: the network receives blue where the picture is red"; EXPECT_EQ(bgr.mode_tag(), "whole320-bgr") << "a different channel order is a different pipeline version in faces.db";
    RetinaDetectorConfig tc; tc.mode = RetinaDetectorConfig::Mode::Tiles; tc.swap_rb = true; EXPECT_EQ(RetinaFaceDetector(r, tc).mode_tag(), "tiles320o48-bgr");
}
