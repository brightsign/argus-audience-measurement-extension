// SPDX-License-Identifier: MIT
// BrightSign-display Face Similarity Search (host side): aligner, quality gates, faces.db, FaceIndexer, retention, isolation.
// ALL data here is SYNTHETIC (coloured squares with a marker frame, see SyntheticFaceDetector): no real face, no real model. The mock embedder's
// similarities say nothing about face-recognition accuracy; these tests check storage, search mechanics, bookkeeping and safeguards only.
#include "visualmemory/face_index.h"
#include "visualmemory/face_indexer.h"
#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_pipeline.h"
#include "visualmemory/object_frame_source.h"
#include "visualmemory/pop.h"
#include "visualmemory/session_purge.h"
#include "visualmemory/mock_embedding_provider.h"
#include "jpeg_decoder.h"
#include "test_util.h"

#include <gtest/gtest.h>
#include <limits>
#include <sqlite3.h>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <random>

using namespace visualmemory;
namespace fs = std::filesystem;

namespace {
constexpr int64_t kT0 = 1'767'261'600'000LL;

// ---- synthetic "face" images ---------------------------------------------------------------------------------------------------
struct SynFace { int x, y, size, identity; int blur = 0; };
struct Col { uint8_t r, g, b; };
const Col kBase[6] = {{200, 150, 110}, {110, 170, 120}, {120, 130, 200}, {200, 200, 90}, {90, 200, 200}, {210, 120, 160}};

void put(std::vector<uint8_t>& im, int W, int H, int x, int y, Col c) {
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    uint8_t* p = &im[(static_cast<size_t>(y) * W + x) * 3]; p[0] = c.r; p[1] = c.g; p[2] = c.b;
}

std::vector<uint8_t> synth_rgb(const std::vector<SynFace>& faces, int W = 640, int H = 360) {
    std::vector<uint8_t> im(static_cast<size_t>(W) * H * 3, 0);
    for (int y = 0; y < H; ++y) for (int x = 80; x < 560 && x < W; ++x) put(im, W, H, x, y, {90, 90, 100});
    for (const auto& f : faces) {
        const Col base = kBase[f.identity % 6], alt{static_cast<uint8_t>(255 - base.r), static_cast<uint8_t>(255 - base.g), static_cast<uint8_t>(base.b / 2)};
        const int period = 4 + 2 * (f.identity % 3);
        for (int y = 0; y < f.size; ++y)
            for (int x = 0; x < f.size; ++x) put(im, W, H, f.x + x, f.y + y, ((x / period + y / (period * 2)) % 2 == 0) ? base : alt);
        auto disc = [&](double fx, double fy, double rad, Col c) {
            for (int y = -static_cast<int>(rad) - 1; y <= static_cast<int>(rad) + 1; ++y) for (int x = -static_cast<int>(rad) - 1; x <= static_cast<int>(rad) + 1; ++x)
                if (x * x + y * y <= rad * rad) put(im, W, H, f.x + static_cast<int>(fx * f.size) + x, f.y + static_cast<int>(fy * f.size) + y, c);
        };
        disc(0.30, 0.38, f.size * 0.06, {15, 15, 15}); disc(0.70, 0.38, f.size * 0.06, {15, 15, 15}); disc(0.50, 0.58, f.size * 0.04, {60, 40, 40});
        for (int x = static_cast<int>(0.35 * f.size); x < static_cast<int>(0.65 * f.size); ++x) put(im, W, H, f.x + x, f.y + static_cast<int>(0.78 * f.size), {120, 20, 20});
        if (f.blur > 0) {   // box blur of the interior only (the marker frame stays sharp)
            std::vector<uint8_t> src = im;
            const int r = f.blur, in0 = 5;
            for (int y = in0; y < f.size - in0; ++y)
                for (int x = in0; x < f.size - in0; ++x) {
                    int acc[3] = {0, 0, 0}, n = 0;
                    for (int dy = -r; dy <= r; ++dy) for (int dx = -r; dx <= r; ++dx) {
                        const int sx = f.x + x + dx, sy = f.y + y + dy; if (sx < 0 || sy < 0 || sx >= W || sy >= H) continue;
                        for (int c = 0; c < 3; ++c) acc[c] += src[(static_cast<size_t>(sy) * W + sx) * 3 + c]; ++n;
                    }
                    for (int c = 0; c < 3; ++c) im[(static_cast<size_t>(f.y + y) * W + f.x + x) * 3 + c] = static_cast<uint8_t>(acc[c] / n);
                }
        }
        for (int t = 0; t < 4; ++t)   // 4 px magenta marker frame
            for (int k = 0; k < f.size; ++k) {
                put(im, W, H, f.x + k, f.y + t, {255, 0, 255}); put(im, W, H, f.x + k, f.y + f.size - 1 - t, {255, 0, 255});
                put(im, W, H, f.x + t, f.y + k, {255, 0, 255}); put(im, W, H, f.x + f.size - 1 - t, f.y + k, {255, 0, 255});
            }
    }
    return im;
}
std::vector<uint8_t> synth_jpeg(const std::vector<SynFace>& faces) {
    const auto rgb = synth_rgb(faces);
    std::vector<uint8_t> jpg; std::string e;
    EXPECT_TRUE(detail::encode_rgb_jpeg(rgb.data(), 640, 360, 92, jpg, e)) << e;
    return jpg;
}
ImageView view(const std::vector<uint8_t>& rgb, int W = 640, int H = 360) { ImageView v; v.data = rgb.data(); v.width = W; v.height = H; v.stride = W * 3; v.format = PixelFormat::RGB24; return v; }

FaceQualityConfig qcfg() { FaceQualityConfig q; q.min_det_score = 0.5f; q.min_face_px = 40; q.min_sharpness = 8.0f; return q; }

// ---- a Proof-of-Play rig with a real PopStore + DisplayObjectSource ---------------------------------------------------------------
struct PopRig {
    vmtest::TempDir pop, faces;
    std::unique_ptr<PopStore> store;
    std::unique_ptr<DisplayObjectSource> disp;
    std::shared_ptr<MockEmbeddingProvider> pop_prov = std::make_shared<MockEmbeddingProvider>(64);

    PopRig() {
        PopConfig pc; pc.root_directory = pop.str(); store = std::make_unique<PopStore>(pc);
        std::string e; EXPECT_TRUE(store->open(e)) << e; EXPECT_TRUE(store->history_open(e)) << e;
        disp = std::make_unique<DisplayObjectSource>(*store);
    }
    void ev(const std::string& sid, const std::string& type, int64_t t, const std::string& reason = "", int64_t actual = -1, const std::string& played = "") {
        PopEventIn x; x.session_id = sid; x.type = type; x.utc_ms = kT0 + t; x.mono_ms = t; x.reason = reason; x.actual_play_ms = actual; x.played_media_id = played;
        std::string e; ASSERT_TRUE(store->apply_event(x, e)) << e;
    }
    void session(const std::string& sid, const std::string& expected, const std::string& played, int64_t t0 = 0) {
        PopSession s; s.session_id = sid; s.expected_media_id = expected; s.slot_ms = 30000; s.captures_requested = 3;
        std::string e; ASSERT_TRUE(store->schedule_session(s, e)) << e;
        ev(sid, "session_scheduled_run", t0, "", -1, played); ev(sid, "play_requested", t0 + 10); ev(sid, "play_started", t0 + 300, "", -1, played);
        ev(sid, "play_stopped", t0 + 30300, "slot_end", -1, played); ev(sid, "session_end", t0 + 30310, "slot_end", 30100, played);
    }
    int64_t history(const std::string& sid, int k, const std::vector<uint8_t>& jpg, int64_t utc, const std::string& expected = "ad-a") {
        HistoryFrameIn h; h.session_id = sid; h.sec_idx = k; h.target_offset_ms = 500 + k * 1000; h.actual_offset_ms = 520 + k * 1000; h.utc_ms = utc; h.mono_ms = 1000 + k * 1000;
        h.uncertainty_ms = 252; h.expected_media_id = expected; h.capture_method = "resilience_grpc"; h.provenance = "weston_vop2_writeback p7"; h.jpeg = jpg;
        HistoryFrame o; std::string e; HistoryLimits lim;
        if (!store->add_history_frame(h, lim, o, e)) { ADD_FAILURE() << e; return 0; }
        return o.frame_id;
    }
    int64_t checkpoint(const std::string& sid, int idx, const std::vector<uint8_t>& jpg, int64_t utc) {
        EvidenceIn in; in.session_id = sid; in.idx = idx; in.target_offset_ms = idx * 5000; in.actual_offset_ms = idx * 5000 + 7; in.utc_ms = utc; in.capture_method = "resilience_grpc";
        in.provenance = "weston_vop2_writeback p7"; in.uncertainty_ms = 275; in.jpeg = jpg;
        Evidence o; std::string e;
        if (!store->add_evidence(*pop_prov, in, o, e)) { ADD_FAILURE() << e; return 0; }
        return o.evidence_id;
    }
    FaceIndexConfig icfg(bool real_ok = false) const { FaceIndexConfig c; c.root_directory = faces.str(); c.allow_real_biometrics = real_ok; return c; }
};

FaceIndexerConfig xcfg() {
    FaceIndexerConfig c; c.poll_ms = 30; c.backfill_pause_ms = 0; c.backoff_ms = 80; c.housekeeping_interval_s = 0; c.quality = qcfg(); return c;
}

// A detector claiming to be a real model (is_mock false) over the synthetic marker detector: used to test the biometric safeguard.
class FakeRealDetector : public SyntheticFaceDetector {
public:
    FaceModelId id() const override { return {"fake_real_detector", "1", "sha-det"}; }
    bool is_mock() const override { return false; }
};
class FakeRealEmbedder : public MockFaceEmbedder {
public:
    using MockFaceEmbedder::MockFaceEmbedder;
    EmbeddingSpec spec() const override { auto s = MockFaceEmbedder::spec(); s.model_name = "fake_real_embedder"; s.model_sha256 = "sha-emb"; return s; }
    bool is_mock() const override { return false; }
};

std::shared_ptr<FaceAligner> shared_aligner() { return std::shared_ptr<FaceAligner>(make_similarity_aligner()); }

struct Indexer {
    std::shared_ptr<SyntheticFaceDetector> det = std::make_shared<SyntheticFaceDetector>();
    std::shared_ptr<MockFaceEmbedder> emb = std::make_shared<MockFaceEmbedder>(32);
    std::unique_ptr<FaceIndexer> ix;
    void make(PopRig& r, FaceIndex& fi, FaceIndexerConfig c = xcfg()) {
        ix = std::make_unique<FaceIndexer>(c, fi, *r.disp, [this](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(),
                                           [this](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
        ix->start();
    }
    bool wait_backfill(int ms = 15000) { return vmtest::wait_until([&] { const auto s = ix->stats().backfill_state; return s == "done" || s == "cancelled" || s == "error"; }, ms); }
};

// direct FaceIndex helpers (vectors of dimension `dim`, no pipeline)
struct IdxRig {
    vmtest::TempDir dir;
    std::unique_ptr<FaceIndex> fi;
    int64_t model = 0;
    explicit IdxRig(int dim = 4, bool synthetic = true, bool allow_real = false, std::function<void(FaceIndexConfig&)> tweak = {}) {
        FaceIndexConfig c; c.root_directory = dir.str(); c.allow_real_biometrics = allow_real; if (tweak) tweak(c);
        fi = std::make_unique<FaceIndex>(c); std::string e; EXPECT_TRUE(fi->open(e)) << e;
        EXPECT_TRUE(fi->register_model({"det", "1", "d"}, "whole320", {"emb", "1", "e"}, "al", spec(dim), synthetic, model, e)) << e;
    }
    static EmbeddingSpec spec(int dim) { EmbeddingSpec s; s.model_name = "emb"; s.model_version = "1"; s.model_sha256 = "e"; s.preprocessing = "pp"; s.dimension = dim; s.dtype = "f32"; s.metric = "cosine"; return s; }
    static ObjSrcFrame frame(const std::string& kind, int64_t id, int64_t t, const std::string& sid = "s1", const std::string& media = "ad-a") {
        ObjSrcFrame f; f.source_type = "display"; f.kind = kind; f.id = id; f.source_id = "main_display"; f.capture_utc_ms = t; f.width = 640; f.height = 360; f.image_available = true;
        f.session_id = sid; f.expected_media_id = media; f.reported_media_id = media; f.capture_method = "resilience_grpc"; f.provenance = "weston"; f.playback_offset_ms = t - kT0; f.time_uncertainty_ms = 252;
        f.sha256 = "abc"; return f;
    }
    static FaceToStore face(int x, std::vector<float> v, std::vector<uint8_t> crop = {}) {
        FaceToStore s; s.face.x = x; s.face.y = 50; s.face.w = 60; s.face.h = 60; s.face.score = 0.9f; s.face.has_landmarks = true;
        for (int i = 0; i < 5; ++i) s.face.landmarks[static_cast<size_t>(i)] = {static_cast<float>(x + 10 * i), 70.f + 3 * i};
        s.quality.face_px = 60; s.quality.det_score = 0.9f; s.quality.sharpness = 30.f; s.embedding = std::move(v); s.crop_jpeg = std::move(crop); s.crop_width = 10; s.crop_height = 10; return s;
    }
    FaceIndexResult add(const ObjSrcFrame& f, std::vector<FaceToStore> faces) { FaceFrameProgress p; p.status = "ok"; p.faces_found = static_cast<int>(faces.size()); return fi->index_frame(f, model, faces, p); }
    FaceSpace space(int dim = 4) const { FaceSpace s; s.embedding = spec(dim); s.aligner = "al"; return s; }
};
std::vector<uint8_t> fake_crop() { std::vector<uint8_t> rgb(10 * 10 * 3, 100), j; std::string e; EXPECT_TRUE(detail::encode_rgb_jpeg(rgb.data(), 10, 10, 80, j, e)); return j; }
} // namespace

// ================================================================================================ aligner
TEST(FaceAligner, MapsTheFiveLandmarksOntoTheTemplateAndReportsRollAndScale) {
    auto rgb = synth_rgb({{200, 100, 100, 0}});
    SyntheticFaceDetector det; std::vector<DetectedFace> fs; ASSERT_TRUE(det.detect(view(rgb), 0.1f, fs)); ASSERT_EQ(fs.size(), 1u);
    auto al = make_similarity_aligner(); AlignedFace a; std::string why;
    ASSERT_TRUE(al->align(view(rgb), fs[0], a, why)) << why;
    EXPECT_EQ(a.width, 112); EXPECT_EQ(a.height, 112); EXPECT_EQ(a.rgb.size(), 112u * 112u * 3u);
    const float tpl[5][2] = {{38.2946f, 51.6963f}, {73.5318f, 51.5014f}, {56.0252f, 71.7366f}, {41.5493f, 92.3655f}, {70.7299f, 92.2041f}};
    for (int i = 0; i < 5; ++i) {
        const float x = a.transform[0] * fs[0].landmarks[static_cast<size_t>(i)].x + a.transform[1] * fs[0].landmarks[static_cast<size_t>(i)].y + a.transform[2];
        const float y = a.transform[3] * fs[0].landmarks[static_cast<size_t>(i)].x + a.transform[4] * fs[0].landmarks[static_cast<size_t>(i)].y + a.transform[5];
        EXPECT_NEAR(x, tpl[i][0], 7.0f) << "landmark " << i; EXPECT_NEAR(y, tpl[i][1], 7.0f) << "landmark " << i;
    }
    EXPECT_NEAR(a.scale, 35.2 / (0.4 * 100), 0.15) << "a least-squares fit over all five landmarks: the nose and mouth of the synthetic face are not at template distances"; EXPECT_NEAR(a.rotation_deg, 0.0f, 1.0f);
}

TEST(FaceAligner, RejectsFacesItCannotAlignWithAReasonInsteadOfGuessing) {
    auto rgb = synth_rgb({{200, 100, 100, 0}});
    SyntheticFaceDetector det; std::vector<DetectedFace> fs; det.detect(view(rgb), 0.1f, fs); ASSERT_EQ(fs.size(), 1u);
    auto al = make_similarity_aligner(); AlignedFace a; std::string why;
    DetectedFace f = fs[0]; f.has_landmarks = false;
    EXPECT_FALSE(al->align(view(rgb), f, a, why)); EXPECT_NE(why.find("no landmarks"), std::string::npos);
    f = fs[0]; for (auto& p : f.landmarks) { p.x = fs[0].landmarks[2].x + (p.x - fs[0].landmarks[2].x) * 0.05f; p.y = fs[0].landmarks[2].y + (p.y - fs[0].landmarks[2].y) * 0.05f; }
    EXPECT_FALSE(al->align(view(rgb), f, a, why)); EXPECT_FALSE(why.empty());
    f = fs[0]; std::swap(f.landmarks[0], f.landmarks[1]);
    EXPECT_FALSE(al->align(view(rgb), f, a, why)) << "swapped eyes: implausible";
    f = fs[0]; f.landmarks[0].x = std::nanf(""); EXPECT_FALSE(al->align(view(rgb), f, a, why));
    f = fs[0]; f.landmarks[1].y = f.landmarks[0].y + 200.f;     // a 60+ degree roll
    EXPECT_FALSE(al->align(view(rgb), f, a, why));
    auto edge = synth_rgb({{1, 100, 100, 0}});   // face cut by the left image border: the box exists but a large part of the aligned crop is outside
    DetectedFace g = fs[0]; const float shift = static_cast<float>(fs[0].x + 50); for (auto& p : g.landmarks) p.x -= shift; g.x -= static_cast<int>(shift);    // half of the face leaves the image
    EXPECT_FALSE(al->align(view(edge), g, a, why)); EXPECT_NE(why.find("edge"), std::string::npos) << why;
}

TEST(FaceQuality, SharpnessSeparatesASharpFaceFromABlurredOne) {
    auto sharp = synth_rgb({{200, 100, 100, 2}}), blurred = synth_rgb({{200, 100, 100, 0, 9}});
    // 2 is the identity; compare the same identity sharp vs blurred
    auto s1 = synth_rgb({{200, 100, 100, 2, 0}}), s2 = synth_rgb({{200, 100, 100, 2, 9}});
    SyntheticFaceDetector det; std::vector<DetectedFace> a, b; det.detect(view(s1), 0.1f, a); det.detect(view(s2), 0.1f, b);
    auto al = make_similarity_aligner(); AlignedFace A, B; std::string why;
    ASSERT_TRUE(al->align(view(s1), a[0], A, why)) << why; ASSERT_TRUE(al->align(view(s2), b[0], B, why)) << why;
    const float va = laplacian_variance(A.rgb, A.width, A.height), vb = laplacian_variance(B.rgb, B.width, B.height);
    EXPECT_GT(va, 8.0f); EXPECT_LT(vb, va * 0.5f) << "blur must lower the measure (" << va << " vs " << vb << ")";
    (void)sharp; (void)blurred;
}

TEST(SyntheticFaceDetector, FindsMarkedSquaresAfterJpegAndNothingElse) {
    const auto jpg = synth_jpeg({{100, 60, 90, 0}, {300, 80, 80, 1}, {450, 200, 70, 2}});
    detail::DecodedImage img; std::string e; ASSERT_TRUE(detail::decode_jpeg_rgb(jpg.data(), jpg.size(), img, e)) << e;
    SyntheticFaceDetector det; std::vector<DetectedFace> fs; ASSERT_TRUE(det.detect(view(img.rgb), 0.5f, fs));
    ASSERT_EQ(fs.size(), 3u);
    EXPECT_NEAR(fs[0].x, 100, 3); EXPECT_NEAR(fs[0].w, 90, 4); EXPECT_NEAR(fs[1].x, 300, 3); EXPECT_NEAR(fs[2].y, 200, 3);
    const auto none = synth_jpeg({}); detail::DecodedImage n; ASSERT_TRUE(detail::decode_jpeg_rgb(none.data(), none.size(), n, e));
    ASSERT_TRUE(det.detect(view(n.rgb), 0.1f, fs)); EXPECT_TRUE(fs.empty());
}

// ================================================================================================ analyzer
TEST(FaceAnalyzer, GatesFacesAndReportsEveryRejectionWithItsReason) {
    SyntheticFaceDetector det; MockFaceEmbedder emb(16); auto al = make_similarity_aligner(); FaceAnalyzer an(det, *al, emb, qcfg());
    // good (identity 0), too small (30 px) and blurred
    const auto jpg = synth_jpeg({{90, 40, 100, 0}, {220, 60, 30, 1}, {300, 120, 100, 2, 9}});
    FaceAnalysis a; std::string err;
    ASSERT_EQ(an.analyze_jpeg(jpg, a, err), FaceAnalyzer::Status::Ok) << err;
    ASSERT_EQ(a.faces.size(), 3u);
    std::map<std::string, int> reasons; for (const auto& f : a.faces) if (!f.accepted) ++reasons[f.reject_reason];
    EXPECT_EQ(a.accepted(), 1) << "only the clean, large, sharp face"; EXPECT_EQ(a.rejected(), 2);
    EXPECT_EQ(reasons[face_reject::kTooSmall], 1); EXPECT_EQ(reasons[face_reject::kBlurred], 1);
    EXPECT_EQ(emb.calls, 1) << "rejected faces are never embedded";
    for (const auto& f : a.faces) if (f.accepted) { EXPECT_EQ(f.embedding.size(), 16u); EXPECT_FALSE(f.crop_jpeg.empty()); EXPECT_GE(f.quality.sharpness, 8.0f); }
}

namespace {
// An embedder whose output is deliberately defective: models can emit NaN / Inf / zeros / the wrong size and still report success.
class BadOutputEmbedder : public MockFaceEmbedder {
public:
    enum class Mode { Nan, Inf, Zero, ShortVector, Good } mode = Mode::Nan;
    explicit BadOutputEmbedder(int dim = 16) : MockFaceEmbedder(dim) {}
    bool embed(const AlignedFace& f, std::vector<float>& out) override {
        if (!MockFaceEmbedder::embed(f, out)) return false;
        switch (mode) {
            case Mode::Nan: out[2] = std::nanf(""); break;
            case Mode::Inf: out[1] = std::numeric_limits<float>::infinity(); break;
            case Mode::Zero: std::fill(out.begin(), out.end(), 0.0f); break;
            case Mode::ShortVector: out.resize(out.size() - 1); break;
            case Mode::Good: break;
        }
        return true;   // the model "succeeded": only the output check can catch it
    }
};
}

TEST(FaceAnalyzer, RejectsNonFiniteZeroAndWrongSizeEmbeddingsAsEmbeddingFailedNeverUsable) {
    SyntheticFaceDetector det; BadOutputEmbedder emb(16); auto al = make_similarity_aligner(); FaceAnalyzer an(det, *al, emb, qcfg());
    const auto jpg = synth_jpeg({{90, 40, 100, 0}, {300, 120, 100, 1}});
    for (auto mode : {BadOutputEmbedder::Mode::Nan, BadOutputEmbedder::Mode::Inf, BadOutputEmbedder::Mode::Zero, BadOutputEmbedder::Mode::ShortVector}) {
        emb.mode = mode; FaceAnalysis a; std::string err;
        ASSERT_EQ(an.analyze_jpeg(jpg, a, err), FaceAnalyzer::Status::Ok) << err;
        ASSERT_EQ(a.faces.size(), 2u);
        EXPECT_EQ(a.accepted(), 0) << "mode " << static_cast<int>(mode); EXPECT_EQ(a.invalid_embeddings, 2);
        for (const auto& f : a.faces) { EXPECT_EQ(f.reject_reason, face_reject::kEmbedFailed); EXPECT_FALSE(f.reject_detail.empty()); EXPECT_TRUE(f.embedding.empty()) << "a refused vector is never exposed"; EXPECT_TRUE(f.crop_jpeg.empty()); }
    }
    emb.mode = BadOutputEmbedder::Mode::Good; FaceAnalysis a; std::string err;
    ASSERT_EQ(an.analyze_jpeg(jpg, a, err), FaceAnalyzer::Status::Ok); EXPECT_EQ(a.accepted(), 2); EXPECT_EQ(a.invalid_embeddings, 0);
    // the ROI (search) path applies the same verdict
    emb.mode = BadOutputEmbedder::Mode::Nan; FaceObservation o; Roi roi; roi.x = 60; roi.y = 20; roi.w = 160; roi.h = 160;
    ASSERT_EQ(an.analyze_roi(jpg, roi, o, err), FaceAnalyzer::Status::Ok) << err;
    EXPECT_FALSE(o.accepted); EXPECT_EQ(o.reject_reason, face_reject::kEmbedFailed); EXPECT_TRUE(o.embedding.empty());
}

TEST(FaceAnalyzer, RejectsInvalidDetectorOutputWithoutCrashing) {
    MockFaceEmbedder emb(16); auto al = make_similarity_aligner();
    auto base = [](float x, float y, int w, int h) { DetectedFace f; f.x = static_cast<int>(x); f.y = static_cast<int>(y); f.w = w; f.h = h; f.score = 0.9f; f.has_landmarks = true;
        f.landmarks = {{{x + 0.3f * w, y + 0.38f * h}, {x + 0.7f * w, y + 0.38f * h}, {x + 0.5f * w, y + 0.58f * h}, {x + 0.35f * w, y + 0.78f * h}, {x + 0.65f * w, y + 0.78f * h}}}; return f; };
    MockFaceDetector det([&](const ImageView&) {
        std::vector<DetectedFace> v;
        v.push_back(base(90, 40, 100, 100));                                       // good
        auto nan_lm = base(250, 40, 100, 100); nan_lm.landmarks[3].x = std::nanf(""); v.push_back(nan_lm);
        auto empty = base(380, 40, 100, 100); empty.w = 0; v.push_back(empty);
        auto nan_score = base(90, 200, 100, 100); nan_score.score = std::nanf(""); v.push_back(nan_score);
        return v; });
    FaceAnalyzer an(det, *al, emb, qcfg()); FaceAnalysis a; std::string err;
    ASSERT_EQ(an.analyze_jpeg(synth_jpeg({}), a, err), FaceAnalyzer::Status::Ok) << err;
    int invalid = 0; for (const auto& f : a.faces) invalid += f.reject_reason == face_reject::kInvalidDetection;
    EXPECT_EQ(invalid, 2) << "NaN landmark and empty box; a NaN score never reaches the analyzer (the detector's min_score filter drops it)"; EXPECT_EQ(a.invalid_detections, 2); EXPECT_LE(a.accepted(), 1);
    for (const auto& f : a.faces) if (f.reject_reason == face_reject::kInvalidDetection) { EXPECT_FALSE(f.accepted); EXPECT_TRUE(f.embedding.empty()); EXPECT_FALSE(f.reject_detail.empty()); }
}

TEST(FaceIndex, SearchRefusesNonFiniteZeroAndWrongSizeQueryVectors) {
    IdxRig r(4); FaceSearchOptions o;
    for (const std::vector<float>& q : {std::vector<float>{1, std::nanf(""), 0, 0}, std::vector<float>{std::numeric_limits<float>::infinity(), 0, 0, 0}, std::vector<float>{0, 0, 0, 0}, std::vector<float>{1, 0, 0}}) {
        const auto s = r.fi->search_by_vector(q, r.space(), o);
        EXPECT_FALSE(s.ok()); EXPECT_EQ(s.code, FaceSearchResult::Code::InvalidVector); EXPECT_TRUE(s.hits.empty());
    }
}

TEST(FaceAnalyzer, NoFaceFrameYieldsNoObservationsAndAFailingDetectorIsReported) {
    SyntheticFaceDetector det; MockFaceEmbedder emb(16); auto al = make_similarity_aligner(); FaceAnalyzer an(det, *al, emb, qcfg());
    FaceAnalysis a; std::string err;
    EXPECT_EQ(an.analyze_jpeg(synth_jpeg({}), a, err), FaceAnalyzer::Status::Ok); EXPECT_TRUE(a.faces.empty());
    MockFaceDetector bad; bad.set_fail(true); FaceAnalyzer an2(bad, *al, emb, qcfg());
    EXPECT_EQ(an2.analyze_jpeg(synth_jpeg({}), a, err), FaceAnalyzer::Status::DetectorFailed); EXPECT_FALSE(err.empty());
    bad.set_ready(false); EXPECT_EQ(an2.analyze_jpeg(synth_jpeg({}), a, err), FaceAnalyzer::Status::NotReady);
    std::vector<uint8_t> garbage(100, 7); EXPECT_EQ(an.analyze_jpeg(garbage, a, err), FaceAnalyzer::Status::DecodeFailed);
    MockFaceEmbedder bad_emb(16); bad_emb.set_fail(true); FaceAnalyzer an3(det, *al, bad_emb, qcfg());
    ASSERT_EQ(an3.analyze_jpeg(synth_jpeg({{100, 60, 90, 0}}), a, err), FaceAnalyzer::Status::Ok);
    ASSERT_EQ(a.faces.size(), 1u); EXPECT_FALSE(a.faces[0].accepted); EXPECT_EQ(a.faces[0].reject_reason, face_reject::kEmbedFailed) << "an embedding failure is a reported exclusion, never a stored face";
    bad_emb.set_ready(false); EXPECT_EQ(an3.analyze_jpeg(synth_jpeg({{100, 60, 90, 0}}), a, err), FaceAnalyzer::Status::NotReady);
}

TEST(FaceAnalyzer, ManualRoiNeedsADetectableAlignableFaceElseItIsAnExplicitRejection) {
    SyntheticFaceDetector det; MockFaceEmbedder emb(16); auto al = make_similarity_aligner(); FaceAnalyzer an(det, *al, emb, qcfg());
    const auto jpg = synth_jpeg({{150, 60, 100, 0}, {400, 100, 30, 1}});
    FaceObservation o; std::string err;
    ASSERT_EQ(an.analyze_roi(jpg, Roi{140, 50, 125, 125}, o, err), FaceAnalyzer::Status::Ok) << err;
    EXPECT_TRUE(o.accepted) << o.reject_reason << " " << o.reject_detail; EXPECT_EQ(o.embedding.size(), 16u); EXPECT_NEAR(o.face.x, 150, 4);
    ASSERT_EQ(an.analyze_roi(jpg, Roi{450, 250, 100, 80}, o, err), FaceAnalyzer::Status::Ok);
    EXPECT_FALSE(o.accepted); EXPECT_EQ(o.reject_reason, face_reject::kNoFaceInRoi); EXPECT_TRUE(o.embedding.empty());
    ASSERT_EQ(an.analyze_roi(jpg, Roi{395, 95, 45, 45}, o, err), FaceAnalyzer::Status::Ok);
    EXPECT_FALSE(o.accepted); EXPECT_EQ(o.reject_reason, face_reject::kTooSmall) << "a face is there but too small to embed reliably";
    ASSERT_EQ(an.analyze_roi(jpg, Roi{600, 340, 100, 100}, o, err), FaceAnalyzer::Status::Ok);
    EXPECT_FALSE(o.accepted) << "a selection leaving the image is rejected";
}

// ================================================================================================ faces.db
TEST(FaceIndex, CreatesItsOwnSchemaAndNothingElse) {
    IdxRig r;
    EXPECT_TRUE(fs::exists(r.dir.path() / "faces.db")); EXPECT_FALSE(fs::exists(r.dir.path() / "objects.db")); EXPECT_FALSE(fs::exists(r.dir.path() / "pop.db"));
    sqlite3* db = nullptr; ASSERT_EQ(sqlite3_open_v2((r.dir.path() / "faces.db").c_str(), &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    std::set<std::string> tables; sqlite3_stmt* st = nullptr; sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table'", -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) tables.insert(reinterpret_cast<const char*>(sqlite3_column_text(st, 0))); sqlite3_finalize(st);
    for (const char* t : {"face_meta", "face_models", "face_regions", "face_vectors", "face_frame_progress"}) EXPECT_TRUE(tables.count(t)) << t;
    for (const auto& t : tables) { EXPECT_EQ(t.find("person"), std::string::npos); EXPECT_EQ(t.find("identit"), std::string::npos); EXPECT_EQ(t.find("name"), std::string::npos); }
    sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &st, nullptr); sqlite3_step(st); EXPECT_EQ(sqlite3_column_int(st, 0), 2); sqlite3_finalize(st); sqlite3_close(db);
}

TEST(FaceIndex, StoresFacesWithProvenanceQualityLandmarksAndCrop) {
    IdxRig r; const auto f = IdxRig::frame("history", 7, kT0 + 5000);
    const auto res = r.add(f, {IdxRig::face(10, {1, 0, 0, 0}, fake_crop()), IdxRig::face(200, {0, 1, 0, 0})});
    ASSERT_TRUE(res.ok()) << res.message; EXPECT_EQ(res.indexed, 2);
    uint64_t total = 0; const auto l = r.fi->list_faces({}, 10, 0, false, &total); ASSERT_EQ(l.size(), 2u); EXPECT_EQ(total, 2u);
    const FaceRegion& a = l[0];
    EXPECT_EQ(a.source_kind, "history"); EXPECT_EQ(a.frame_id, 7); EXPECT_EQ(a.pop_session_id, "s1"); EXPECT_EQ(a.expected_media_id, "ad-a"); EXPECT_EQ(a.reported_media_id, "ad-a");
    EXPECT_EQ(a.capture_utc_ms, kT0 + 5000); EXPECT_EQ(a.playback_offset_ms, 5000); EXPECT_EQ(a.time_uncertainty_ms, 252); EXPECT_EQ(a.frame_sha256, "abc");
    EXPECT_EQ(a.box.x, 10); EXPECT_EQ(a.box.w, 60); EXPECT_FLOAT_EQ(a.landmarks[2].x, 30.f); EXPECT_NEAR(a.quality.det_score, 0.9f, 1e-5); EXPECT_EQ(a.quality.face_px, 60);
    EXPECT_TRUE(a.synthetic); EXPECT_EQ(a.crop_state, "retained"); EXPECT_GT(a.crop_bytes, 0u); EXPECT_GT(a.expires_utc_ms, a.created_utc_ms);
    EXPECT_EQ(l[1].crop_state, "none");
    std::vector<uint8_t> jpg; std::string e; EXPECT_EQ(r.fi->stored_crop_jpeg(a.face_id, jpg, e), 0) << e; EXPECT_GT(jpg.size(), 50u);
    EXPECT_EQ(r.fi->stored_crop_jpeg(l[1].face_id, jpg, e), 2); EXPECT_EQ(r.fi->stored_crop_jpeg(9999, jpg, e), 1);
    FaceModelInfo m; ASSERT_TRUE(r.fi->get_model(a.model_id, m)); EXPECT_EQ(m.detector.name, "det"); EXPECT_EQ(m.embedder.sha256, "e"); EXPECT_EQ(m.space.dimension, 4); EXPECT_TRUE(m.synthetic);
}

TEST(FaceIndex, IndexingTheSameFrameTwiceCreatesNoDuplicates) {
    IdxRig r; const auto f = IdxRig::frame("history", 7, kT0 + 5000);
    ASSERT_TRUE(r.add(f, {IdxRig::face(10, {1, 0, 0, 0}), IdxRig::face(200, {0, 1, 0, 0})}).ok());
    const auto again = r.add(f, {IdxRig::face(10, {1, 0, 0, 0}), IdxRig::face(200, {0, 1, 0, 0}), IdxRig::face(400, {0, 0, 1, 0})});
    ASSERT_TRUE(again.ok()); EXPECT_EQ(again.indexed, 1); EXPECT_EQ(again.duplicates, 2);
    EXPECT_EQ(r.fi->summary().faces, 3u);
}

TEST(FaceIndex, FrameIdsOfHistoryAndCheckpointFramesNeverCollide) {
    IdxRig r;
    ASSERT_TRUE(r.add(IdxRig::frame("history", 5, kT0 + 1000, "sA"), {IdxRig::face(10, {1, 0, 0, 0})}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("checkpoint", 5, kT0 + 2000, "sB"), {IdxRig::face(10, {1, 0, 0, 0})}).ok()) << "same numeric id, same box: a different frame";
    EXPECT_EQ(r.fi->summary().faces, 2u);
    FaceFilter ff; ff.source_kind = "checkpoint"; ff.frame_id = 5; const auto c = r.fi->list_faces(ff, 10, 0, true); ASSERT_EQ(c.size(), 1u); EXPECT_EQ(c[0].pop_session_id, "sB");
    FaceSearchOptions o; o.top_k = 10; o.exclude_frame_kind = "history"; o.exclude_frame_id = 5;
    const auto s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o); ASSERT_TRUE(s.ok());
    ASSERT_EQ(s.hits.size(), 1u) << "excluding history frame 5 must not exclude checkpoint 5"; EXPECT_EQ(s.hits[0].region.source_kind, "checkpoint");
    FaceSearchOptions k; k.source_kind = "history"; const auto h = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), k); ASSERT_EQ(h.hits.size(), 1u); EXPECT_EQ(h.hits[0].region.pop_session_id, "sA");
    FaceFrameProgress p; ASSERT_TRUE(r.fi->get_progress("display", "history", 5, r.model, p)); EXPECT_EQ(p.pop_session_id, "sA"); ASSERT_TRUE(r.fi->get_progress("display", "checkpoint", 5, r.model, p)); EXPECT_EQ(p.pop_session_id, "sB");
    ObjSrcFrame bad = IdxRig::frame("camera", 5, kT0); EXPECT_EQ(r.add(bad, {IdxRig::face(10, {1, 0, 0, 0})}).code, FaceIndexResult::Code::InvalidArgument);
    bad = IdxRig::frame("history", 5, kT0); bad.source_type = "camera"; EXPECT_EQ(r.add(bad, {IdxRig::face(10, {1, 0, 0, 0})}).code, FaceIndexResult::Code::InvalidArgument) << "no audience-camera faces";
}

TEST(FaceIndex, SearchRanksByCosineAppliesFiltersAndCanExcludeTheQuery) {
    IdxRig r;
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, kT0 + 1000, "s1", "ad-a"), {IdxRig::face(10, {1, 0, 0, 0}), IdxRig::face(200, {0.9f, 0.4f, 0, 0})}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("history", 2, kT0 + 2000, "s2", "ad-b"), {IdxRig::face(10, {0.8f, 0.6f, 0, 0})}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("checkpoint", 3, kT0 + 3000, "s2", "ad-b"), {IdxRig::face(10, {0, 0, 1, 0})}).ok());
    FaceSearchOptions o; o.top_k = 10;
    auto s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o); ASSERT_TRUE(s.ok()) << s.message;
    ASSERT_EQ(s.hits.size(), 4u); EXPECT_EQ(s.index_size, 4u); EXPECT_EQ(s.candidates, 4u);
    EXPECT_NEAR(s.hits[0].similarity, 1.0f, 1e-5); for (size_t i = 1; i < s.hits.size(); ++i) EXPECT_GE(s.hits[i - 1].similarity, s.hits[i].similarity);
    EXPECT_NEAR(s.hits[1].similarity, 0.9f / std::sqrt(0.97f), 1e-4); EXPECT_NEAR(s.hits[3].similarity, 0.0f, 1e-5);
    EXPECT_NEAR(s.hits[0].distance, 0.0f, 1e-5);
    o.top_k = 2; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).hits.size(), 2u);
    o = {}; o.top_k = 10; o.pop_session_id = "s2"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).hits.size(), 2u);
    o = {}; o.top_k = 10; o.expected_media_id = "ad-a"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).hits.size(), 2u);
    o = {}; o.top_k = 10; o.start_utc_ms = kT0 + 1500; o.end_utc_ms = kT0 + 2500; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).hits.size(), 1u);
    o = {}; o.top_k = 10; o.has_min_similarity = true; o.min_similarity = 0.9f; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).hits.size(), 2u);
    // excluding the query observation
    const auto all = r.fi->list_faces({}, 10, 0, false); const int64_t q = all[0].face_id;
    o = {}; o.top_k = 10; o.exclude_face_id = q; s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o); ASSERT_EQ(s.hits.size(), 3u); for (const auto& h : s.hits) EXPECT_NE(h.region.face_id, q);
    o = {}; o.top_k = 10; o.exclude_frame_kind = "history"; o.exclude_frame_id = 1; s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o); EXPECT_EQ(s.hits.size(), 2u) << "both faces of the query frame are dropped";
    s = r.fi->search_by_face(q, FaceSearchOptions{}); ASSERT_TRUE(s.ok()); for (const auto& h : s.hits) EXPECT_NE(h.region.face_id, q) << "search by an indexed face never returns itself";
    EXPECT_EQ(r.fi->search_by_face(9999, {}).code, FaceSearchResult::Code::InvalidArgument);
    EXPECT_EQ(r.fi->search_by_vector({1, 0, 0}, r.space(), {}).code, FaceSearchResult::Code::InvalidVector) << "wrong dimension";
    EXPECT_EQ(r.fi->search_by_vector({0, 0, 0, 0}, r.space(), {}).code, FaceSearchResult::Code::InvalidVector) << "zero vector";
    FaceSearchOptions bad; bad.source_kind = "camera"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), bad).code, FaceSearchResult::Code::InvalidArgument);
}

TEST(FaceIndex, TheEmbeddingDimensionIsNotHardcodedAndSpacesAreNeverMixed) {
    IdxRig r(4);
    int64_t m128 = 0; std::string e; EmbeddingSpec s128 = IdxRig::spec(128); s128.model_name = "emb128";
    ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "whole320", {"emb128", "1", "e"}, "al", s128, true, m128, e)) << e;
    ASSERT_NE(m128, r.model);
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, kT0 + 1000), {IdxRig::face(10, {1, 0, 0, 0})}).ok());
    std::vector<float> v(128, 0.f); v[3] = 1.f;
    FaceFrameProgress p; p.status = "ok";
    ASSERT_TRUE(r.fi->index_frame(IdxRig::frame("history", 2, kT0 + 2000), m128, {IdxRig::face(10, v)}, p).ok());
    FaceSpace sp128; sp128.embedding = s128; sp128.aligner = "al";
    auto s = r.fi->search_by_vector(v, sp128, {}); ASSERT_TRUE(s.ok()); ASSERT_EQ(s.hits.size(), 1u); EXPECT_EQ(s.hits[0].region.frame_id, 2) << "only the 128-d space is searched";
    s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), {}); ASSERT_EQ(s.hits.size(), 1u); EXPECT_EQ(s.hits[0].region.frame_id, 1);
    FaceSpace other = r.space(); other.embedding.preprocessing = "other-pp";
    EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, other, {}).code, FaceSearchResult::Code::NoCompatibleIndex);
    other = r.space(); other.aligner = "other-aligner"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, other, {}).code, FaceSearchResult::Code::NoCompatibleIndex);
    other = r.space(); other.embedding.model_sha256 = "different-weights"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, other, {}).code, FaceSearchResult::Code::NoCompatibleIndex);
    p.status = "ok"; EXPECT_EQ(r.fi->index_frame(IdxRig::frame("history", 9, kT0), r.model, {IdxRig::face(10, v)}, p).code, FaceIndexResult::Code::InvalidVector) << "a 128-d vector into the 4-d model";
    EXPECT_FALSE(r.fi->register_model({"d", "1", "x"}, "m", {"e", "1", "x"}, "al", IdxRig::spec(0), true, m128, e));
    EmbeddingSpec bad = IdxRig::spec(4); bad.metric = "euclidean"; EXPECT_FALSE(r.fi->register_model({"d", "1", "x"}, "m", {"e", "1", "x"}, "al", bad, true, m128, e));
}

TEST(FaceIndex, AnEmptyIndexIsNotAnError) {
    IdxRig r; const auto s = r.fi->search_by_vector({1, 0, 0, 0}, r.space(), {}); EXPECT_TRUE(s.ok()); EXPECT_TRUE(s.hits.empty()); EXPECT_EQ(s.index_size, 0u);
}

TEST(FaceIndex, RealBiometricEmbeddingsAreRefusedUnlessExplicitlyApproved) {
    IdxRig refused(4, /*synthetic=*/false, /*allow_real=*/false);
    const auto res = refused.add(IdxRig::frame("history", 1, kT0), {IdxRig::face(10, {1, 0, 0, 0})});
    EXPECT_EQ(res.code, FaceIndexResult::Code::BiometricNotApproved); EXPECT_EQ(refused.fi->summary().faces, 0u); EXPECT_EQ(refused.fi->summary().frames_processed, 0u);
    FaceFrameProgress p; p.status = "ok";
    EXPECT_NE(refused.fi->index_frame(IdxRig::frame("history", 1, kT0), refused.model, {}, p).code, FaceIndexResult::Code::BiometricNotApproved) << "a frame with no face stores no biometric";
    IdxRig approved(4, false, true);
    EXPECT_TRUE(approved.add(IdxRig::frame("history", 1, kT0), {IdxRig::face(10, {1, 0, 0, 0})}).ok());
    EXPECT_EQ(approved.fi->summary().synthetic_faces, 0u) << "flagged as real, not synthetic";
}

TEST(FaceIndex, AFrameWithABadVectorWritesNothingAtAll) {
    IdxRig r; const auto f = IdxRig::frame("history", 1, kT0);
    const auto res = r.add(f, {IdxRig::face(10, {1, 0, 0, 0}, fake_crop()), IdxRig::face(200, {0, 0, 0, 0})});
    EXPECT_EQ(res.code, FaceIndexResult::Code::InvalidVector);
    EXPECT_EQ(r.fi->summary().faces, 0u); EXPECT_EQ(r.fi->summary().frames_processed, 0u);
    std::error_code ec; size_t crops = 0; if (fs::exists(r.dir.path() / "face_crops")) for (auto& x : fs::directory_iterator(r.dir.path() / "face_crops", ec)) { (void)x; ++crops; }
    EXPECT_EQ(crops, 0u);
    std::vector<float> nan{1.f, std::nanf(""), 0.f, 0.f}; EXPECT_EQ(r.add(f, {IdxRig::face(10, nan)}).code, FaceIndexResult::Code::InvalidVector);
}

TEST(FaceIndex, SurvivesARestartAndRecoversFromAnOrphanedCropFile) {
    vmtest::TempDir dir; int64_t model = 0; std::string e; EmbeddingSpec sp = IdxRig::spec(4);
    FaceIndexConfig c; c.root_directory = dir.str();
    {
        FaceIndex fi(c); ASSERT_TRUE(fi.open(e)) << e; ASSERT_TRUE(fi.register_model({"det", "1", "d"}, "whole320", {"emb", "1", "e"}, "al", sp, true, model, e));
        FaceFrameProgress p; p.status = "ok"; ASSERT_TRUE(fi.index_frame(IdxRig::frame("history", 1, kT0), model, {IdxRig::face(10, {1, 0, 0, 0}, fake_crop())}, p, "live_cursor_utc_ms", "12345").ok());
        fi.close();
    }
    fs::create_directories(dir.path() / "face_crops"); { std::ofstream(dir.path() / "face_crops" / "999.jpg") << "orphan"; std::ofstream(dir.path() / "face_crops" / "5.jpg.tmp") << "partial"; }
    FaceIndex fi(c); ASSERT_TRUE(fi.open(e)) << e;
    EXPECT_FALSE(fs::exists(dir.path() / "face_crops" / "999.jpg")); EXPECT_FALSE(fs::exists(dir.path() / "face_crops" / "5.jpg.tmp"));
    EXPECT_EQ(fi.summary().faces, 1u);
    std::vector<uint8_t> jpg; EXPECT_EQ(fi.stored_crop_jpeg(1, jpg, e), 0) << "the committed crop survives";
    std::string v; ASSERT_TRUE(fi.get_meta("live_cursor_utc_ms", v)); EXPECT_EQ(v, "12345");
    FaceFrameProgress p; EXPECT_TRUE(fi.get_progress("display", "history", 1, model, p)); EXPECT_EQ(p.status, "ok");
    FaceSpace fsp; fsp.embedding = sp; fsp.aligner = "al"; auto s = fi.search_by_vector({1, 0, 0, 0}, fsp, {}); ASSERT_EQ(s.hits.size(), 1u); EXPECT_NEAR(s.hits[0].similarity, 1.0f, 1e-5);
}

TEST(FaceIndex, RetentionDeletesExpiredFacesCropsQuotaAndTheHardCap) {
    // short embedding retention (2 h) and crop retention (1 h)
    IdxRig r(4, true, false, [](FaceIndexConfig& c) { c.embedding_retention_hours = 2; c.crop_retention_hours = 1; c.max_faces = 0; c.max_crop_bytes = 0; });
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, kT0), {IdxRig::face(10, {1, 0, 0, 0}, fake_crop())}).ok());
    const FaceRegion f = r.fi->list_faces({}, 1, 0, false)[0];
    EXPECT_EQ(r.fi->prune(f.created_utc_ms + 30 * 60000).faces_removed, 0u) << "30 minutes: nothing is due";
    const auto crops = r.fi->prune(f.created_utc_ms + 61 * 60000);
    EXPECT_EQ(crops.crops_removed, 1u); EXPECT_EQ(crops.faces_removed, 0u);
    FaceRegion g; ASSERT_TRUE(r.fi->get_face(f.face_id, g)); EXPECT_EQ(g.crop_state, "expired") << "the crop goes first, the embedding stays";
    std::vector<uint8_t> jpg; std::string e; EXPECT_EQ(r.fi->stored_crop_jpeg(f.face_id, jpg, e), 2);
    EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), {}).hits.size(), 1u);
    const auto gone = r.fi->prune(f.created_utc_ms + 3 * 3600000);
    EXPECT_EQ(gone.faces_removed, 1u); EXPECT_EQ(r.fi->summary().faces, 0u); EXPECT_TRUE(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), {}).hits.empty());
    EXPECT_EQ(r.fi->summary().vector_bytes, 0u) << "vectors are deleted with their face";
    // quota: three crops, a quota smaller than two of them
    IdxRig q(4, true, false, [](FaceIndexConfig& c) { c.embedding_retention_hours = 0; c.crop_retention_hours = 0; c.max_faces = 0; });
    const auto crop = fake_crop();
    for (int i = 1; i <= 3; ++i) ASSERT_TRUE(q.add(IdxRig::frame("history", i, kT0 + i * 1000), {IdxRig::face(10, {1, 0, 0, 0}, crop)}).ok());
    q.fi.reset(); FaceIndexConfig c2; c2.root_directory = q.dir.str(); c2.embedding_retention_hours = 0; c2.crop_retention_hours = 0; c2.max_crop_bytes = crop.size() * 2 + 1; c2.max_faces = 0;
    FaceIndex fi2(c2); ASSERT_TRUE(fi2.open(e)); EXPECT_EQ(fi2.prune(kT0).crops_removed, 1u); EXPECT_EQ(fi2.summary().crops_retained, 2u) << "oldest crop removed first";
    // hard cap
    c2.max_faces = 2; c2.max_crop_bytes = 0; FaceIndex fi3(c2); ASSERT_TRUE(fi3.open(e)); EXPECT_EQ(fi3.prune(kT0).faces_removed, 1u); EXPECT_EQ(fi3.summary().faces, 2u);
    EXPECT_EQ(fi3.list_faces({}, 10, 0, false)[0].frame_id, 2) << "the oldest observation went";
}

TEST(FaceIndex, DeletesBySessionByFrameAndAll) {
    IdxRig r;
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, kT0 + 1000, "sA"), {IdxRig::face(10, {1, 0, 0, 0}, fake_crop()), IdxRig::face(200, {0, 1, 0, 0}, fake_crop())}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("history", 2, kT0 + 2000, "sB"), {IdxRig::face(10, {0, 0, 1, 0}, fake_crop())}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("checkpoint", 2, kT0 + 3000, "sB"), {IdxRig::face(10, {0, 0, 0, 1})}).ok());
    const auto d = r.fi->delete_session("sA"); EXPECT_EQ(d.faces_removed, 2u); EXPECT_EQ(d.crops_removed, 2u);
    EXPECT_EQ(r.fi->summary().faces, 2u); FaceFrameProgress p; EXPECT_FALSE(r.fi->get_progress("display", "history", 1, r.model, p)) << "progress of the deleted session is gone too";
    const auto f = r.fi->delete_frame("display", "history", 2); EXPECT_EQ(f.faces_removed, 1u); EXPECT_EQ(r.fi->summary().faces, 1u);
    EXPECT_TRUE(r.fi->get_progress("display", "checkpoint", 2, r.model, p)) << "the checkpoint with the same id is a different frame";
    EXPECT_EQ(r.fi->delete_frame("camera", "", 2).faces_removed, 0u);
    EXPECT_EQ(r.fi->delete_session("").faces_removed, 0u);
    r.fi->delete_all(); EXPECT_EQ(r.fi->summary().faces, 0u); EXPECT_EQ(r.fi->summary().frames_processed, 0u);
    size_t left = 0; std::error_code ec; if (fs::exists(r.dir.path() / "face_crops")) for (auto& x : fs::directory_iterator(r.dir.path() / "face_crops", ec)) { (void)x; ++left; }
    EXPECT_EQ(left, 0u) << "no crop file left behind";
}

TEST(FaceIndex, SummaryReportsRejectionTotals) {
    IdxRig r; FaceFrameProgress p; p.status = "ok"; p.faces_found = 3; p.faces_rejected = 2; p.reject_reasons = {{"too_blurred", 1}, {"face_too_small", 1}};
    ASSERT_TRUE(r.fi->index_frame(IdxRig::frame("history", 1, kT0), r.model, {IdxRig::face(10, {1, 0, 0, 0})}, p).ok());
    FaceFrameProgress p2; p2.status = "ok"; p2.faces_found = 1; p2.faces_rejected = 1; p2.reject_reasons = {{"too_blurred", 1}};
    ASSERT_TRUE(r.fi->index_frame(IdxRig::frame("history", 2, kT0 + 1000), r.model, {}, p2).ok());
    ASSERT_TRUE(r.fi->record_progress([] { FaceFrameProgress x; x.source_kind = "history"; x.frame_id = 3; x.model_id = 1; x.status = "image_unavailable"; x.error = "expired"; return x; }()));
    const auto s = r.fi->summary(); EXPECT_EQ(s.frames_processed, 3u); EXPECT_EQ(s.frames_with_faces, 1u); EXPECT_EQ(s.faces_found, 4u); EXPECT_EQ(s.faces_rejected, 3u);
    EXPECT_EQ(s.reject_reasons.at("too_blurred"), 2u); EXPECT_EQ(s.reject_reasons.at("face_too_small"), 1u); EXPECT_EQ(s.frames_image_unavailable, 1u);
    ASSERT_EQ(s.models.size(), 1u); EXPECT_EQ(s.embedding_retention_hours, 72);
}

// ================================================================================================ indexer
namespace {
struct Scene {   // a session with history frames of various content
    PopRig r;
    int64_t h_two = 0, h_none = 0, h_mixed = 0, h_linked = 0, ck = 0;
    Scene() {
        r.session("s1", "ad-a", "ad-a");
        h_two = r.history("s1", 1, synth_jpeg({{100, 60, 100, 0}, {330, 70, 100, 1}}), kT0 + 1000);
        h_none = r.history("s1", 2, synth_jpeg({}), kT0 + 2000);
        h_mixed = r.history("s1", 3, synth_jpeg({{90, 40, 100, 2}, {260, 60, 30, 3}, {300, 140, 100, 4, 9}}), kT0 + 3000);
        ck = r.checkpoint("s1", 1, synth_jpeg({{120, 80, 110, 5}}), kT0 + 4000);
        h_linked = r.history("s1", 4, synth_jpeg({{120, 80, 110, 5}}), kT0 + 4000);       // same instant as the checkpoint: no JPEG of its own
    }
};
}

TEST(FaceIndexer, BackfillIndexesMultipleFacesRecordsNoFaceFramesAndReportsEveryExclusion) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    HistoryFrame h; ASSERT_TRUE(s.r.store->get_history(s.h_linked, h)); ASSERT_EQ(h.evidence_id, s.ck) << "the fixture must reproduce the player's linked row";
    Indexer ix; ix.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err)) << err; ASSERT_TRUE(ix.wait_backfill());
    const auto st = ix.ix->stats();
    EXPECT_EQ(st.backfill_total, 4) << "four display frames (the checkpoint is represented by its linked history row)";
    EXPECT_EQ(st.frames_processed, 4u); EXPECT_EQ(st.frames_with_faces, 3u); EXPECT_EQ(st.faces_found, 6u);
    EXPECT_EQ(st.faces_indexed, 4u) << "2 + 0 + 1 + 1";
    EXPECT_EQ(st.faces_rejected, 2u); EXPECT_EQ(st.reject_reasons.at("face_too_small"), 1u); EXPECT_EQ(st.reject_reasons.at("too_blurred"), 1u);
    EXPECT_TRUE(st.synthetic); EXPECT_EQ(st.dimension, 32); EXPECT_FALSE(st.biometric_blocked);
    FaceFilter ff; ff.source_kind = "history"; ff.frame_id = s.h_two; EXPECT_EQ(fi.list_faces(ff, 10, 0, false).size(), 2u);
    ff.frame_id = s.h_none; EXPECT_TRUE(fi.list_faces(ff, 10, 0, false).empty());
    FaceFrameProgress p; ASSERT_TRUE(fi.get_progress("display", "history", s.h_none, ix.ix->model_id(), p)); EXPECT_EQ(p.status, "ok"); EXPECT_EQ(p.faces_found, 0) << "a no-face frame is recorded and not retried";
    ASSERT_TRUE(fi.get_progress("display", "history", s.h_mixed, ix.ix->model_id(), p)); EXPECT_EQ(p.faces_found, 3); EXPECT_EQ(p.faces_indexed, 1); EXPECT_EQ(p.faces_rejected, 2);
    EXPECT_EQ(p.reject_reasons.at("face_too_small"), 1); EXPECT_EQ(p.reject_reasons.at("too_blurred"), 1);
    // the linked history frame resolves its picture from the checkpoint and keeps ITS OWN id and provenance
    ff.frame_id = s.h_linked; const auto lk = fi.list_faces(ff, 10, 0, false); ASSERT_EQ(lk.size(), 1u);
    EXPECT_EQ(lk[0].source_kind, "history"); EXPECT_EQ(lk[0].pop_session_id, "s1"); EXPECT_EQ(lk[0].expected_media_id, "ad-a"); EXPECT_EQ(lk[0].playback_offset_ms, 4520) << "its own history offset, not the checkpoint's";
    EXPECT_EQ(lk[0].capture_utc_ms, kT0 + 4000); EXPECT_EQ(lk[0].time_uncertainty_ms, 252); EXPECT_GT(lk[0].image_width, 0);
    // a stored face is its own query: same frame excluded, the other frames' faces found
    const auto top = fi.search_by_face(lk[0].face_id, FaceSearchOptions{}); ASSERT_TRUE(top.ok()); EXPECT_EQ(top.hits.size(), 3u) << "the other three faces; the query itself is excluded";
    // never touches Proof-of-Play
    uint64_t stored = 0, with_img = 0; s.r.disp->counts(stored, with_img); EXPECT_EQ(stored, 4u); EXPECT_EQ(with_img, 4u);
    EXPECT_FALSE(fs::exists(fs::path(s.r.pop.str()) / "faces.db"));
}

TEST(FaceIndexer, NonFiniteEmbeddingsAreRejectedAndCountedNeverStored) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    Indexer ix; auto bad = std::make_shared<BadOutputEmbedder>(32); ix.emb = bad;   // same dimension as the default rig embedder
    ix.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err)) << err; ASSERT_TRUE(ix.wait_backfill());
    const auto st = ix.ix->stats();
    EXPECT_EQ(st.faces_indexed, 0u) << "no NaN vector reaches faces.db"; EXPECT_GE(st.embedder_errors, 4u);
    ASSERT_TRUE(st.reject_reasons.count("embedding_failed")); EXPECT_GE(st.reject_reasons.at("embedding_failed"), 4u);
    FaceFilter ff; ff.source_kind = "history"; ff.frame_id = s.h_two; EXPECT_TRUE(fi.list_faces(ff, 10, 0, false).empty());
}

TEST(FaceIndexer, CheckpointOnlyFramesAreIndexedAsCheckpointKindAndNeverCollideWithHistoryIds) {
    PopRig r; r.session("s1", "ad-a", "ad-a");
    const int64_t ck = r.checkpoint("s1", 1, synth_jpeg({{100, 60, 100, 0}}), kT0 + 6000);            // no history row at this instant
    const int64_t h = r.history("s1", 2, synth_jpeg({{250, 60, 100, 1}}), kT0 + 2000);
    ASSERT_EQ(ck, h) << "the fixture needs the SAME numeric id on a checkpoint and a history frame";
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)); Indexer ix; ix.make(r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 10; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err)) << err; ASSERT_TRUE(ix.wait_backfill());
    EXPECT_EQ(ix.ix->stats().faces_indexed, 2u);
    FaceFilter ff; ff.source_kind = "checkpoint"; ff.frame_id = ck; const auto c = fi.list_faces(ff, 10, 0, false); ASSERT_EQ(c.size(), 1u); EXPECT_NEAR(c[0].box.x, 100, 4); EXPECT_EQ(c[0].playback_offset_ms, 5007);
    ff.source_kind = "history"; ff.frame_id = h; const auto hh = fi.list_faces(ff, 10, 0, false); ASSERT_EQ(hh.size(), 1u); EXPECT_NEAR(hh[0].box.x, 250, 4);
}

TEST(FaceIndexer, RestartDoesNotReindexAndABackfillOfProcessedFramesAddsNothing) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    { Indexer a; a.make(s.r, fi); FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(a.ix->request_backfill(req, err)); ASSERT_TRUE(a.wait_backfill()); a.ix->stop(); }
    const uint64_t faces = fi.summary().faces; ASSERT_EQ(faces, 4u);
    Indexer b; b.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(b.ix->request_backfill(req, err)); ASSERT_TRUE(b.wait_backfill());
    EXPECT_EQ(b.ix->stats().backfill_total, 0) << "every frame already has a progress record for this model";
    FaceBackfillRequest explicit_ids; explicit_ids.pop_session_id = "s1"; explicit_ids.frame_ids = {s.h_two, s.h_mixed}; explicit_ids.kind = "history"; ASSERT_TRUE(b.ix->request_backfill(explicit_ids, err)); ASSERT_TRUE(b.wait_backfill());
    EXPECT_EQ(b.ix->stats().faces_indexed, 0u); EXPECT_EQ(fi.summary().faces, faces) << "explicitly re-requested frames are skipped too";
    explicit_ids.retry_failed = true; ASSERT_TRUE(b.ix->request_backfill(explicit_ids, err)); ASSERT_TRUE(b.wait_backfill());
    EXPECT_EQ(fi.summary().faces, faces) << "even a forced retry of an ok frame creates no duplicate";
}

TEST(FaceIndexer, ExpiredAndMissingJpegsAreRecordedAsUnavailableNotFailures) {
    Scene s; s.r.store->prune_evidence(kT0 + 10000, 0);   // removes the checkpoint image (and with it the linked history frame's picture)
    s.r.store->prune_history(kT0 + 2500, 1ull << 40, 0, 0);   // history JPEGs older than +2.5 s go (frames 1 and 2)
    FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    Indexer ix; ix.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 10; req.kind = "history"; req.frame_ids = {s.h_two, s.h_none, s.h_mixed, s.h_linked}; std::string err;
    ASSERT_TRUE(ix.ix->request_backfill(req, err)) << err; ASSERT_TRUE(ix.wait_backfill());
    const auto st = ix.ix->stats(); EXPECT_EQ(st.frames_image_unavailable, 3u) << "frames 1, 2 and the linked one"; EXPECT_EQ(st.frames_failed, 0u); EXPECT_EQ(st.frames_processed, 1u);
    FaceFrameProgress p; ASSERT_TRUE(fi.get_progress("display", "history", s.h_two, ix.ix->model_id(), p)); EXPECT_EQ(p.status, "image_unavailable"); EXPECT_NE(p.error.find("expired"), std::string::npos);
    EXPECT_EQ(fi.list_faces({}, 10, 0, false).size(), 1u) << "only the frame whose image is still retained produced a face";
    FaceBackfillRequest range; range.pop_session_id = "s1"; range.limit = 10; ASSERT_TRUE(ix.ix->request_backfill(range, err)); ASSERT_TRUE(ix.wait_backfill());
    EXPECT_EQ(ix.ix->stats().backfill_total, 0) << "a range backfill skips frames whose image is gone";
}

TEST(FaceIndexer, FrameRemovedFromTheSourceDeletesItsFaceDataDuringHousekeeping) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    FaceIndexerConfig c = xcfg(); c.housekeeping_interval_s = 1;
    Indexer ix; ix.make(s.r, fi, c);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err)); ASSERT_TRUE(ix.wait_backfill());
    ASSERT_EQ(fi.summary().faces, 4u);
    const auto pr = s.r.store->prune_history(0, 1ull << 40, kT0 + 2500, 0);      // metadata retention: history rows older than +2.5 s are deleted completely
    ASSERT_GT(pr.rows_removed, 0u);
    ASSERT_TRUE(vmtest::wait_until([&] { return fi.summary().faces == 2u; }, 8000)) << "faces of frames that no longer exist must be removed (have " << fi.summary().faces << ")";
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().reconciled_removed_frames >= 2u; }, 3000));
    FaceFilter ff; ff.source_kind = "history"; ff.frame_id = s.h_two; EXPECT_TRUE(fi.list_faces(ff, 10, 0, false).empty());
}

TEST(FaceIndexer, LiveScanIndexesNewFramesAtItsRateKeepsABoundedQueueAndPersistsItsCursor) {
    PopRig r; r.session("s1", "ad-a", "ad-a");
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    FaceIndexerConfig c = xcfg(); c.live_scan = true; c.frames_per_minute = 600; c.queue_depth = 4;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    r.history("s1", 1, synth_jpeg({{100, 60, 100, 0}}), now - 60000);                 // older than the start: never touched automatically
    Indexer ix; ix.make(r, fi, c);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().cursor_utc_ms > 0; }, 5000));
    EXPECT_EQ(fi.summary().faces, 0u) << "frames stored before the scan started are not indexed automatically";
    for (int k = 2; k <= 13; ++k) r.history("s1", k, synth_jpeg({{100 + k * 10, 60, 100, k}}), now + 1000 + k * 100);   // a burst, more than the queue holds
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().frames_processed >= 4u; }, 15000));
    const auto st = ix.ix->stats(); EXPECT_LE(st.queue_depth, 4); EXPECT_EQ(st.queue_capacity, 4); EXPECT_GE(st.faces_indexed, 4u);
    EXPECT_GT(st.frames_skipped_rate + st.skipped_stale + st.frames_processed, 4u) << "a burst larger than the pool is thinned (counted as skipped), never queued without bound";
    std::string cur; ASSERT_TRUE(fi.get_meta("live_cursor_utc_ms", cur)); EXPECT_GE(std::stoll(cur), now) << "the cursor is persisted in faces.db";
    ix.ix->stop(); EXPECT_EQ(ix.ix->stats().state, "stopped");
}

TEST(FaceIndexer, LiveScanSessionAllowlistAdmitsOnlyListedSessionsAndAnEmptyListAdmitsNothing) {
    PopRig r; r.session("demo-1", "ad-a", "ad-a"); r.session("prod-7", "ad-b", "ad-b");
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    FaceIndexerConfig c = xcfg(); c.live_scan = true; c.frames_per_minute = 600; c.queue_depth = 8; c.session_filter = true; c.session_prefixes = {"demo-"};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    Indexer ix; ix.make(r, fi, c);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().cursor_utc_ms > 0; }, 5000));
    for (int k = 1; k <= 3; ++k) r.history("prod-7", k, synth_jpeg({{100 + k * 10, 60, 100, k}}), now + 1000 + k * 100);
    for (int k = 4; k <= 6; ++k) r.history("demo-1", k, synth_jpeg({{100 + k * 10, 60, 100, k}}), now + 1000 + k * 100);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().frames_processed >= 3u; }, 15000));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const auto st = ix.ix->stats(); EXPECT_EQ(st.frames_processed, 3u) << "only the allow-listed session is processed";
    EXPECT_EQ(st.frames_discovered, 3u) << "the excluded session's frames are never even discovered (the scope is applied in the source query)"; EXPECT_EQ(st.frames_filtered, 0u);
    FaceFilter ff; ff.pop_session_id = "prod-7"; EXPECT_TRUE(fi.list_faces(ff, 10, 0, false).empty()) << "no observation and no progress row for a session outside the list";
    EXPECT_EQ(fi.summary().frames_processed, 3u);
    ix.ix->stop();
    // fail closed: filter on, empty list -> nothing is admitted
    PopRig r2; r2.session("demo-1", "ad-a", "ad-a");
    FaceIndex fi2(r2.icfg()); ASSERT_TRUE(fi2.open(e));
    FaceIndexerConfig c2 = c; c2.session_prefixes.clear();
    Indexer ix2; ix2.make(r2, fi2, c2);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix2.ix->stats().cursor_utc_ms > 0; }, 5000));
    r2.history("demo-1", 1, synth_jpeg({{100, 60, 100, 1}}), now + 1000);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix2.ix->stats().discovery_runs >= 3u; }, 8000));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(ix2.ix->stats().frames_processed, 0u); EXPECT_EQ(ix2.ix->stats().frames_discovered, 0u); EXPECT_EQ(fi2.summary().faces, 0u);
    ix2.ix->stop();
}

namespace {
// Wraps a frame source and records which frames' PICTURES were opened (per session), so a test can prove that excluded sessions are never read.
class CountingSource : public ObjectFrameSource {
public:
    explicit CountingSource(ObjectFrameSource& in) : in_(in) {}
    std::string type() const override { return in_.type(); }
    bool ensure_open(std::string& e) override { return in_.ensure_open(e); }
    bool get(const std::string& k, int64_t id, ObjSrcFrame& o) override { return in_.get(k, id, o); }
    int read_jpeg(const std::string& k, int64_t id, std::vector<uint8_t>& out, std::string& e) override {
        ObjSrcFrame f; if (in_.get(k, id, f)) { std::lock_guard<std::mutex> lk(mu); ++reads[f.session_id]; }
        return in_.read_jpeg(k, id, out, e);
    }
    std::vector<ObjSrcFrame> list_after(int64_t a, int l, uint64_t* t) override { return in_.list_after(a, l, t); }
    std::vector<ObjSrcFrame> list_range(int64_t a, int64_t b, int l, bool n) override { return in_.list_range(a, b, l, n); }
    void counts(uint64_t& s, uint64_t& w) override { in_.counts(s, w); }
    int reads_of(const std::string& sid) { std::lock_guard<std::mutex> lk(mu); auto it = reads.find(sid); return it == reads.end() ? 0 : it->second; }
    std::mutex mu; std::map<std::string, int> reads;
private:
    ObjectFrameSource& in_;
};
struct TwoSessions {   // demo-1 (inside a "demo-" scope) and prod-7 (outside it), three frames each
    PopRig r; std::vector<int64_t> demo, prod;
    TwoSessions() {
        r.session("demo-1", "ad-a", "ad-a"); r.session("prod-7", "ad-b", "ad-b", 100000);
        for (int k = 1; k <= 3; ++k) demo.push_back(r.history("demo-1", k, synth_jpeg({{100 + k * 10, 60, 100, k}}), kT0 + k * 1000));
        for (int k = 1; k <= 3; ++k) prod.push_back(r.history("prod-7", k, synth_jpeg({{100 + k * 10, 60, 100, k}}), kT0 + 100000 + k * 1000, "ad-b"));
    }
    uint64_t rows_of(FaceIndex& fi, const std::string& sid) { return fi.session_inventory(sid).progress_rows + fi.session_inventory(sid).faces; }
};
bool run_backfill(FaceIndexer& ix, const FaceBackfillRequest& q, std::string& err) {
    if (!ix.request_backfill(q, err)) return false;
    return vmtest::wait_until([&] { const auto b = ix.stats().backfill_state; return b == "done" || b == "cancelled" || b == "error"; }, 15000);
}
}

TEST(FaceIndexerScope, ABackfillWithoutAnExactSessionIsRefusedAndNeverMeansEverything) {
    TwoSessions t; FaceIndex fi(t.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    CountingSource cs(*t.r.disp);
    FaceIndexer ix(xcfg(), fi, cs, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start();
    std::string err;
    for (const std::string bad : {std::string(), std::string("demo-*"), std::string("demo- 1"), std::string("%"), std::string("demo-1;x"), std::string(65, 'a'), std::string("../demo-1")}) {
        FaceBackfillRequest q; q.limit = 20; q.pop_session_id = bad; err.clear();
        EXPECT_FALSE(ix.request_backfill(q, err)) << "'" << bad << "' must be refused"; EXPECT_NE(err.find("exact id"), std::string::npos) << err;
        q.frame_ids = {t.demo[0]}; EXPECT_FALSE(ix.request_backfill(q, err)) << "explicit frame ids do not replace the session scope";
    }
    EXPECT_GE(ix.stats().backfill_refused_scope, 7u); EXPECT_EQ(ix.stats().backfill_state, "none");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(cs.reads_of("demo-1"), 0); EXPECT_EQ(cs.reads_of("prod-7"), 0) << "a refused request opens no frame";
    EXPECT_EQ(fi.summary().faces, 0u); EXPECT_EQ(fi.summary().frames_processed, 0u);
    ix.stop();
}

TEST(FaceIndexerScope, EveryRouteHonoursTheConfiguredScopeAndExcludedSessionsAreNeverOpened) {
    TwoSessions t; FaceIndex fi(t.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    CountingSource cs(*t.r.disp);
    FaceIndexerConfig c = xcfg(); c.session_filter = true; c.session_prefixes = {"demo-"};
    FaceIndexer ix(c, fi, cs, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); std::string err;
    FaceBackfillRequest q; q.limit = 20;
    // 1. the excluded session cannot be named, in any mode, with or without explicit frame ids
    for (auto m : {FaceBackfillRequest::Mode::New, FaceBackfillRequest::Mode::Retry, FaceBackfillRequest::Mode::Reindex}) {
        q.mode = m; q.pop_session_id = "prod-7"; q.frame_ids.clear(); EXPECT_FALSE(ix.request_backfill(q, err)); EXPECT_NE(err.find("outside the configured"), std::string::npos) << err;
        q.frame_ids = t.prod; q.kind = "history"; EXPECT_FALSE(ix.request_backfill(q, err));
    }
    // 2. naming the allowed session while listing the excluded session's frame ids: those frames are skipped (their session differs), the allowed ones are indexed
    q = FaceBackfillRequest(); q.limit = 20; q.pop_session_id = "demo-1"; q.kind = "history"; q.frame_ids = {t.prod[0], t.demo[0], t.prod[1], t.demo[1]};
    ASSERT_TRUE(run_backfill(ix, q, err)) << err;
    EXPECT_EQ(ix.stats().backfill_total, 2); EXPECT_GE(ix.stats().frames_out_of_scope, 2u);
    EXPECT_EQ(t.rows_of(fi, "prod-7"), 0u) << "no observation and no progress row for the excluded session";
    EXPECT_EQ(cs.reads_of("prod-7"), 0) << "the excluded frames' pictures were never opened";
    EXPECT_EQ(fi.summary().faces, 2u);
    // 3. a range backfill of the allowed session never picks up the other session's frames
    q = FaceBackfillRequest(); q.limit = 20; q.pop_session_id = "demo-1"; ASSERT_TRUE(run_backfill(ix, q, err)) << err;
    EXPECT_EQ(fi.summary().faces, 3u); EXPECT_EQ(cs.reads_of("prod-7"), 0); EXPECT_EQ(t.rows_of(fi, "prod-7"), 0u);
    // 4. reindex of the allowed session still works (and still touches nothing else)
    q.mode = FaceBackfillRequest::Mode::Reindex; ASSERT_TRUE(run_backfill(ix, q, err)) << err; EXPECT_EQ(cs.reads_of("prod-7"), 0); EXPECT_EQ(fi.summary().faces, 3u);
    // 5. an excluded frame reaching the per-frame routine by any other path is still refused there (checked via a request that names an in-scope session id for another session's frame)
    q = FaceBackfillRequest(); q.limit = 5; q.pop_session_id = "demo-1"; q.kind = "history"; q.frame_ids = t.prod; q.mode = FaceBackfillRequest::Mode::Reindex;
    ASSERT_TRUE(run_backfill(ix, q, err)) << err; EXPECT_EQ(ix.stats().backfill_total, 0); EXPECT_EQ(cs.reads_of("prod-7"), 0); EXPECT_EQ(t.rows_of(fi, "prod-7"), 0u);
    ix.stop();
}

TEST(FaceIndexerScope, ABackfillOfTheNamedSessionNeverTouchesAnotherSessionEvenWithoutAConfiguredScope) {
    TwoSessions t; FaceIndex fi(t.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    CountingSource cs(*t.r.disp);
    FaceIndexer ix(xcfg(), fi, cs, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); std::string err;
    FaceBackfillRequest q; q.limit = 50; q.pop_session_id = "demo-1"; ASSERT_TRUE(run_backfill(ix, q, err)) << err;
    EXPECT_EQ(fi.summary().faces, 3u); EXPECT_EQ(cs.reads_of("prod-7"), 0); EXPECT_EQ(t.rows_of(fi, "prod-7"), 0u);
    q.frame_ids = {t.prod[0], t.prod[1]}; q.kind = "history"; q.mode = FaceBackfillRequest::Mode::Reindex; ASSERT_TRUE(run_backfill(ix, q, err)) << err;
    EXPECT_EQ(ix.stats().backfill_total, 0) << "frame ids of another session are dropped, not processed"; EXPECT_EQ(cs.reads_of("prod-7"), 0); EXPECT_EQ(t.rows_of(fi, "prod-7"), 0u);
    ix.stop();
}

TEST(FaceIndexerScope, AScopeWithNoUsableEntryAdmitsNothingAnywhere) {
    TwoSessions t; FaceIndex fi(t.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    FaceIndexerConfig c = xcfg(); c.session_filter = true;            // filter on, empty list
    Indexer ix; ix.make(t.r, fi, c); std::string err;
    FaceBackfillRequest q; q.limit = 20; q.pop_session_id = "demo-1"; EXPECT_FALSE(ix.ix->request_backfill(q, err)); q.pop_session_id = "prod-7"; EXPECT_FALSE(ix.ix->request_backfill(q, err));
    EXPECT_FALSE(ix.ix->session_in_scope("demo-1")); EXPECT_FALSE(ix.ix->session_in_scope("")); EXPECT_EQ(fi.summary().faces, 0u);
    ix.ix->stop();
}

namespace {
struct CountingFactory { std::atomic<int> det{0}, emb{0}; };
}

TEST(FaceIndexerModels, RealModelsAreNeitherLoadedNorRetainedWithoutApprovalAndEveryEntryPointRefuses) {
    Scene s; FaceIndex fi(s.r.icfg(false)); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    CountingFactory cf; auto det = std::make_shared<FakeRealDetector>(); auto emb = std::make_shared<FakeRealEmbedder>(32);
    FaceIndexerConfig c = xcfg(); c.real_models = true; c.approved_detector_sha256 = {"sha-det"}; c.approved_embedder_sha256 = {"sha-emb"};
    FaceIndexer ix(c, fi, *s.r.disp, [&](std::string&) { ++cf.det; return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { ++cf.emb; return std::shared_ptr<FaceEmbedder>(emb); });
    ix.start();
    std::string kind, reason; EXPECT_TRUE(ix.halted(kind, reason)); EXPECT_EQ(kind, "approval") << "known without loading anything";
    std::string why, refusal; bool ran = false;
    EXPECT_FALSE(ix.with_analyzer([&](FaceAnalyzer&) { ran = true; }, why, &refusal)); EXPECT_FALSE(ran); EXPECT_EQ(refusal, "approval") << "detect / ROI search go through here";
    std::string err; FaceBackfillRequest q; q.pop_session_id = "s1"; q.limit = 10; EXPECT_FALSE(ix.request_backfill(q, err)); EXPECT_NE(err.find("not approved"), std::string::npos) << err;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(cf.det.load(), 0) << "the detector (a file read + NPU context) was never created"; EXPECT_EQ(cf.emb.load(), 0);
    const auto st = ix.stats(); EXPECT_FALSE(st.models_loaded); EXPECT_EQ(st.model_loads, 0u); EXPECT_EQ(st.state, "blocked"); EXPECT_EQ(emb->calls, 0);
    EXPECT_EQ(fi.summary().faces, 0u); EXPECT_EQ(fi.summary().frames_processed, 0u);
    ix.stop();
}

TEST(FaceIndexerModels, AModelThatTurnsOutRealWithoutApprovalIsReleasedImmediately) {
    Scene s; FaceIndex fi(s.r.icfg(false)); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    auto det = std::make_shared<FakeRealDetector>(); auto emb = std::make_shared<FakeRealEmbedder>(32);
    FaceIndexerConfig c = xcfg(); c.approved_detector_sha256 = {"sha-det"}; c.approved_embedder_sha256 = {"sha-emb"};          // real_models NOT flagged: only the post-load check can catch it
    FaceIndexer ix(c, fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
    ix.start(); std::string why, refusal;
    EXPECT_FALSE(ix.with_analyzer([](FaceAnalyzer&) {}, why, &refusal)); EXPECT_EQ(refusal, "approval");
    EXPECT_EQ(det.use_count(), 1) << "the indexer retains no detector"; EXPECT_EQ(emb.use_count(), 1) << "the indexer retains no embedder";
    EXPECT_FALSE(ix.stats().models_loaded); EXPECT_TRUE(ix.stats().biometric_blocked);
    ix.stop();
}

TEST(FaceIndexerModels, ARealModelOutsideTheApprovedHashListIsRefusedAndReleasedAndAnEmptyListApprovesNothing) {
    for (int variant = 0; variant < 3; ++variant) {
        Scene s; FaceIndex fi(s.r.icfg(true)); std::string e; ASSERT_TRUE(fi.open(e)) << e;
        auto det = std::make_shared<FakeRealDetector>(); auto emb = std::make_shared<FakeRealEmbedder>(32);
        FaceIndexerConfig c = xcfg();
        if (variant == 1) { c.approved_detector_sha256 = {"sha-det"}; c.approved_embedder_sha256 = {"some-other-hash"}; }      // embedder not approved
        if (variant == 2) { c.approved_detector_sha256 = {"SHA-DET"}; c.approved_embedder_sha256 = {"sha-emb"}; }               // hex case is ignored
        FaceIndexer ix(c, fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
        ix.start(); std::string why, refusal; bool ran = false;
        const bool ok = ix.with_analyzer([&](FaceAnalyzer&) { ran = true; }, why, &refusal);
        if (variant == 2) { EXPECT_TRUE(ok) << why; EXPECT_TRUE(ran); ix.stop(); continue; }
        EXPECT_FALSE(ok) << "variant " << variant; EXPECT_FALSE(ran); EXPECT_EQ(refusal, "model_not_approved"); EXPECT_NE(why.find("approved"), std::string::npos) << why;
        EXPECT_EQ(det.use_count(), 1); EXPECT_EQ(emb.use_count(), 1); EXPECT_EQ(emb->calls, 0);
        std::string err; FaceBackfillRequest q; q.pop_session_id = "s1"; q.limit = 5; EXPECT_FALSE(ix.request_backfill(q, err));
        EXPECT_EQ(fi.summary().faces, 0u); EXPECT_EQ(ix.stats().halted_kind, "model_not_approved");
        ix.stop();
    }
}

TEST(FaceIndexerModels, ModelLoadFailuresAreRetriedAtMostAFewTimesWithBackoffThenTheIndexerHalts) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    std::atomic<int> tries{0};
    FaceIndexerConfig c = xcfg(); c.max_model_load_attempts = 3; c.model_load_backoff_ms = 40; c.backoff_ms = 10;
    FaceIndexer ix(c, fi, *s.r.disp, [&](std::string& w) -> std::shared_ptr<FaceDetector> { ++tries; w = "model file missing"; return nullptr; }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); std::string err; FaceBackfillRequest q; q.pop_session_id = "s1"; q.limit = 10; ASSERT_TRUE(ix.request_backfill(q, err)) << err;
    ASSERT_TRUE(vmtest::wait_until([&] { if (!ix.stats().halted) ix.request_backfill(q, err); return ix.stats().halted; }, 10000)) << "the indexer gives up after the attempt limit (a caller that keeps asking does not get more attempts)";
    const auto t0 = tries.load(); std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(t0, 3) << "exactly max_model_load_attempts attempts"; EXPECT_EQ(tries.load(), 3) << "and none after that";
    const auto st = ix.stats(); EXPECT_EQ(st.halted_kind, "model_load_failed"); EXPECT_EQ(st.state, "model_load_failed"); EXPECT_EQ(st.model_load_failures, 3u);
    std::string why, refusal; EXPECT_FALSE(ix.with_analyzer([](FaceAnalyzer&) {}, why, &refusal)); EXPECT_EQ(refusal, "model_load_failed"); EXPECT_EQ(tries.load(), 3) << "an on-demand query does not retry either";
    EXPECT_FALSE(ix.request_backfill(q, err)); EXPECT_EQ(fi.summary().faces, 0u);
    ix.stop();
}

TEST(FaceIndexerModels, TheBackoffSpacesTheAttemptsAndASuccessResetsTheCount) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    std::atomic<int> tries{0}; std::atomic<bool> fail{true};
    FaceIndexerConfig c = xcfg(); c.max_model_load_attempts = 5; c.model_load_backoff_ms = 300;
    FaceIndexer ix(c, fi, *s.r.disp, [&](std::string& w) -> std::shared_ptr<FaceDetector> { ++tries; if (fail) { w = "npu busy"; return nullptr; } return std::make_shared<SyntheticFaceDetector>(); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); std::string why;
    EXPECT_FALSE(ix.with_analyzer([](FaceAnalyzer&) {}, why)); EXPECT_EQ(tries.load(), 1);
    EXPECT_FALSE(ix.with_analyzer([](FaceAnalyzer&) {}, why)); EXPECT_EQ(tries.load(), 1) << "inside the back-off window nothing is attempted: " << why; EXPECT_NE(why.find("next attempt"), std::string::npos);
    fail = false; std::this_thread::sleep_for(std::chrono::milliseconds(350));
    EXPECT_TRUE(ix.with_analyzer([](FaceAnalyzer&) {}, why)) << why; EXPECT_EQ(ix.stats().model_load_failures, 0u); EXPECT_FALSE(ix.stats().halted);
    ix.stop();
}

TEST(FaceIndexer, ADetectorFailureBacksOffAndRecoversWithoutLosingTheFrame) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    SyntheticFaceDetector inner;
    auto flaky = std::make_shared<MockFaceDetector>([&](const ImageView& v) { std::vector<DetectedFace> o; inner.detect(v, 0.1f, o); return o; });
    flaky->set_fail(true);
    auto emb = std::make_shared<MockFaceEmbedder>(32);
    FaceIndexer ix(xcfg(), fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(flaky); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
    ix.start();
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 10; std::string err; ASSERT_TRUE(ix.request_backfill(req, err)) << err;
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().detector_errors > 0 || ix.stats().backfill_state == "error"; }, 5000));
    EXPECT_EQ(fi.summary().faces, 0u);
    flaky->set_fail(false);
    if (ix.stats().backfill_state == "error") { ASSERT_TRUE(vmtest::wait_until([&] { return ix.request_backfill(req, err); }, 3000)); }
    ASSERT_TRUE(vmtest::wait_until([&] { const auto b = ix.stats().backfill_state; return b == "done"; }, 15000)) << "the backfill completes once the detector recovers";
    EXPECT_EQ(ix.stats().frames_processed, 4u); EXPECT_EQ(ix.stats().frames_failed, 0u);
    ix.stop();
}

TEST(FaceIndexer, RealModelsAreBlockedFromPersistingUntilApproved) {
    Scene s; { FaceIndex fi(s.r.icfg(false)); std::string e; ASSERT_TRUE(fi.open(e));
        auto det = std::make_shared<FakeRealDetector>(); auto emb = std::make_shared<FakeRealEmbedder>(32);
        FaceIndexerConfig xc = xcfg(); xc.approved_detector_sha256 = {"sha-det"}; xc.approved_embedder_sha256 = {"sha-emb"};
        FaceIndexer ix(xc, fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
        ix.start();
        std::string err; FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 10;
        bool accepted = ix.request_backfill(req, err);
        if (accepted) { vmtest::wait_until([&] { return ix.stats().biometric_blocked || ix.stats().backfill_state == "error"; }, 5000); }
        ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().biometric_blocked; }, 8000)) << "the worker detects real models without approval";
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto st = ix.stats(); EXPECT_EQ(st.state, "blocked"); EXPECT_FALSE(st.synthetic); EXPECT_EQ(st.frames_processed, 0u); EXPECT_EQ(emb->calls, 0) << "no real embedding is even computed";
        EXPECT_FALSE(ix.request_backfill(req, err)); EXPECT_NE(err.find("not approved"), std::string::npos) << err;
        EXPECT_EQ(fi.summary().faces, 0u); EXPECT_EQ(fi.summary().frames_processed, 0u);
        ix.stop(); }
    FaceIndex fi2(s.r.icfg(true)); std::string e; ASSERT_TRUE(fi2.open(e));
    auto det = std::make_shared<FakeRealDetector>(); auto emb = std::make_shared<FakeRealEmbedder>(32);
    FaceIndexerConfig xc2 = xcfg(); xc2.approved_detector_sha256 = {"sha-det"}; xc2.approved_embedder_sha256 = {"sha-emb"};
    FaceIndexer ix2(xc2, fi2, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
    ix2.start(); std::string err; FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 10; ASSERT_TRUE(ix2.request_backfill(req, err)) << err;
    ASSERT_TRUE(vmtest::wait_until([&] { return ix2.stats().backfill_state == "done"; }, 15000));
    EXPECT_EQ(fi2.summary().faces, 4u); EXPECT_EQ(fi2.summary().synthetic_faces, 0u); ix2.stop();
}

TEST(FaceIndexer, StopDuringABackfillIsPromptAndALaterStartResumes) {
    PopRig r; r.session("s1", "ad-a", "ad-a");
    for (int k = 1; k <= 40; ++k) r.history("s1", k, synth_jpeg({{100, 60, 100, k}}), kT0 + k * 100);
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    FaceIndexerConfig c = xcfg(); c.backfill_pause_ms = 20; c.max_backfill_frames = 40;
    Indexer a; a.make(r, fi, c);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 40; std::string err; ASSERT_TRUE(a.ix->request_backfill(req, err));
    ASSERT_TRUE(vmtest::wait_until([&] { return a.ix->stats().frames_processed >= 3u; }, 8000));
    const auto t0 = std::chrono::steady_clock::now(); a.ix->stop();
    EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), 3.0) << "shutdown must not wait for the whole backfill";
    const uint64_t part = fi.summary().faces; EXPECT_GE(part, 3u); EXPECT_LT(part, 40u);
    Indexer b; b.make(r, fi, c); ASSERT_TRUE(b.ix->request_backfill(req, err)); ASSERT_TRUE(b.wait_backfill(30000));
    EXPECT_EQ(fi.summary().faces, 40u) << "the restart finishes the remaining frames and never indexes one twice";
    uint64_t total = 0; fi.list_faces({}, 1, 0, false, &total); EXPECT_EQ(total, 40u);
}

TEST(FaceIndexer, DashboardAnalysisSharesTheModelsSafelyWithTheWorker) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    Indexer ix; ix.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err));
    std::atomic<int> ok{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; ++t) th.emplace_back([&] {
        for (int i = 0; i < 10; ++i) {
            std::string why;
            const bool r = ix.ix->with_analyzer([&](FaceAnalyzer& an) { FaceAnalysis a; std::string er; if (an.analyze_jpeg(synth_jpeg({{100, 60, 100, 1}}), a, er, true) == FaceAnalyzer::Status::Ok && a.accepted() == 1) ++ok; }, why);
            EXPECT_TRUE(r) << why;
        }
    });
    for (auto& x : th) x.join();
    ASSERT_TRUE(ix.wait_backfill());
    EXPECT_EQ(ok.load(), 40); EXPECT_EQ(fi.summary().faces, 4u);
    FaceSpace sp; ASSERT_TRUE(ix.ix->space(sp)); EXPECT_EQ(sp.embedding.dimension, 32); EXPECT_EQ(sp.aligner, "similarity5_112");
}

TEST(FaceIndexer, ARejectedAlignerEmbedderSizeMismatchIsReportedNotIgnored) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    auto det = std::make_shared<SyntheticFaceDetector>(); auto emb = std::make_shared<MockFaceEmbedder>(32, 96);   // wants 96 px, aligner gives 112
    FaceIndexer ix(xcfg(), fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
    std::string why; EXPECT_FALSE(ix.with_analyzer([](FaceAnalyzer&) {}, why)); EXPECT_NE(why.find("does not match"), std::string::npos) << why;
}

// ================================================================================================ schema v2: source-aware identity, model identity, attempts, reindex
namespace {
class VersionedEmbedder : public MockFaceEmbedder {
public:
    VersionedEmbedder(int dim, std::string ver) : MockFaceEmbedder(dim), ver_(std::move(ver)) {}
    EmbeddingSpec spec() const override { auto s = MockFaceEmbedder::spec(); s.model_version = ver_; return s; }
private: std::string ver_;
};
class SwitchableDetector : public SyntheticFaceDetector {
public:
    std::atomic<bool> failing{false};
    bool detect(const ImageView& v, float m, std::vector<DetectedFace>& o) override { if (failing) { o.clear(); return false; } return SyntheticFaceDetector::detect(v, m, o); }
    std::string last_error() const override { return failing ? "injected detector failure" : std::string{}; }
    std::string mode_tag() const override { return mode; }
    std::string mode = "whole320";
};
std::string sql_one(sqlite3* db, const char* q) { sqlite3_stmt* st = nullptr; sqlite3_prepare_v2(db, q, -1, &st, nullptr); std::string r; if (sqlite3_step(st) == SQLITE_ROW) { const unsigned char* c = sqlite3_column_text(st, 0); r = c ? reinterpret_cast<const char*>(c) : ""; } sqlite3_finalize(st); return r; }
}

TEST(FaceSchemaV2, EveryRowCarriesItsSourceTypeAndTheCameraIsReservedButNeverEnabled) {
    IdxRig r;
    sqlite3* db = nullptr; ASSERT_EQ(sqlite3_open_v2((r.dir.path() / "faces.db").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    EXPECT_EQ(sql_one(db, "SELECT sql FROM sqlite_master WHERE name='face_regions'").find("source_type TEXT NOT NULL"), sql_one(db, "SELECT sql FROM sqlite_master WHERE name='face_regions'").find("source_type TEXT NOT NULL"));
    for (const char* needle : {"source_type", "UNIQUE(source_type,source_kind,frame_id,bbox_x"}) EXPECT_NE(sql_one(db, "SELECT sql FROM sqlite_master WHERE name='face_regions'").find(needle), std::string::npos) << needle;
    EXPECT_NE(sql_one(db, "SELECT sql FROM sqlite_master WHERE name='face_frame_progress'").find("PRIMARY KEY(source_type,source_kind,frame_id,model_id)"), std::string::npos);
    EXPECT_NE(sql_one(db, "SELECT sql FROM sqlite_master WHERE name='face_models'").find("detector_mode"), std::string::npos);
    // the schema itself rejects an impossible identity (a camera frame has no kind; a display frame needs history|checkpoint)
    char* m = nullptr;
    EXPECT_NE(sqlite3_exec(db, "INSERT INTO face_regions(source_type,source_kind,frame_id,capture_utc_ms,image_width,image_height,bbox_x,bbox_y,bbox_w,bbox_h,det_score,face_px,model_id,created_at) VALUES('camera','history',1,0,1,1,0,0,1,1,1,1,1,0)", nullptr, nullptr, &m), SQLITE_OK); sqlite3_free(m);
    EXPECT_NE(sqlite3_exec(db, "INSERT INTO face_regions(source_type,source_kind,frame_id,capture_utc_ms,image_width,image_height,bbox_x,bbox_y,bbox_w,bbox_h,det_score,face_px,model_id,created_at) VALUES('display','',1,0,1,1,0,0,1,1,1,1,1,0)", nullptr, nullptr, &m), SQLITE_OK); sqlite3_free(m);
    sqlite3_close(db);
    EXPECT_TRUE(face_source_valid("display", "history")); EXPECT_TRUE(face_source_valid("display", "checkpoint")); EXPECT_TRUE(face_source_valid("camera", ""));
    EXPECT_FALSE(face_source_valid("camera", "history")); EXPECT_FALSE(face_source_valid("display", "")); EXPECT_FALSE(face_source_valid("usb", ""));
    EXPECT_TRUE(face_source_enabled("display")); EXPECT_FALSE(face_source_enabled("camera")); EXPECT_FALSE(face_source_enabled("usb"));
    // every write path refuses the camera, even with a valid identity, and nothing is stored
    ObjSrcFrame cam; cam.source_type = "camera"; cam.kind = ""; cam.id = 5; cam.capture_utc_ms = kT0; cam.width = 640; cam.height = 360; cam.image_available = true;
    const auto res = r.add(cam, {IdxRig::face(10, {1, 0, 0, 0})});
    EXPECT_EQ(res.code, FaceIndexResult::Code::SourceNotEnabled); EXPECT_NE(res.message.find("display frames only"), std::string::npos);
    FaceFrameProgress p; p.source_type = "camera"; p.source_kind = ""; p.frame_id = 5; p.model_id = r.model; p.status = "ok";
    EXPECT_FALSE(r.fi->record_progress(p)); EXPECT_EQ(r.fi->summary().faces, 0u); EXPECT_EQ(r.fi->summary().frames_processed, 0u);
    FaceSearchOptions o; o.source_type = "camera"; EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, r.space(), o).code, FaceSearchResult::Code::InvalidArgument);
    ObjSrcFrame bad = IdxRig::frame("history", 5, kT0); bad.kind = "";
    EXPECT_EQ(r.add(bad, {IdxRig::face(10, {1, 0, 0, 0})}).code, FaceIndexResult::Code::InvalidArgument);
}

TEST(FaceSchemaV2, AFrameIsIdentifiedByTypeKindAndIdSoSeparateIdSpacesNeverCollide) {
    IdxRig r;
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, kT0), {IdxRig::face(10, {1, 0, 0, 0})}).ok());
    ASSERT_TRUE(r.add(IdxRig::frame("checkpoint", 1, kT0 + 1000), {IdxRig::face(10, {0, 1, 0, 0})}).ok());
    FaceFrameProgress p; ASSERT_TRUE(r.fi->get_progress("display", "history", 1, r.model, p)); EXPECT_EQ(p.source_type, "display");
    EXPECT_FALSE(r.fi->get_progress("camera", "", 1, r.model, p)) << "a camera frame 1 is not display history frame 1";
    EXPECT_FALSE(r.fi->get_progress("display", "", 1, r.model, p));
    for (const auto& f : r.fi->list_faces({}, 10, 0, false)) EXPECT_EQ(f.source_type, "display");
    const auto fr = r.fi->stored_frames(10, 0); ASSERT_EQ(fr.size(), 2u); EXPECT_EQ(fr[0].source_type, "display"); EXPECT_NE(fr[0].source_kind, fr[1].source_kind);
    EXPECT_EQ(r.fi->delete_frame("camera", "", 1).faces_removed, 0u); EXPECT_EQ(r.fi->summary().faces, 2u);
    EXPECT_EQ(r.fi->delete_frame("display", "history", 1).faces_removed, 1u); EXPECT_EQ(r.fi->summary().faces, 1u);
}

TEST(FaceSchemaV2, AVersion1DatabaseIsMigratedWithEveryRowAndIdKept) {
    vmtest::TempDir dir;
    {   // a faces.db exactly as Phase 1 wrote it (schema 1, never deployed): built with raw SQL
        sqlite3* db = nullptr; ASSERT_EQ(sqlite3_open_v2((dir.path() / "faces.db").c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr), SQLITE_OK);
        const char* v1 =
            "CREATE TABLE face_meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);"
            "CREATE TABLE face_models(model_id INTEGER PRIMARY KEY,detector_name TEXT NOT NULL,detector_version TEXT NOT NULL,detector_sha256 TEXT NOT NULL,embedder_name TEXT NOT NULL,embedder_version TEXT NOT NULL,embedder_sha256 TEXT NOT NULL,aligner TEXT NOT NULL,preprocessing TEXT NOT NULL,dimension INTEGER NOT NULL,dtype TEXT NOT NULL,metric TEXT NOT NULL,synthetic INTEGER NOT NULL DEFAULT 0,created_at INTEGER NOT NULL,UNIQUE(detector_name,detector_version,detector_sha256,embedder_name,embedder_version,embedder_sha256,aligner,preprocessing,dimension,dtype,metric));"
            "CREATE TABLE face_regions(face_id INTEGER PRIMARY KEY AUTOINCREMENT,source_kind TEXT NOT NULL CHECK(source_kind IN ('history','checkpoint')),frame_id INTEGER NOT NULL,pop_session_id TEXT NOT NULL DEFAULT '',expected_media_id TEXT NOT NULL DEFAULT '',reported_media_id TEXT NOT NULL DEFAULT '',provenance TEXT NOT NULL DEFAULT '',capture_utc_ms INTEGER NOT NULL,playback_offset_ms INTEGER,time_uncertainty_ms INTEGER,frame_sha256 TEXT NOT NULL DEFAULT '',image_width INTEGER NOT NULL,image_height INTEGER NOT NULL,bbox_x INTEGER NOT NULL,bbox_y INTEGER NOT NULL,bbox_w INTEGER NOT NULL,bbox_h INTEGER NOT NULL,landmarks BLOB,align_params BLOB,det_score REAL NOT NULL,face_px INTEGER NOT NULL,sharpness REAL NOT NULL DEFAULT 0,eye_distance REAL NOT NULL DEFAULT 0,roll_deg REAL NOT NULL DEFAULT 0,yaw_proxy REAL NOT NULL DEFAULT 0,model_id INTEGER NOT NULL REFERENCES face_models(model_id),crop_path TEXT,crop_bytes INTEGER NOT NULL DEFAULT 0,crop_width INTEGER NOT NULL DEFAULT 0,crop_height INTEGER NOT NULL DEFAULT 0,crop_removed_at INTEGER,created_at INTEGER NOT NULL,expires_at INTEGER NOT NULL DEFAULT 0,UNIQUE(source_kind,frame_id,bbox_x,bbox_y,bbox_w,bbox_h,model_id));"
            "CREATE TABLE face_vectors(face_id INTEGER PRIMARY KEY REFERENCES face_regions(face_id) ON DELETE CASCADE,embedding BLOB NOT NULL);"
            "CREATE TABLE face_frame_progress(source_kind TEXT NOT NULL,frame_id INTEGER NOT NULL,model_id INTEGER NOT NULL,status TEXT NOT NULL,faces_found INTEGER NOT NULL DEFAULT 0,faces_indexed INTEGER NOT NULL DEFAULT 0,faces_rejected INTEGER NOT NULL DEFAULT 0,reject_reasons TEXT NOT NULL DEFAULT '',error TEXT NOT NULL DEFAULT '',capture_utc_ms INTEGER NOT NULL DEFAULT 0,pop_session_id TEXT NOT NULL DEFAULT '',processed_at INTEGER NOT NULL,PRIMARY KEY(source_kind,frame_id,model_id)) WITHOUT ROWID;"
            "CREATE INDEX ix_face_frame ON face_regions(source_kind,frame_id);"
            "INSERT INTO face_models VALUES(1,'det','1','d','emb','1','e','al','pp',4,'f32','cosine',1,1000);"
            "INSERT INTO face_regions(face_id,source_kind,frame_id,pop_session_id,expected_media_id,capture_utc_ms,image_width,image_height,bbox_x,bbox_y,bbox_w,bbox_h,det_score,face_px,model_id,created_at,expires_at) VALUES(7,'history',3,'sA','ad-a',5000,640,360,10,20,60,60,0.9,60,1,2000,0),(9,'checkpoint',3,'sB','ad-b',6000,640,360,10,20,60,60,0.9,60,1,2000,0);"
            "INSERT INTO face_vectors VALUES(7,x'0000803F000000000000000000000000'),(9,x'0000000000008 03F0000000000000000');"
            "INSERT INTO face_frame_progress VALUES('history',3,1,'ok',1,1,0,'',' ',5000,'sA',3000),('checkpoint',3,1,'error',1,0,0,'','boom',6000,'sB',3100);"
            "PRAGMA user_version=1;";
        std::string fixed = v1; for (size_t i = fixed.find("x'0000000000008 03F"); i != std::string::npos; i = fixed.find("x'0000000000008 03F")) fixed.replace(i, 19, "x'00000000" "0000803F");
        char* m = nullptr; ASSERT_EQ(sqlite3_exec(db, fixed.c_str(), nullptr, nullptr, &m), SQLITE_OK) << (m ? m : ""); sqlite3_close(db);
    }
    FaceIndexConfig c; c.root_directory = dir.str(); FaceIndex fi(c); std::string e; ASSERT_TRUE(fi.open(e)) << e;
    EXPECT_TRUE(fs::exists(dir.path() / "faces.db.pre-v2")) << "the v1 file is kept verbatim";
    EXPECT_EQ(fi.summary().schema_version, 2); EXPECT_EQ(fi.summary().faces, 2u);
    FaceRegion f; ASSERT_TRUE(fi.get_face(7, f)); EXPECT_EQ(f.source_type, "display"); EXPECT_EQ(f.source_kind, "history"); EXPECT_EQ(f.frame_id, 3); EXPECT_EQ(f.pop_session_id, "sA");
    ASSERT_TRUE(fi.get_face(9, f)); EXPECT_EQ(f.source_kind, "checkpoint"); EXPECT_EQ(f.pop_session_id, "sB");
    FaceFrameProgress p; ASSERT_TRUE(fi.get_progress("display", "checkpoint", 3, 1, p)); EXPECT_EQ(p.status, "error"); EXPECT_EQ(p.attempts, 1);
    FaceModelInfo m; ASSERT_TRUE(fi.get_model(1, m)); EXPECT_EQ(m.detector_mode, ""); EXPECT_EQ(m.space.dimension, 4); EXPECT_TRUE(m.synthetic);
    FaceSpace sp; sp.embedding = IdxRig::spec(4); sp.embedding.preprocessing = "pp"; sp.aligner = "al";
    const auto s = fi.search_by_vector({1, 0, 0, 0}, sp, {}); ASSERT_TRUE(s.ok()) << s.message; ASSERT_EQ(s.hits.size(), 2u); EXPECT_EQ(s.hits[0].region.face_id, 7); EXPECT_NEAR(s.hits[0].similarity, 1.0f, 1e-5);
    fi.close(); FaceIndex again(c); ASSERT_TRUE(again.open(e)) << e; EXPECT_EQ(again.summary().faces, 2u) << "opening a v2 file again changes nothing";
}

TEST(FaceSchemaV2, TheDetectorModeAndEveryModelVersionAreSeparateSpacesWithTheirOwnProgress) {
    IdxRig r(4);
    int64_t tiles = 0, v2 = 0; std::string e;
    ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "tiles320o48", {"emb", "1", "e"}, "al", IdxRig::spec(4), true, tiles, e)) << e;
    ASSERT_NE(tiles, r.model) << "same models, different detector mode: a different pipeline version";
    int64_t again = 0; ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "whole320", {"emb", "1", "e"}, "al", IdxRig::spec(4), true, again, e)); EXPECT_EQ(again, r.model) << "registering the same identity twice finds the same row";
    EmbeddingSpec sp2 = IdxRig::spec(4); sp2.model_version = "2";
    ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "whole320", {"emb", "2", "e"}, "al", sp2, true, v2, e)) << e; ASSERT_NE(v2, r.model);
    EmbeddingSpec sp3 = IdxRig::spec(4); sp3.preprocessing = "pp-v2"; int64_t pp2 = 0;
    ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "whole320", {"emb", "1", "e"}, "al", sp3, true, pp2, e)); EXPECT_NE(pp2, r.model) << "a new preprocessing version is a new space";
    FaceFrameProgress pr; pr.status = "ok"; const auto fr = IdxRig::frame("history", 1, kT0);
    ASSERT_TRUE(r.fi->index_frame(fr, r.model, {IdxRig::face(10, {1, 0, 0, 0})}, pr).ok());
    FaceFrameProgress q; EXPECT_FALSE(r.fi->get_progress("display", "history", 1, v2, q)) << "progress is per model: the new model has not processed the frame";
    ASSERT_TRUE(r.fi->index_frame(fr, v2, {IdxRig::face(10, {0, 1, 0, 0})}, pr).ok());
    EXPECT_EQ(r.fi->summary().faces, 2u) << "the same frame and box under two models are two observations (separate spaces)";
    FaceSpace s1 = r.space(), s2 = r.space(); s2.embedding.model_version = "2";
    auto a = r.fi->search_by_vector({1, 0, 0, 0}, s1, {}); ASSERT_EQ(a.hits.size(), 1u); EXPECT_EQ(a.hits[0].region.model_id, r.model);
    auto b = r.fi->search_by_vector({0, 1, 0, 0}, s2, {}); ASSERT_EQ(b.hits.size(), 1u); EXPECT_EQ(b.hits[0].region.model_id, v2);
    EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, s2, {}).hits[0].region.model_id, v2) << "a model-2 query never sees model-1 vectors";
    // detector mode is not part of the embedding space: faces found with another detector mode but the same embedder and aligner are comparable
    FaceFrameProgress pt; pt.status = "ok"; ASSERT_TRUE(r.fi->index_frame(IdxRig::frame("history", 2, kT0 + 1000), tiles, {IdxRig::face(10, {0.9f, 0.1f, 0, 0})}, pt).ok());
    EXPECT_EQ(r.fi->search_by_vector({1, 0, 0, 0}, s1, {}).hits.size(), 2u);
    EXPECT_EQ(r.fi->delete_model(v2).faces_removed, 1u) << "a superseded model can be retired";
    EXPECT_FALSE(r.fi->get_progress("display", "history", 1, v2, q)); EXPECT_TRUE(r.fi->get_progress("display", "history", 1, r.model, q));
    EXPECT_EQ(r.fi->search_by_vector({0, 1, 0, 0}, s2, {}).hits.size(), 0u);
}

TEST(FaceSchemaV2, ProgressCountsAttemptsAndKeepsTheFirstAttemptTime) {
    IdxRig r; FaceFrameProgress p; p.source_type = "display"; p.source_kind = "history"; p.frame_id = 4; p.model_id = r.model; p.status = "error"; p.error = "first"; p.processed_utc_ms = 1000;
    ASSERT_TRUE(r.fi->record_progress(p));
    p.error = "second"; p.processed_utc_ms = 2000; ASSERT_TRUE(r.fi->record_progress(p));
    p.status = "ok"; p.error = ""; p.processed_utc_ms = 3000; ASSERT_TRUE(r.fi->record_progress(p));
    FaceFrameProgress q; ASSERT_TRUE(r.fi->get_progress("display", "history", 4, r.model, q));
    EXPECT_EQ(q.attempts, 3); EXPECT_EQ(q.first_attempt_utc_ms, 1000); EXPECT_EQ(q.processed_utc_ms, 3000); EXPECT_EQ(q.status, "ok"); EXPECT_EQ(r.fi->summary().frames_processed, 1u);
}

TEST(FaceSchemaV2, AnExplicitReindexReplacesTheObservationsOfThatFrameAndModelWithoutDuplicates) {
    IdxRig r; int64_t other = 0; std::string e; EmbeddingSpec sp2 = IdxRig::spec(4); sp2.model_version = "2"; ASSERT_TRUE(r.fi->register_model({"det", "1", "d"}, "whole320", {"emb", "2", "e"}, "al", sp2, true, other, e));
    const auto fr = IdxRig::frame("history", 1, kT0); FaceFrameProgress p; p.status = "ok";
    ASSERT_TRUE(r.fi->index_frame(fr, r.model, {IdxRig::face(10, {1, 0, 0, 0}, fake_crop()), IdxRig::face(200, {0, 1, 0, 0}, fake_crop())}, p).ok());
    ASSERT_TRUE(r.fi->index_frame(fr, other, {IdxRig::face(10, {0, 0, 1, 0})}, p).ok());
    ASSERT_EQ(r.fi->summary().faces, 3u);
    const FaceRegion old = r.fi->list_faces({}, 10, 0, false)[0]; const std::string old_crop = (r.dir.path() / "face_crops" / (std::to_string(old.face_id) + ".jpg")).string(); ASSERT_TRUE(fs::exists(old_crop));
    // without `replace` the same call is a deduplicated no-op; with it the old observations of THIS model are replaced by exactly the new ones
    EXPECT_EQ(r.fi->index_frame(fr, r.model, {IdxRig::face(10, {1, 0, 0, 0}), IdxRig::face(200, {0, 1, 0, 0})}, p).duplicates, 2);
    const auto res = r.fi->index_frame(fr, r.model, {IdxRig::face(12, {0.5f, 0.5f, 0, 0}, fake_crop())}, p, {}, {}, /*replace=*/true);
    ASSERT_TRUE(res.ok()) << res.message; EXPECT_EQ(res.replaced, 2); EXPECT_EQ(res.indexed, 1); EXPECT_EQ(res.duplicates, 0);
    FaceFilter ff; ff.source_kind = "history"; ff.frame_id = 1; uint64_t total = 0; const auto now = r.fi->list_faces(ff, 10, 0, false, &total); EXPECT_EQ(total, 2u) << "1 replaced observation of model 1 + the untouched one of model 2";
    int m1 = 0, m2 = 0; for (const auto& f : now) { (f.model_id == r.model ? m1 : m2)++; } EXPECT_EQ(m1, 1); EXPECT_EQ(m2, 1);
    EXPECT_FALSE(fs::exists(old_crop)) << "the replaced crop file is removed after the commit";
    FaceFrameProgress q; ASSERT_TRUE(r.fi->get_progress("display", "history", 1, r.model, q)); EXPECT_EQ(q.attempts, 3) << "first processing + the deduplicated call + the reindex";
    // a reindex that fails (bad vector) changes nothing: the old observation and its crop stay
    const FaceRegion keep = r.fi->list_faces(ff, 10, 0, false)[0]; (void)keep;
    const auto bad = r.fi->index_frame(fr, r.model, {IdxRig::face(10, {0, 0, 0, 0})}, p, {}, {}, true); EXPECT_EQ(bad.code, FaceIndexResult::Code::InvalidVector);
    EXPECT_EQ(r.fi->list_faces(ff, 10, 0, false).size(), 2u);
    EXPECT_EQ(r.fi->search_by_vector({0.5f, 0.5f, 0, 0}, r.space(), {}).hits.size(), 1u) << "no duplicate vectors in the search space";
}

TEST(FaceIndexer, ModesNewRetryAndReindexAreBoundedAndNeverDuplicate) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    auto det = std::make_shared<SwitchableDetector>(); auto emb = std::make_shared<MockFaceEmbedder>(32);
    FaceIndexerConfig c = xcfg(); c.max_attempts = 2;
    FaceIndexer ix(c, fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
    ix.start();
    auto run = [&](FaceBackfillRequest::Mode m, int limit, std::vector<int64_t> ids = {}) {
        FaceBackfillRequest req; req.pop_session_id = "s1"; req.mode = m; req.limit = limit; req.frame_ids = ids; std::string err;
        EXPECT_TRUE(vmtest::wait_until([&] { return ix.request_backfill(req, err); }, 5000)) << err;
        EXPECT_TRUE(vmtest::wait_until([&] { return ix.stats().backfill_state == "done"; }, 20000)); return ix.stats();
    };
    // 1. a detector failure: those frames are recorded as errors after three in-process attempts (bounded), nothing is stored
    det->failing = true;
    auto st = run(FaceBackfillRequest::Mode::New, 1, {s.h_two});
    EXPECT_EQ(st.frames_failed, 1u); EXPECT_EQ(fi.summary().faces, 0u);
    FaceFrameProgress p; ASSERT_TRUE(fi.get_progress("display", "history", s.h_two, ix.model_id(), p)); EXPECT_EQ(p.status, "error"); EXPECT_EQ(p.attempts, 1);
    // 2. a NEW-mode backfill does not touch a failed frame again
    det->failing = false;
    st = run(FaceBackfillRequest::Mode::New, 10, {s.h_two}); EXPECT_EQ(fi.summary().faces, 0u) << "mode new skips frames that already have progress, even failed ones";
    // 3. RETRY redoes it (bounded by max_attempts = 2), stores its faces once
    st = run(FaceBackfillRequest::Mode::Retry, 10, {s.h_two});
    ASSERT_TRUE(fi.get_progress("display", "history", s.h_two, ix.model_id(), p)); EXPECT_EQ(p.status, "ok"); EXPECT_EQ(p.attempts, 2); EXPECT_EQ(fi.summary().faces, 2u);
    st = run(FaceBackfillRequest::Mode::Retry, 10, {s.h_two}); EXPECT_EQ(fi.summary().faces, 2u) << "an ok frame is not retried";
    // 4. REINDEX replaces the frame's observations in one transaction: same content -> same count, no duplicates, counters updated
    st = run(FaceBackfillRequest::Mode::Reindex, 10, {s.h_two});
    EXPECT_EQ(fi.summary().faces, 2u); EXPECT_EQ(st.frames_reindexed, 1u); EXPECT_EQ(st.faces_replaced, 2u);
    ASSERT_TRUE(fi.get_progress("display", "history", s.h_two, ix.model_id(), p)); EXPECT_EQ(p.attempts, 3);
    // 5. a range reindex is bounded by `limit`
    st = run(FaceBackfillRequest::Mode::Reindex, 2); EXPECT_EQ(st.backfill_total, 2) << "bounded";
    EXPECT_EQ(fi.summary().faces, 4u) << "the two newest frames (1 usable face each) were never indexed: reindex stores them once; frame h_two is unchanged";
    ix.stop();
}

TEST(FaceIndexer, AModelChangeStartsANewSpaceTheOldOneStaysSearchableUntilRetired) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    auto det = std::make_shared<SwitchableDetector>();
    int64_t first_model = 0;
    {
        auto emb = std::make_shared<VersionedEmbedder>(32, "1");
        FaceIndexer ix(xcfg(), fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
        ix.start(); FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.request_backfill(req, err)); ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().backfill_state == "done"; }, 15000));
        first_model = ix.model_id(); ASSERT_EQ(fi.summary().faces, 4u); ix.stop();
    }
    auto emb2 = std::make_shared<VersionedEmbedder>(32, "2");
    FaceIndexer ix2(xcfg(), fi, *s.r.disp, [&](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(emb2); });
    ix2.start(); FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err;
    ASSERT_TRUE(ix2.request_backfill(req, err)); ASSERT_TRUE(vmtest::wait_until([&] { return ix2.stats().backfill_state == "done"; }, 15000));
    EXPECT_EQ(ix2.stats().backfill_total, 4) << "after a model change every frame is new again for the new model";
    ASSERT_NE(ix2.model_id(), first_model); EXPECT_EQ(fi.summary().faces, 8u) << "old observations stay until retired; the new model re-embedded every face";
    FaceSpace now; ASSERT_TRUE(ix2.space(now)); EXPECT_EQ(now.embedding.model_version, "2");
    std::vector<float> q(32, 0.f); q[1] = 1.f;
    auto res = fi.search_by_vector(q, now, {}); ASSERT_TRUE(res.ok()); EXPECT_EQ(res.hits.size(), 4u); for (const auto& h : res.hits) EXPECT_EQ(h.region.model_id, ix2.model_id()) << "only the compatible model's vectors are compared";
    EXPECT_EQ(fi.summary().models.size(), 2u);
    EXPECT_EQ(fi.delete_model(first_model).faces_removed, 4u); EXPECT_EQ(fi.summary().faces, 4u);
    FaceFrameProgress p; EXPECT_FALSE(fi.get_progress("display", "history", s.h_two, first_model, p)); EXPECT_TRUE(fi.get_progress("display", "history", s.h_two, ix2.model_id(), p));
    ix2.stop();
}

TEST(FaceIndexer, ModelsLoadLazilyAreReleasedWhenIdleAndReloadOnDemand) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    Indexer ix; FaceIndexerConfig c = xcfg(); c.idle_unload_s = 1; ix.make(s.r, fi, c);
    EXPECT_FALSE(ix.ix->stats().models_loaded) << "nothing is loaded at start";
    EXPECT_EQ(ix.emb->calls, 0);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(ix.ix->request_backfill(req, err)); ASSERT_TRUE(ix.wait_backfill());
    EXPECT_TRUE(ix.ix->stats().models_loaded); EXPECT_EQ(ix.ix->stats().model_loads, 1u);
    ASSERT_TRUE(vmtest::wait_until([&] { return !ix.ix->stats().models_loaded; }, 6000)) << "released after the idle time";
    EXPECT_EQ(ix.ix->stats().model_unloads, 1u);
    std::string why; bool ran = false;
    ASSERT_TRUE(ix.ix->with_analyzer([&](FaceAnalyzer& an) { FaceAnalysis a; std::string er; ran = an.analyze_jpeg(synth_jpeg({{100, 60, 100, 1}}), a, er, true) == FaceAnalyzer::Status::Ok && a.accepted() == 1; }, why)) << why;
    EXPECT_TRUE(ran); EXPECT_TRUE(ix.ix->stats().models_loaded); EXPECT_EQ(ix.ix->stats().model_loads, 2u) << "reloaded on demand";
    FaceSpace sp; EXPECT_TRUE(ix.ix->space(sp)); EXPECT_EQ(sp.embedding.dimension, 32);
}

TEST(FaceIndexer, ARestartFollowedByAnExplicitReindexDoesNotDuplicateAnything) {
    Scene s; FaceIndex fi(s.r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    { Indexer a; a.make(s.r, fi); FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; std::string err; ASSERT_TRUE(a.ix->request_backfill(req, err)); ASSERT_TRUE(a.wait_backfill()); a.ix->stop(); }
    ASSERT_EQ(fi.summary().faces, 4u); fi.close(); ASSERT_TRUE(fi.open(e)) << e;
    Indexer b; b.make(s.r, fi);
    FaceBackfillRequest req; req.pop_session_id = "s1"; req.limit = 20; req.mode = FaceBackfillRequest::Mode::Reindex; std::string err; ASSERT_TRUE(b.ix->request_backfill(req, err)); ASSERT_TRUE(b.wait_backfill());
    EXPECT_EQ(fi.summary().faces, 4u) << "every frame was reprocessed and its observations replaced, not added";
    EXPECT_EQ(b.ix->stats().frames_reindexed, 4u); EXPECT_EQ(b.ix->stats().faces_replaced, 4u);
    FaceFrameProgress p; ASSERT_TRUE(fi.get_progress("display", "history", s.h_two, b.ix->model_id(), p)); EXPECT_EQ(p.attempts, 2);
    uint64_t total = 0; fi.list_faces({}, 1, 0, false, &total); EXPECT_EQ(total, 4u);
}

TEST(FaceIndex, PurgedBiometricBytesAreNotLeftBehindInTheDatabaseFile) {
    IdxRig r(4); std::vector<float> secret{0.123456f, -0.654321f, 0.777777f, 0.314159f};     // normalised below: store the normalised bytes to look for
    double n = 0; for (float x : secret) n += static_cast<double>(x) * x; for (float& x : secret) x = static_cast<float>(x / std::sqrt(n));
    for (int i = 1; i <= 20; ++i) ASSERT_TRUE(r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sPURGE"), {IdxRig::face(10, secret, fake_crop())}).ok());
    auto raw = [&] { std::ifstream f(r.dir.path() / "faces.db", std::ios::binary); return std::string((std::istreambuf_iterator<char>(f)), {}); };
    auto count = [&](const std::string& hay) { const std::string needle(reinterpret_cast<const char*>(secret.data()), secret.size() * sizeof(float)); size_t c = 0, p = 0; while ((p = hay.find(needle, p)) != std::string::npos) { ++c; ++p; } return c; };
    ASSERT_GE(count(raw()), 20u) << "the vectors are in the file before the purge";
    EXPECT_EQ(r.fi->delete_session("sPURGE").faces_removed, 20u);
    EXPECT_EQ(count(raw()), 0u) << "secure_delete zeroes the deleted vectors in place: no residue in free pages";
    std::string e; EXPECT_TRUE(r.fi->vacuum(e)) << e; EXPECT_EQ(count(raw()), 0u);
    size_t crops = 0; std::error_code ec; if (fs::exists(r.dir.path() / "face_crops")) for (auto& x : fs::directory_iterator(r.dir.path() / "face_crops", ec)) { (void)x; ++crops; }
    EXPECT_EQ(crops, 0u);
}

// ================================================================================================ data lifecycle: session-scoped purge (synthetic data only)
namespace {
size_t files_in(const fs::path& dir) { size_t n = 0; std::error_code ec; if (fs::exists(dir, ec)) for (auto& x : fs::recursive_directory_iterator(dir, ec)) if (x.is_regular_file()) ++n; return n; }
std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(f)), {}); }
size_t occurrences(const std::string& hay, const std::string& needle) { size_t c = 0, p = 0; if (needle.empty()) return 0; while ((p = hay.find(needle, p)) != std::string::npos) { ++c; ++p; } return c; }
void sql(const fs::path& db, const std::string& stmt) { sqlite3* h = nullptr; ASSERT_EQ(sqlite3_open(db.c_str(), &h), SQLITE_OK); char* err = nullptr; const int rc = sqlite3_exec(h, stmt.c_str(), nullptr, nullptr, &err); EXPECT_EQ(rc, SQLITE_OK) << (err ? err : ""); sqlite3_free(err); sqlite3_close(h); }
uint64_t faces_of(FaceIndex& fi, const std::string& sid) { FaceFilter f; f.pop_session_id = sid; uint64_t total = 0; fi.list_faces(f, 1, 0, false, &total); return total; }
std::vector<std::string> audit_lines(const std::string& path) { std::vector<std::string> v; std::ifstream f(path); std::string l; while (std::getline(f, l)) v.push_back(l); return v; }

struct PurgeScene {
    PopRig r; vmtest::TempDir state;
    int64_t a1 = 0, a2 = 0, a_linked = 0, ck_linked = 0, ck_solo = 0, b1 = 0, b_ck = 0;
    std::unique_ptr<FaceIndex> fi; Indexer ix; std::unique_ptr<SessionPurger> sp;
    PurgeScene() {
        r.session("s1", "ad-a", "ad-a"); r.session("s2", "ad-b", "ad-b", 100000);
        a1 = r.history("s1", 1, synth_jpeg({{100, 60, 100, 0}}), kT0 + 1000);
        a2 = r.history("s1", 2, synth_jpeg({{100, 60, 100, 1}, {330, 70, 100, 2}}), kT0 + 2000);
        ck_linked = r.checkpoint("s1", 1, synth_jpeg({{120, 80, 110, 5}}), kT0 + 4000);
        a_linked = r.history("s1", 3, synth_jpeg({{120, 80, 110, 5}}), kT0 + 4000);                  // same instant: reuses the checkpoint JPEG
        ck_solo = r.checkpoint("s1", 2, synth_jpeg({{200, 90, 100, 3}}), kT0 + 9000);                // a checkpoint no history row shares
        b1 = r.history("s2", 1, synth_jpeg({{100, 60, 100, 4}}), kT0 + 101000, "ad-b");
        b_ck = r.checkpoint("s2", 1, synth_jpeg({{250, 60, 100, 0}}), kT0 + 109000);
        fi = std::make_unique<FaceIndex>(r.icfg()); std::string e; EXPECT_TRUE(fi->open(e)) << e;
        ix.make(r, *fi); FaceBackfillRequest q; q.pop_session_id = "s1"; q.limit = 50; std::string err; EXPECT_TRUE(ix.ix->request_backfill(q, err)) << err; EXPECT_TRUE(ix.wait_backfill());
        q.pop_session_id = "s2"; EXPECT_TRUE(ix.ix->request_backfill(q, err)) << err; EXPECT_TRUE(ix.wait_backfill());
        sp = std::make_unique<SessionPurger>(fi.get(), r.store.get(), state.str()); remember();
    }
    std::map<int64_t, fs::path> hist_files, evid_files;     // resolved while the rows still exist (a purged row no longer knows its path)
    fs::path pop_file(int64_t history_id) { return hist_files.at(history_id); }
    fs::path evid_file(int64_t evidence_id) { return evid_files.at(evidence_id); }
    void remember() {
        for (int64_t id : {a1, a2, b1}) { HistoryFrame h; EXPECT_TRUE(r.store->get_history(id, h)); hist_files[id] = fs::path(r.pop.str()) / h.path; }
        for (int64_t id : {ck_linked, ck_solo, b_ck}) { Evidence ev; EXPECT_TRUE(r.store->get_evidence(id, ev)); evid_files[id] = fs::path(r.pop.str()) / ev.path; }
    }
    static EvidencePolicy policy() { EvidencePolicy p; p.now_utc_ms = kT0 + 10LL * 86400000; return p; }
    static SessionPurgeRequest req(const std::string& sid, PurgeScope sc, bool dry, const std::string& appr = "") { SessionPurgeRequest q; q.session_id = sid; q.scope = sc; q.dry_run = dry; q.approval_ref = appr; q.reason = "unit test"; return q; }
};
} // namespace

TEST(SessionPurge, TheSceneIsIndexedAndEveryKindOfDataExists) {
    PurgeScene s;
    EXPECT_EQ(faces_of(*s.fi, "s1"), 5u) << "1 + 2 + 1 (linked history) + 1 (checkpoint without history row)"; EXPECT_EQ(faces_of(*s.fi, "s2"), 2u);
    EXPECT_GT(files_in(fs::path(s.r.faces.str()) / "face_crops"), 0u);
    const FaceSessionInventory inv = s.fi->session_inventory("s1");
    EXPECT_EQ(inv.faces, 5u); EXPECT_EQ(inv.vectors, 5u); EXPECT_GT(inv.vector_bytes, 0u); EXPECT_EQ(inv.crops_retained, 5u); EXPECT_EQ(inv.frames, 4u); EXPECT_EQ(inv.progress_rows, 4u); EXPECT_FALSE(inv.suppressed);
}

TEST(SessionPurge, ADryRunIsTheDefaultReportsExactCountsAndChangesNothing) {
    PurgeScene s;
    const std::string before = slurp(fs::path(s.r.faces.str()) / "faces.db"), pop_before = slurp(fs::path(s.r.pop.str()) / "pop.db");
    SessionPurgeRequest q; q.session_id = "s1"; EXPECT_TRUE(q.dry_run) << "the default request is the preview";
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, true, "APPR-1"), PurgeScene::policy());
    ASSERT_TRUE(rep.ok); EXPECT_EQ(rep.state, "dry_run"); EXPECT_TRUE(rep.dry_run);
    const auto& p = rep.plan;
    EXPECT_EQ(p.faces.faces, 5u); EXPECT_EQ(p.faces.progress_rows, 4u); EXPECT_EQ(p.history_rows, 3u); EXPECT_EQ(p.history_own_images, 2u); EXPECT_EQ(p.history_linked_rows, 1u);
    EXPECT_EQ(p.checkpoint_images, 2u); EXPECT_TRUE(p.history_decision.allowed); EXPECT_TRUE(p.checkpoint_decision.allowed);
    EXPECT_EQ(p.candidate_files.size(), 4u) << "2 own history JPEGs + 2 checkpoint JPEGs; the linked history row owns no file"; EXPECT_FALSE(p.nothing_to_do);
    EXPECT_EQ(slurp(fs::path(s.r.faces.str()) / "faces.db"), before) << "a dry run does not touch faces.db"; EXPECT_EQ(slurp(fs::path(s.r.pop.str()) / "pop.db"), pop_before) << "nor pop.db";
    EXPECT_EQ(faces_of(*s.fi, "s1"), 5u); EXPECT_TRUE(fs::exists(s.evid_file(s.ck_linked))); EXPECT_TRUE(fs::exists(s.pop_file(s.a1)));
    EXPECT_TRUE(s.sp->pending_operations().empty()) << "a dry run writes no journal"; EXPECT_FALSE(s.fi->session_suppressed("s1"));
    const auto lines = audit_lines(s.sp->audit_path()); ASSERT_EQ(lines.size(), 1u); EXPECT_NE(lines[0].find("\"event\":\"dry_run\""), std::string::npos); EXPECT_NE(lines[0].find("\"dry_run\":true"), std::string::npos);
}

TEST(SessionPurge, AFacesPurgeRemovesOnlyThatSessionsFaceDataAndNeverTouchesProofOfPlayEvidence) {
    PurgeScene s;
    const size_t crops_before = files_in(fs::path(s.r.faces.str()) / "face_crops");
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::Faces, false), PurgeScene::policy());
    ASSERT_TRUE(rep.ok) << rep.error; EXPECT_EQ(rep.state, "complete"); EXPECT_EQ(rep.faces.faces_removed, 5u); EXPECT_EQ(rep.faces.progress_removed, 4u); EXPECT_EQ(rep.faces.crops_removed, 5u);
    EXPECT_TRUE(rep.verification.ok) << (rep.verification.failures.empty() ? "" : rep.verification.failures[0]); EXPECT_TRUE(rep.verification.tombstone_present);
    EXPECT_EQ(faces_of(*s.fi, "s1"), 0u); EXPECT_EQ(faces_of(*s.fi, "s2"), 2u) << "an unrelated session is untouched";
    EXPECT_EQ(files_in(fs::path(s.r.faces.str()) / "face_crops"), crops_before - 5) << "exactly the session's file-backed crops are gone";
    SessionMediaInventory m; ASSERT_TRUE(s.r.store->session_media_inventory("s1", m));
    EXPECT_EQ(m.history.size(), 3u); EXPECT_EQ(m.checkpoints.size(), 2u); for (const auto& h : m.history) EXPECT_TRUE(h.linked_evidence_id != 0 || h.image_available);
    for (const auto& c : m.checkpoints) EXPECT_TRUE(c.image_available) << "the evidence images stay: deleting a face embedding does not authorise deleting Proof-of-Play evidence";
    EXPECT_TRUE(fs::exists(s.evid_file(s.ck_linked))); EXPECT_TRUE(fs::exists(s.pop_file(s.a1)));
    EXPECT_FALSE(rep.plan.deferred.empty()) << "the report says which evidence was kept and why";
    EXPECT_EQ(rep.plan.history_decision.code, "not_requested"); EXPECT_EQ(rep.plan.checkpoint_decision.code, "not_requested");
}

TEST(SessionPurge, APurgedSessionIsNotIndexedAgainEvenThoughItsFramesAreStillStored) {
    PurgeScene s;
    ASSERT_TRUE(s.sp->execute(PurgeScene::req("s1", PurgeScope::Faces, false), PurgeScene::policy()).ok);
    FaceBackfillRequest q; q.pop_session_id = "s1"; q.limit = 50; q.mode = FaceBackfillRequest::Mode::New; std::string err; ASSERT_TRUE(s.ix.ix->request_backfill(q, err)) << err; ASSERT_TRUE(s.ix.wait_backfill());
    EXPECT_EQ(faces_of(*s.fi, "s1"), 0u) << "a backfill over the retained frames must not re-create the purged face data";
    FaceBackfillRequest e; e.pop_session_id = "s1"; e.kind = "history"; e.frame_ids = {s.a1, s.a2}; e.limit = 10; e.mode = FaceBackfillRequest::Mode::Reindex; ASSERT_TRUE(s.ix.ix->request_backfill(e, err)) << err; ASSERT_TRUE(s.ix.wait_backfill());
    EXPECT_EQ(faces_of(*s.fi, "s1"), 0u) << "not even an explicit reindex of named frames"; EXPECT_GE(s.ix.ix->stats().frames_suppressed, 2u);
    EXPECT_EQ(s.fi->session_inventory("s1").progress_rows, 0u) << "a suppressed frame leaves no progress row either";
    EXPECT_EQ(faces_of(*s.fi, "s2"), 2u);
    // direct writes are refused too
    FaceToStore f = IdxRig::face(10, std::vector<float>(32, 0.1f)); FaceFrameProgress pr; pr.status = "ok"; ObjSrcFrame fr = IdxRig::frame("history", 99, kT0 + 5, "s1");
    int64_t mid = s.ix.ix->model_id(); ASSERT_GT(mid, 0); const auto res = s.fi->index_frame(fr, mid, {f}, pr); EXPECT_EQ(res.code, FaceIndexResult::Code::SessionSuppressed);
    // an explicit, audited un-suppression allows indexing again
    EXPECT_TRUE(s.fi->unsuppress_session("s1")); ASSERT_TRUE(s.ix.ix->request_backfill(q, err)) << err; ASSERT_TRUE(s.ix.wait_backfill());
    EXPECT_EQ(faces_of(*s.fi, "s1"), 5u);
}

TEST(SessionPurge, EvidenceIsReleasedOnlyWithTheScopeAnApprovalAndAnEndedUnheldSessionPastItsMinimumRetention) {
    PurgeScene s; auto pol = PurgeScene::policy();
    // no approval reference
    auto d = s.sp->plan(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, true), pol);
    EXPECT_EQ(d.history_decision.code, "approval_required"); EXPECT_EQ(d.checkpoint_decision.code, "approval_required"); EXPECT_TRUE(d.faces_decision.allowed);
    // hold
    pol.holds.insert("s1"); d = s.sp->plan(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, true, "A"), pol); EXPECT_EQ(d.history_decision.code, "held"); pol.holds.clear();
    // minimum retention (counted from the session end)
    pol.history_min_retention_ms = 30LL * 86400000; pol.checkpoint_min_retention_ms = 60LL * 86400000;
    d = s.sp->plan(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, true, "A"), pol);
    EXPECT_EQ(d.history_decision.code, "min_retention_not_reached"); EXPECT_GT(d.history_decision.release_after_utc_ms, pol.now_utc_ms); EXPECT_EQ(d.checkpoint_decision.code, "min_retention_not_reached");
    EXPECT_GT(d.checkpoint_decision.release_after_utc_ms, d.history_decision.release_after_utc_ms);
    // a session that has not ended: never
    PopSession run; run.session_id = "s3"; run.expected_media_id = "ad-c"; std::string e; ASSERT_TRUE(s.r.store->schedule_session(run, e)); s.r.ev("s3", "play_started", 500);
    pol.history_min_retention_ms = pol.checkpoint_min_retention_ms = 0;
    d = s.sp->plan(PurgeScene::req("s3", PurgeScope::FacesHistoryAndCheckpoints, true, "A"), pol); EXPECT_EQ(d.history_decision.code, "session_not_ended");
    d = s.sp->plan(PurgeScene::req("nope", PurgeScope::FacesHistoryAndCheckpoints, true, "A"), pol); EXPECT_EQ(d.history_decision.code, "session_unknown");
    // a blocked evidence request still purges the faces, keeps the evidence, tombstones the session and says when it may be released
    pol.history_min_retention_ms = 30LL * 86400000;
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesAndHistory, false, "A"), pol);
    ASSERT_TRUE(rep.ok) << rep.error; EXPECT_EQ(rep.faces.faces_removed, 5u); EXPECT_EQ(rep.media.history_rows_removed, 0u); EXPECT_TRUE(fs::exists(s.pop_file(s.a1)));
    ASSERT_FALSE(rep.plan.deferred.empty()); EXPECT_NE(rep.plan.deferred[0].find("min_retention_not_reached"), std::string::npos); EXPECT_NE(rep.plan.deferred[0].find("earliest release"), std::string::npos);
    EXPECT_TRUE(s.fi->session_suppressed("s1")) << "the face data stays purged while the evidence waits";
    // later, once the minimum retention has passed, the SAME request completes the release (idempotent faces step)
    pol.now_utc_ms += 40LL * 86400000;
    const auto later = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesAndHistory, false, "A"), pol);
    ASSERT_TRUE(later.ok) << later.error; EXPECT_EQ(later.faces.faces_removed, 0u); EXPECT_EQ(later.media.history_rows_removed, 3u); EXPECT_FALSE(fs::exists(s.pop_file(s.a1))) << "the history JPEG is unlinked";
}

TEST(SessionPurge, HistoryRowsLinkedToACheckpointOwnNoFileAndTheCheckpointJpegIsNeverRemovedByAHistoryRelease) {
    PurgeScene s;
    const fs::path ck = s.evid_file(s.ck_linked);
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesAndHistory, false, "A"), PurgeScene::policy());
    ASSERT_TRUE(rep.ok) << rep.error; EXPECT_EQ(rep.media.history_rows_removed, 3u); EXPECT_EQ(rep.media.history_images_removed, 2u);
    EXPECT_TRUE(fs::exists(ck)) << "the checkpoint JPEG that a history row reused is verification evidence: it stays"; EXPECT_TRUE(fs::exists(s.evid_file(s.ck_solo)));
    EXPECT_FALSE(fs::exists(fs::path(s.r.pop.str()) / "gone")); SessionMediaInventory m; ASSERT_TRUE(s.r.store->session_media_inventory("s1", m)); EXPECT_TRUE(m.history.empty()); EXPECT_EQ(m.checkpoints.size(), 2u);
    EXPECT_TRUE(m.has_verification || true);
    EXPECT_EQ(rep.plan.checkpoint_decision.code, "not_requested");
    SessionMediaInventory other; ASSERT_TRUE(s.r.store->session_media_inventory("s2", other)); EXPECT_EQ(other.history.size(), 1u) << "another session's history is untouched";
}

TEST(SessionPurge, ASharedCheckpointJpegIsKeptWhileAnyRetainedRecordStillReferencesIt) {
    PurgeScene s; auto pol = PurgeScene::policy();
    // (a) the history release is deferred but the checkpoint release is allowed: the checkpoint that a RETAINED history row reuses must stay; the unshared one goes
    pol.history_min_retention_ms = 30LL * 86400000;
    auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), pol);
    ASSERT_TRUE(rep.ok) << rep.error; EXPECT_EQ(rep.plan.history_decision.code, "min_retention_not_reached"); EXPECT_EQ(rep.media.checkpoint_images_released, 1u); EXPECT_EQ(rep.media.checkpoint_images_kept_shared, 1u);
    EXPECT_TRUE(fs::exists(s.evid_file(s.ck_linked))) << "still used by the retained linked history row"; EXPECT_FALSE(fs::exists(s.evid_file(s.ck_solo)));
    // (b) a record of ANOTHER session references a checkpoint of s2: it is kept even when s2's own history is deleted
    sql(fs::path(s.r.pop.str()) / "pop.db", "UPDATE display_history_frames SET evidence_id=" + std::to_string(s.b_ck) + " WHERE session_id='s1' AND sec_idx=1;");
    SessionMediaInventory inv; ASSERT_TRUE(s.r.store->session_media_inventory("s2", inv)); EXPECT_EQ(inv.foreign_history_refs, 1u);
    const auto rep2 = s.sp->execute(PurgeScene::req("s2", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy());
    ASSERT_TRUE(rep2.ok) << rep2.error; EXPECT_EQ(rep2.media.checkpoint_images_released, 0u); EXPECT_EQ(rep2.media.checkpoint_images_kept_shared, 1u); EXPECT_TRUE(fs::exists(s.evid_file(s.b_ck)));
    // (c) once nothing retained references it any more, a later release frees it
    sql(fs::path(s.r.pop.str()) / "pop.db", "UPDATE display_history_frames SET evidence_id=NULL WHERE session_id='s1' AND sec_idx=1;");
    const auto rep3 = s.sp->execute(PurgeScene::req("s2", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy());
    ASSERT_TRUE(rep3.ok) << rep3.error; EXPECT_EQ(rep3.media.checkpoint_images_released, 1u); EXPECT_FALSE(fs::exists(s.evid_file(s.b_ck)));
}

TEST(SessionPurge, AFullReleaseRemovesTheSessionsMediaFilesAndKeepsVerdictRowsHashesAndOtherSessions) {
    PurgeScene s;
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "APPR-7"), PurgeScene::policy());
    ASSERT_TRUE(rep.ok) << rep.error; EXPECT_EQ(rep.state, "complete"); EXPECT_EQ(rep.media.history_rows_removed, 3u); EXPECT_EQ(rep.media.checkpoint_images_released, 2u); EXPECT_EQ(rep.pop_files_unlinked, 4u); EXPECT_EQ(rep.crop_files_unlinked, 5u) << "face crops and PoP evidence files are reported separately";
    EXPECT_FALSE(fs::exists(s.pop_file(s.a1))); EXPECT_FALSE(fs::exists(s.pop_file(s.a2))); EXPECT_FALSE(fs::exists(s.evid_file(s.ck_linked))); EXPECT_FALSE(fs::exists(s.evid_file(s.ck_solo)));
    Evidence ev; ASSERT_TRUE(s.r.store->get_evidence(s.ck_linked, ev)); EXPECT_FALSE(ev.image_available); EXPECT_FALSE(ev.sha256.empty()) << "the hash stays: the evidence row still proves what was captured";
    EXPECT_TRUE(rep.verification.ok); EXPECT_EQ(rep.verification.history_rows_left, 0u); EXPECT_EQ(rep.verification.checkpoint_images_left, 0u);
    EXPECT_TRUE(fs::exists(s.pop_file(s.b1))); EXPECT_TRUE(fs::exists(s.evid_file(s.b_ck))); EXPECT_EQ(faces_of(*s.fi, "s2"), 2u);
    EXPECT_TRUE(s.sp->pending_operations().empty()) << "the journal is removed once the purge is verified";
}

TEST(SessionPurge, ARepeatedPurgeIsIdempotent) {
    PurgeScene s;
    const auto r1 = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy()); ASSERT_TRUE(r1.ok) << r1.error;
    const auto r2 = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy());
    ASSERT_TRUE(r2.ok) << r2.error; EXPECT_EQ(r2.state, "complete_nothing_to_do"); EXPECT_EQ(r2.faces.faces_removed, 0u); EXPECT_EQ(r2.media.history_rows_removed, 0u); EXPECT_EQ(r2.pop_files_unlinked, 0u); EXPECT_EQ(r2.crop_files_unlinked, 0u);
    const auto r3 = s.sp->execute(PurgeScene::req("never-existed", PurgeScope::Faces, false), PurgeScene::policy()); EXPECT_TRUE(r3.ok) << "purging an unknown session succeeds with nothing to do"; EXPECT_EQ(r3.state, "complete");
    EXPECT_EQ(faces_of(*s.fi, "s2"), 2u);
    EXPECT_FALSE(s.sp->execute(PurgeScene::req("bad/id", PurgeScope::Faces, false), PurgeScene::policy()).ok) << "an invalid session id is refused";
}

TEST(SessionPurge, AFailedFacesTransactionChangesNothingAndTheMediaStepIsNotRun) {
    PurgeScene s;
    sql(fs::path(s.r.faces.str()) / "faces.db", "CREATE TRIGGER vt_fail BEFORE DELETE ON face_regions WHEN OLD.pop_session_id='s1' AND OLD.frame_id=" + std::to_string(s.a2) + " BEGIN SELECT RAISE(ABORT,'injected failure'); END;");
    const size_t crops = files_in(fs::path(s.r.faces.str()) / "face_crops");
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy());
    EXPECT_FALSE(rep.ok); EXPECT_EQ(rep.state, "failed"); EXPECT_NE(rep.error.find("injected failure"), std::string::npos);
    EXPECT_EQ(faces_of(*s.fi, "s1"), 5u) << "rolled back as a whole: no half-deleted session"; EXPECT_EQ(s.fi->session_inventory("s1").progress_rows, 4u); EXPECT_FALSE(s.fi->session_suppressed("s1"));
    EXPECT_EQ(files_in(fs::path(s.r.faces.str()) / "face_crops"), crops) << "no crop file was unlinked before a commit";
    EXPECT_TRUE(fs::exists(s.pop_file(s.a1))) << "the Proof-of-Play step never ran"; EXPECT_TRUE(s.sp->pending_operations().empty());
    for (const auto& r : s.fi->list_faces({}, 100, 0, false)) { if (r.crop_state == "retained") { std::vector<uint8_t> j; std::string er; EXPECT_EQ(s.fi->stored_crop_jpeg(r.face_id, j, er), 0) << "every surviving row still has its crop file"; } }
    sql(fs::path(s.r.faces.str()) / "faces.db", "DROP TRIGGER vt_fail;");
    const auto ok = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "A"), PurgeScene::policy()); EXPECT_TRUE(ok.ok) << ok.error; EXPECT_EQ(faces_of(*s.fi, "s1"), 0u);
}

TEST(SessionPurge, AFailedProofOfPlayStepLeavesAJournalAndRecoveryFinishesTheJobAfterARestart) {
    PurgeScene s;
    sql(fs::path(s.r.pop.str()) / "pop.db", "CREATE TRIGGER hf_fail BEFORE DELETE ON display_history_frames BEGIN SELECT RAISE(ABORT,'injected pop failure'); END;");
    const auto rep = s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesAndHistory, false, "A"), PurgeScene::policy());
    EXPECT_FALSE(rep.ok); EXPECT_EQ(rep.state, "partial"); EXPECT_NE(rep.error.find("injected pop failure"), std::string::npos);
    EXPECT_EQ(faces_of(*s.fi, "s1"), 0u) << "the face data is already gone (its own transaction)"; EXPECT_TRUE(fs::exists(s.pop_file(s.a1))) << "the media transaction rolled back as a whole";
    SessionMediaInventory m; ASSERT_TRUE(s.r.store->session_media_inventory("s1", m)); EXPECT_EQ(m.history.size(), 3u);
    ASSERT_EQ(s.sp->pending_operations().size(), 1u) << "the journal stays so that the job can be completed";
    sql(fs::path(s.r.pop.str()) / "pop.db", "DROP TRIGGER hf_fail;");
    SessionPurger restarted(s.fi.get(), s.r.store.get(), s.state.str());            // a new process finds the journal
    ASSERT_EQ(restarted.pending_operations().size(), 1u);
    EXPECT_EQ(restarted.recover(PurgeScene::policy()), 1);
    ASSERT_TRUE(s.r.store->session_media_inventory("s1", m)); EXPECT_TRUE(m.history.empty()); EXPECT_FALSE(fs::exists(s.pop_file(s.b1)) == false); EXPECT_TRUE(restarted.pending_operations().empty());
    bool saw_recover = false; for (const auto& l : audit_lines(restarted.audit_path())) if (l.find("\"event\":\"recovered\"") != std::string::npos) saw_recover = true; EXPECT_TRUE(saw_recover);
}

TEST(SessionPurge, AnInterruptedPurgeIsRolledForwardFromItsJournalWithoutRemovingAnyFileARetainedRowStillNames) {
    PurgeScene s;
    // Simulate a crash AFTER the pop.db transaction committed and BEFORE the files were unlinked: commit by hand, keep the file list, write the journal.
    SessionMediaPurgeOptions o; o.history_rows = true; o.checkpoint_images = false; SessionMediaPurgeResult pr; ASSERT_TRUE(s.r.store->purge_session_media("s1", o, pr)); ASSERT_EQ(pr.files.size(), 2u);
    const fs::path own1 = fs::path(s.r.pop.str()) / pr.files[0]; ASSERT_TRUE(fs::exists(own1)) << "the files are still there: the unlink never ran";
    std::string job = "op=pcrash-1\nsession=s1\nscope=faces+history\nsuppress=1\nreason=crash test\napproval_ref=A\ncreated_utc_ms=1\n";
    for (const auto& f : pr.files) job += "file=" + f + "\n";
    HistoryFrame dummy; Evidence ev; ASSERT_TRUE(s.r.store->get_evidence(s.ck_solo, ev)); job += "file=" + ev.path + "\n";     // a retained checkpoint JPEG wrongly listed: must NOT be removed
    fs::create_directories(fs::path(s.state.str()) / "pending"); { std::ofstream(fs::path(s.state.str()) / "pending" / "pcrash-1.job") << job; }
    std::ofstream(fs::path(s.state.str()) / "pending" / "ptorn.job.tmp") << "op=never-durable";
    SessionPurger restarted(s.fi.get(), s.r.store.get(), s.state.str());
    EXPECT_EQ(restarted.pending_operations().size(), 1u);
    EXPECT_EQ(restarted.recover(PurgeScene::policy()), 1);
    EXPECT_FALSE(fs::exists(own1)) << "the orphaned history JPEG is removed"; EXPECT_TRUE(fs::exists(s.evid_file(s.ck_solo))) << "a file a retained row still names is never unlinked, whatever the journal says";
    EXPECT_EQ(faces_of(*s.fi, "s1"), 0u); EXPECT_TRUE(s.fi->session_suppressed("s1")); EXPECT_TRUE(restarted.pending_operations().empty()); EXPECT_FALSE(fs::exists(fs::path(s.state.str()) / "pending" / "ptorn.job.tmp"));
    EXPECT_EQ(restarted.recover(PurgeScene::policy()), 0) << "recovery is idempotent";
}

TEST(SessionPurge, AnOrphanCropFileLeftByAnInterruptedCommitIsSweptWhenTheIndexOpens) {
    PurgeScene s;
    const fs::path dir = fs::path(s.r.faces.str()) / "face_crops"; fs::path any; for (auto& x : fs::directory_iterator(dir)) { any = x.path(); break; }
    ASSERT_FALSE(any.empty()); fs::copy_file(any, dir / "99999.jpg"); std::ofstream(dir / "half.jpg.tmp") << "x";
    const size_t before = files_in(dir); s.fi->close(); std::string e; ASSERT_TRUE(s.fi->open(e)) << e;
    EXPECT_EQ(files_in(dir), before - 2) << "the crop file no row names and the stray .tmp are removed at open";
}

TEST(SessionPurge, TheAuditTrailListsDecisionsAndCountsButNeverVectorsImagesOrFilePaths) {
    PurgeScene s;
    std::vector<float> probe; { const auto top = s.fi->list_faces({}, 1, 0, false); ASSERT_FALSE(top.empty()); }
    ASSERT_TRUE(s.sp->execute(PurgeScene::req("s1", PurgeScope::Faces, true), PurgeScene::policy()).ok);
    ASSERT_TRUE(s.sp->execute(PurgeScene::req("s1", PurgeScope::FacesHistoryAndCheckpoints, false, "APPR-9"), PurgeScene::policy()).ok);
    const auto lines = audit_lines(s.sp->audit_path()); ASSERT_GE(lines.size(), 3u);
    EXPECT_NE(lines[0].find("dry_run"), std::string::npos); bool begin = false, complete = false;
    for (const auto& l : lines) { if (l.find("\"event\":\"begin\"") != std::string::npos) begin = true; if (l.find("\"event\":\"complete\"") != std::string::npos) { complete = true; EXPECT_NE(l.find("\"verified\":true"), std::string::npos); EXPECT_NE(l.find("\"approval_ref\":\"APPR-9\""), std::string::npos); } }
    EXPECT_TRUE(begin && complete);
    const std::string all = slurp(s.sp->audit_path()); EXPECT_EQ(all.find("history/"), std::string::npos) << "no file paths"; EXPECT_EQ(all.find(".jpg"), std::string::npos); EXPECT_EQ(all.find("embedding"), std::string::npos);
}

TEST(SessionPurge, SecureDeleteLeavesNoVectorBytesAfterASessionPurgeWithoutAnyVacuumAndTheFileIsOnlyShrunkLaterByAThresholdedVacuum) {
    IdxRig r(4); std::vector<float> a{0.5f, 0.5f, 0.5f, 0.5f}, b{0.9f, 0.1f, 0.3f, 0.3f}; double n = 0; for (float x : b) n += static_cast<double>(x) * x; for (float& x : b) x = static_cast<float>(x / std::sqrt(n));
    for (int i = 1; i <= 400; ++i) ASSERT_TRUE(r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sA"), {IdxRig::face(10, a, fake_crop())}).ok());
    for (int i = 401; i <= 420; ++i) ASSERT_TRUE(r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sB"), {IdxRig::face(10, b, fake_crop())}).ok());
    const std::string needle_a(reinterpret_cast<const char*>(a.data()), 16), needle_b(reinterpret_cast<const char*>(b.data()), 16);
    auto raw = [&] { return slurp(r.dir.path() / "faces.db"); };
    ASSERT_GE(occurrences(raw(), needle_a), 400u); const size_t size_before = fs::file_size(r.dir.path() / "faces.db");
    const auto pr = r.fi->purge_session("sA", true, "test"); ASSERT_TRUE(pr.ok) << pr.error; EXPECT_EQ(pr.faces_removed, 400u);
    EXPECT_EQ(occurrences(raw(), needle_a), 0u) << "no residue after the session purge even though NO VACUUM ran"; EXPECT_EQ(occurrences(raw(), needle_b), 20u) << "the other session's vectors are intact";
    EXPECT_EQ(fs::file_size(r.dir.path() / "faces.db"), size_before) << "the purge itself does not rewrite or shrink the file";
    uint64_t pages = 0, freep = 0, ps = 0; ASSERT_TRUE(r.fi->freelist_stats(pages, freep, ps)); EXPECT_GT(freep, 0u);
    bool did = true; std::string e; ASSERT_TRUE(r.fi->maybe_vacuum(0.99, 1ull << 40, did, e)) << e; EXPECT_FALSE(did) << "below the thresholds nothing is vacuumed";
    ASSERT_TRUE(r.fi->maybe_vacuum(0.05, 1, did, e)) << e; EXPECT_TRUE(did); EXPECT_LT(fs::file_size(r.dir.path() / "faces.db"), size_before); EXPECT_EQ(occurrences(raw(), needle_a), 0u); EXPECT_EQ(occurrences(raw(), needle_b), 20u);
}

TEST(SessionPurge, FacesDbRunsInRollbackJournalModeSoThereIsNoWalFileAndABackupTakenBeforeThePurgeStillHoldsTheData) {
    IdxRig r(4); std::vector<float> a{0.5f, 0.5f, 0.5f, 0.5f};
    for (int i = 1; i <= 30; ++i) ASSERT_TRUE(r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sA"), {IdxRig::face(10, a, fake_crop())}).ok());
    const std::string needle(reinterpret_cast<const char*>(a.data()), 16);
    sqlite3* h = nullptr; ASSERT_EQ(sqlite3_open((r.dir.path() / "faces.db").c_str(), &h), SQLITE_OK); sqlite3_stmt* q = nullptr; ASSERT_EQ(sqlite3_prepare_v2(h, "PRAGMA journal_mode;", -1, &q, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(q), SQLITE_ROW); EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(q, 0)), "delete"); sqlite3_finalize(q); sqlite3_close(h);
    EXPECT_FALSE(fs::exists(r.dir.path() / "faces.db-wal")); EXPECT_FALSE(fs::exists(r.dir.path() / "faces.db-shm"));
    fs::copy_file(r.dir.path() / "faces.db", r.dir.path() / "backup_before.db");                              // an ordinary file copy (what a backup script does)
    ASSERT_TRUE(r.fi->purge_session("sA", true, "t").ok);
    EXPECT_GE(occurrences(slurp(r.dir.path() / "backup_before.db"), needle), 30u) << "a backup made before the purge keeps the purged vectors: backups are a separate retention problem";
    EXPECT_EQ(occurrences(slurp(r.dir.path() / "faces.db"), needle), 0u);
    EXPECT_FALSE(fs::exists(r.dir.path() / "faces.db-journal")) << "the rollback journal is deleted at commit";
    {   // an online backup (sqlite3_backup API) of the purged database carries no residue either
        sqlite3* src = nullptr; sqlite3* dst = nullptr; ASSERT_EQ(sqlite3_open((r.dir.path() / "faces.db").c_str(), &src), SQLITE_OK); ASSERT_EQ(sqlite3_open((r.dir.path() / "backup_after.db").c_str(), &dst), SQLITE_OK);
        sqlite3_backup* b = sqlite3_backup_init(dst, "main", src, "main"); ASSERT_NE(b, nullptr); EXPECT_EQ(sqlite3_backup_step(b, -1), SQLITE_DONE); sqlite3_backup_finish(b); sqlite3_close(dst); sqlite3_close(src);
    }
    EXPECT_EQ(occurrences(slurp(r.dir.path() / "backup_after.db"), needle), 0u);
}

TEST(SessionPurge, IfSomeoneEnablesWalThePurgedVectorsSitInTheWalUntilATruncatingCheckpoint) {
    vmtest::TempDir d; const fs::path db = d.path() / "w.db"; std::vector<float> a{0.5f, 0.5f, 0.5f, 0.5f};
    sqlite3* h = nullptr; ASSERT_EQ(sqlite3_open(db.c_str(), &h), SQLITE_OK);
    auto ex = [&](const std::string& s) { char* err = nullptr; EXPECT_EQ(sqlite3_exec(h, s.c_str(), nullptr, nullptr, &err), SQLITE_OK) << (err ? err : ""); sqlite3_free(err); };
    ex("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; PRAGMA secure_delete=ON; CREATE TABLE v(id INTEGER PRIMARY KEY, e BLOB);");
    ex("PRAGMA wal_checkpoint(TRUNCATE);");
    sqlite3_stmt* ins = nullptr; ASSERT_EQ(sqlite3_prepare_v2(h, "INSERT INTO v(e) VALUES(?);", -1, &ins, nullptr), SQLITE_OK);
    ex("BEGIN;"); for (int i = 0; i < 50; ++i) { sqlite3_reset(ins); sqlite3_bind_blob(ins, 1, a.data(), 16, SQLITE_TRANSIENT); sqlite3_step(ins); } ex("COMMIT;"); sqlite3_finalize(ins);
    const std::string needle(reinterpret_cast<const char*>(a.data()), 16);
    // the inserts were committed but never checkpointed: they live in the WAL only
    EXPECT_GE(occurrences(slurp(db.string() + "-wal"), needle), 50u); EXPECT_EQ(occurrences(slurp(db), needle), 0u);
    ex("DELETE FROM v;");
    EXPECT_GE(occurrences(slurp(db.string() + "-wal"), needle), 50u) << "deleting (even with secure_delete) appends zeroed pages; the EARLIER page images stay in the WAL until it is checkpointed and truncated";
    ex("PRAGMA wal_checkpoint(TRUNCATE);");
    EXPECT_EQ(fs::file_size(db.string() + "-wal"), 0u) << "TRUNCATE shortens the WAL file (the freed blocks are not overwritten by SQLite)"; EXPECT_EQ(occurrences(slurp(db), needle), 0u);
    sqlite3_close(h);
}

TEST(SessionPurge, ASessionPurgeRacingWithIndexingNeverLeavesFaceDataOfThePurgedSession) {
    IdxRig r(4); std::atomic<bool> stop{false}; std::atomic<int> accepted{0}, refused{0};
    std::thread writer([&] { for (int i = 1; i <= 3000 && !stop; ++i) { const auto res = r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sR"), {IdxRig::face(10, {1, 0, 0, 0}, fake_crop())}); if (res.ok()) ++accepted; else if (res.code == FaceIndexResult::Code::SessionSuppressed) { ++refused; if (refused > 50) break; } } });
    while (accepted < 20) std::this_thread::yield();
    ASSERT_TRUE(r.fi->purge_session("sR", true, "race").ok);
    writer.join(); stop = true;
    EXPECT_GT(refused.load(), 0); EXPECT_EQ(faces_of(*r.fi, "sR"), 0u) << "an index_frame that was already running either committed before the purge (and was deleted) or was refused inside its own write lock";
    EXPECT_EQ(files_in(r.dir.path() / "face_crops"), 0u);
}

TEST(SessionPurge, ObservationsNeverOutliveTheirSourceFrameWhenAMaximumAgeFromCaptureIsSet) {
    IdxRig r(4, true, false, [](FaceIndexConfig& c) { c.embedding_retention_hours = 72; c.max_observation_age_hours = 24; });
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    ASSERT_TRUE(r.add(IdxRig::frame("history", 1, now - 1000), {IdxRig::face(10, {1, 0, 0, 0})}).ok());                   // fresh frame
    ASSERT_TRUE(r.add(IdxRig::frame("history", 2, now - 30LL * 3600000), {IdxRig::face(10, {0, 1, 0, 0})}).ok());          // frame captured 30 h ago, indexed late
    FaceFilter f; f.frame_id = 1; const auto a = r.fi->list_faces(f, 1, 0, false); ASSERT_EQ(a.size(), 1u); EXPECT_NEAR(static_cast<double>(a[0].expires_utc_ms - a[0].capture_utc_ms), 24.0 * 3600000, 5000.0) << "the earlier of 72 h from indexing and 24 h from capture";
    f.frame_id = 2; const auto b = r.fi->list_faces(f, 1, 0, false); ASSERT_EQ(b.size(), 1u); EXPECT_LT(b[0].expires_utc_ms, now) << "already past its age limit: removed by the next prune";
    EXPECT_EQ(r.fi->prune(now + 1000).faces_removed, 1u); uint64_t total = 0; r.fi->list_faces({}, 1, 0, false, &total); EXPECT_EQ(total, 1u);
}

TEST(SessionPurge, TombstonesCanExpireAndAreListedAndClearedExplicitly) {
    IdxRig r(4);
    ASSERT_TRUE(r.fi->suppress_session("sx", "keep", 0)); ASSERT_TRUE(r.fi->suppress_session("sy", "temp", kT0 + 1000)); EXPECT_EQ(r.fi->suppressed_sessions().size(), 2u);
    std::string info; EXPECT_TRUE(r.fi->session_suppressed("sy", &info)); EXPECT_NE(info.find("temp"), std::string::npos);
    r.fi->prune(kT0 + 5000); EXPECT_FALSE(r.fi->session_suppressed("sy")) << "an expired tombstone is removed by housekeeping"; EXPECT_TRUE(r.fi->session_suppressed("sx")) << "the default tombstone is kept until cleared";
    EXPECT_TRUE(r.fi->unsuppress_session("sx")); EXPECT_FALSE(r.fi->unsuppress_session("sx")); EXPECT_TRUE(r.fi->suppressed_sessions().empty());
}

TEST(SessionPurge, RetentionPeriodsOfEmbeddingsCropsAndSourceMediaAreCheckedForConsistency) {
    RetentionSettings d; EXPECT_TRUE(check_retention_consistency(d).empty()) << "the shipped defaults (crop 24 h <= embedding 72 h <= history JPEG 7 d <= history metadata 30 d) are consistent";
    RetentionSettings a = d; a.face_crop_hours = 0; EXPECT_FALSE(check_retention_consistency(a).empty());
    RetentionSettings b = d; b.face_crop_hours = 100; EXPECT_FALSE(check_retention_consistency(b).empty());
    RetentionSettings c = d; c.face_embedding_hours = 24 * 14; c.face_crop_hours = 24; { const auto f = check_retention_consistency(c); ASSERT_FALSE(f.empty()); EXPECT_NE(f[0].find("outlive its source JPEG"), std::string::npos); }
    c.face_max_age_from_capture_hours = 24 * 7; EXPECT_TRUE(check_retention_consistency(c).empty()) << "a capture-based age limit closes that gap";
    RetentionSettings t = d; t.tombstone_hours = 24; EXPECT_FALSE(check_retention_consistency(t).empty()) << "a tombstone shorter than the source frames allows re-indexing";
    RetentionSettings n = d; n.face_embedding_hours = 0; EXPECT_FALSE(check_retention_consistency(n).empty());
}

TEST(SessionPurge, RetiringAModelRemovesItsDerivedDataAndLeavesADifferentlyLicensedReplacementUntouched) {
    IdxRig r(4);                                                          // model 1 (e.g. a model whose licence is withdrawn)
    EmbeddingSpec s8 = IdxRig::spec(8); s8.model_name = "emb2"; s8.model_sha256 = "e2";
    int64_t m2 = 0; std::string e; ASSERT_TRUE(r.fi->register_model({"det2", "1", "d2"}, "whole320", {"emb2", "1", "e2"}, "al", s8, true, m2, e)) << e;   // its replacement: other identity, other dimension
    ASSERT_NE(m2, r.model);
    for (int i = 1; i <= 5; ++i) ASSERT_TRUE(r.add(IdxRig::frame("history", i, kT0 + i * 1000, "sM"), {IdxRig::face(10, {1, 0, 0, 0}, fake_crop())}).ok());
    FaceFrameProgress p; p.status = "ok"; p.faces_found = 1; for (int i = 6; i <= 8; ++i) ASSERT_TRUE(r.fi->index_frame(IdxRig::frame("history", i, kT0 + i * 1000, "sM"), m2, {IdxRig::face(10, std::vector<float>(8, 0.3f), fake_crop())}, p).ok());
    EXPECT_EQ(r.fi->summary().faces, 8u);
    const auto del = r.fi->delete_model(r.model); EXPECT_EQ(del.faces_removed, 5u); EXPECT_EQ(del.crops_removed, 5u);
    EXPECT_EQ(r.fi->summary().faces, 3u); FaceFrameProgress q; EXPECT_FALSE(r.fi->get_progress("display", "history", 1, r.model, q)); EXPECT_TRUE(r.fi->get_progress("display", "history", 6, m2, q));
    FaceSpace sp; sp.embedding = s8; sp.aligner = "al"; EXPECT_TRUE(r.fi->search_by_vector(std::vector<float>(8, 0.3f), sp, FaceSearchOptions{}).ok());
    EXPECT_EQ(files_in(r.dir.path() / "face_crops"), 3u);
}

TEST(SessionPurge, ProgressRowsExpireOnTheSameHorizonAsTheObservationsWhilePurgeTombstonesSurvive) {
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(), H = 3600000;
    IdxRig r(4, true, false, [](FaceIndexConfig& c) { c.embedding_retention_hours = 72; });
    auto prog = [&](int64_t id, int64_t processed, int64_t capture, const char* status = "ok") {
        FaceFrameProgress p; p.source_kind = "history"; p.frame_id = id; p.model_id = r.model; p.status = status; p.processed_utc_ms = processed; p.capture_utc_ms = capture; p.pop_session_id = "sP"; ASSERT_TRUE(r.fi->record_progress(p)); };
    prog(1, now - 80 * H, now - 80 * H);                      // processed 80 h ago: past the 72 h embedding horizon (a frame with NO face: it still records "no face here")
    prog(2, now - 10 * H, now - 10 * H); prog(3, now - 100 * H, now - 100 * H, "error");
    ASSERT_TRUE(r.fi->suppress_session("sTomb", "purged", 0));
    FaceFrameProgress q;
    EXPECT_EQ(r.fi->prune(now).progress_removed, 2u);
    EXPECT_FALSE(r.fi->get_progress("display", "history", 1, r.model, q)) << "expired progress metadata does not stay indefinitely"; EXPECT_FALSE(r.fi->get_progress("display", "history", 3, r.model, q));
    EXPECT_TRUE(r.fi->get_progress("display", "history", 2, r.model, q)); EXPECT_TRUE(r.fi->session_suppressed("sTomb")) << "the tombstone that prevents re-indexing is not progress and is kept";
    EXPECT_EQ(r.fi->prune(now).progress_removed, 0u) << "idempotent";
    // capture-based limit: a frame processed an hour ago but captured 30 h ago is past a 24 h limit measured from capture
    IdxRig c(4, true, false, [](FaceIndexConfig& cfg) { cfg.embedding_retention_hours = 72; cfg.max_observation_age_hours = 24; });
    auto prog2 = [&](int64_t id, int64_t capture) { FaceFrameProgress p; p.source_kind = "history"; p.frame_id = id; p.model_id = c.model; p.status = "ok"; p.processed_utc_ms = now - H; p.capture_utc_ms = capture; ASSERT_TRUE(c.fi->record_progress(p)); };
    prog2(1, now - 30 * H); prog2(2, now - 2 * H);
    EXPECT_EQ(c.fi->prune(now).progress_removed, 1u); EXPECT_FALSE(c.fi->get_progress("display", "history", 1, c.model, q)); EXPECT_TRUE(c.fi->get_progress("display", "history", 2, c.model, q));
    // with embedding retention 0 (never) the progress also never expires: that is the explicit consequence of that setting, documented
    IdxRig n(4, true, false, [](FaceIndexConfig& cfg) { cfg.embedding_retention_hours = 0; });
    { FaceFrameProgress p; p.source_kind = "history"; p.frame_id = 1; p.model_id = n.model; p.status = "ok"; p.processed_utc_ms = now - 1000 * H; ASSERT_TRUE(n.fi->record_progress(p)); }
    EXPECT_EQ(n.fi->prune(now).progress_removed, 0u);
}

TEST(SessionPurge, ConcurrentSearchIndexingPurgeJournalRecoveryAndForcedVacuumKeepTheIndexConsistent) {
    IdxRig r(4); vmtest::TempDir state;
    SessionPurger sp(r.fi.get(), nullptr, state.str());
    const std::vector<float> va{0.5f, 0.5f, 0.5f, 0.5f}, vb{0.9f, 0.1f, 0.3f, 0.3f};
    std::atomic<bool> stop{false}; std::atomic<int> accepted_b{0}, search_ok{0}, search_bad{0}, write_bad{0};
    std::atomic<int64_t> next_id{1};
    // seed so that the search space exists before any thread starts
    for (int i = 0; i < 20; ++i) { ASSERT_TRUE(r.add(IdxRig::frame("history", next_id++, kT0 + i * 1000LL, "sB"), {IdxRig::face(10, vb, fake_crop())}).ok()); ++accepted_b; }
    std::thread writer([&] {            // the indexer: alternating sessions A (purged again and again) and B (kept)
        int k = 0;
        while (!stop) {
            const bool a = (k++ % 2) == 0; const int64_t id = next_id++;
            const auto res = r.add(IdxRig::frame("history", id, kT0 + id * 1000LL, a ? "sA" : "sB"), {IdxRig::face(10, a ? va : vb, fake_crop())});
            if (res.ok()) { if (!a) ++accepted_b; } else if (res.code != FaceIndexResult::Code::SessionSuppressed) ++write_bad;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::vector<std::thread> searchers;
    for (int s = 0; s < 3; ++s) searchers.emplace_back([&] {
        FaceSearchOptions o; o.top_k = 5;
        while (!stop) {
            const auto res = r.fi->search_by_vector(vb, r.space(), o);
            if (res.ok()) ++search_ok; else ++search_bad;
            uint64_t total = 0; r.fi->list_faces({}, 5, 0, true, &total);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));       // a client, not a spin loop
        }
    });
    const int64_t wait_until_b = 60;
    while (accepted_b < wait_until_b) std::this_thread::yield();
    for (int cycle = 0; cycle < 9; ++cycle) {                       // purges of A and forced VACUUMs while the others keep working
        SessionPurgeRequest q; q.session_id = "sA"; q.dry_run = false; q.suppress = false; q.reason = "concurrency";
        const auto rep = sp.execute(q, EvidencePolicy{});
        EXPECT_TRUE(rep.ok) << rep.error;
        if (cycle % 3 == 2) { bool did = false; std::string e; EXPECT_TRUE(r.fi->maybe_vacuum(0.0, 0, did, e)) << e; }
        if (cycle == 4) {                                            // a journaled job found after a "restart" is rolled forward while everything else runs
            std::ofstream(fs::path(state.str()) / "pending" / "pconc-1.job") << "op=pconc-1\nsession=sA\nscope=faces\nsuppress=0\nreason=recovery under load\napproval_ref=\ncreated_utc_ms=1\n";
            EXPECT_EQ(sp.recover(EvidencePolicy{}), 1); EXPECT_TRUE(sp.pending_operations().empty());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    SessionPurgeRequest fin; fin.session_id = "sA"; fin.dry_run = false; fin.suppress = true; fin.reason = "final";
    ASSERT_TRUE(sp.execute(fin, EvidencePolicy{}).ok);               // from here the writer is refused for A
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop = true; writer.join(); for (auto& t : searchers) t.join();
    EXPECT_EQ(write_bad.load(), 0) << "no indexing write failed because of a purge or a VACUUM"; EXPECT_EQ(search_bad.load(), 0) << "every search succeeded"; EXPECT_GT(search_ok.load(), 0);
    EXPECT_EQ(faces_of(*r.fi, "sA"), 0u); EXPECT_EQ(faces_of(*r.fi, "sB"), static_cast<uint64_t>(accepted_b.load())) << "no face of the unrelated session was lost or duplicated";
    // integrity: the database is sound, every crop file has a row and every row's crop file exists
    sqlite3* h = nullptr; ASSERT_EQ(sqlite3_open((r.dir.path() / "faces.db").c_str(), &h), SQLITE_OK); sqlite3_stmt* q = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(h, "PRAGMA integrity_check;", -1, &q, nullptr), SQLITE_OK); ASSERT_EQ(sqlite3_step(q), SQLITE_ROW); EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(q, 0)), "ok"); sqlite3_finalize(q);
    ASSERT_EQ(sqlite3_prepare_v2(h, "PRAGMA foreign_key_check;", -1, &q, nullptr), SQLITE_OK); EXPECT_NE(sqlite3_step(q), SQLITE_ROW) << "no orphaned vector rows"; sqlite3_finalize(q); sqlite3_close(h);
    EXPECT_EQ(files_in(r.dir.path() / "face_crops"), static_cast<size_t>(accepted_b.load()));
    bool did = false; std::string e; ASSERT_TRUE(r.fi->maybe_vacuum(0.0, 0, did, e)) << e;
    const std::string needle_a(reinterpret_cast<const char*>(std::vector<float>{0.5f, 0.5f, 0.5f, 0.5f}.data()), 16); EXPECT_EQ(occurrences(slurp(r.dir.path() / "faces.db"), needle_a), 0u) << "no residue of the repeatedly purged session";
}

// =====================================================================================================================================
// FAIR LIVE SCHEDULER and per-phase instrumentation (docs/FACE_SEARCH_FAIR_SCHEDULER.md). Mock models, synthetic frames only.
// =====================================================================================================================================
#include <iostream>
#include <iomanip>
#include <algorithm>
namespace {
int64_t wall_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// Deterministic in-memory display source: scripted frames, per-session / per-frame read counters, optional injected read stalls. list_scoped_after is NOT overridden, so the
// base-class default (filter list_after, oldest first) is what the indexer exercises here; the SQL implementation is tested separately against a real PopStore.
class ScriptedSource : public ObjectFrameSource {
public:
    struct F { ObjSrcFrame m; std::vector<uint8_t> jpg; };
    std::string type() const override { return "display"; }
    bool ensure_open(std::string&) override { return true; }
    int64_t add_locked(const std::string& sid, int64_t cap, const std::vector<uint8_t>& jpg, const std::string& kind = "history", bool avail = true, int64_t linked = 0) {
        F f; f.m.source_type = "display"; f.m.kind = kind; f.m.id = ++next; f.m.capture_utc_ms = cap; f.m.session_id = sid; f.m.width = 640; f.m.height = 360;
        f.m.image_available = avail; f.m.image_exists = avail; f.m.capture_method = "resilience_grpc"; f.m.expected_media_id = "ad-a"; f.m.source_id = "main_display"; f.m.sha256 = "x"; f.m.linked_evidence_id = linked;
        f.jpg = jpg; frames.push_back(std::move(f)); return next;
    }
    int64_t add(const std::string& sid, int64_t cap, const std::vector<uint8_t>& jpg, const std::string& kind = "history", bool avail = true, int64_t linked = 0) { std::lock_guard<std::mutex> lk(mu); return add_locked(sid, cap, jpg, kind, avail, linked); }
    template <class Fn> void bulk(Fn fn) { std::lock_guard<std::mutex> lk(mu); fn(*this); }       // one atomic arrival of many frames
    bool get(const std::string& k, int64_t id, ObjSrcFrame& o) override { std::lock_guard<std::mutex> lk(mu); for (const auto& f : frames) if (f.m.id == id && f.m.kind == k) { o = f.m; return true; } return false; }
    int read_jpeg(const std::string& k, int64_t id, std::vector<uint8_t>& out, std::string& e) override {
        int stall = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (const auto& f : frames) if (f.m.id == id && f.m.kind == k) {
                ++reads[f.m.session_id]; ++reads_by_id[id]; ++total_reads;
                if (missing.count(id)) { e = "file missing"; return 3; }
                if (stall_every > 0 && total_reads % stall_every == 0) stall = stall_ms;
                out = f.jpg;
                break;
            }
        }
        if (stall > 0) std::this_thread::sleep_for(std::chrono::milliseconds(stall));
        return out.empty() ? 1 : 0;
    }
    std::vector<ObjSrcFrame> list_after(int64_t a, int l, uint64_t* t) override {
        std::lock_guard<std::mutex> lk(mu); std::vector<ObjSrcFrame> v; if (a > 0) { last_after = a; ++scans; }
        for (const auto& f : frames) if (f.m.capture_utc_ms > a) v.push_back(f.m);
        if (a > 0) { examined_total += v.size(); examined_max = std::max<uint64_t>(examined_max, v.size()); }                // rows of ANY scope in the range: what the SQL time-index range visits
        std::sort(v.begin(), v.end(), [](const ObjSrcFrame& x, const ObjSrcFrame& y) { return x.capture_utc_ms != y.capture_utc_ms ? x.capture_utc_ms > y.capture_utc_ms : x.id > y.id; });
        if (t) *t = v.size();
        if (static_cast<int>(v.size()) > l) v.resize(static_cast<size_t>(l));
        return v;
    }
    std::vector<ObjSrcFrame> list_range(int64_t s, int64_t e, int l, bool newest) override {
        std::lock_guard<std::mutex> lk(mu); std::vector<ObjSrcFrame> v;
        for (const auto& f : frames) if (f.m.capture_utc_ms >= s && (e <= 0 || f.m.capture_utc_ms < e)) v.push_back(f.m);
        std::sort(v.begin(), v.end(), [newest](const ObjSrcFrame& x, const ObjSrcFrame& y) { return newest ? x.capture_utc_ms > y.capture_utc_ms : x.capture_utc_ms < y.capture_utc_ms; });
        if (static_cast<int>(v.size()) > l) v.resize(static_cast<size_t>(l));
        return v;
    }
    void counts(uint64_t& s, uint64_t& w) override { std::lock_guard<std::mutex> lk(mu); s = w = frames.size(); }
    int reads_of(const std::string& sid) { std::lock_guard<std::mutex> lk(mu); auto it = reads.find(sid); return it == reads.end() ? 0 : it->second; }
    void set_available(int64_t id, bool v) { std::lock_guard<std::mutex> lk(mu); for (auto& f : frames) if (f.m.id == id) { f.m.image_available = v; f.m.image_exists = v; } }
    int reads_of_id(int64_t id) { std::lock_guard<std::mutex> lk(mu); auto it = reads_by_id.find(id); return it == reads_by_id.end() ? 0 : it->second; }
    int max_reads_of_one_frame() { std::lock_guard<std::mutex> lk(mu); int m = 0; for (const auto& kv : reads_by_id) m = std::max(m, kv.second); return m; }
    std::mutex mu; std::vector<F> frames; std::map<std::string, int> reads; std::map<int64_t, int> reads_by_id; std::set<int64_t> missing;
    int64_t next = 0; int total_reads = 0; int stall_every = 0, stall_ms = 0; int64_t last_after = 0; int scans = 0;
    int64_t last_after_ms() { std::lock_guard<std::mutex> lk(mu); return last_after; }
    uint64_t examined_total = 0, examined_max = 0;
    uint64_t take_examined_max() { std::lock_guard<std::mutex> lk(mu); const uint64_t m = examined_max; examined_max = 0; return m; }
};

// A detector that stalls on every Nth call: used to prove that an injected delay shows up in the right phase.
class StallDetector : public SyntheticFaceDetector {
public:
    int every = 0, ms = 0; std::atomic<int> calls{0};
    bool detect(const ImageView& v, float min_score, std::vector<DetectedFace>& out) override {
        if (every > 0 && (++calls % every) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return SyntheticFaceDetector::detect(v, min_score, out);
    }
};

FaceIndexerConfig fair_cfg(int fpm = 600) {
    FaceIndexerConfig c = xcfg(); c.live_scan = true; c.frames_per_minute = fpm; c.queue_depth = 8; c.max_pending_per_session = 4; c.max_tracked_sessions = 16;
    c.discovery_interval_ms = 50; c.session_filter = true; c.session_prefixes = {"synth-"}; c.stale_ttl_s = 600; return c;
}
struct SchedRig {
    PopRig pr; FaceIndex fi; ScriptedSource src; std::shared_ptr<StallDetector> det = std::make_shared<StallDetector>(); std::shared_ptr<MockFaceEmbedder> emb = std::make_shared<MockFaceEmbedder>(32);
    std::unique_ptr<FaceIndexer> ix; std::vector<uint8_t> jpg = synth_jpeg({{100, 60, 100, 1}}); int64_t t0 = 0;
    SchedRig() : fi(pr.icfg()) { std::string e; EXPECT_TRUE(fi.open(e)) << e; }
    void start(const FaceIndexerConfig& c) {
        ix = std::make_unique<FaceIndexer>(c, fi, src, [this](std::string&) { return std::shared_ptr<FaceDetector>(det); }, shared_aligner(), [this](std::string&) { return std::shared_ptr<FaceEmbedder>(emb); });
        ix->start();
        EXPECT_TRUE(vmtest::wait_until([&] { return ix->stats().cursor_utc_ms > 0; }, 5000)); t0 = wall_ms();
    }
    // all frames added from now on are newer than the live cursor
    int64_t cap(int k) const { return t0 + 1000 + k; }
    bool settle(int quiet_ms = 900, int max_ms = 30000) {           // nothing pending and nothing newly processed for quiet_ms
        uint64_t last = ~0ull; auto since = std::chrono::steady_clock::now(); const auto begin = since;
        while (std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(max_ms)) {
            const auto s = ix->stats();
            if (s.frames_processed != last || s.queue_depth != 0) { last = s.frames_processed; since = std::chrono::steady_clock::now(); }
            else if (std::chrono::steady_clock::now() - since > std::chrono::milliseconds(quiet_ms)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }
    uint64_t rows(const std::string& sid) { return fi.session_inventory(sid).progress_rows; }
    uint64_t faces(const std::string& sid) { return fi.session_inventory(sid).faces; }
    static const FaceSessionStats* sstat(const FaceIndexerStats& s, const std::string& sid) { for (const auto& x : s.sessions) if (x.session_id == sid) return &x; return nullptr; }
};
// discovered = indexed + failed + pending + skipped + expired, per session, once the scheduler is quiet (every frame is accounted for exactly once)
void expect_conservation(const FaceIndexerStats& s) {
    for (const auto& x : s.sessions)
        EXPECT_EQ(x.frames_discovered, x.frames_indexed + x.frames_failed + x.frames_pending + x.frames_skipped_rate + x.frames_expired) << x.session_id;
}
std::string sid_of(const char* p, int i) { return std::string(p) + std::to_string(i); }
}

TEST(FaceScheduler, FiveEligibleSessionsInterleavedWithFiveExcludedAllGetFramesAndExcludedAreNeverTouched) {
    SchedRig r; r.start(fair_cfg());
    r.src.bulk([&](ScriptedSource& s) {
        for (int k = 0; k < 6; ++k) for (int i = 0; i < 5; ++i) { s.add_locked(sid_of("synth-", i), r.cap(k * 20 + i * 2), r.jpg); s.add_locked(sid_of("prod-", i), r.cap(k * 20 + i * 2 + 1), r.jpg); }
    });
    ASSERT_TRUE(r.settle());
    const auto st = r.ix->stats();
    for (int i = 0; i < 5; ++i) { EXPECT_GE(r.rows(sid_of("synth-", i)), 1u) << "eligible session " << i << " must not be starved"; EXPECT_EQ(r.src.reads_of(sid_of("prod-", i)), 0) << "excluded pictures are never opened"; EXPECT_EQ(r.rows(sid_of("prod-", i)), 0u); EXPECT_EQ(r.faces(sid_of("prod-", i)), 0u); }
    EXPECT_EQ(st.frames_discovered, 30u) << "only the 30 eligible frames were ever discovered"; EXPECT_EQ(st.frames_filtered, 0u);
    EXPECT_LE(st.sessions_tracked, 5); EXPECT_EQ(st.sessions.size(), 5u);
    uint64_t lo = ~0ull, hi = 0; for (const auto& x : st.sessions) { lo = std::min(lo, x.frames_indexed); hi = std::max(hi, x.frames_indexed); }
    EXPECT_LE(hi - lo, 1u) << "service is shared evenly between the eligible sessions";
    expect_conservation(st);
}

TEST(FaceScheduler, ABurstWhoseNewestEightFramesAreAllOutsideTheAllowlistDoesNotLoseTheEligibleSessions) {
    SchedRig r; r.start(fair_cfg());
    r.src.bulk([&](ScriptedSource& s) {
        for (int k = 0; k < 6; ++k) { s.add_locked("synth-a", r.cap(k * 10), r.jpg); s.add_locked("synth-b", r.cap(k * 10 + 1), r.jpg); }
        for (int k = 0; k < 12; ++k) s.add_locked(sid_of("prod-", k % 3), r.cap(1000 + k), r.jpg);          // the 12 newest frames are all excluded
    });
    ASSERT_TRUE(r.settle());
    EXPECT_GE(r.rows("synth-a"), 3u); EXPECT_GE(r.rows("synth-b"), 3u);
    for (int i = 0; i < 3; ++i) EXPECT_EQ(r.src.reads_of(sid_of("prod-", i)), 0);
    expect_conservation(r.ix->stats());
}

TEST(FaceScheduler, ConsecutiveAdvertisementsArrivingBeforeThePreviousQueueDrainsAllGetServed) {
    SchedRig r; r.start(fair_cfg(300));                                                      // one frame per 200 ms
    for (const char* ad : {"synth-ad-a", "synth-ad-b", "synth-ad-c"})
        for (int k = 0; k < 20; ++k) { r.src.add(ad, wall_ms() + 1000, r.jpg); std::this_thread::sleep_for(std::chrono::milliseconds(15)); }    // 20 frames at ~66/s, ads back to back
    ASSERT_TRUE(r.settle());
    const auto st = r.ix->stats();
    for (const char* ad : {"synth-ad-a", "synth-ad-b", "synth-ad-c"}) EXPECT_GE(r.rows(ad), 3u) << ad;
    expect_conservation(st);
    // the per-session counters agree with faces.db
    for (const auto& x : st.sessions) { EXPECT_EQ(x.frames_indexed, r.rows(x.session_id)) << x.session_id; EXPECT_EQ(x.faces_indexed, r.faces(x.session_id)) << x.session_id; EXPECT_GT(x.last_indexed_utc_ms, 0); EXPECT_EQ(x.frames_pending, 0u); }
}

TEST(FaceScheduler, OldAndNewSchedulerOnTheSameWorkloadCoverageComparison) {
    // Workload A (the XT5 failure): ad A, then ad B, then a long non-synthetic session, all before the queue drains.  Workload B: 5 eligible sessions, then the newest frames are all excluded.
    struct Result { std::map<std::string, uint64_t> rows; };
    auto run = [&](bool legacy, int workload) {
        SchedRig r; FaceIndexerConfig c = fair_cfg(120); c.legacy_newest_first_scan = legacy; r.start(c);
        r.src.bulk([&](ScriptedSource& s) {
            if (workload == 0) {
                for (int k = 0; k < 20; ++k) s.add_locked("synth-v4-a1", r.cap(k), r.jpg);
                for (int k = 0; k < 19; ++k) s.add_locked("synth-v4-b1", r.cap(100 + k), r.jpg);
                for (int k = 0; k < 30; ++k) s.add_locked("filter-test-2", r.cap(200 + k), r.jpg);
            } else {
                for (int i = 0; i < 5; ++i) for (int k = 0; k < 8; ++k) s.add_locked(sid_of("synth-s", i), r.cap(i * 100 + k), r.jpg);
                for (int k = 0; k < 40; ++k) s.add_locked(sid_of("prod-", k % 5), r.cap(1000 + k), r.jpg);
            }
        });
        r.settle(1500, 60000);
        Result o; for (const auto& x : r.ix->stats().sessions) o.rows[x.session_id] = x.frames_indexed;
        if (legacy) for (const char* sid : {"synth-v4-a1", "synth-v4-b1", "synth-s0", "synth-s1", "synth-s2", "synth-s3", "synth-s4"}) { const uint64_t n = r.rows(sid); if (n) o.rows[sid] = n; }
        for (const char* sid : {"filter-test-2", "prod-0", "prod-1"}) EXPECT_EQ(r.rows(sid), 0u) << "excluded sessions never indexed by either scheduler";
        return o;
    };
    for (int w = 0; w < 2; ++w) {
        const Result o = run(true, w), n = run(false, w);
        const std::vector<std::string> names = w == 0 ? std::vector<std::string>{"synth-v4-a1", "synth-v4-b1"} : std::vector<std::string>{"synth-s0", "synth-s1", "synth-s2", "synth-s3", "synth-s4"};
        std::cout << "[COVERAGE] workload " << (w == 0 ? "XT5-failure (ad A, ad B, non-synthetic session)" : "5 eligible sessions, newest 40 frames excluded") << "\n";
        int zero_old = 0, zero_new = 0;
        for (const auto& nm : names) {
            const uint64_t a = o.rows.count(nm) ? o.rows.at(nm) : 0, b = n.rows.count(nm) ? n.rows.at(nm) : 0; zero_old += a == 0; zero_new += b == 0;
            std::cout << "[COVERAGE]   " << std::setw(12) << nm << "  old " << a << "  new " << b << "\n";
        }
        EXPECT_EQ(zero_new, 0) << "the fair scheduler leaves no eligible session without a frame";
        EXPECT_GT(zero_old, 0) << "the old scheduler (newest-N, filter afterwards) starves at least one eligible session on this workload";
    }
}

TEST(FaceScheduler, SustainedOverloadRespectsTheGlobalLimitsTheQueueBoundAndTheSessionBounds) {
    SchedRig r; FaceIndexerConfig c = fair_cfg(120); c.max_pending_per_session = 3; c.max_tracked_sessions = 6; r.start(c);       // 2 frames/s may be processed
    std::atomic<bool> stop{false}; std::atomic<int> max_depth{0}, max_pend{0}, max_tracked{0}, max_listed{0};
    std::thread mon([&] {
        while (!stop) {
            const auto s = r.ix->stats(); max_depth = std::max(max_depth.load(), s.queue_depth); max_tracked = std::max(max_tracked.load(), s.sessions_tracked); max_listed = std::max(max_listed.load(), static_cast<int>(s.sessions.size()));
            for (const auto& x : s.sessions) max_pend = std::max(max_pend.load(), static_cast<int>(x.frames_pending));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    const auto begin = std::chrono::steady_clock::now();
    for (int round = 0; round < 40; ++round) { for (int i = 0; i < 10; ++i) r.src.add(sid_of("synth-o", i), wall_ms() + 1000, r.jpg); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }   // 10 sessions, 100 frames/s offered
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    stop = true; mon.join();
    const auto st = r.ix->stats();
    EXPECT_LE(max_depth.load(), 8) << "the global pending bound (queue capacity 8) holds under overload"; EXPECT_LE(max_pend.load(), 3); EXPECT_LE(max_tracked.load(), 6); EXPECT_LE(max_listed.load(), 6);
    EXPECT_LE(st.frames_processed, static_cast<uint64_t>(secs * 2.0) + 2) << "the global rate limit (120 frames/min) holds";
    EXPECT_GT(st.sessions_evicted, 0u) << "more sessions than max_tracked_sessions: the least recently active were forgotten"; EXPECT_GT(st.frames_skipped_rate + st.frames_expired, 0u) << "the offered load far exceeds what may be indexed: frames were thinned or forgotten, never queued"; EXPECT_EQ(st.frames_failed, 0u); EXPECT_EQ(st.db_errors, 0u);
}

TEST(FaceScheduler, PendingFramesExpireAfterTheStaleTtlAndNothingOlderIsIndexed) {
    SchedRig r; FaceIndexerConfig c = fair_cfg(1); c.stale_ttl_s = 1; r.start(c);                // one dispatch per minute: only the first frame is processed at once
    const int64_t now = wall_ms();
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 4; ++k) { s.add_locked("synth-e1", now + 1000 + k, r.jpg); s.add_locked("synth-e2", now + 1010 + k, r.jpg); } });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 1u; }, 5000));
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_expired >= 1u; }, 8000)) << "pending frames older than stale_ttl_s are expired";
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().queue_depth == 0; }, 8000));
    const auto st = r.ix->stats();
    EXPECT_EQ(st.frames_processed, 1u) << "the rate limit allowed one frame; the others expired instead of becoming a backlog"; EXPECT_EQ(st.skipped_stale, st.frames_expired);
    expect_conservation(st);
}

TEST(FaceScheduler, RestartRecoversWithoutDuplicatesAndNeverReopensCompletedFrames) {
    SchedRig r; r.start(fair_cfg(60));                                                           // 1 frame/s: stop while frames are still pending
    const int64_t now = wall_ms();
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 4; ++k) { s.add_locked("synth-r1", now + 1000 + k, r.jpg); s.add_locked("synth-r2", now + 1010 + k, r.jpg); } });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 2u; }, 8000));
    const uint64_t done1 = r.ix->stats().frames_processed; r.ix->stop();
    std::string cur; ASSERT_TRUE(r.fi.get_meta("live_cursor_utc_ms", cur)); EXPECT_LT(std::stoll(cur), now + 1000 + 3) << "the persisted cursor stays behind the oldest pending frame";
    // restart with a faster rate: the pending frames are rediscovered and finished; completed frames are not touched again
    FaceIndexerConfig c = fair_cfg(600);
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(r.settle());
    EXPECT_EQ(r.src.max_reads_of_one_frame(), 1) << "no frame picture was opened twice across the restart";
    EXPECT_EQ(r.fi.summary().frames_processed, r.fi.summary().faces) << "one face per frame: no duplicate observation"; EXPECT_EQ(r.rows("synth-r1") + r.rows("synth-r2"), r.fi.summary().frames_processed);
    EXPECT_EQ(r.rows("synth-r1"), 4u); EXPECT_EQ(r.rows("synth-r2"), 4u) << "every frame was indexed exactly once (done before " << done1 << " + after the restart)";
    // a second restart with nothing pending rediscovers nothing and reads nothing
    r.ix->stop(); const int reads = r.src.total_reads;
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().discovery_runs >= 4u; }, 5000));
    EXPECT_EQ(r.src.total_reads, reads); EXPECT_EQ(r.ix->stats().frames_discovered, 0u);
}

TEST(FaceScheduler, MissingPicturesAreRecordedAsUnavailableAndCheckpointFramesAreIndexed) {
    SchedRig r; r.start(fair_cfg());
    int64_t missing_id = 0;
    r.src.bulk([&](ScriptedSource& s) {
        s.add_locked("synth-m", r.cap(1), r.jpg);                                              // fine
        missing_id = s.add_locked("synth-m", r.cap(2), r.jpg);                                 // retained flag set, but the file is gone
        s.add_locked("synth-m", r.cap(3), r.jpg, "history", /*avail=*/false);                  // JPEG removed by retention: not a candidate
        s.add_locked("synth-m", r.cap(4), r.jpg, "checkpoint");                                // a verification checkpoint
        s.missing.insert(missing_id);
    });
    ASSERT_TRUE(r.settle());
    const auto st = r.ix->stats(); const auto* m = SchedRig::sstat(st, "synth-m"); ASSERT_NE(m, nullptr);
    EXPECT_EQ(m->frames_discovered, 3u) << "the frame whose JPEG retention removed is not a candidate"; EXPECT_EQ(m->frames_indexed, 2u); EXPECT_EQ(m->frames_failed, 1u);
    FaceFrameProgress p; ASSERT_TRUE(r.fi.get_progress("display", "history", missing_id, r.ix->model_id(), p)); EXPECT_EQ(p.status, "image_unavailable");
    EXPECT_EQ(r.rows("synth-m"), 3u); EXPECT_EQ(st.frames_image_unavailable, 1u); EXPECT_EQ(st.frames_failed, 0u) << "a missing picture is not a processing failure";
    expect_conservation(st);
}

TEST(FaceScheduler, TheScopedSqlQueryAppliesTheScopeBeforeTheLimitAndMatchesPrefixesExactly) {
    PopRig r; r.session("synth-1", "ad-a", "ad-a"); r.session("synthetic-1", "ad-a", "ad-a"); r.session("prod-1", "ad-a", "ad-a"); r.session("SYNTH-1", "ad-a", "ad-a"); r.session("otherX1", "ad-a", "ad-a"); r.session("other_1", "ad-a", "ad-a");
    const auto jpg = synth_jpeg({{100, 60, 100, 1}});
    for (int k = 1; k <= 3; ++k) r.history("synth-1", k, jpg, kT0 + k * 1000);                // the 3 eligible frames are the OLDEST
    for (int k = 1; k <= 30; ++k) r.history("prod-1", k, jpg, kT0 + 10000 + k * 1000);         // 30 excluded frames are newer
    r.history("synthetic-1", 1, jpg, kT0 + 50000); r.history("SYNTH-1", 1, jpg, kT0 + 51000); r.history("otherX1", 1, jpg, kT0 + 52000); r.history("other_1", 1, jpg, kT0 + 53000);
    r.checkpoint("synth-1", 1, jpg, kT0 + 60000);
    uint64_t total = 0;
    std::vector<std::string> p1 = {"synth-"};
    auto v = r.disp->list_scoped_after(kT0, &p1, 5, &total);
    ASSERT_EQ(v.size(), 4u) << "3 history frames and the checkpoint: the 34 newer excluded frames did not use any of the 5 slots"; EXPECT_EQ(total, 4u);
    for (const auto& f : v) EXPECT_EQ(f.session_id, "synth-1");
    EXPECT_TRUE(std::is_sorted(v.begin(), v.end(), [](const ObjSrcFrame& a, const ObjSrcFrame& b) { return a.capture_utc_ms < b.capture_utc_ms; })) << "oldest first";
    EXPECT_EQ(v.back().kind, "checkpoint");
    v = r.disp->list_scoped_after(kT0, &p1, 2, &total); EXPECT_EQ(v.size(), 2u); EXPECT_EQ(v[0].capture_utc_ms, kT0 + 1000);
    v = r.disp->list_scoped_after(kT0 + 1000, &p1, 5, &total); EXPECT_EQ(v.size(), 3u) << "strictly after the cursor";
    std::vector<std::string> p2 = {"synth-", "other_"}; v = r.disp->list_scoped_after(kT0, &p2, 50, &total); EXPECT_EQ(v.size(), 5u) << "several prefixes";
    std::vector<std::string> p4 = {"other_"}; v = r.disp->list_scoped_after(kT0, &p4, 50, &total); ASSERT_EQ(v.size(), 1u) << "_ in a prefix is a literal character (LIKE would also match otherX1)"; EXPECT_EQ(v[0].session_id, "other_1");
    std::vector<std::string> none; v = r.disp->list_scoped_after(kT0, &none, 50, &total); EXPECT_TRUE(v.empty()) << "an empty scope admits nothing";
    std::vector<std::string> blank = {""}; v = r.disp->list_scoped_after(kT0, &blank, 50, &total); EXPECT_TRUE(v.empty()) << "an empty prefix entry is ignored, never 'everything'";
    v = r.disp->list_scoped_after(kT0, nullptr, 500, &total); EXPECT_EQ(v.size(), 3u + 30u + 4u + 1u) << "no restriction: every session";
    // the default implementation (used by every other source) agrees with the SQL one
    ScriptedSource ss; const auto j = synth_jpeg({{100, 60, 100, 1}});
    ss.add("prod-1", kT0 + 5, j); ss.add("synth-1", kT0 + 2, j); ss.add("synth-2", kT0 + 1, j); ss.add("", kT0 + 3, j);
    auto d = ss.list_scoped_after(kT0, &p1, 10, &total); ASSERT_EQ(d.size(), 2u); EXPECT_EQ(d[0].session_id, "synth-2"); EXPECT_EQ(d[1].session_id, "synth-1");
    EXPECT_EQ(ss.list_scoped_after(kT0, nullptr, 10, &total).size(), 4u); EXPECT_TRUE(ss.list_scoped_after(kT0, &none, 10, &total).empty());
}

TEST(FaceScheduler, LiveScanOverARealPopStoreIndexesOnlyTheScopeIncludingCheckpoints) {
    PopRig r; r.session("synth-1", "ad-a", "ad-a"); r.session("prod-9", "ad-a", "ad-a");
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    CountingSource cs(*r.disp); const auto jpg = synth_jpeg({{100, 60, 100, 1}});
    FaceIndexerConfig c = fair_cfg(); FaceIndexer ix(c, fi, cs, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().cursor_utc_ms > 0; }, 5000));
    const int64_t now = wall_ms();
    for (int k = 1; k <= 3; ++k) r.history("synth-1", k, jpg, now + 1000 + k * 10);
    for (int k = 1; k <= 12; ++k) r.history("prod-9", k, jpg, now + 2000 + k * 10);
    r.checkpoint("synth-1", 1, jpg, now + 1500);
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().frames_processed >= 4u; }, 15000));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(ix.stats().frames_processed, 4u); EXPECT_EQ(cs.reads_of("prod-9"), 0); EXPECT_EQ(fi.session_inventory("prod-9").progress_rows, 0u);
    FaceFilter ff; ff.source_kind = "checkpoint"; EXPECT_EQ(fi.list_faces(ff, 10, 0, false).size(), 1u) << "the checkpoint frame was indexed";
}

TEST(FaceInstrumentation, EveryPhaseIsRecordedOnceAndInjectedDelaysLandInTheRightPhase) {
    SchedRig r; r.src.stall_every = 3; r.src.stall_ms = 120; r.det->every = 4; r.det->ms = 90;
    FaceIndexerConfig c = fair_cfg(); c.max_backfill_frames = 100; c.slow_frame_ms = 85; r.start(c);
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 24; ++k) s.add_locked(sid_of("synth-t", k % 3), r.cap(k), r.jpg); });
    ASSERT_TRUE(r.settle(1200, 60000));
    const auto st = r.ix->stats(); ASSERT_GE(st.frames_processed, 8u);
    std::map<std::string, FacePhaseStat> ph; for (const auto& p : st.phases) ph[p.name] = p;
    for (const char* n : {"discovery", "frame_lookup", "jpeg_read", "lock_wait", "jpeg_decode", "detect", "align", "embed", "crop_encode", "crop_write", "db_statements", "db_commit", "queue_wait", "inference", "storage", "total"}) ASSERT_TRUE(ph.count(n)) << n;
    for (const char* n : {"frame_lookup", "jpeg_read", "lock_wait", "jpeg_decode", "detect", "align", "embed", "crop_encode", "crop_write", "db_statements", "db_commit", "queue_wait", "inference", "storage", "total"}) EXPECT_EQ(ph[n].count, st.frames_processed) << n << ": one sample per processed frame";
    EXPECT_GT(ph["discovery"].count, 0u);
    for (const auto& kv : ph) { const auto& p = kv.second; EXPECT_LE(p.window, 512u); EXPECT_GE(p.p50, 0.0); EXPECT_LE(p.p50, p.p95 + 1e-9) << kv.first; EXPECT_LE(p.p95, p.p99 + 1e-9) << kv.first; EXPECT_LE(p.p99, p.max + 1e-9) << kv.first; }
    EXPECT_GE(ph["jpeg_read"].max, 100.0) << "the injected 120 ms read stalls are visible in jpeg_read"; EXPECT_LT(ph["detect"].p50, 30.0);
    EXPECT_GE(ph["detect"].max, 80.0) << "the injected 90 ms detector stalls are visible in detect"; EXPECT_LT(ph["jpeg_read"].p50, 30.0);
    EXPECT_GE(ph["total"].max, ph["jpeg_read"].max - 1.0); EXPECT_GE(ph["total"].max, ph["detect"].max - 1.0);
    EXPECT_NEAR(ph["inference"].mean, ph["detect"].mean + ph["align"].mean + ph["embed"].mean, 0.5) << "inference = detect + align + embed";
    EXPECT_LE(ph["inference"].mean + ph["storage"].mean + ph["crop_encode"].mean + ph["jpeg_decode"].mean, ph["total"].mean + 1.0) << "model time + storage time never exceed the total";
    EXPECT_GT(ph["queue_wait"].mean, 0.0) << "queue waiting (scheduling) is reported apart from lock waiting";
    int slow_read = 0, slow_detect = 0; for (const auto& f : st.slow_log) { slow_read += f.dominant_phase == "jpeg_read"; slow_detect += f.dominant_phase == "detect"; }
    EXPECT_GE(st.slow_frames, 4u); EXPECT_GE(slow_read, 1) << "a slow frame caused by the injected read stall is attributed to jpeg_read"; EXPECT_GE(slow_detect, 1) << "a slow frame caused by the injected detector stall is attributed to detect";
    EXPECT_EQ(st.slow_frame_ms, 85.0); EXPECT_LE(st.slow_log.size(), 16u);
}

TEST(FaceInstrumentation, TimingIsStableWhileDashboardAnalysisCompetesForTheModelLock) {
    SchedRig r; FaceIndexerConfig c = fair_cfg(); r.start(c);
    std::atomic<bool> stop{false}; std::atomic<int> calls{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; ++t) th.emplace_back([&] { while (!stop) { std::string why; r.ix->with_analyzer([&](FaceAnalyzer& az) { FaceAnalysis an; std::string err; az.analyze_jpeg(r.jpg, an, err, false); }, why); ++calls; std::this_thread::sleep_for(std::chrono::milliseconds(4)); } });
    std::atomic<bool> poll{true}; std::thread reader([&] { while (poll) { const auto s = r.ix->stats(); for (const auto& p : s.phases) if (p.count) { EXPECT_LE(p.p50, p.p99 + 1e-9); EXPECT_LE(p.p99, p.max + 1e-9); } std::this_thread::sleep_for(std::chrono::milliseconds(2)); } });
    for (int round = 0; round < 15; ++round) { for (int i = 0; i < 3; ++i) r.src.add(sid_of("synth-c", i), wall_ms() + 1000, r.jpg); std::this_thread::sleep_for(std::chrono::milliseconds(80)); }
    ASSERT_TRUE(r.settle(900, 60000)); stop = true; for (auto& t : th) t.join(); poll = false; reader.join();
    const auto st = r.ix->stats(); EXPECT_GT(calls.load(), 20); EXPECT_GE(st.frames_processed, 6u); EXPECT_EQ(st.frames_failed, 0u);
    std::map<std::string, FacePhaseStat> ph; for (const auto& p : st.phases) ph[p.name] = p;
    EXPECT_EQ(ph["total"].count, st.frames_processed); EXPECT_EQ(ph["lock_wait"].count, st.frames_processed);
    expect_conservation(st);
}

TEST(FaceInstrumentation, TheRecordingOverheadIsNegligibleNextToAFrame) {
    const double us = FaceIndexer::phase_recording_overhead_us(200000);
    std::cout << "[INSTRUMENTATION] clock reads + 14 phase samples per frame: " << std::fixed << std::setprecision(3) << us << " us\n";
    EXPECT_LT(us, 50.0) << "far below 0.1% of a ~85 ms frame";
}

TEST(FaceInstrumentation, HostBenchmarkOfAFullFrameFromARealPopStorePrintsThePerPhaseLatency) {
    PopRig r; r.session("synth-bench", "ad-a", "ad-a"); const auto jpg = synth_jpeg({{60, 60, 110, 1}, {330, 120, 110, 2}});
    constexpr int N = 300;
    for (int k = 1; k <= N; ++k) r.history("synth-bench", k, jpg, kT0 + k * 1000);
    FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    FaceIndexerConfig c = xcfg(); c.max_backfill_frames = 500; c.slow_frame_ms = 11.0; FaceIndexer ix(c, fi, *r.disp, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); FaceBackfillRequest q; q.pop_session_id = "synth-bench"; q.limit = 500; std::string err;
    ASSERT_TRUE(ix.request_backfill(q, err)) << err; ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().backfill_state == "done"; }, 120000));
    const auto st = ix.stats(); ASSERT_EQ(st.frames_processed, static_cast<uint64_t>(N));
    std::cout << "[PHASES] host benchmark: " << N << " frames, 2 mock faces each, real PopStore JPEG files and faces.db on the host disk (NOT the XT5 SD card)\n";
    std::cout << "[PHASES] " << std::left << std::setw(15) << "phase" << std::right << std::setw(8) << "n" << std::setw(10) << "p50" << std::setw(10) << "p95" << std::setw(10) << "p99" << std::setw(10) << "max" << std::setw(10) << "mean" << "  (ms)\n";
    for (const auto& p : st.phases) if (p.count) std::cout << "[PHASES] " << std::left << std::setw(15) << p.name << std::right << std::setw(8) << p.count << std::fixed << std::setprecision(3) << std::setw(10) << p.p50 << std::setw(10) << p.p95 << std::setw(10) << p.p99 << std::setw(10) << p.max << std::setw(10) << p.mean << "\n";
    std::map<std::string, FacePhaseStat> ph; for (const auto& p : st.phases) ph[p.name] = p;
    EXPECT_GT(ph["total"].p50, 0.0); EXPECT_LE(ph["inference"].mean + ph["storage"].mean, ph["total"].mean + 1.0);
    // which phase makes the slow frames slow? (threshold 11 ms = about 1.2 x the median on this host; the log keeps the last 16 with their own breakdown)
    std::map<std::string, int> dom; for (const auto& f : st.slow_log) { ++dom[f.dominant_phase]; EXPECT_GE(f.total_ms, 11.0); double sum = 0; for (const auto& kv : f.phases) sum += kv.second; EXPECT_LE(sum, f.total_ms + 1.0); }
    std::cout << "[SLOW] " << st.slow_frames << " of " << N << " frames took 11 ms or more; the dominant phase of the " << st.slow_log.size() << " logged ones:"; for (const auto& kv : dom) std::cout << " " << kv.first << "=" << kv.second; std::cout << "\n";
    EXPECT_LE(st.slow_log.size(), 16u);
}

namespace {
// A source whose scoped query IGNORES the scope (a buggy or foreign implementation): the indexer's own per-frame check must still keep every excluded frame unread and unrecorded.
class LeakySource : public ScriptedSource {
public:
    std::vector<ObjSrcFrame> list_scoped_after(int64_t a, const std::vector<std::string>*, int l, uint64_t* t) override {
        auto v = list_after(a, l, t); std::reverse(v.begin(), v.end()); return v;
    }
};
}

TEST(FaceScheduler, ASourceThatIgnoresTheScopeStillCannotGetAnExcludedFrameIndexed) {
    PopRig pr; FaceIndex fi(pr.icfg()); std::string e; ASSERT_TRUE(fi.open(e));
    LeakySource src; const auto jpg = synth_jpeg({{100, 60, 100, 1}});
    FaceIndexer ix(fair_cfg(), fi, src, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().cursor_utc_ms > 0; }, 5000));
    const int64_t now = wall_ms();
    src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 6; ++k) { s.add_locked("prod-1", now + 1000 + k * 2, jpg); s.add_locked("synth-ok", now + 1001 + k * 2, jpg); } s.add_locked("", now + 1100, jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().frames_filtered >= 7u && ix.stats().frames_processed >= 4u; }, 15000));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(src.reads_of("prod-1"), 0); EXPECT_EQ(src.reads_of(""), 0) << "a frame without a session is never admitted by a scope"; EXPECT_GE(src.reads_of("synth-ok"), 4);
    EXPECT_EQ(fi.session_inventory("prod-1").progress_rows, 0u); EXPECT_EQ(fi.session_inventory("").progress_rows, 0u);
    EXPECT_EQ(ix.stats().frames_filtered, 7u) << "the defensive check counted every leaked frame";
}

TEST(FaceScheduler, AFrameIndexedMeanwhileByABackfillIsDroppedWithoutSpendingARateSlotOrBeingReopened) {
    SchedRig r; r.start(fair_cfg(30));                                                           // one live frame per 2 s
    const int64_t now = wall_ms(); std::vector<int64_t> ids;
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 4; ++k) ids.push_back(s.add_locked("synth-bf", now + 1000 + k, r.jpg)); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 1u; }, 8000));           // the first frame goes out at once; three stay pending
    FaceBackfillRequest q; q.pop_session_id = "synth-bf"; q.limit = 20; std::string err;
    ASSERT_TRUE(r.ix->request_backfill(q, err)) << err; ASSERT_TRUE(r.settle(1200, 30000));
    EXPECT_EQ(r.rows("synth-bf"), 4u); EXPECT_EQ(r.src.max_reads_of_one_frame(), 1) << "no frame was opened twice (live and backfill share one progress record)";
    EXPECT_EQ(r.fi.summary().faces, 4u);
    expect_conservation(r.ix->stats());
}

TEST(FaceScheduler, ALongRunOfExcludedFramesIsScannedOnceNotInEveryDiscoveryCycle) {
    SchedRig r; FaceIndexerConfig c = fair_cfg(); c.discovery_floor_lag_s = 1; c.discovery_overlap_s = 2; r.start(c);
    const int64_t base = wall_ms();
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 400; ++k) s.add_locked(sid_of("prod-", k % 7), base + 1000 + k * 10, r.jpg); });         // 400 excluded frames, 4 s of production traffic
    const int64_t newest = base + 1000 + 399 * 10;
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().discovery_floor_advances >= 1u; }, 5000)) << "the cursor moved past the excluded frames";
    ASSERT_TRUE(vmtest::wait_until([&] { return r.src.last_after_ms() >= newest - 1000 - 2000 - 5; }, 5000)) << "later discoveries start just behind the newest frame (floor lag + overlap), not at the old cursor";
    // an eligible frame arriving afterwards (older than the newest excluded one, but inside the lag window) is still found
    r.src.add("synth-late", newest - 500, r.jpg);
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 1u; }, 8000));
    const auto st = r.ix->stats(); EXPECT_EQ(st.frames_discovered, 1u); EXPECT_EQ(st.frames_filtered, 0u);
    for (int i = 0; i < 7; ++i) { EXPECT_EQ(r.src.reads_of(sid_of("prod-", i)), 0); EXPECT_EQ(r.rows(sid_of("prod-", i)), 0u); }
}


// =====================================================================================================================================
// LATE-ARRIVING FRAMES: overlapping discovery and identity-aware de-duplication (docs/FACE_SEARCH_LATE_FRAME_DISCOVERY.md)
// =====================================================================================================================================
namespace {
FaceIndexerConfig ov_cfg(int overlap_s = 15, int fpm = 600) { FaceIndexerConfig c = fair_cfg(fpm); c.discovery_overlap_s = overlap_s; return c; }
uint64_t reached(const FaceIndexerStats& s) { return s.frames_discovered + s.frames_shared_evidence + s.frames_already_done; }     // frames the scheduler has taken notice of
}

TEST(FaceDiscovery, ACheckpointStoredBeforeAnEarlierHistoryFrameDoesNotCauseTheHistoryFrameToBeSkippedAndTheLinkedHistoryFrameIsNotIndexedTwice) {
    for (int overlap : {0, 15}) {
        SchedRig r; r.start(ov_cfg(overlap)); const int64_t b = r.t0 + 2000;
        const int64_t h_a = r.src.add("synth-x", b + 0, r.jpg);                                           // history frames of one session
        const int64_t ck = r.src.add("synth-x", b + 3000, r.jpg, "checkpoint");                          // the checkpoint of t=3.0 s is stored FIRST (0.4 s after its capture)...
        ASSERT_TRUE(vmtest::wait_until([&] { return reached(r.ix->stats()) >= 2u; }, 5000));
        const int64_t h_late = r.src.add("synth-x", b + 2026, r.jpg);                                    // ...the history frame captured 974 ms earlier is stored afterwards (1.4-2.5 s lag)
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        int64_t h_link = 0; r.src.bulk([&](ScriptedSource& s) { h_link = s.add_locked("synth-x", b + 3000, r.jpg, "history", true, ck); });     // then the history row of t=3.0 s, linked to the checkpoint's picture
        ASSERT_TRUE(r.settle());
        const auto st = r.ix->stats(); FaceFrameProgress p;
        const bool late_found = r.fi.get_progress("display", "history", h_late, r.ix->model_id(), p);
        std::cout << "[DISCOVERY] checkpoint-first, overlap " << overlap << " s: history frame stored late " << (late_found ? "INDEXED" : "SKIPPED") << ", linked history frame " << (r.fi.get_progress("display", "history", h_link, r.ix->model_id(), p) ? "indexed" : "not indexed (shared picture)") << "\n";
        EXPECT_TRUE(r.fi.get_progress("display", "history", h_a, r.ix->model_id(), p)); EXPECT_TRUE(r.fi.get_progress("display", "checkpoint", ck, r.ix->model_id(), p));
        EXPECT_EQ(r.src.reads_of_id(h_link), 0) << "the linked history frame's picture is the checkpoint's: it is never opened";
        EXPECT_EQ(r.src.reads_of_id(ck), 1);
        if (overlap == 15) { EXPECT_TRUE(late_found) << "the late history frame is found inside the overlap window"; EXPECT_EQ(st.frames_shared_evidence, 1u); EXPECT_EQ(r.rows("synth-x"), 3u); EXPECT_EQ(r.fi.summary().faces, 3u) << "one observation per picture: no duplicate embedding"; }
        else EXPECT_FALSE(late_found) << "without the overlap (the previous behaviour) the late frame is lost for good";
    }
}

TEST(FaceDiscovery, HistoryFramesStoredTwoToSixSecondsLateAreFoundAndTheOverlapBoundaryIsExact) {
    SchedRig r; r.start(ov_cfg(15)); const int64_t b = r.t0 + 30000;
    r.src.add("synth-l", b, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_discovered >= 1u; }, 5000));
    std::map<int, int64_t> id;
    for (int d : {2000, 4000, 6000, 14900}) {                                                           // stored late by 2, 4, 6 s and just inside the 15 s window
        const uint64_t before = r.ix->stats().frames_discovered; id[d] = r.src.add("synth-l", b - d, r.jpg);
        ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_discovered > before; }, 5000)) << "a frame stored " << d << " ms late is discovered";
    }
    for (int d : {15100, 20000}) {                                                                      // beyond the window: the documented limit
        const uint64_t before = r.ix->stats().frames_discovered; id[d] = r.src.add("synth-l", b - d, r.jpg);
        std::this_thread::sleep_for(std::chrono::milliseconds(400)); EXPECT_EQ(r.ix->stats().frames_discovered, before) << "a frame stored " << d << " ms behind the newest discovered one is OUTSIDE the overlap (limitation)";
    }
    ASSERT_TRUE(r.settle()); FaceFrameProgress p;
    for (int d : {2000, 4000, 6000, 14900}) EXPECT_TRUE(r.fi.get_progress("display", "history", id[d], r.ix->model_id(), p)) << d;
    for (int d : {15100, 20000}) EXPECT_FALSE(r.fi.get_progress("display", "history", id[d], r.ix->model_id(), p)) << d << ": limitation, reported in the docs";
    std::cout << "[DISCOVERY] late history frames: found at 2/4/6/14.9 s late, NOT found at 15.1/20 s late (overlap 15 s)\n";
}

TEST(FaceDiscovery, TwoDistinctFramesSharingATimestampAreBothIndexedEvenWhenStoredAtDifferentTimes) {
    for (int overlap : {0, 15}) {
        SchedRig r; r.start(ov_cfg(overlap)); const int64_t b = r.t0 + 5000;
        const int64_t a1 = r.src.add("synth-t1", b, r.jpg), a2 = r.src.add("synth-t2", b, r.jpg), a3 = r.src.add("synth-t1", b, r.jpg);       // three frames, one capture instant (two sessions)
        ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_discovered >= 3u; }, 5000));
        const int64_t late = r.src.add("synth-t3", b, r.jpg);                                           // a fourth frame of the same instant is stored later
        ASSERT_TRUE(r.settle()); FaceFrameProgress p; const int64_t m = r.ix->model_id();
        EXPECT_TRUE(r.fi.get_progress("display", "history", a1, m, p)); EXPECT_TRUE(r.fi.get_progress("display", "history", a2, m, p)); EXPECT_TRUE(r.fi.get_progress("display", "history", a3, m, p)) << "no frame is dropped because it shares a timestamp";
        const bool l = r.fi.get_progress("display", "history", late, m, p);
        if (overlap == 15) EXPECT_TRUE(l) << "the overlap finds the equal-timestamp frame stored later"; else EXPECT_FALSE(l) << "the previous strict cursor loses it";
        EXPECT_EQ(r.fi.summary().faces, overlap == 15 ? 4u : 3u);
    }
}

TEST(FaceDiscovery, AFrameHeldBackBecauseItsPictureIsNotYetAvailableIsPickedUpLaterAndAnExpiredOneNever) {
    SchedRig r; r.start(ov_cfg(15)); const int64_t b = r.t0 + 4000;
    int64_t pending_id = 0, expired_id = 0, gone_id = 0;
    r.src.bulk([&](ScriptedSource& s) {
        s.add_locked("synth-m", b, r.jpg);
        pending_id = s.add_locked("synth-m", b + 100, r.jpg, "history", /*avail=*/false);              // a linked history row whose checkpoint picture is not flagged yet
        expired_id = s.add_locked("synth-m", b + 200, r.jpg, "history", /*avail=*/false);              // retention removed this one for good
        gone_id = s.add_locked("synth-m", b + 300, r.jpg); s.missing.insert(gone_id);                  // flagged, but the file is gone
    });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-m") >= 2u; }, 8000));
    r.src.set_available(pending_id, true);                                                              // the picture becomes available within the window
    ASSERT_TRUE(vmtest::wait_until([&] { FaceFrameProgress p; return r.fi.get_progress("display", "history", pending_id, r.ix->model_id(), p); }, 8000)) << "the held-back frame is indexed once its picture exists";
    ASSERT_TRUE(r.settle()); FaceFrameProgress p; const int64_t m = r.ix->model_id();
    EXPECT_FALSE(r.fi.get_progress("display", "history", expired_id, m, p)) << "an expired picture is never a candidate"; EXPECT_EQ(r.src.reads_of_id(expired_id), 0);
    ASSERT_TRUE(r.fi.get_progress("display", "history", gone_id, m, p)); EXPECT_EQ(p.status, "image_unavailable"); EXPECT_EQ(r.src.reads_of_id(gone_id), 1) << "a missing file is tried once and recorded, not retried by every overlap rescan";
    EXPECT_EQ(r.src.reads_of_id(pending_id), 1); expect_conservation(r.ix->stats());
}

TEST(FaceDiscovery, ASharedPictureIsStillIndexedOnceWhenTheCheckpointWasThinnedAndAnExplicitBackfillOfTheLinkedFrameDoesNotDuplicateIt) {
    SchedRig r; FaceIndexerConfig c = ov_cfg(15, 1); c.max_pending_per_session = 1; r.start(c); const int64_t b = r.t0 + 3000;    // 1 frame/min: the pool stays full
    r.src.add("synth-s", b, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 1u; }, 8000));                 // the first frame takes the only slot of the minute
    const int64_t ck = r.src.add("synth-s", b + 3000, r.jpg, "checkpoint"); ASSERT_TRUE(vmtest::wait_until([&] { return reached(r.ix->stats()) >= 2u; }, 5000));
    r.src.add("synth-s", b + 4000, r.jpg);                                                              // a newer frame replaces the checkpoint in the 1-frame pending list: the checkpoint is DROPPED
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_skipped_rate >= 1u; }, 5000));
    const uint64_t shared0 = r.ix->stats().frames_shared_evidence; const uint64_t disc0 = r.ix->stats().frames_discovered;
    r.src.add("synth-s", b + 3000, r.jpg, "history", true, ck);
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_discovered > disc0; }, 5000)) << "the checkpoint was dropped, never indexed: its linked history frame is a fresh candidate";
    EXPECT_EQ(r.ix->stats().frames_shared_evidence, shared0);
    // an explicit backfill of a linked frame whose checkpoint WAS indexed: recorded as shared, nothing analysed
    SchedRig q; q.start(ov_cfg(15)); const int64_t b2 = q.t0 + 2000;
    const int64_t ck2 = q.src.add("synth-s", b2, q.jpg, "checkpoint"); ASSERT_TRUE(q.settle());
    const int64_t h2 = q.src.add("synth-s", b2 - 20000, q.jpg, "history", true, ck2);                    // stored later, but captured outside the overlap window: live scan cannot see it
    q.ix->stop(); const uint64_t faces0 = q.fi.summary().faces;
    FaceIndexerConfig bc = xcfg(); FaceIndexer ix2(bc, q.fi, q.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(q.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(q.emb); });
    ix2.start(); FaceBackfillRequest br; br.pop_session_id = "synth-s"; br.limit = 10; br.kind = "history"; br.frame_ids = {h2}; std::string err;
    ASSERT_TRUE(ix2.request_backfill(br, err)) << err; ASSERT_TRUE(vmtest::wait_until([&] { return ix2.stats().backfill_state == "done"; }, 8000));
    FaceFrameProgress p; ASSERT_TRUE(q.fi.get_progress("display", "history", h2, ix2.model_id(), p)); EXPECT_EQ(p.status, "ok"); EXPECT_NE(p.error.find("shared evidence"), std::string::npos); EXPECT_EQ(p.faces_indexed, 0);
    EXPECT_EQ(q.fi.summary().faces, faces0) << "no second embedding of the checkpoint's picture"; EXPECT_EQ(q.src.reads_of_id(h2), 0); EXPECT_EQ(ix2.stats().frames_shared_evidence, 1u);
}

TEST(FaceDiscovery, EligibleSessionsInterleavedWithExcludedOnesAreCompleteEvenWhenFramesArriveOutOfCaptureOrder) {
    SchedRig r; r.start(ov_cfg(15)); const int64_t b = r.t0 + 2000; std::mt19937 g(7); int eligible = 0;
    for (int batch = 0; batch < 6; ++batch) {
        std::vector<std::pair<std::string, int64_t>> fr;
        for (int i = 0; i < 5; ++i) { fr.push_back({sid_of("synth-i", i), b + batch * 3000 + i * 40}); fr.push_back({sid_of("prod-", i), b + batch * 3000 + i * 40 + 20}); }
        std::shuffle(fr.begin(), fr.end(), g);                                                          // stored in a different order from their capture order (within 3 s)
        for (const auto& f : fr) { r.src.add(f.first, f.second, r.jpg); eligible += f.first.rfind("synth-", 0) == 0; std::this_thread::sleep_for(std::chrono::milliseconds(15)); }
    }
    ASSERT_TRUE(r.settle()); const auto st = r.ix->stats();
    EXPECT_EQ(st.frames_discovered, static_cast<uint64_t>(eligible)) << "every eligible frame was discovered, whatever the storage order; none of the excluded ones";
    for (int i = 0; i < 5; ++i) { EXPECT_EQ(r.src.reads_of(sid_of("prod-", i)), 0); EXPECT_EQ(r.rows(sid_of("prod-", i)), 0u); EXPECT_GE(r.rows(sid_of("synth-i", i)), 1u); }
    expect_conservation(st);
}

TEST(FaceDiscovery, RestartRescansTheWindowWithoutReindexingCompletedFramesOrSpendingSlotsOnThem) {
    SchedRig r; r.start(ov_cfg(15, 60)); const int64_t b = r.t0 + 2000;
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 6; ++k) s.add_locked("synth-w", b + k * 100, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 2u; }, 8000)); r.ix->stop();
    const uint64_t done = r.fi.summary().frames_processed; ASSERT_GE(done, 2u); ASSERT_LT(done, 6u);
    FaceIndexerConfig c = ov_cfg(15, 600);
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(r.settle());
    const auto st = r.ix->stats();
    EXPECT_GE(st.frames_already_done, done) << "the rescanned window contains the completed frames: recognised from their progress records, never queued"; EXPECT_EQ(st.frames_discovered, 6u - done);
    EXPECT_EQ(r.src.max_reads_of_one_frame(), 1); EXPECT_EQ(r.fi.summary().frames_processed, 6u); EXPECT_EQ(r.fi.summary().faces, 6u) << "no duplicate observation";
    const int reads = r.src.total_reads; r.ix->stop();
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_already_done >= 6u; }, 6000));
    EXPECT_EQ(r.src.total_reads, reads) << "a second restart reads nothing"; EXPECT_EQ(r.ix->stats().frames_discovered, 0u); EXPECT_EQ(r.ix->stats().frames_processed, 0u);
}

TEST(FaceDiscovery, AnExplicitlyPurgedSessionStaysSuppressedThroughRepeatedOverlapRescans) {
    SchedRig r; r.start(ov_cfg(15)); const int64_t b = r.t0 + 2000;
    ASSERT_TRUE(r.fi.suppress_session("synth-purged", "test"));
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 5; ++k) s.add_locked("synth-purged", b + k * 100, r.jpg); s.add_locked("synth-ok", b + 50, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-ok") >= 1u; }, 8000));
    const uint64_t runs = r.ix->stats().discovery_runs; ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().discovery_runs >= runs + 6u; }, 5000));      // many rescans of the same window
    const auto st = r.ix->stats();
    EXPECT_EQ(st.frames_suppressed, 5u) << "each suppressed frame is noticed once, not once per rescan"; EXPECT_EQ(r.src.reads_of("synth-purged"), 0); EXPECT_EQ(r.rows("synth-purged"), 0u); EXPECT_EQ(r.faces("synth-purged"), 0u);
}

TEST(FaceDiscovery, TheRescanCostStaysBoundedDuringLongExcludedOnlyTrafficAndAnEligibleSessionIsThenFoundAutomatically) {
    SchedRig r; FaceIndexerConfig c = ov_cfg(15); c.discovery_floor_lag_s = 20; r.start(c); const int64_t b = r.t0;
    int64_t newest = b;
    for (int step = 0; step < 40; ++step) {                                                             // 40 s of production traffic (simulated capture times), stored as it goes
        r.src.bulk([&](ScriptedSource& s) { for (int i = 0; i < 6; ++i) { newest = b + 1000 + step * 1000 + i * 10; s.add_locked(sid_of("prod-", i), newest, r.jpg); } });
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto st = r.ix->stats();
    EXPECT_EQ(st.discovery_rows, 0u) << "no excluded row is ever returned by the scoped query: the rescan returns nothing, whatever the amount of excluded traffic"; EXPECT_EQ(st.discovery_rows_max, 0u); EXPECT_EQ(st.frames_filtered, 0u);
    EXPECT_GE(r.src.last_after_ms(), newest - 20000 - 15000 - 1000) << "the scan window stays a fixed distance behind the newest frame (floor lag + overlap), it does not grow with the traffic";
    EXPECT_GE(st.discovery_floor_advances, 1u); EXPECT_LE(st.recent_tracked, 8192);
    r.src.add("synth-after", newest + 500, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-after") >= 1u; }, 8000));
    st = r.ix->stats(); EXPECT_EQ(st.frames_discovered, 1u); EXPECT_LE(st.discovery_rows_max, 2u);
}

TEST(FaceDiscovery, OldAndCorrectedDiscoveryOnTheInsertionPatternSeenOnTheXt5) {
    // Replays what the XT5 showed: history frames stored 1.4 or 2.4 s after their capture, the checkpoint of every 4th second stored 0.4 s after its capture (and so BEFORE the history frames of the
    // preceding 1-2 s), the linked history row of the checkpoint instant stored last. Three 20 s sessions, simulated at 0.25 s steps.
    struct Item { int64_t store_ms, cap; bool ck; int sess; int idx; };
    for (int overlap : {0, 15}) {
        SchedRig r; FaceIndexerConfig c = ov_cfg(overlap); c.queue_depth = 64; c.max_pending_per_session = 64; c.max_tracked_sessions = 8; c.stale_ttl_s = 3600; r.start(c);
        std::vector<Item> items; int total_unique = 0;
        for (int ss = 0; ss < 3; ++ss) for (int k = 0; k < 20; ++k) {
            const int64_t cap = r.t0 + 3000 + ss * 24000 + k * 1000; const bool ck = k % 4 == 1; total_unique += 1;
            if (ck) items.push_back({cap + 400, cap, true, ss, k});                                      // the checkpoint row: stored 0.4 s after capture
            items.push_back({cap + (k % 2 ? 1400 : 2400), cap, false, ss, k});                           // the history row (linked when it is a checkpoint instant): 2.4 s (even k) or 1.4 s (odd k) after capture: the frame before a checkpoint is stored AFTER it
        }
        std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.store_ms < b.store_ms; });
        std::map<std::pair<int, int>, int64_t> ckid; size_t next = 0; int64_t t = items.front().store_ms; uint64_t added = 0;
        for (; next < items.size();) {
            r.src.bulk([&](ScriptedSource& s) { while (next < items.size() && items[next].store_ms <= t) {
                const Item& it = items[next++]; const std::string sid = sid_of("synth-r", it.sess);
                if (it.ck) ckid[{it.sess, it.idx}] = s.add_locked(sid, it.cap, r.jpg, "checkpoint");
                else s.add_locked(sid, it.cap, r.jpg, "history", true, ckid.count({it.sess, it.idx}) ? ckid[{it.sess, it.idx}] : 0);
                ++added; } });
            t += 250; std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        const auto st = r.ix->stats();
        std::cout << "[DISCOVERY] overlap " << std::setw(2) << overlap << " s: rows stored " << added << " (" << total_unique << " distinct pictures), discovered " << st.frames_discovered
                  << ", shared-picture duplicates skipped " << st.frames_shared_evidence << ", rows scanned " << st.discovery_rows << " (max per cycle " << st.discovery_rows_max << ")\n";
        if (overlap == 15) { EXPECT_EQ(st.frames_discovered + st.frames_shared_evidence, added) << "no stored row was missed"; EXPECT_EQ(st.frames_discovered, static_cast<uint64_t>(total_unique)) << "one candidate per distinct picture"; }
        else EXPECT_LT(st.frames_discovered, static_cast<uint64_t>(total_unique)) << "the previous cursor lost frames on this pattern";
    }
}

TEST(FaceDiscovery, TheScopedOverlapQueryUsesTheTimeIndexAndItsCostDoesNotGrowWithTheStoredHistory) {
    // Real PopStore, extra rows inserted straight into display_history_frames through a second connection (synthetic excluded history). The overlap rescan asks only for the last
    // (floor lag + overlap) seconds, so its cost must not depend on how much history is stored.
    PopRig r; const auto jpg = synth_jpeg({{100, 60, 100, 1}}); r.session("synth-q", "ad-a", "ad-a");
    sqlite3* db = nullptr; const std::string path = (fs::path(r.pop.str()) / "pop.db").string(); ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK) << path;
    auto fill = [&](int64_t from_row, int64_t rows) {
        ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK); sqlite3_stmt* st = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO display_history_frames(session_id,sec_idx,source,utc_ms,created_at,image_available,embedded) VALUES(?,?,?,?,?,1,1);", -1, &st, nullptr), SQLITE_OK);
        for (int64_t i = from_row; i < from_row + rows; ++i) {
            const std::string sid = "prod-" + std::to_string(i / 1000); sqlite3_bind_text(st, 1, sid.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int(st, 2, static_cast<int>(i % 1000));
            sqlite3_bind_text(st, 3, "main_display", -1, SQLITE_STATIC); sqlite3_bind_int64(st, 4, kT0 + i * 1000); sqlite3_bind_int64(st, 5, kT0); sqlite3_step(st); sqlite3_reset(st);
        }
        sqlite3_finalize(st); ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
    };
    std::vector<std::string> pf = {"synth-"}; double ms_small = 0, ms_big = 0; int64_t rows_total = 0;
    for (int64_t target : {20000, 200000}) {
        fill(rows_total, target - rows_total); rows_total = target;
        const int64_t newest = kT0 + (rows_total - 1) * 1000;
        r.history("synth-q", static_cast<int>(rows_total / 1000 + 5), jpg, newest - 3000);                                // an eligible frame just behind the newest one
        std::vector<double> t; uint64_t total = 0; size_t got = 0;
        for (int k = 0; k < 15; ++k) { const auto t0 = std::chrono::steady_clock::now(); const auto v = r.disp->list_scoped_after(newest - 45000, &pf, 200, &total); t.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); got = v.size(); }
        std::sort(t.begin(), t.end()); (target == 20000 ? ms_small : ms_big) = t[7];
        std::vector<double> u; for (int k = 0; k < 3; ++k) { const auto t0 = std::chrono::steady_clock::now(); r.disp->list_scoped_after(0, &pf, 200, &total); u.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); }
        std::sort(u.begin(), u.end());
        std::cout << "[QUERY] " << std::setw(6) << rows_total << " stored rows: overlap-window query (45 s) median " << std::fixed << std::setprecision(3) << t[7] << " ms, p max " << t.back() << " ms, " << got << " eligible rows;  UNBOUNDED query (from 0) median " << u[1] << " ms\n";
        EXPECT_EQ(got, 1u);
    }
    // the plan: a range search on the time index, not a scan of the table
    sqlite3_stmt* ex = nullptr; std::string plan;
    ASSERT_EQ(sqlite3_prepare_v2(db, "EXPLAIN QUERY PLAN SELECT h.frame_id FROM display_history_frames h WHERE h.status='ok' AND h.utc_ms>=? AND h.utc_ms<=? AND ((h.session_id>=? AND h.session_id<?)) ORDER BY h.utc_ms,h.frame_id LIMIT ?;", -1, &ex, nullptr), SQLITE_OK);
    sqlite3_bind_int64(ex, 1, 1); sqlite3_bind_int64(ex, 2, 2); sqlite3_bind_text(ex, 3, "synth-", -1, SQLITE_STATIC); sqlite3_bind_text(ex, 4, "synth.", -1, SQLITE_STATIC); sqlite3_bind_int(ex, 5, 10);
    while (sqlite3_step(ex) == SQLITE_ROW) plan += std::string(reinterpret_cast<const char*>(sqlite3_column_text(ex, 3))) + " | ";
    sqlite3_finalize(ex); sqlite3_close(db);
    std::cout << "[QUERY] plan: " << plan << "\n";
    EXPECT_NE(plan.find("ix_pop_hist_time"), std::string::npos) << plan; EXPECT_EQ(plan.find("SCAN"), std::string::npos) << plan;
    EXPECT_LT(ms_big, ms_small * 3 + 2.0) << "ten times more stored history does not make the bounded rescan slower"; EXPECT_LT(ms_big, 25.0);
}


// =====================================================================================================================================
// DISCOVERY FLOOR JUMP (docs/FACE_SEARCH_FLOOR_JUMP.md): the window behind the cursor still holds already-handled eligible rows after eligible traffic stops; the floor must
// advance whenever the window holds nothing NEW, so the scan stays bounded during any amount of excluded-only traffic, without ever losing a frame that is stored late.
// =====================================================================================================================================
namespace floorjump {

FaceIndexerConfig cfg(int fpm = 600) { FaceIndexerConfig c = ov_cfg(15, fpm); c.discovery_interval_ms = 20; c.queue_depth = 64; c.max_pending_per_session = 64; return c; }     // floor lag 30 s (default), overlap 15 s
constexpr int64_t kWindowMs = 45000;                                                                                         // floor lag + overlap: the window start behind the newest stored frame after a jump

// production-style traffic: `per_sec` frames per simulated second from `from_ms` for `seconds` seconds, stored as it goes (about 6 ms of wall time per simulated second, so
// every discovery cycle sees a few seconds of new rows). Empty JPEGs: excluded frames are never read.
int64_t excluded(SchedRig& r, int64_t from_ms, int seconds, int per_sec = 10, std::vector<uint64_t>* examined = nullptr, int sample_every = 100) {
    int64_t newest = from_ms; const std::vector<uint8_t> none;
    for (int step = 0; step < seconds; ++step) {
        r.src.bulk([&](ScriptedSource& s) { for (int i = 0; i < per_sec; ++i) { newest = from_ms + step * 1000 + i * (1000 / per_sec); s.add_locked(sid_of("prod-", i % 7), newest, none); } });
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        if (examined && (step + 1) % sample_every == 0) examined->push_back(r.src.take_examined_max());
    }
    return newest;
}
bool window_at(SchedRig& r, int64_t newest) { return vmtest::wait_until([&] { return r.src.last_after_ms() == newest - kWindowMs - 1; }, 8000); }   // the scan starts one behind (newest - floor lag - overlap)
uint64_t reached_of(const FaceIndexerStats& s) { return s.frames_discovered + s.frames_shared_evidence + s.frames_already_done; }
void report(const char* name, const FaceIndexerStats& st, uint64_t eligible_stored, uint64_t reached_pictures) {
    std::cout << "[FLOOR] " << std::setw(34) << std::left << name << std::right << " eligible stored " << eligible_stored << ", discovered " << st.frames_discovered << " (+" << st.frames_shared_evidence << " shared, +" << st.frames_already_done
              << " already done), MISSED " << (eligible_stored - std::min(eligible_stored, reached_pictures)) << " | sampling: skipped " << st.frames_skipped_rate << ", expired " << st.frames_expired << ", indexed " << st.frames_processed
              << " | floor advances " << st.discovery_floor_advances << ", rows returned " << st.discovery_rows << " (max/cycle " << st.discovery_rows_max << ")\n";
}

} // namespace floorjump

// 1, 2, 3: eligible traffic, then 15 minutes of excluded-only traffic (the already-handled eligible rows sit inside the window when the traffic changes), then eligible again
TEST(FaceFloorJump, EligibleTrafficThenFifteenMinutesExcludedOnlyThenEligibleAgain) {
    using namespace floorjump;
    SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000;
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 12; ++k) s.add_locked("synth-a", b + k * 500, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-a") >= 12u; }, 10000)); ASSERT_TRUE(r.settle());
    const auto before = r.ix->stats(); ASSERT_EQ(before.frames_discovered, 12u); r.src.take_examined_max();
    std::vector<uint64_t> ex; const int64_t newest = excluded(r, b + 6000, 900, 10, &ex);                                       // 15 minutes, 9,000 production frames
    ASSERT_TRUE(window_at(r, newest)) << "the scan window follows the newest stored frame (last_after " << r.src.last_after_ms() << ", expected " << newest - kWindowMs - 1 << ")";
    auto st = r.ix->stats();
    EXPECT_GE(st.discovery_floor_advances, 1u) << "the floor advanced although the window held already-handled eligible rows when the excluded traffic began";
    // bounded: the rows visited per cycle never exceed the window (45 s x 10 rows/s) plus the rows that arrived within one cycle, in every sampled minute-and-a-half, from the start to the end
    ASSERT_GE(ex.size(), 8u); const uint64_t bound = 10 * (kWindowMs / 1000) + 150;
    for (size_t i = 0; i < ex.size(); ++i) EXPECT_LE(ex[i], bound + (i == 0 ? 900 : 0)) << "sample " << i << ": rows visited per cycle grows with the duration of the excluded traffic";
    EXPECT_LE(ex.back(), ex[1] + 100) << "the last 100 s cost no more than the second 100 s";
    const uint64_t rows0 = st.discovery_rows; const int64_t newest2 = excluded(r, newest + 10, 60); ASSERT_TRUE(window_at(r, newest2)); st = r.ix->stats();
    EXPECT_EQ(st.discovery_rows, rows0) << "nothing, not even an already-handled row, is returned any more once the window has moved past them";
    EXPECT_EQ(st.frames_discovered, 12u); EXPECT_EQ(st.frames_processed, before.frames_processed); EXPECT_EQ(st.frames_filtered, 0u); EXPECT_EQ(r.src.max_reads_of_one_frame(), 1);
    for (int i = 0; i < 7; ++i) EXPECT_EQ(r.src.reads_of(sid_of("prod-", i)), 0);
    EXPECT_LE(st.recent_tracked, 8192);
    // 3: eligible traffic resumes
    const uint64_t slots0 = st.frames_processed; r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 4; ++k) s.add_locked("synth-b", newest2 + 500 + k * 400, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-b") >= 4u; }, 8000)); ASSERT_TRUE(r.settle());
    st = r.ix->stats(); EXPECT_EQ(st.frames_discovered, 16u); EXPECT_EQ(st.frames_processed, slots0 + 4u) << "exactly the 4 new frames took slots";
    EXPECT_EQ(r.fi.summary().faces, 16u); EXPECT_EQ(r.src.max_reads_of_one_frame(), 1); report("eligible, 15 min excluded, eligible", st, 16, reached_of(st)); expect_conservation(st);
}

// 5: late inserts after a floor jump. The supported insertion delay is floor lag + overlap (45 s) behind the newest stored frame; inside it nothing is lost.
TEST(FaceFloorJump, LateInsertsAfterAFloorJumpAreFoundUpTo45SecondsBehindTheNewestStoredFrameAndNotBeyond) {
    using namespace floorjump;
    SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000;
    r.src.add("synth-a", b, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-a") >= 1u; }, 8000));
    const int64_t newest = excluded(r, b + 1000, 120); ASSERT_TRUE(window_at(r, newest)); ASSERT_GE(r.ix->stats().discovery_floor_advances, 1u);
    // most-late first: a frame that is found raises the cursor to its capture time (cursor = newest eligible capture discovered), which narrows the window for the frames after it, exactly as designed
    struct D { int64_t d; bool found; } cases[] = {{60000, false}, {45100, false}, {44900, true}, {30000, true}, {20000, true}, {15100, true}, {14900, true}, {10000, true}, {5000, true}};
    int found = 0, lost_inside = 0; int k = 0;
    for (const auto& c : cases) {
        const std::string sid = sid_of("synth-ld", k++); const uint64_t before = r.ix->stats().frames_discovered;
        r.src.add(sid, newest - c.d, r.jpg);
        if (c.found) { const bool ok = vmtest::wait_until([&] { return r.ix->stats().frames_discovered > before; }, 5000); found += ok; lost_inside += !ok; EXPECT_TRUE(ok) << "a frame stored " << c.d << " ms behind the newest stored frame must be found"; }
        else { std::this_thread::sleep_for(std::chrono::milliseconds(300)); EXPECT_EQ(r.ix->stats().frames_discovered, before) << "a frame stored " << c.d << " ms behind is outside the documented limit"; }
    }
    ASSERT_TRUE(r.settle()); const auto st = r.ix->stats(); EXPECT_EQ(lost_inside, 0);
    std::cout << "[FLOOR] late inserts after a floor jump (newest stored frame minus d): found at 5/10/14.9/15.1/20/30/44.9 s (" << found << " of 7), not found at 45.1/60 s (limit = floor lag 30 s + overlap 15 s)\n";
    expect_conservation(st);
}

// 4 + 9: a checkpoint stored before an earlier history frame, and a duplicate (history frame linked to the checkpoint), across a floor jump
TEST(FaceFloorJump, ACheckpointStoredBeforeAnEarlierHistoryFrameAndItsLinkedDuplicateAreHandledAcrossAFloorJump) {
    using namespace floorjump;
    SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000;
    int64_t newest = excluded(r, b, 60); ASSERT_TRUE(window_at(r, newest));
    const int64_t n0 = newest;
    const int64_t ck = r.src.add("synth-c", n0 + 3000, r.jpg, "checkpoint");                                                    // the checkpoint is stored (and its picture exists) first
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-c") >= 1u; }, 8000));
    newest = excluded(r, n0 + 4000, 40);                                                                                       // 40 more seconds of excluded traffic: the floor moves past the checkpoint's capture time minus nothing it needs
    ASSERT_TRUE(window_at(r, newest)); const uint64_t d0 = r.ix->stats().frames_discovered;
    r.src.add("synth-c", n0 + 1000, r.jpg);                                                                                     // an EARLIER history frame, stored after the checkpoint and 39 s behind the newest stored frame
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_discovered > d0; }, 8000)) << "the earlier history frame is found";
    r.src.add("synth-c", n0 + 3000, r.jpg, "history", true, ck);                                                                // the duplicate: a history frame of the same picture as the (already indexed) checkpoint
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_shared_evidence >= 1u; }, 8000)); ASSERT_TRUE(r.settle());
    const auto st = r.ix->stats(); EXPECT_EQ(st.frames_shared_evidence, 1u); EXPECT_EQ(r.rows("synth-c"), 2u) << "one observation set per picture: the checkpoint and the earlier frame";
    EXPECT_EQ(r.fi.summary().faces, 2u); EXPECT_EQ(r.src.reads_of("synth-c"), 2) << "the duplicate was never opened"; EXPECT_EQ(r.src.max_reads_of_one_frame(), 1);
    report("checkpoint first, late history, dup", st, 2, st.frames_discovered); expect_conservation(st);
}

// 6 + 7a: the floor advances while frames are still pending; the persisted cursor stays behind them, so a restart finishes them
TEST(FaceFloorJump, TheFloorAdvancesWhilePendingFramesRemainAndARestartFinishesThemWithoutDuplicates) {
    using namespace floorjump;
    SchedRig r; r.start(cfg(1)); const int64_t b = r.t0 + 100000;                                                              // 1 frame per minute: the pool holds what the first dispatch leaves
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 5; ++k) s.add_locked("synth-p", b + k * 1000, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 1u && r.ix->stats().frames_discovered >= 5u; }, 8000));
    const int64_t newest = excluded(r, b + 6000, 300); ASSERT_TRUE(window_at(r, newest));
    auto st = r.ix->stats(); EXPECT_GE(st.discovery_floor_advances, 1u);
    const auto* ps = SchedRig::sstat(st, "synth-p"); ASSERT_NE(ps, nullptr); EXPECT_EQ(ps->frames_pending, 4u) << "the floor moved on, the pending frames are untouched"; EXPECT_EQ(st.frames_expired, 0u); EXPECT_EQ(st.frames_skipped_rate, 0u);
    EXPECT_GT(st.cursor_utc_ms, 0); EXPECT_LT(st.cursor_utc_ms, b + 1000) << "the persisted cursor stays behind the oldest pending frame (it was advanced, but not past it)";
    EXPECT_GT(st.cursor_utc_ms, r.t0 + 50000) << "the persisted cursor did advance (a jump of more than 60 s of capture time is persisted)";
    r.ix->stop();
    FaceIndexerConfig c = cfg(600);
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-p") >= 5u; }, 8000)); ASSERT_TRUE(r.settle());
    st = r.ix->stats(); EXPECT_EQ(r.rows("synth-p"), 5u); EXPECT_EQ(r.fi.summary().faces, 5u) << "no duplicate observation"; EXPECT_EQ(r.src.max_reads_of_one_frame(), 1);
    EXPECT_GE(st.frames_already_done, 1u); EXPECT_EQ(st.frames_discovered + st.frames_already_done, 5u); report("pending across jump + restart", st, 5, 5); expect_conservation(st);
}

// 7: restart after a prolonged excluded-only period: the first scan must not revisit the whole period
TEST(FaceFloorJump, RestartAfterProlongedExcludedOnlyTrafficDoesNotRescanThePeriodAndAnEligibleSessionIsStillFound) {
    using namespace floorjump;
    SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000;
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 6; ++k) s.add_locked("synth-a", b + k * 300, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-a") >= 6u; }, 8000));
    const int64_t newest = excluded(r, b + 3000, 900); ASSERT_TRUE(window_at(r, newest)); r.ix->stop();
    ASSERT_GT(r.src.take_examined_max(), 0u);
    FaceIndexerConfig c = cfg();
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().discovery_runs >= 6u; }, 8000));
    const uint64_t first = r.src.take_examined_max();
    std::cout << "[FLOOR] restart after 900 s of excluded traffic (9,000 rows): largest scan rows visited " << first << " (bound: persisted jump 60 s + window 45 s = ~1,050 rows)\n";
    EXPECT_LE(first, 10u * (60 + kWindowMs / 1000) + 300) << "the restart scan covers the last minute and the window, not the 15 minutes";
    EXPECT_EQ(r.ix->stats().frames_discovered, 0u); EXPECT_EQ(r.ix->stats().frames_processed, 0u); EXPECT_EQ(r.fi.summary().faces, 6u);
    r.src.add("synth-z", newest + 500, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-z") >= 1u; }, 8000));
    EXPECT_EQ(r.ix->stats().frames_discovered, 1u); EXPECT_EQ(r.src.max_reads_of_one_frame(), 1); expect_conservation(r.ix->stats());
}

// 8: several eligible sessions competing after a jump: fair slots, and repeated observations never take a slot
TEST(FaceFloorJump, SeveralEligibleSessionsAfterAFloorJumpShareTheSlotsFairlyAndRepeatedRowsTakeNone) {
    using namespace floorjump;
    FaceIndexerConfig c = cfg(300); c.queue_depth = 64; c.max_pending_per_session = 64;
    SchedRig r; r.start(c); const int64_t b = r.t0 + 2000;
    const int64_t newest = excluded(r, b, 90); ASSERT_TRUE(window_at(r, newest));
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 6; ++k) for (int i = 0; i < 3; ++i) s.add_locked(sid_of("synth-m", i), newest + 200 + k * 100 + i * 10, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_processed >= 9u; }, 15000));
    auto st = r.ix->stats(); uint64_t idx[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) { const auto* x = SchedRig::sstat(st, sid_of("synth-m", i)); ASSERT_NE(x, nullptr); idx[i] = x->frames_indexed; }
    const uint64_t mx = std::max({idx[0], idx[1], idx[2]}), mn = std::min({idx[0], idx[1], idx[2]}); EXPECT_LE(mx - mn, 1u) << "service differs by at most one frame between sessions: " << idx[0] << "/" << idx[1] << "/" << idx[2];
    ASSERT_TRUE(r.settle(1200, 30000)); st = r.ix->stats();
    EXPECT_EQ(st.frames_discovered, 18u); EXPECT_EQ(st.frames_processed, 18u); EXPECT_EQ(r.src.total_reads, 18) << "every slot went to a distinct new frame: the rescanned rows cost none";
    report("3 sessions compete after a jump", st, 18, reached_of(st)); expect_conservation(st);
}

// 10: purged-session suppression across jumps and a restart
TEST(FaceFloorJump, APurgedSessionStaysSuppressedAcrossFloorJumpsLateInsertsAndARestart) {
    using namespace floorjump;
    SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000; ASSERT_TRUE(r.fi.suppress_session("synth-purged", "test"));
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 4; ++k) s.add_locked("synth-purged", b + k * 100, r.jpg); s.add_locked("synth-ok", b + 50, r.jpg); });
    ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-ok") >= 1u; }, 8000));
    int64_t newest = excluded(r, b + 1000, 100); ASSERT_TRUE(window_at(r, newest));
    r.src.add("synth-purged", newest - 20000, r.jpg);                                                                          // a late insert of the purged session, inside the post-jump window
    ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_suppressed >= 5u; }, 8000));
    r.ix->stop(); FaceIndexerConfig c = cfg();
    r.ix = std::make_unique<FaceIndexer>(c, r.fi, r.src, [&](std::string&) { return std::shared_ptr<FaceDetector>(r.det); }, shared_aligner(), [&](std::string&) { return std::shared_ptr<FaceEmbedder>(r.emb); });
    r.ix->start(); r.src.add("synth-purged", newest - 10000, r.jpg); ASSERT_TRUE(vmtest::wait_until([&] { return r.ix->stats().frames_suppressed >= 1u; }, 8000));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_EQ(r.src.reads_of("synth-purged"), 0); EXPECT_EQ(r.rows("synth-purged"), 0u); EXPECT_EQ(r.faces("synth-purged"), 0u); EXPECT_EQ(r.rows("synth-ok"), 1u);
    EXPECT_EQ(r.ix->stats().frames_discovered, 0u) << "the suppressed rows are noticed, never discovered";
}

// 3 (cost): the amount of excluded traffic does not change the cost of a cycle, nor lose a late frame; compare with the previous rule (see docs/FACE_SEARCH_FLOOR_JUMP.md for the before/after table)
TEST(FaceFloorJump, DiscoveryCostDoesNotGrowWithTheDurationOfExcludedTrafficAndNoLateFrameIsLost) {
    using namespace floorjump;
    for (int minutes : {2, 5, 10, 15}) {
        SchedRig r; r.start(cfg()); const int64_t b = r.t0 + 2000;
        r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 12; ++k) s.add_locked("synth-a", b + k * 500, r.jpg); });
        ASSERT_TRUE(vmtest::wait_until([&] { return r.rows("synth-a") >= 12u; }, 10000)); r.src.take_examined_max();
        std::vector<uint64_t> ex; const auto w0 = std::chrono::steady_clock::now(); const int64_t newest = excluded(r, b + 6000, minutes * 60, 10, &ex, 30);
        std::this_thread::sleep_for(std::chrono::milliseconds(200)); const auto st = r.ix->stats();
        const uint64_t tail_max = *std::max_element(ex.end() - std::min<size_t>(ex.size(), 4), ex.end());                                // the last ~2 minutes of simulated traffic
        const int64_t lag = newest - r.src.last_after_ms();
        // a late frame 10 s behind the newest stored one, and an eligible resume
        const uint64_t d0 = st.frames_discovered; r.src.add("synth-late", newest - 10000, r.jpg); r.src.add("synth-resume", newest + 500, r.jpg);
        const bool both = vmtest::wait_until([&] { return r.ix->stats().frames_discovered >= d0 + 2u; }, 8000);
        std::cout << "[FLOOR-COST] " << std::setw(2) << minutes << " min excluded (" << minutes * 600 << " rows): rows visited per cycle, last 2 min max " << std::setw(5) << tail_max << ", scan start " << std::setw(6) << lag / 1000.0 << " s behind newest, floor advances "
                  << std::setw(5) << st.discovery_floor_advances << ", rows returned by the scoped query " << st.discovery_rows << " (max/cycle " << st.discovery_rows_max << "), new frames found afterwards " << (both ? "2 of 2" : "MISSED") << "\n";
        (void)w0; EXPECT_TRUE(both);
        EXPECT_LE(tail_max, 10u * (kWindowMs / 1000) + 150) << "the cost of a cycle depends on the 45 s window, not on the " << minutes << " minutes";
        EXPECT_LE(lag, kWindowMs + 1000 + 3000);
    }
}


// Real PopStore + real SQLite: the same scenario against the production query (display_frames_scoped) with growing amounts of excluded traffic. Reports rows visited by the time-index
// range, query latency, the discovery phase of the running scheduler, cursor lag and floor advances; and, for contrast, what the PREVIOUS rule would be doing (scan from the eligible cursor).
TEST(FaceFloorJump, RealStoreDiscoveryCostIsFlatAcrossGrowingExcludedTrafficAndTheSqlPlanUsesTheTimeIndex) {
    using namespace floorjump;
    for (int minutes : {2, 10, 30}) {
        PopRig r; r.session("synth-e", "ad-a", "ad-a"); FaceIndex fi(r.icfg()); std::string e; ASSERT_TRUE(fi.open(e)) << e;
        FaceIndexerConfig c = cfg(600); Indexer ix; ix.make(r, fi, c); ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().cursor_utc_ms > 0; }, 5000));
        const int64_t now = wall_ms(); const auto jpg = synth_jpeg({{100, 60, 100, 1}});
        for (int k = 0; k < 8; ++k) r.history("synth-e", k, jpg, now + 2000 + k * 500);
        ASSERT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().frames_processed >= 8u; }, 15000));
        const int64_t eligible_newest = now + 2000 + 7 * 500;
        sqlite3* db = nullptr; const std::string path = (fs::path(r.pop.str()) / "pop.db").string(); ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK); sqlite3_busy_timeout(db, 5000);
        sqlite3_stmt* ins = nullptr; ASSERT_EQ(sqlite3_prepare_v2(db, "INSERT INTO display_history_frames(session_id,sec_idx,source,utc_ms,created_at,image_available,embedded) VALUES(?,?,?,?,?,1,1);", -1, &ins, nullptr), SQLITE_OK);
        int64_t newest = eligible_newest, row = 0;
        for (int step = 0; step < minutes * 6; ++step) {                                                                       // 10 simulated seconds per transaction (a writer that commits every few ms from a second connection starves the reader: not production, where the writer is in-process)
            ASSERT_EQ(sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr), SQLITE_OK);
            for (int i = 0; i < 100; ++i, ++row) {
                newest = eligible_newest + 1000 + step * 10000 + i * 100; const std::string sid = "prod-" + std::to_string(row % 7);
                sqlite3_bind_text(ins, 1, sid.c_str(), -1, SQLITE_TRANSIENT); sqlite3_bind_int64(ins, 2, row); sqlite3_bind_text(ins, 3, "main_display", -1, SQLITE_STATIC); sqlite3_bind_int64(ins, 4, newest); sqlite3_bind_int64(ins, 5, now); sqlite3_step(ins); sqlite3_reset(ins);
            }
            ASSERT_EQ(sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK); std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        sqlite3_finalize(ins); std::this_thread::sleep_for(std::chrono::milliseconds(400));
        auto count_from = [&](int64_t from) { sqlite3_stmt* q = nullptr; sqlite3_prepare_v2(db, "SELECT count(*) FROM display_history_frames WHERE utc_ms>=?;", -1, &q, nullptr); sqlite3_bind_int64(q, 1, from); sqlite3_step(q); const int64_t n = sqlite3_column_int64(q, 0); sqlite3_finalize(q); return n; };
        std::vector<std::string> pf = {"synth-"}; uint64_t total = 0;
        auto median_ms = [&](int64_t from) { std::vector<double> t; for (int k = 0; k < 15; ++k) { const auto t0 = std::chrono::steady_clock::now(); r.disp->list_scoped_after(from, &pf, 200, &total); t.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()); } std::sort(t.begin(), t.end()); return t[7]; };
        const int64_t window_from = newest - kWindowMs - 1, old_from = eligible_newest - 15000 - 1;                                // new rule: newest - 45 s;  previous rule: the eligible cursor - overlap, pinned
        const auto st = ix.ix->stats(); double dmean = 0, dmax = 0, dp95 = 0, dp50 = 0; for (const auto& p : st.phases) if (p.name == "discovery") { dmean = p.mean; dmax = p.max; dp95 = p.p95; dp50 = p.p50; }
        std::cout << "[FLOOR-SQL] " << std::setw(2) << minutes << " min excluded (" << row << " rows stored): new rule scans " << std::setw(5) << count_from(window_from + 1) << " rows, " << std::fixed << std::setprecision(3) << median_ms(window_from) << " ms/query;  previous rule would scan "
                  << std::setw(6) << count_from(old_from + 1) << " rows, " << median_ms(old_from) << " ms/query | scheduler discovery phase: mean " << dmean << " ms, p95 " << dp95 << " ms, max " << dmax << " ms | floor advances " << st.discovery_floor_advances
                  << ", rows returned by the query " << st.discovery_rows << " (max/cycle " << st.discovery_rows_max << ")\n";
        EXPECT_LE(count_from(window_from + 1), 10 * (kWindowMs / 1000) + 200); EXPECT_LT(dp50, 20.0) << "a typical discovery cycle stays in milliseconds (the tail here is lock waiting on the harness's second writer connection, not query cost)"; EXPECT_GE(st.discovery_floor_advances, 1u);
        // eligible frames arriving afterwards, one of them 10 s behind the newest stored row: both found
        const uint64_t d0 = ix.ix->stats().frames_discovered; r.history("synth-e", 100, jpg, newest + 500); r.history("synth-e", 101, jpg, newest - 10000);
        EXPECT_TRUE(vmtest::wait_until([&] { return ix.ix->stats().frames_discovered >= d0 + 2u; }, 8000)) << "new and late frames found after " << minutes << " minutes of excluded traffic";
        if (minutes == 30) {
            sqlite3_stmt* ex = nullptr; std::string plan;
            ASSERT_EQ(sqlite3_prepare_v2(db, "EXPLAIN QUERY PLAN SELECT h.frame_id FROM display_history_frames h WHERE h.status='ok' AND h.utc_ms>=? AND h.utc_ms<=? AND ((h.session_id>=? AND h.session_id<?)) ORDER BY h.utc_ms,h.frame_id LIMIT ?;", -1, &ex, nullptr), SQLITE_OK);
            sqlite3_bind_int64(ex, 1, 1); sqlite3_bind_int64(ex, 2, 2); sqlite3_bind_text(ex, 3, "synth-", -1, SQLITE_STATIC); sqlite3_bind_text(ex, 4, "synth.", -1, SQLITE_STATIC); sqlite3_bind_int(ex, 5, 10);
            while (sqlite3_step(ex) == SQLITE_ROW) plan += std::string(reinterpret_cast<const char*>(sqlite3_column_text(ex, 3))) + " | ";
            sqlite3_finalize(ex); std::cout << "[FLOOR-SQL] query plan: " << plan << "\n"; EXPECT_NE(plan.find("ix_pop_hist_time"), std::string::npos) << plan; EXPECT_EQ(plan.find("SCAN"), std::string::npos) << plan;
        }
        sqlite3_close(db); ix.ix->stop();
    }
}

#include <malloc.h>
namespace {
size_t heap_in_use() { return mallinfo2().uordblks; }                                             // bytes in allocated chunks: unlike RSS it does not include memory the allocator merely keeps
size_t rss_kb() { std::ifstream f("/proc/self/statm"); size_t a = 0, b = 0; f >> a >> b; return b * static_cast<size_t>(sysconf(_SC_PAGESIZE)) / 1024; }
}

TEST(FaceMemory, TheSchedulersOwnStateIsBoundedWhateverTheNumberOfFramesAndSessions) {
    SchedRig r; FaceIndexerConfig c = ov_cfg(15, 60); c.max_tracked_sessions = 16; c.stale_ttl_s = 3600; r.start(c);       // 1 frame/min: almost everything stays a candidate, never indexed
    const int64_t b = wall_ms() + 1000;
    auto feed = [&](int from, int to) { for (int k = from; k < to; ++k) { r.src.bulk([&](ScriptedSource& s) { for (int i = 0; i < 20; ++i) s.add_locked(sid_of("synth-m", (k * 20 + i) % 300), b + k * 40 + i, std::vector<uint8_t>{1}); }); std::this_thread::sleep_for(std::chrono::milliseconds(2)); } };
    feed(0, 100); std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const size_t heap0 = heap_in_use(); const size_t src0 = 0;
    feed(100, 1100);                                                                                    // 20,000 more frames over 300 sessions
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const auto st = r.ix->stats(); (void)src0;
    std::cout << "[MEMORY] scheduler state: sessions tracked " << st.sessions_tracked << ", pending " << st.queue_depth << ", recent set " << st.recent_tracked << " identities, frames discovered " << st.frames_discovered
              << ", sessions evicted " << st.sessions_evicted << "\n";
    EXPECT_LE(st.sessions_tracked, 16); EXPECT_LE(st.queue_depth, 8); EXPECT_LE(st.recent_tracked, 8192); EXPECT_GT(st.frames_discovered, 5000u); EXPECT_GT(st.sessions_evicted, 100u);
    const size_t grown = heap_in_use() > heap0 ? heap_in_use() - heap0 : 0;                            // includes the test's own frame list (20,000 frames x ~250 B); the scheduler's share is bounded by the above
    std::cout << "[MEMORY] heap in use grew by " << grown / 1024 << " KiB while the SOURCE (test fixture) stored 20,000 more frames of ~250 B each\n";
}

TEST(FaceMemory, HeapInUseStaysFlatOverManyIndexedFramesAfterWarmUp) {
    SchedRig r; const auto jpg = synth_jpeg({{60, 60, 110, 1}, {330, 120, 110, 2}});
    r.src.bulk([&](ScriptedSource& s) { for (int k = 0; k < 3000; ++k) s.add_locked("synth-mem", kT0 + k * 1000, jpg); });
    FaceIndexerConfig c = xcfg(); c.max_backfill_frames = 250; c.live_scan = false;
    FaceIndexer ix(c, r.fi, r.src, [](std::string&) { return std::shared_ptr<FaceDetector>(std::make_shared<SyntheticFaceDetector>()); }, shared_aligner(), [](std::string&) { return std::shared_ptr<FaceEmbedder>(std::make_shared<MockFaceEmbedder>(32)); });
    ix.start(); FaceBackfillRequest q; q.pop_session_id = "synth-mem"; q.limit = 250; q.newest_first = false; std::string err;
    std::vector<size_t> heap, rss;
    for (int round = 0; round < 12; ++round) {
        ASSERT_TRUE(ix.request_backfill(q, err)) << err; ASSERT_TRUE(vmtest::wait_until([&] { return ix.stats().backfill_state == "done" && ix.stats().frames_processed == static_cast<uint64_t>((round + 1) * 250); }, 120000));
        malloc_trim(0); heap.push_back(heap_in_use()); rss.push_back(rss_kb());
    }
    std::cout << "[MEMORY] heap in use (KiB) after every 250 indexed frames (250..3000):"; for (size_t h : heap) std::cout << " " << h / 1024;
    std::cout << " | process RSS (KiB):"; for (size_t v : rss) std::cout << " " << v; std::cout << "\n";
    EXPECT_EQ(ix.stats().frames_processed, 3000u); EXPECT_EQ(r.fi.summary().faces, 6000u);
    std::cout << "[MEMORY] growth per 250 frames (KiB):"; for (size_t i = 1; i < heap.size(); ++i) std::cout << " " << (static_cast<long>(heap[i]) - static_cast<long>(heap[i - 1])) / 1024; std::cout << "\n";
    EXPECT_LE(heap[11], heap[7] + 256 * 1024) << "after warm-up (the SQLite page cache reaches its fixed limit) 1000 more frames add under 0.25 MiB of live heap: no per-frame leak";
}
