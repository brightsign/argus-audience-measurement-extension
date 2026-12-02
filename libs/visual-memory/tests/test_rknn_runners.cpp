// Host tests of the REAL runner classes (src/tools/face_models_rknn.cpp) against a stub RKNN runtime (no NPU, no real weights: the "model files" are arbitrary bytes).
// What they prove: the SHA-256 approval gate runs BEFORE rknn_init, tensor-shape mismatches are refused and the context destroyed, the NPU core is pinned,
// outputs are matched by element count, and a wrong-size input never reaches rknn_run. They do NOT test detection or embedding quality.
#include "rknn_api.h"
#include "tools/face_models_rknn.h"
#include "visualmemory/face_models.h"

#include <gtest/gtest.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// ---- stub runtime ---------------------------------------------------------------------------------------------------------------------------------
namespace {
struct Stub {
    int init_calls = 0, destroy_calls = 0, run_calls = 0, core_calls = 0; rknn_core_mask last_core = RKNN_NPU_CORE_AUTO;
    uint32_t n_in = 1, n_out = 3; uint32_t in_elems = 320 * 320 * 3; rknn_tensor_format in_fmt = RKNN_TENSOR_NHWC; std::vector<uint32_t> out_elems = {16800, 8400, 42000};
    int init_rc = RKNN_SUCC;
    void reset() { *this = Stub(); }
} g;
}
extern "C" {
int rknn_init(rknn_context* c, void*, uint32_t, uint32_t, rknn_init_extend*) { ++g.init_calls; if (g.init_rc != RKNN_SUCC) return g.init_rc; *c = 1; return RKNN_SUCC; }
int rknn_destroy(rknn_context) { ++g.destroy_calls; return RKNN_SUCC; }
int rknn_set_core_mask(rknn_context, rknn_core_mask m) { ++g.core_calls; g.last_core = m; return RKNN_SUCC; }
int rknn_query(rknn_context, rknn_query_cmd cmd, void* info, uint32_t) {
    if (cmd == RKNN_QUERY_IN_OUT_NUM) { auto* io = static_cast<rknn_input_output_num*>(info); io->n_input = g.n_in; io->n_output = g.n_out; return RKNN_SUCC; }
    auto* a = static_cast<rknn_tensor_attr*>(info);
    if (cmd == RKNN_QUERY_INPUT_ATTR) { a->n_elems = g.in_elems; a->fmt = g.in_fmt; return RKNN_SUCC; }
    if (cmd == RKNN_QUERY_OUTPUT_ATTR) { a->n_elems = a->index < g.out_elems.size() ? g.out_elems[a->index] : 0; return RKNN_SUCC; }
    return -1;
}
int rknn_inputs_set(rknn_context, uint32_t, rknn_input*) { return RKNN_SUCC; }
int rknn_run(rknn_context, rknn_run_extend*) { ++g.run_calls; return RKNN_SUCC; }
int rknn_outputs_get(rknn_context, uint32_t n, rknn_output outs[], rknn_output_extend*) {
    for (uint32_t i = 0; i < n; ++i) { outs[i].buf = new float[g.out_elems[outs[i].index]](); outs[i].size = g.out_elems[outs[i].index] * 4; static_cast<float*>(outs[i].buf)[0] = float(outs[i].index) + 0.5f; }
    return RKNN_SUCC;
}
int rknn_outputs_release(rknn_context, uint32_t n, rknn_output outs[]) { for (uint32_t i = 0; i < n; ++i) delete[] static_cast<float*>(outs[i].buf); return RKNN_SUCC; }
}

namespace {
using namespace argus_faces;
struct TmpModel {
    std::string path, sha;
    explicit TmpModel(const std::string& tag) {
        path = std::string("/tmp/vm_rknn_runner_test_") + tag + ".bin";
        std::vector<uint8_t> b(4096); for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<uint8_t>((i * 31 + tag.size()) & 0xff);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), b.size());
        sha = visualmemory::face_model_sha256(b);
    }
    ~TmpModel() { std::remove(path.c_str()); }
};
const std::string kOther(64, 'a');
}

class RknnRunners : public ::testing::Test { protected: void SetUp() override { g.reset(); } };

TEST_F(RknnRunners, UnlistedHashNeverReachesRknnInit) {
    TmpModel m("unlisted");
    RknnRetinaRunner r({m.path, 2, {kOther}});
    EXPECT_FALSE(r.init());
    EXPECT_EQ(g.init_calls, 0);                                   // the approval gate runs before any NPU context exists
    EXPECT_NE(r.last_error().find("not in the approved model list"), std::string::npos);
    RknnSFaceRunner s({m.path, 2, {kOther}});
    EXPECT_FALSE(s.init()); EXPECT_EQ(g.init_calls, 0);
}
TEST_F(RknnRunners, EmptyApprovalListApprovesNothing) {
    TmpModel m("empty");
    RknnRetinaRunner r({m.path, 2, {}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, 0);
}
TEST_F(RknnRunners, MissingFileIsRefusedWithoutInit) {
    RknnRetinaRunner r({"/tmp/vm_rknn_runner_test_does_not_exist.bin", 2, {kOther}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, 0);
}
TEST_F(RknnRunners, ApprovedHashLoadsAndPinsCore2) {
    TmpModel m("ok_retina");
    std::string upper = m.sha; for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));   // hex case does not matter
    RknnRetinaRunner r({m.path, 2, {kOther, upper}});
    ASSERT_TRUE(r.init()) << r.last_error();
    EXPECT_EQ(g.init_calls, 1); EXPECT_EQ(g.core_calls, 1); EXPECT_EQ(g.last_core, RKNN_NPU_CORE_2);
    EXPECT_EQ(r.id().sha256, m.sha);                              // the identity stored in faces.db is the hash of the file actually loaded
}
TEST_F(RknnRunners, RetinaShapeMismatchesAreRefusedAndContextDestroyed) {
    TmpModel m("shape");
    g.in_elems = 640 * 640 * 3; { RknnRetinaRunner r({m.path, 2, {m.sha}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); } g.reset();
    g.in_fmt = RKNN_TENSOR_NCHW; { RknnRetinaRunner r({m.path, 2, {m.sha}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); } g.reset();
    g.n_out = 2; { RknnRetinaRunner r({m.path, 2, {m.sha}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); } g.reset();
    g.out_elems = {16800, 8400, 4200 * 5}; { RknnRetinaRunner r({m.path, 2, {m.sha}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); }
}
TEST_F(RknnRunners, RetinaOutputsAreMatchedByElementCountNotPosition) {
    TmpModel m("order");
    g.out_elems = {42000, 16800, 8400};                           // landms, loc, scores: a different export order
    RknnRetinaRunner r({m.path, 2, {m.sha}}); ASSERT_TRUE(r.init()) << r.last_error();
    std::vector<uint8_t> rgb(320 * 320 * 3, 114); std::vector<float> loc, sc, lm;
    ASSERT_TRUE(r.run(rgb.data(), loc, sc, lm));
    EXPECT_EQ(loc.size(), 16800u); EXPECT_EQ(sc.size(), 8400u); EXPECT_EQ(lm.size(), 42000u);
    EXPECT_FLOAT_EQ(loc[0], 1.5f); EXPECT_FLOAT_EQ(sc[0], 2.5f); EXPECT_FLOAT_EQ(lm[0], 0.5f);     // each vector came from the tensor with the matching size
}
TEST_F(RknnRunners, SFaceAcceptsOnly112x112x3AndReportsDimension) {
    TmpModel m("sface");
    g.n_out = 1; g.in_elems = 112 * 112 * 3; g.out_elems = {128};
    RknnSFaceRunner s({m.path, 2, {m.sha}}); ASSERT_TRUE(s.init()) << s.last_error();
    EXPECT_EQ(s.output_dim(), 128);
    visualmemory::AlignedFace bad; bad.width = 96; bad.height = 96; bad.rgb.assign(96 * 96 * 3, 0);
    std::vector<float> out; EXPECT_FALSE(s.run(bad, out)); EXPECT_EQ(g.run_calls, 0);       // a wrong-size picture never reaches the NPU
    visualmemory::AlignedFace ok; ok.width = 112; ok.height = 112; ok.rgb.assign(112 * 112 * 3, 7);
    ASSERT_TRUE(s.run(ok, out)); EXPECT_EQ(out.size(), 128u); EXPECT_EQ(g.run_calls, 1);
}
TEST_F(RknnRunners, SFaceRejectsWrongInputSizeAndImplausibleOutput) {
    TmpModel m("sface_bad");
    g.n_out = 1; g.in_elems = 128 * 128 * 3; g.out_elems = {128}; { RknnSFaceRunner s({m.path, 2, {m.sha}}); EXPECT_FALSE(s.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); } g.reset();
    g.n_out = 1; g.in_elems = 112 * 112 * 3; g.out_elems = {100000}; { RknnSFaceRunner s({m.path, 2, {m.sha}}); EXPECT_FALSE(s.init()); EXPECT_EQ(g.init_calls, g.destroy_calls); } g.reset();
    g.n_out = 2; g.in_elems = 112 * 112 * 3; g.out_elems = {128, 128}; { RknnSFaceRunner s({m.path, 2, {m.sha}}); EXPECT_FALSE(s.init()); }
}
TEST_F(RknnRunners, RunBeforeInitFails) {
    TmpModel m("noinit");
    RknnRetinaRunner r({m.path, 2, {m.sha}}); std::vector<uint8_t> rgb(320 * 320 * 3); std::vector<float> a, b, c;
    EXPECT_FALSE(r.run(rgb.data(), a, b, c)); EXPECT_EQ(g.run_calls, 0);
}
