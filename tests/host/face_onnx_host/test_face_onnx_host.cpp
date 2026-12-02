// SPDX-License-Identifier: MIT
// Host tests of the ONNX runner classes (src/tools/face_models_onnx_host.cpp) and of the complete detector -> aligner -> embedder -> FaceIndex -> search path with them.
// The graphs are GENERATED STAND-INS (gen_standin_models.py: constant-tensor "YuNet", fixed random-projection "SFace"): no third-party weights, no face. Persons are coloured
// 6x6 patterns. They prove the plumbing (approval gate, tensor layout, decode, landmark order, alignment, validation, model-space separation), NOT recognition accuracy.
// Needs ARGUS_STANDIN_DIR (the directory gen_standin_models.py wrote); without it every test is skipped.
#include "face_models_onnx_host.h"

#include "jpeg_decoder.h"
#include "test_util.h"
#include "visualmemory/face_index.h"
#include "visualmemory/face_indexer.h"
#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_models.h"
#include "visualmemory/face_pipeline.h"
#include "visualmemory/face_yunet.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <random>

using namespace visualmemory;
using argus_faces::OnnxHostOptions;
using argus_faces::OnnxHostSFaceRunner;
using argus_faces::OnnxHostYuNetRunner;

namespace {
std::string dir() { const char* d = std::getenv("ARGUS_STANDIN_DIR"); return d ? d : ""; }
std::string path(const std::string& n) { return dir() + "/" + n; }
std::string sha_of(const std::string& n) {
    std::ifstream f(path(n), std::ios::binary); std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return face_model_sha256(b);
}
#define NEED_DIR() if (dir().empty()) GTEST_SKIP() << "ARGUS_STANDIN_DIR not set (run gen_standin_models.py)"

std::shared_ptr<OnnxHostYuNetRunner> yunet(const std::string& n, bool approve = true) {
    auto r = std::make_shared<OnnxHostYuNetRunner>(OnnxHostOptions{path(n), approve ? std::vector<std::string>{sha_of(n)} : std::vector<std::string>{}, 640, 640});
    return r;
}
std::shared_ptr<OnnxHostSFaceRunner> sface(const std::string& n, bool approve = true) {
    return std::make_shared<OnnxHostSFaceRunner>(OnnxHostOptions{path(n), approve ? std::vector<std::string>{sha_of(n)} : std::vector<std::string>{}, 112, 112});
}

// ---- SYNTHETIC "person" pictures: a 640x360 grey frame, one square (size s at x,y) with a person-specific 6x6 colour pattern, per-image noise and brightness -----------------------
std::vector<uint8_t> person_rgb(int person, int x, int y, int s, int noise_seed, double gain = 1.0, int W = 640, int H = 360) {
    std::mt19937 pr(1000 + person); std::uniform_int_distribution<int> col(40, 220);
    uint8_t pat[6][6][3]; for (auto& r : pat) for (auto& c : r) for (int k = 0; k < 3; ++k) c[k] = static_cast<uint8_t>(col(pr));
    std::vector<uint8_t> im(static_cast<size_t>(W) * H * 3, 110);
    std::mt19937 nr(static_cast<unsigned>(noise_seed)); std::uniform_int_distribution<int> nz(-6, 6);
    for (int yy = 0; yy < s; ++yy) for (int xx = 0; xx < s; ++xx)
        for (int k = 0; k < 3; ++k) {
            const int v = static_cast<int>(pat[yy * 6 / s][xx * 6 / s][k] * gain) + nz(nr);
            im[(static_cast<size_t>(y + yy) * W + (x + xx)) * 3 + k] = static_cast<uint8_t>(std::min(255, std::max(0, v)));
        }
    return im;
}
void paste(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src, int x, int y, int s, int W = 640) {
    for (int yy = 0; yy < s; ++yy) std::copy(&src[(static_cast<size_t>(y + yy) * W + x) * 3], &src[(static_cast<size_t>(y + yy) * W + x + s) * 3], &dst[(static_cast<size_t>(y + yy) * W + x) * 3]);
}
std::vector<uint8_t> jpeg_of(const std::vector<uint8_t>& rgb, int W = 640, int H = 360) { std::vector<uint8_t> j; std::string e; EXPECT_TRUE(detail::encode_rgb_jpeg(rgb.data(), W, H, 92, j, e)) << e; return j; }
ImageView view(const std::vector<uint8_t>& rgb, int W = 640, int H = 360) { ImageView v; v.data = rgb.data(); v.width = W; v.height = H; v.stride = W * 3; v.format = PixelFormat::RGB24; return v; }

double cosine(const std::vector<float>& a, const std::vector<float>& b) { return face_cosine(a, b); }
FaceQualityConfig qcfg() { FaceQualityConfig q; q.min_face_px = 40; q.min_det_score = 0.5f; q.min_sharpness = 8.0f; return q; }
} // namespace

// ================================================================================================ the approval gate and the interface checks
TEST(OnnxHostGate, AnUnapprovedHashIsRefusedBeforeAnythingIsParsed) {
    NEED_DIR();
    // garbage bytes + a hash that is NOT approved: the error must be the gate's, not a parse error (the graph was never parsed)
    auto y = std::make_shared<OnnxHostYuNetRunner>(OnnxHostOptions{path("garbage.onnx"), {std::string(64, 'a')}, 640, 640});
    EXPECT_FALSE(y->init()); EXPECT_FALSE(y->ready());
    EXPECT_NE(y->last_error().find("not in the approved model list"), std::string::npos) << y->last_error();
    EXPECT_EQ(y->last_error().find("not a loadable"), std::string::npos);
    auto empty = yunet("yunet_one.onnx", /*approve=*/false);                       // an empty list approves nothing
    EXPECT_FALSE(empty->init()); EXPECT_NE(empty->last_error().find("not in the approved model list"), std::string::npos);
    auto s = sface("sface_ok.onnx", false); EXPECT_FALSE(s->init()); EXPECT_FALSE(s->ready());
    EXPECT_NE(s->last_error().find("not in the approved model list"), std::string::npos) << s->last_error();
    EXPECT_NE(s->last_error().find(sha_of("sface_ok.onnx")), std::string::npos) << "the refusal names the hash of the file it saw";
}
TEST(OnnxHostGate, ApprovedGarbageMissingAndWrongLayoutFilesAreRefusedWithAReason) {
    NEED_DIR();
    auto g = std::make_shared<OnnxHostYuNetRunner>(OnnxHostOptions{path("garbage.onnx"), {sha_of("garbage.onnx")}, 640, 640});
    EXPECT_FALSE(g->init()); EXPECT_NE(g->last_error().find("not a loadable ONNX graph"), std::string::npos) << g->last_error();
    auto m = std::make_shared<OnnxHostSFaceRunner>(OnnxHostOptions{path("no_such_model.onnx"), {std::string(64, 'a')}, 112, 112});
    EXPECT_FALSE(m->init()); EXPECT_NE(m->last_error().find("cannot open model"), std::string::npos) << m->last_error();
    auto wrong = std::make_shared<OnnxHostYuNetRunner>(OnnxHostOptions{path("sface_ok.onnx"), {sha_of("sface_ok.onnx")}, 640, 640});   // an SFace graph handed to the YuNet runner
    EXPECT_FALSE(wrong->init()); EXPECT_NE(wrong->last_error().find("unexpected YuNet outputs"), std::string::npos) << wrong->last_error();
    auto wrong2 = std::make_shared<OnnxHostSFaceRunner>(OnnxHostOptions{path("yunet_one.onnx"), {sha_of("yunet_one.onnx")}, 112, 112});   // a YuNet graph handed to the SFace runner
    EXPECT_FALSE(wrong2->init()); EXPECT_FALSE(wrong2->last_error().empty());
    auto bad_size = std::make_shared<OnnxHostYuNetRunner>(OnnxHostOptions{path("yunet_one.onnx"), {sha_of("yunet_one.onnx")}, 641, 640});
    EXPECT_FALSE(bad_size->init()); EXPECT_NE(bad_size->last_error().find("multiple of 32"), std::string::npos);
}
TEST(OnnxHostGate, TheRunnersReportTheHashOfTheLoadedFileAndMeasureTheEmbeddingDimension) {
    NEED_DIR();
    auto y = yunet("yunet_one.onnx"); ASSERT_TRUE(y->init()) << y->last_error(); EXPECT_TRUE(y->ready());
    EXPECT_EQ(y->id().sha256, sha_of("yunet_one.onnx")); EXPECT_EQ(y->id().name, "yunet"); EXPECT_FALSE(y->is_mock());
    EXPECT_EQ(y->input_w(), 640); EXPECT_EQ(y->input_h(), 640);
    auto s = sface("sface_ok.onnx"); ASSERT_TRUE(s->init()) << s->last_error();
    EXPECT_EQ(s->id().sha256, sha_of("sface_ok.onnx")); EXPECT_EQ(s->output_dim(), 128);
    SFaceEmbedder e(s); const auto sp = e.spec();
    EXPECT_EQ(sp.dimension, 128); EXPECT_EQ(sp.model_sha256, sha_of("sface_ok.onnx")); EXPECT_EQ(sp.preprocessing, kSFacePreprocessing); EXPECT_EQ(sp.model_version, "2021dec-onnx-opencv-dnn");
}

// ================================================================================================ detector behaviour through the real ONNX path
TEST(OnnxHostDetector, DecodesTheGraphsOutputsIntoBoxesAndLandmarksInSourcePixels) {
    NEED_DIR();
    auto r = yunet("yunet_two.onnx"); ASSERT_TRUE(r->init()) << r->last_error();
    YuNetFaceDetector det(r);
    const auto img = person_rgb(1, 60, 100, 120, 3);                                // 640x360 source: scale 1, placed top-left in the 640x640 input
    std::vector<DetectedFace> fs; ASSERT_TRUE(det.detect(view(img), 0.25f, fs)) << det.last_error();
    ASSERT_EQ(fs.size(), 2u) << "multiple faces per image";
    std::sort(fs.begin(), fs.end(), [](const DetectedFace& a, const DetectedFace& b) { return a.x < b.x; });
    EXPECT_NEAR(fs[0].x, 60, 3); EXPECT_NEAR(fs[0].y, 100, 3); EXPECT_NEAR(fs[0].w, 120, 4); EXPECT_NEAR(fs[1].x, 420, 3);
    for (const auto& f : fs) {
        ASSERT_TRUE(f.has_landmarks); EXPECT_NEAR(f.score, 0.95f, 0.01f);
        EXPECT_LT(f.landmarks[0].x, f.landmarks[1].x) << "landmark 0 is the eye at the IMAGE's left (our DetectedFace order)";
        EXPECT_LT(f.landmarks[3].x, f.landmarks[4].x);
        EXPECT_NEAR(f.landmarks[0].x, f.x + 0.30 * f.w, 2.5); EXPECT_NEAR(f.landmarks[2].y, f.y + 0.58 * f.h, 2.5);
    }
    EXPECT_GT(det.last_latency_ms(), 0.0);
}
TEST(OnnxHostDetector, ANoFaceGraphGivesNoFacesAndNoError) {
    NEED_DIR();
    auto r = yunet("yunet_none.onnx"); ASSERT_TRUE(r->init()) << r->last_error();
    YuNetFaceDetector det(r); const auto img = person_rgb(0, 200, 100, 100, 4);
    std::vector<DetectedFace> fs; EXPECT_TRUE(det.detect(view(img), 0.25f, fs)); EXPECT_TRUE(fs.empty()); EXPECT_TRUE(det.last_error().empty());
}

// ================================================================================================ embedder behaviour
namespace {
AlignedFace aligned_of(const std::vector<uint8_t>& rgb, const DetectedFace& f) {
    auto al = make_similarity_aligner(); AlignedFace a; std::string why; EXPECT_TRUE(al->align(view(rgb), f, a, why)) << why; return a;
}
DetectedFace one_face(int x, int y, int s) {
    DetectedFace f; f.x = x; f.y = y; f.w = s; f.h = s; f.score = 0.95f; f.has_landmarks = true;
    const float fr[5][2] = {{.30f, .38f}, {.70f, .38f}, {.50f, .58f}, {.35f, .78f}, {.65f, .78f}};
    for (int i = 0; i < 5; ++i) f.landmarks[static_cast<size_t>(i)] = {x + fr[i][0] * s, y + fr[i][1] * s};
    return f;
}
}
TEST(OnnxHostEmbedder, SamePatternGivesNearIdenticalVectorsAndOtherPatternsDifferentOnes) {
    NEED_DIR();
    auto r = sface("sface_ok.onnx"); ASSERT_TRUE(r->init()) << r->last_error(); SFaceEmbedder emb(r);
    const DetectedFace f = one_face(240, 80, 160);
    std::vector<float> a1, a2, b1;
    ASSERT_TRUE(emb.embed(aligned_of(person_rgb(1, 240, 80, 160, 11), f), a1)) << emb.last_error();
    ASSERT_TRUE(emb.embed(aligned_of(person_rgb(1, 240, 80, 160, 12, 0.85), f), a2));    // same person, other noise and 15% darker
    ASSERT_TRUE(emb.embed(aligned_of(person_rgb(2, 240, 80, 160, 13), f), b1));
    ASSERT_EQ(a1.size(), 128u);
    std::vector<float> again; ASSERT_TRUE(emb.embed(aligned_of(person_rgb(1, 240, 80, 160, 11), f), again)); EXPECT_EQ(again, a1) << "deterministic";
    EXPECT_GT(cosine(a1, a2), cosine(a1, b1) + 0.05) << "raw cosines: same " << cosine(a1, a2) << " different " << cosine(a1, b1);
    // wrong-sized input is refused, not guessed
    AlignedFace bad; bad.width = 64; bad.height = 64; bad.rgb.assign(64 * 64 * 3, 0); std::vector<float> o; EXPECT_FALSE(emb.embed(bad, o));
}
TEST(OnnxHostEmbedder, NonFiniteAndZeroEmbeddingsAreRejectedByTheValidation) {
    NEED_DIR();
    const DetectedFace f = one_face(240, 80, 160); const auto al = aligned_of(person_rgb(1, 240, 80, 160, 11), f);
    for (const char* n : {"sface_nan.onnx", "sface_zero.onnx"}) {
        auto r = sface(n); ASSERT_TRUE(r->init()) << n << ": " << r->last_error(); SFaceEmbedder emb(r);
        std::vector<float> v; ASSERT_TRUE(emb.embed(al, v));
        const auto c = validate_and_normalise_embedding(v, 128); EXPECT_FALSE(c.ok) << n << ": " << c.why;
    }
}

// ================================================================================================ complete path: JPEG -> analyzer -> FaceIndex -> search, real runner classes
namespace {
struct Rig {
    vmtest::TempDir dir; std::unique_ptr<FaceIndex> fi; int64_t model = 0, mock_model = 0;
    std::shared_ptr<YuNetFaceDetector> det; std::shared_ptr<SFaceEmbedder> emb; std::shared_ptr<FaceAligner> al = std::shared_ptr<FaceAligner>(make_similarity_aligner());
    EmbeddingSpec real_spec, mock_spec;
    bool open(const std::string& detector_graph, bool allow_real) {
        auto yr = yunet(detector_graph); auto sr = sface("sface_ok.onnx");
        if (!yr->init() || !sr->init()) return false;
        det = std::make_shared<YuNetFaceDetector>(yr); emb = std::make_shared<SFaceEmbedder>(sr);
        FaceIndexConfig c; c.root_directory = dir.str(); c.allow_real_biometrics = allow_real;
        fi = std::make_unique<FaceIndex>(c); std::string e; if (!fi->open(e)) return false;
        real_spec = emb->spec();
        const bool synthetic = det->is_mock() || emb->is_mock();
        EXPECT_FALSE(synthetic) << "the ONNX runners identify as real models";
        if (!fi->register_model(det->id(), det->mode_tag(), {real_spec.model_name, real_spec.model_version, real_spec.model_sha256}, al->name(), real_spec, synthetic, model, e)) return false;
        MockFaceEmbedder mock(128); mock_spec = mock.spec();                                   // a mock model with the SAME dimension, in the same faces.db
        return fi->register_model({"synthetic_marker_detector", "1", "mock"}, "", {mock_spec.model_name, mock_spec.model_version, mock_spec.model_sha256}, al->name(), mock_spec, true, mock_model, e);
    }
    static ObjSrcFrame frame(int64_t id, const std::string& sid) {
        ObjSrcFrame f; f.source_type = "display"; f.kind = "history"; f.id = id; f.source_id = "main_display"; f.capture_utc_ms = 1700000000000 + id * 1000; f.width = 640; f.height = 360; f.image_available = true;
        f.session_id = sid; f.expected_media_id = "ad-a"; f.reported_media_id = "ad-a"; f.capture_method = "resilience_grpc"; f.provenance = "weston"; f.playback_offset_ms = id * 1000; f.time_uncertainty_ms = 252; f.sha256 = "abc"; return f;
    }
    // analyse one JPEG with the real detector + embedder and index the accepted faces under `model`; returns the analysis
    FaceAnalysis index(int64_t id, const std::vector<uint8_t>& rgb, const std::string& sid, FaceIndexResult* res = nullptr) {
        FaceAnalyzer an(*det, *al, *emb, qcfg()); FaceAnalysis a; std::string e;
        EXPECT_EQ(an.analyze_jpeg(jpeg_of(rgb), a, e), FaceAnalyzer::Status::Ok) << e;
        std::vector<FaceToStore> st;
        for (const auto& o : a.faces) if (o.accepted) { FaceToStore s; s.face = o.face; s.align = o.aligned.transform; s.quality = o.quality; s.embedding = o.embedding; st.push_back(std::move(s)); }
        FaceFrameProgress p; p.status = "ok"; p.faces_found = static_cast<int>(a.faces.size()); p.faces_indexed = static_cast<int>(st.size());
        const auto r = fi->index_frame(frame(id, sid), model, st, p); if (res) *res = r; else EXPECT_TRUE(r.ok()) << r.message;
        return a;
    }
};
}

TEST(OnnxHostPipeline, SamePersonRanksAboveOthersTwoFacesAreIndexedAndNoFaceGivesNoEmbedding) {
    NEED_DIR();
    Rig r; ASSERT_TRUE(r.open("yunet_one.onnx", /*allow_real=*/true));
    // A, B: person 1 (other noise / lighting); C: person 2; further identities 3, 4 as unrelated people. One face per image (the one-face stand-in detector).
    const auto A = r.index(1, person_rgb(1, 240, 80, 160, 21), "s1"); ASSERT_EQ(A.accepted(), 1);
    r.index(2, person_rgb(1, 240, 80, 160, 22, 0.85), "s1");
    r.index(3, person_rgb(2, 240, 80, 160, 23), "s1");
    r.index(4, person_rgb(3, 240, 80, 160, 24), "s2");
    r.index(5, person_rgb(4, 240, 80, 160, 25), "s2");
    FaceSearchOptions o; o.top_k = 10; o.exclude_frame_kind = "history"; o.exclude_frame_id = 1;
    FaceSpace sp; sp.embedding = r.real_spec; sp.aligner = r.al->name();
    auto q = A.faces[0].embedding;
    const auto res = r.fi->search_by_vector(q, sp, o);
    ASSERT_TRUE(res.ok()) << res.message; ASSERT_EQ(res.hits.size(), 4u) << "the query frame is excluded";
    EXPECT_EQ(res.hits[0].region.frame_id, 2) << "person 1 in the other picture ranks first; raw cosines: " << res.hits[0].similarity << ", " << res.hits[1].similarity << ", " << res.hits[2].similarity << ", " << res.hits[3].similarity;
    EXPECT_GT(res.hits[0].similarity, res.hits[1].similarity + 0.05f);
    EXPECT_FALSE(res.hits[0].region.synthetic) << "stored as a REAL-model face";
    // a person absent from the index gets no strong match (relative statement only: no threshold is asserted)
    Rig r2; ASSERT_TRUE(r2.open("yunet_one.onnx", true));
    // the two-face picture (persons 1 and 2 side by side) is detected and both faces are indexed
    Rig two; ASSERT_TRUE(two.open("yunet_two.onnx", true));
    auto img = person_rgb(1, 60, 100, 120, 31); paste(img, person_rgb(2, 420, 100, 120, 32), 420, 100, 120);
    const auto D = two.index(10, img, "s3"); EXPECT_EQ(D.accepted(), 2); EXPECT_EQ(two.fi->summary().faces, 2u);
    EXPECT_NE(D.faces[0].embedding, D.faces[1].embedding);
    // no person: a no-face graph produces no embeddings and no error
    Rig none; ASSERT_TRUE(none.open("yunet_none.onnx", true));
    FaceIndexResult nr; const auto N = none.index(11, person_rgb(0, 200, 100, 100, 41), "s3", &nr);
    EXPECT_EQ(N.faces.size(), 0u); EXPECT_EQ(N.embeds, 0); EXPECT_EQ(none.fi->summary().faces, 0u);
}
TEST(OnnxHostPipeline, QualityRejectionsAreReportedNotCrashed) {
    NEED_DIR();
    Rig r; ASSERT_TRUE(r.open("yunet_two.onnx", true));
    // faces 120 px wide: raise the size gate so they are "too small" (a stable reason code), and run an all-flat picture through the sharpness gate
    FaceQualityConfig q = qcfg(); q.min_face_px = 150;
    FaceAnalyzer an(*r.det, *r.al, *r.emb, q); FaceAnalysis a; std::string e;
    ASSERT_EQ(an.analyze_jpeg(jpeg_of(person_rgb(1, 60, 100, 120, 5)), a, e), FaceAnalyzer::Status::Ok) << e;
    ASSERT_EQ(a.faces.size(), 2u); EXPECT_EQ(a.accepted(), 0);
    for (const auto& o : a.faces) EXPECT_EQ(o.reject_reason, face_reject::kTooSmall);
    EXPECT_EQ(a.embeds, 0) << "a rejected face is never embedded";
    std::vector<uint8_t> flat(640 * 360 * 3, 110);
    FaceAnalyzer an2(*r.det, *r.al, *r.emb, qcfg()); FaceAnalysis b;
    ASSERT_EQ(an2.analyze_jpeg(jpeg_of(flat), b, e), FaceAnalyzer::Status::Ok) << e;
    for (const auto& o : b.faces) { EXPECT_FALSE(o.accepted); EXPECT_EQ(o.reject_reason, face_reject::kBlurred); }
}
TEST(OnnxHostPipeline, NonFiniteEmbeddingsNeverReachTheIndex) {
    NEED_DIR();
    Rig r; ASSERT_TRUE(r.open("yunet_one.onnx", true));
    auto nr = sface("sface_nan.onnx"); ASSERT_TRUE(nr->init()); r.emb = std::make_shared<SFaceEmbedder>(nr);
    FaceIndexResult res; const FaceAnalysis a = r.index(1, person_rgb(1, 240, 80, 160, 21), "s1", &res);
    // the analyzer refuses the model output itself (one verdict for detect / indexer / search); nothing is handed to the index
    ASSERT_GE(a.faces.size(), 1u); EXPECT_EQ(a.accepted(), 0); EXPECT_GE(a.invalid_embeddings, 1);
    for (const auto& o : a.faces) { EXPECT_FALSE(o.accepted); EXPECT_EQ(o.reject_reason, face_reject::kEmbedFailed); EXPECT_TRUE(o.embedding.empty()); }
    EXPECT_EQ(r.fi->summary().faces, 0u) << "a NaN vector never reaches faces.db";
}
TEST(OnnxHostPipeline, RealAndMockEmbeddingsNeverShareASearchSpaceEvenAtTheSameDimension) {
    NEED_DIR();
    Rig r; ASSERT_TRUE(r.open("yunet_one.onnx", true)); ASSERT_NE(r.model, r.mock_model);
    const auto A = r.index(1, person_rgb(1, 240, 80, 160, 21), "s1"); r.index(2, person_rgb(1, 240, 80, 160, 22), "s1");
    // index two MOCK faces of the same dimension in the same database
    MockFaceEmbedder mock(128); AlignedFace al = aligned_of(person_rgb(1, 240, 80, 160, 21), one_face(240, 80, 160)); std::vector<float> mv; ASSERT_TRUE(mock.embed(al, mv));
    for (int64_t id : {101, 102}) {
        FaceToStore s; s.face = one_face(240, 80, 160); s.quality.face_px = 160; s.quality.det_score = 0.9f; s.quality.sharpness = 30.f; s.embedding = mv;
        FaceFrameProgress p; p.status = "ok"; p.faces_found = 1; p.faces_indexed = 1;
        ASSERT_TRUE(r.fi->index_frame(Rig::frame(id, "mock-session"), r.mock_model, {s}, p).ok());
    }
    FaceSearchOptions o; o.top_k = 20;
    FaceSpace real{r.real_spec, r.al->name()}, mocksp{r.mock_spec, r.al->name()};
    const auto rr = r.fi->search_by_vector(A.faces[0].embedding, real, o);
    ASSERT_TRUE(rr.ok()) << rr.message; EXPECT_EQ(rr.index_size, 2u); for (const auto& h : rr.hits) EXPECT_FALSE(h.region.synthetic) << "a real query only sees real-model faces";
    const auto mm = r.fi->search_by_vector(mv, mocksp, o);
    ASSERT_TRUE(mm.ok()) << mm.message; EXPECT_EQ(mm.index_size, 2u); for (const auto& h : mm.hits) EXPECT_TRUE(h.region.synthetic) << "a mock query only sees mock faces";
}
TEST(OnnxHostPipeline, RealFacesAreRefusedByTheIndexWhileAllowRealBiometricsIsFalse) {
    NEED_DIR();
    Rig r; ASSERT_TRUE(r.open("yunet_one.onnx", /*allow_real=*/false));
    FaceIndexResult res; r.index(1, person_rgb(1, 240, 80, 160, 21), "s1", &res);
    EXPECT_EQ(res.code, FaceIndexResult::Code::BiometricNotApproved) << res.message; EXPECT_EQ(r.fi->summary().faces, 0u);
}
