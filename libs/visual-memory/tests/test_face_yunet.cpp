// SPDX-License-Identifier: MIT
// YuNet adapter (geometry, BGR input tensor, 3-stride decode, NMS, landmark order, rejection reasons) and embedding validation, tested with ANALYTIC tensors from a mock runner.
// No weights and no real face are involved; nothing here says anything about real detection or recognition accuracy.
#include "visualmemory/face_models.h"
#include "visualmemory/face_yunet.h"

#include <gtest/gtest.h>
#include <cmath>
#include <limits>

using namespace visualmemory;

namespace {
ImageView view(const std::vector<uint8_t>& v, int W, int H) { ImageView i; i.data = v.data(); i.width = W; i.height = H; i.stride = W * 3; i.format = PixelFormat::RGB24; return i; }
// Upright face: image-left eye first (our DetectedFace order == YuNet's raw order, see face_yunet.h).
SyntheticYuNetFace face_at(float x, float y, float w, float h, float score = 0.9f) {
    SyntheticYuNetFace f; f.x = x; f.y = y; f.w = w; f.h = h; f.score = score;
    f.landmarks = {{{x + 0.30f * w, y + 0.38f * h}, {x + 0.70f * w, y + 0.38f * h}, {x + 0.50f * w, y + 0.58f * h}, {x + 0.35f * w, y + 0.78f * h}, {x + 0.65f * w, y + 0.78f * h}}};
    return f;
}
}

TEST(YuNetGeometry, NativeScaleTopLeftAndDownscaleNeverUpscale) {
    auto g = yunet_geometry(640, 360, 640, 640);
    EXPECT_FLOAT_EQ(g.scale, 1.0f); EXPECT_EQ(g.resize_w, 640); EXPECT_EQ(g.resize_h, 360);
    g = yunet_geometry(1280, 720, 640, 640);
    EXPECT_FLOAT_EQ(g.scale, 0.5f); EXPECT_EQ(g.resize_w, 640); EXPECT_EQ(g.resize_h, 360);
    g = yunet_geometry(320, 180, 640, 640);
    EXPECT_FLOAT_EQ(g.scale, 1.0f) << "no upscaling unless asked";
    g = yunet_geometry(320, 180, 640, 640, true);
    EXPECT_FLOAT_EQ(g.scale, 2.0f); EXPECT_EQ(g.resize_h, 360);
    EXPECT_FALSE(yunet_geometry(0, 10, 640, 640).valid());
}

TEST(YuNetInput, BgrOrderRawValuesZeroPadding) {
    std::vector<uint8_t> im(8 * 4 * 3); for (size_t i = 0; i < 8 * 4; ++i) { im[i * 3] = 10; im[i * 3 + 1] = 20; im[i * 3 + 2] = 30; }   // R=10 G=20 B=30
    const auto g = yunet_geometry(8, 4, 32, 32);
    std::vector<float> t; ASSERT_TRUE(yunet_input_nchw_bgr(view(im, 8, 4), g, t));
    ASSERT_EQ(t.size(), 3u * 32 * 32);
    const size_t plane = 32 * 32;
    EXPECT_FLOAT_EQ(t[0], 30.0f) << "plane 0 is BLUE (OpenCV blobFromImage swapRB=false on a BGR image)";
    EXPECT_FLOAT_EQ(t[plane], 20.0f); EXPECT_FLOAT_EQ(t[2 * plane], 10.0f);
    EXPECT_FLOAT_EQ(t[7], 30.0f); EXPECT_FLOAT_EQ(t[8], 0.0f) << "right of the picture is zero padding";
    EXPECT_FLOAT_EQ(t[4 * 32], 0.0f) << "below the picture is zero padding";
    ImageView bad = view(im, 8, 4); bad.format = PixelFormat::BGR24;
    EXPECT_FALSE(yunet_input_nchw_bgr(bad, g, t));
}

TEST(YuNetDecode, RoundTripThreeStridesBoxesAndLandmarks) {
    std::vector<SyntheticYuNetFace> truth = {face_at(40, 30, 32, 40), face_at(200, 100, 70, 90), face_at(400, 50, 150, 190)};   // strides 8, 16, 32 in the mock
    auto runner = std::make_shared<MockYuNetRunner>([&](const float*, int) { return truth; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(640 * 360 * 3, 90); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.3f, out)) << det.last_error();
    ASSERT_EQ(out.size(), 3u);
    for (size_t k = 0; k < 3; ++k) {
        const SyntheticYuNetFace* t = nullptr; for (const auto& c : truth) if (std::fabs(c.x - out[k].x) < 2 && std::fabs(c.y - out[k].y) < 2) t = &c;
        ASSERT_NE(t, nullptr) << "no truth match for decoded face " << k;
        EXPECT_NEAR(out[k].w, t->w, 1.0); EXPECT_NEAR(out[k].h, t->h, 1.0); EXPECT_NEAR(out[k].score, 0.9f, 1e-5);
        ASSERT_TRUE(out[k].has_landmarks);
        for (int n = 0; n < 5; ++n) { EXPECT_NEAR(out[k].landmarks[static_cast<size_t>(n)].x, t->landmarks[static_cast<size_t>(n)].x, 0.02); EXPECT_NEAR(out[k].landmarks[static_cast<size_t>(n)].y, t->landmarks[static_cast<size_t>(n)].y, 0.02); }
    }
    EXPECT_GE(out[0].score, out[1].score);
    EXPECT_EQ(det.mode_tag(), "yunet-whole640x640-bgr255");
    EXPECT_TRUE(det.is_mock());
}

TEST(YuNetDecode, LandmarkOrderIsImageLeftEyeFirstAndMatchesAlignerTemplate) {
    auto f = face_at(250, 100, 100, 120);       // eyes at x = 280 and 320
    auto runner = std::make_shared<MockYuNetRunner>([&](const float*, int) { return std::vector<SyntheticYuNetFace>{f}; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(640 * 360 * 3, 100); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.3f, out)); ASSERT_EQ(out.size(), 1u);
    const auto& lm = out[0].landmarks;
    EXPECT_LT(lm[0].x, lm[1].x) << "landmark 0 = eye at the image's left";
    EXPECT_LT(lm[3].x, lm[4].x) << "landmark 3 = mouth corner at the image's left";
    EXPECT_LT(lm[0].y, lm[2].y); EXPECT_LT(lm[2].y, lm[3].y);
    auto al = make_similarity_aligner(); AlignedFace a; std::string why;
    ASSERT_TRUE(al->align(view(im, 640, 360), out[0], a, why)) << why;
    const float* T = a.transform.data();       // [a b tx; c d ty]
    auto map = [&](const FacePoint& p, float& x, float& y) { x = T[0] * p.x + T[1] * p.y + T[2]; y = T[3] * p.x + T[4] * p.y + T[5]; };
    float x, y; map(lm[0], x, y); EXPECT_NEAR(x, 38.2946f, 1.0f); EXPECT_NEAR(y, 51.6963f, 1.0f);      // first row of the ArcFace/SFace template == OpenCV mean_face_shape
    map(lm[1], x, y); EXPECT_NEAR(x, 73.5318f, 1.0f); EXPECT_NEAR(y, 51.5014f, 1.0f);
    // Swapped eyes (a wrong ordering) must NOT be aligned silently.
    DetectedFace sw = out[0]; std::swap(sw.landmarks[0], sw.landmarks[1]); std::swap(sw.landmarks[3], sw.landmarks[4]);
    EXPECT_FALSE(al->align(view(im, 640, 360), sw, a, why)) << "a 180 degree roll is refused by the aligner";
    EXPECT_FALSE(why.empty());
}

TEST(YuNetDecode, DownscaledSourceIsUnmapped) {
    auto f = face_at(100, 80, 60, 80);          // in INPUT coordinates of a 1280x720 -> 640x360 frame: source box is twice as large
    auto runner = std::make_shared<MockYuNetRunner>([&](const float*, int) { return std::vector<SyntheticYuNetFace>{f}; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(1280 * 720 * 3, 80); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 1280, 720), 0.3f, out)); ASSERT_EQ(out.size(), 1u);
    EXPECT_NEAR(out[0].x, 200, 2); EXPECT_NEAR(out[0].y, 160, 2); EXPECT_NEAR(out[0].w, 120, 2); EXPECT_NEAR(out[0].h, 160, 2);
    EXPECT_NEAR(out[0].landmarks[0].x, 2 * f.landmarks[0].x, 0.05);
}

TEST(YuNetDecode, NmsKeepsDistinctFacesAndMergesDuplicatesAndThresholdApplies) {
    auto runner = std::make_shared<MockYuNetRunner>([](const float*, int) {
        return std::vector<SyntheticYuNetFace>{face_at(100, 100, 80, 100, 0.95f), face_at(104, 102, 80, 100, 0.80f), face_at(400, 100, 80, 100, 0.65f)}; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(640 * 360 * 3, 90); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.3f, out));
    // the mock writes one anchor per face: the two overlapping faces map to the same stride-16 cell neighbourhood but different anchors; NMS must merge them
    ASSERT_EQ(out.size(), 2u);
    EXPECT_NEAR(out[0].score, 0.95f, 1e-5);
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.7f, out)); EXPECT_EQ(out.size(), 1u) << "min_score filters before NMS";
}

TEST(YuNetDecode, RejectionReasonsAreSurfacedNotSilent) {
    // a face whose centre is in the zero padding below the 360-row picture: decodes, then is outside the source image
    auto runner = std::make_shared<MockYuNetRunner>([](const float*, int) { return std::vector<SyntheticYuNetFace>{face_at(100, 420, 60, 60, 0.9f), face_at(300, 100, 2, 2, 0.9f)}; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(640 * 360 * 3, 90); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.3f, out));
    EXPECT_TRUE(out.empty());
    bool outside = false, small = false;
    for (const auto& r : det.last_rejections()) { outside |= r.reason == "box_outside_image"; small |= r.reason == "box_too_small"; }
    EXPECT_TRUE(outside); EXPECT_TRUE(small);
}

TEST(YuNetDecode, NonFiniteAndShapeErrorsDoNotCrash) {
    YuNetOutputs o; const auto g = yunet_geometry(640, 640, 640, 640);
    static const int kS[3] = {8, 16, 32};
    for (int k = 0; k < 3; ++k) { auto& s = o.s[static_cast<size_t>(k)]; s.stride = kS[k]; const size_t A = static_cast<size_t>(640 / kS[k]) * (640 / kS[k]); s.cls.assign(A, 0); s.obj.assign(A, 0); s.bbox.assign(A * 4, 0); s.kps.assign(A * 10, 0); }
    o.s[1].cls[5] = 1; o.s[1].obj[5] = 1; o.s[1].bbox[5 * 4 + 2] = std::numeric_limits<float>::infinity();
    std::vector<DetectedFace> fs; std::vector<YuNetRejection> rej; std::string why;
    ASSERT_TRUE(yunet_decode(o, g, {}, fs, &rej, why)); EXPECT_TRUE(fs.empty()); ASSERT_EQ(rej.size(), 1u); EXPECT_EQ(rej[0].reason, "non_finite_output");
    o.s[0].cls[3] = std::nanf(""); o.s[0].obj[3] = 1;
    ASSERT_TRUE(yunet_decode(o, g, {}, fs, &rej, why)); EXPECT_TRUE(fs.empty()) << "a NaN score never passes the threshold";
    o.s[2].kps.resize(10);
    EXPECT_FALSE(yunet_decode(o, g, {}, fs, &rej, why)); EXPECT_NE(why.find("tensor sizes"), std::string::npos);
    MockYuNetRunner bad; bad.set_ready(false); auto br = std::make_shared<MockYuNetRunner>(); br->set_ready(false);
    YuNetFaceDetector d2(br); std::vector<uint8_t> im(64 * 64 * 3); std::vector<DetectedFace> out;
    EXPECT_FALSE(d2.detect(view(im, 64, 64), 0.3f, out)); EXPECT_FALSE(d2.last_error().empty());
}

TEST(FaceEmbeddingValidation, RejectsBadVectorsAndNormalisesGood) {
    std::vector<float> v(128, 0.0f);
    auto r = validate_and_normalise_embedding(v, 128); EXPECT_FALSE(r.ok); EXPECT_EQ(r.why, "near-zero norm");
    v[3] = std::nanf(""); r = validate_and_normalise_embedding(v, 128); EXPECT_FALSE(r.ok); EXPECT_EQ(r.why, "non-finite value");
    v[3] = std::numeric_limits<float>::infinity(); r = validate_and_normalise_embedding(v, 128); EXPECT_FALSE(r.ok);
    std::vector<float> w(127, 1.0f); r = validate_and_normalise_embedding(w, 128); EXPECT_FALSE(r.ok); EXPECT_EQ(r.why, "wrong dimension"); EXPECT_EQ(w.size(), 127u);
    std::vector<float> g(128, 0.0f); g[0] = 3; g[1] = 4; r = validate_and_normalise_embedding(g, 128); ASSERT_TRUE(r.ok);
    EXPECT_NEAR(g[0], 0.6f, 1e-6); EXPECT_NEAR(g[1], 0.8f, 1e-6);
    std::vector<float> a = {1, 0}, b = {0, 2}, c = {-3, 0};
    EXPECT_NEAR(face_cosine(a, b), 0.0, 1e-12); EXPECT_NEAR(face_cosine(a, a), 1.0, 1e-12); EXPECT_NEAR(face_cosine(a, c), -1.0, 1e-12);
    EXPECT_TRUE(std::isnan(face_cosine(a, std::vector<float>{0, 0}))); EXPECT_TRUE(std::isnan(face_cosine(a, std::vector<float>{1})));
    EXPECT_TRUE(std::isnan(face_cosine(a, std::vector<float>{std::nanf(""), 1})));
}

TEST(SFacePreprocessing, RgbRaw0to255Nchw) {
    AlignedFace f; f.width = 112; f.height = 112; f.rgb.assign(112 * 112 * 3, 0);
    f.rgb[0] = 11; f.rgb[1] = 22; f.rgb[2] = 33;                       // first pixel R,G,B
    std::vector<float> t; ASSERT_TRUE(sface_input_nchw(f, t));
    const size_t plane = 112 * 112;
    EXPECT_FLOAT_EQ(t[0], 11.0f) << "plane 0 is RED: OpenCV FaceRecognizerSF::feature uses blobFromImage(aligned_BGR, 1.0, 112x112, 0, swapRB=true), i.e. an RGB 0..255 blob";
    EXPECT_FLOAT_EQ(t[plane], 22.0f); EXPECT_FLOAT_EQ(t[2 * plane], 33.0f);
}

TEST(YuNetDecode, WeakFacesAreReportedForTheQualityGateNotHidden) {
    auto runner = std::make_shared<MockYuNetRunner>([](const float*, int) { return std::vector<SyntheticYuNetFace>{face_at(100, 100, 80, 100, 0.40f), face_at(400, 100, 80, 100, 0.10f)}; });
    YuNetFaceDetector det(runner);
    std::vector<uint8_t> im(640 * 360 * 3, 90); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.25f, out));
    ASSERT_EQ(out.size(), 1u) << "0.40 is reported (the pipeline then rejects it as low_detection_score), 0.10 is noise";
    EXPECT_NEAR(out[0].score, 0.40f, 1e-5);
}

// ================================================================================================ symmetric padding (640x360 in a fixed 640x384 input)
TEST(YuNetPadSymmetric, GeometryIs12PixelsTopAndBottomZeroLeftRight) {
    const auto g = yunet_geometry(640, 360, 640, 384, false, YuNetPad::Symmetric);
    EXPECT_FLOAT_EQ(g.scale, 1.0f); EXPECT_EQ(g.resize_w, 640); EXPECT_EQ(g.resize_h, 360); EXPECT_EQ(g.pad_x, 0); EXPECT_EQ(g.pad_y, 12);
    const auto t = yunet_geometry(640, 360, 640, 384);                 // default stays the OpenCV top-left placement
    EXPECT_EQ(t.pad_x, 0); EXPECT_EQ(t.pad_y, 0); EXPECT_EQ(t.pad, YuNetPad::TopLeft);
    const auto o = yunet_geometry(8, 4, 32, 32, false, YuNetPad::Symmetric);       // both axes, floor of the half
    EXPECT_EQ(o.pad_x, 12); EXPECT_EQ(o.pad_y, 14);
}

TEST(YuNetPadSymmetric, PictureSitsAt12ZeroRowsAboveAndBelowBgrRaw) {
    std::vector<uint8_t> im(640 * 360 * 3); for (int y = 0; y < 360; ++y) for (int x = 0; x < 640; ++x) { im[(static_cast<size_t>(y) * 640 + x) * 3] = 10; im[(static_cast<size_t>(y) * 640 + x) * 3 + 1] = 20; im[(static_cast<size_t>(y) * 640 + x) * 3 + 2] = static_cast<uint8_t>(y % 200 + 30); }
    const auto g = yunet_geometry(640, 360, 640, 384, false, YuNetPad::Symmetric);
    std::vector<float> t; ASSERT_TRUE(yunet_input_nchw_bgr(view(im, 640, 360), g, t));
    const size_t plane = 640u * 384u; ASSERT_EQ(t.size(), plane * 3);
    auto at = [&](int c, int y, int x) { return t[static_cast<size_t>(c) * plane + static_cast<size_t>(y) * 640 + x]; };
    for (int y : {0, 5, 11}) for (int c = 0; c < 3; ++c) { EXPECT_FLOAT_EQ(at(c, y, 0), 0.0f); EXPECT_FLOAT_EQ(at(c, y, 639), 0.0f); }
    for (int y : {372, 380, 383}) for (int c = 0; c < 3; ++c) EXPECT_FLOAT_EQ(at(c, y, 320), 0.0f);
    EXPECT_FLOAT_EQ(at(0, 12, 0), 30.0f) << "first picture row (source y 0, B = y%200+30) sits at input row 12";   // plane 0 = B
    EXPECT_FLOAT_EQ(at(1, 12, 639), 20.0f); EXPECT_FLOAT_EQ(at(2, 12, 7), 10.0f);
    EXPECT_FLOAT_EQ(at(0, 12 + 359, 5), static_cast<float>(359 % 200 + 30)) << "last picture row at input row 371";
    EXPECT_FLOAT_EQ(at(0, 372, 5), 0.0f);
}

TEST(YuNetPadSymmetric, DecodeMapsBackExactlyThroughThe12PixelOffsetIncludingEdgesAndPaddingLandmarks) {
    // truth in SOURCE coordinates; the runner works in INPUT coordinates (source + 12 px vertically)
    auto src_face = [](float x, float y, float w, float h, float score) {
        SyntheticYuNetFace f; f.x = x; f.y = y; f.w = w; f.h = h; f.score = score;
        f.landmarks = {{{x + 0.30f * w, y + 0.38f * h}, {x + 0.70f * w, y + 0.38f * h}, {x + 0.50f * w, y + 0.58f * h}, {x + 0.35f * w, y + 0.78f * h}, {x + 0.65f * w, y + 0.78f * h}}}; return f; };
    std::vector<SyntheticYuNetFace> truth = {src_face(100, 0, 60, 40, 0.95f),             // touches the top edge (y 0..40)
                                             src_face(300, 320, 60, 40, 0.90f),           // touches the bottom edge (y 320..360)
                                             src_face(500, 150, 80, 100, 0.85f)};         // middle
    // a face whose box starts above the picture: its landmarks fall in the top padding (source y < 0)
    truth.push_back(src_face(20, -30, 70, 70, 0.80f));
    auto runner = std::make_shared<MockYuNetRunner>([&](const float*, int) {
        std::vector<SyntheticYuNetFace> in = truth; for (auto& f : in) { f.y += 12; for (auto& p : f.landmarks) p.y += 12; } return in; }, 640, 384);
    YuNetFaceDetector det(runner, {}, false, YuNetPad::Symmetric);
    EXPECT_NE(det.mode_tag().find("padsym"), std::string::npos);
    std::vector<uint8_t> im(640 * 360 * 3, 90); std::vector<DetectedFace> out;
    ASSERT_TRUE(det.detect(view(im, 640, 360), 0.3f, out)) << det.last_error();
    ASSERT_EQ(out.size(), 4u);
    for (const auto& t : truth) {
        const DetectedFace* d = nullptr; for (const auto& c : out) if (std::fabs(c.score - t.score) < 1e-4f) d = &c;
        ASSERT_NE(d, nullptr) << "no detection with score " << t.score;
        const float ex0 = std::max(0.0f, t.x), ey0 = std::max(0.0f, t.y), ex1 = std::min(640.0f, t.x + t.w), ey1 = std::min(360.0f, t.y + t.h);   // box clipped to the source image
        EXPECT_NEAR(d->x, ex0, 1.0f); EXPECT_NEAR(d->y, ey0, 1.0f); EXPECT_NEAR(d->w, ex1 - ex0, 1.0f); EXPECT_NEAR(d->h, ey1 - ey0, 1.0f);
        EXPECT_GE(d->y, 0); EXPECT_LE(d->y + d->h, 360);
        ASSERT_TRUE(d->has_landmarks);
        for (int n = 0; n < 5; ++n) { EXPECT_NEAR(d->landmarks[static_cast<size_t>(n)].x, t.landmarks[static_cast<size_t>(n)].x, 1e-2); EXPECT_NEAR(d->landmarks[static_cast<size_t>(n)].y, t.landmarks[static_cast<size_t>(n)].y, 1e-2) << "landmark " << n << " (unclamped, may be in the padding)"; }
    }
    // the padding landmark really is outside the picture and survives un-padding with its negative source coordinate
    const DetectedFace* top = nullptr; for (const auto& c : out) if (std::fabs(c.score - 0.80f) < 1e-4f) top = &c;
    ASSERT_NE(top, nullptr); EXPECT_LT(top->landmarks[0].y, 0.0f);
    // contrast: the SAME input interpreted top-left would be off by exactly 12 px
    YuNetFaceDetector tl(runner, {}, false, YuNetPad::TopLeft); std::vector<DetectedFace> o2; ASSERT_TRUE(tl.detect(view(im, 640, 360), 0.3f, o2));
    const DetectedFace* m = nullptr; for (const auto& c : o2) if (std::fabs(c.score - 0.85f) < 1e-4f) m = &c; ASSERT_NE(m, nullptr); EXPECT_NEAR(m->y, 150 + 12, 1.0f);
}
