// Host tests of the isolated NPU smoke test's logic (src/tools/face_npu_smoke_*): the comparison core, the YuNet RKNN runner against a STUB runtime and the manifest gates.
// No NPU, no real weights, no face: "model files" are arbitrary bytes, images are generated texture, faces are analytic tensors.
#include "rknn_api.h"
#include "tools/face_npu_smoke_core.h"
#include "tools/face_npu_smoke_rknn.h"

#include <gtest/gtest.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {
struct Stub {
    int init_calls = 0, destroy_calls = 0, run_calls = 0; rknn_core_mask last_core = RKNN_NPU_CORE_AUTO; uint32_t n_in = 1, n_out = 12, in_elems = 640 * 384 * 3;
    bool names = true; int wrong_out = -1;
    void reset() { *this = Stub(); }
} g;
const char* kKind[4] = {"cls", "obj", "bbox", "kps"}; const int kW[4] = {1, 1, 4, 10}; const int kS[3] = {8, 16, 32};
uint32_t out_elems(uint32_t i) { const int k = i / 3, s = i % 3; return static_cast<uint32_t>((384 / kS[s]) * (640 / kS[s]) * kW[k]); }
}
extern "C" {
int rknn_init(rknn_context* c, void*, uint32_t, uint32_t, rknn_init_extend*) { ++g.init_calls; *c = 1; return RKNN_SUCC; }
int rknn_destroy(rknn_context) { ++g.destroy_calls; return RKNN_SUCC; }
int rknn_set_core_mask(rknn_context, rknn_core_mask m) { g.last_core = m; return RKNN_SUCC; }
int rknn_query(rknn_context, rknn_query_cmd cmd, void* info, uint32_t) {
    if (cmd == RKNN_QUERY_IN_OUT_NUM) { auto* io = static_cast<rknn_input_output_num*>(info); io->n_input = g.n_in; io->n_output = g.n_out; return RKNN_SUCC; }
    auto* a = static_cast<rknn_tensor_attr*>(info);
    if (cmd == RKNN_QUERY_INPUT_ATTR) { a->n_elems = g.in_elems; a->fmt = RKNN_TENSOR_NHWC; return RKNN_SUCC; }
    if (cmd == RKNN_QUERY_OUTPUT_ATTR) {
        const uint32_t i = a->index; a->n_elems = out_elems(i) + (static_cast<int>(i) == g.wrong_out ? 1 : 0);
        if (g.names) std::snprintf(a->name, RKNN_MAX_NAME_LEN, "%s_%d", kKind[i / 3], kS[i % 3]); else a->name[0] = 0;
        return RKNN_SUCC;
    }
    return -1;
}
int rknn_inputs_set(rknn_context, uint32_t, rknn_input*) { return RKNN_SUCC; }
int rknn_run(rknn_context, rknn_run_extend*) { ++g.run_calls; return RKNN_SUCC; }
int rknn_outputs_get(rknn_context, uint32_t n, rknn_output outs[], rknn_output_extend*) {
    for (uint32_t i = 0; i < n; ++i) { outs[i].buf = new float[out_elems(outs[i].index)](); outs[i].size = out_elems(outs[i].index) * 4; static_cast<float*>(outs[i].buf)[0] = static_cast<float>(outs[i].index) + 0.5f; }
    return RKNN_SUCC;
}
int rknn_outputs_release(rknn_context, uint32_t n, rknn_output outs[]) { for (uint32_t i = 0; i < n; ++i) delete[] static_cast<float*>(outs[i].buf); return RKNN_SUCC; }
}

namespace {
using namespace argus_faces;
struct TmpModel {
    std::string path, sha;
    explicit TmpModel(const std::string& tag) {
        path = "/tmp/vm_npu_smoke_test_" + tag + ".bin"; std::vector<uint8_t> b(2048); for (size_t i = 0; i < b.size(); ++i) b[i] = static_cast<uint8_t>((i * 17 + tag.size()) & 0xff);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size())); sha = visualmemory::face_model_sha256(b);
    }
    ~TmpModel() { std::remove(path.c_str()); }
};
}

TEST(NpuSmokeCore, SelfTestComparisonLogicAcceptsIdenticalAndRejectsNanShiftedAndWrongSpace) {
    const auto r = argus_npu_smoke::run_self_test();
    EXPECT_TRUE(r.pass) << r.report.dump(1);
    ASSERT_EQ(r.report["cases"].size(), 4u);
    for (const auto& c : r.report["cases"]) EXPECT_TRUE(c["behaved"].get<bool>()) << c.dump();
}

TEST(NpuSmokeCore, MetricsAreCorrect) {
    const int a[4] = {0, 0, 10, 10}, b[4] = {5, 0, 10, 10}, c[4] = {20, 20, 5, 5};
    EXPECT_NEAR(argus_npu_smoke::box_iou(a, a), 1.0, 1e-12); EXPECT_NEAR(argus_npu_smoke::box_iou(a, b), 50.0 / 150.0, 1e-12); EXPECT_EQ(argus_npu_smoke::box_iou(a, c), 0.0);
    EXPECT_NEAR(argus_npu_smoke::kendall_tau({1, 2, 3, 4}, {10, 20, 30, 40}), 1.0, 1e-12); EXPECT_NEAR(argus_npu_smoke::kendall_tau({1, 2, 3, 4}, {40, 30, 20, 10}), -1.0, 1e-12);
    const auto s = argus_npu_smoke::stat_of({1, 2, 3, 4, 100}); EXPECT_EQ(s.n, 5u); EXPECT_DOUBLE_EQ(s.p50, 3); EXPECT_DOUBLE_EQ(s.max, 100);
}

TEST(NpuSmokeManifest, RefusesAnyCoreButTwoMissingApprovalAndBadHashes) {
    const std::string p = "/tmp/vm_npu_smoke_manifest.json"; const std::string h(64, 'a');
    auto write = [&](int core, const std::string& approval, const std::string& sha) {
        std::ofstream(p) << R"({"yunet_rknn":{"path":"y.rknn","sha256":")" << sha << R"(","onnx_source_sha256":")" << h << R"("},"sface_rknn":{"path":"s.rknn","sha256":")" << h << R"(","onnx_source_sha256":")" << h
                         << R"("},"images_dir":"/i","reference":"/r.json","report":"/storage/sd/npu_smoke/r.json","approval_reference":")" << approval << R"(","npu_core":)" << core << "}";
    };
    argus_npu_smoke::Manifest m; std::string e;
    write(2, "REF-1", h); EXPECT_TRUE(m.load(p, e)) << e;
    write(1, "REF-1", h); EXPECT_FALSE(m.load(p, e)); EXPECT_NE(e.find("core"), std::string::npos);
    write(2, "", h); EXPECT_FALSE(m.load(p, e)); EXPECT_NE(e.find("approval"), std::string::npos);
    write(2, "REF-1", "abc"); EXPECT_FALSE(m.load(p, e));
    std::remove(p.c_str());
}

TEST(RknnYuNetRunner, HashGateBeforeInitCorePinnedNamesMatchedAndInputConvertedToUint8Nhwc) {
    TmpModel mdl("y1"); g.reset();
    RknnYuNetRunner bad({mdl.path, 2, {std::string(64, '0')}});
    EXPECT_FALSE(bad.init()); EXPECT_EQ(g.init_calls, 0) << "an unapproved file never reaches rknn_init"; EXPECT_NE(bad.last_error().find("not in the approved"), std::string::npos);
    RknnYuNetRunner ok({mdl.path, 2, {mdl.sha}});
    ASSERT_TRUE(ok.init()) << ok.last_error(); EXPECT_EQ(g.init_calls, 1); EXPECT_EQ(g.last_core, RKNN_NPU_CORE_2);
    EXPECT_NE(ok.describe().find("cls_8"), std::string::npos); EXPECT_EQ(ok.id().sha256, mdl.sha);
    std::vector<float> in(3u * 640 * 384, 7.0f); visualmemory::YuNetOutputs out; ASSERT_TRUE(ok.run(in.data(), out));
    EXPECT_EQ(g.run_calls, 1);
    EXPECT_EQ(out.s[0].stride, 8); EXPECT_EQ(out.s[0].cls.size(), 3840u); EXPECT_EQ(out.s[0].bbox.size(), 3840u * 4); EXPECT_EQ(out.s[2].kps.size(), 240u * 10);
    EXPECT_FLOAT_EQ(out.s[0].cls[0], 0.5f) << "index 0 = cls_8"; EXPECT_FLOAT_EQ(out.s[1].obj[0], 4.5f) << "index 4 = obj_16"; EXPECT_FLOAT_EQ(out.s[2].kps[0], 11.5f) << "index 11 = kps_32";
}

TEST(RknnYuNetRunner, RefusesWrongShapeUnnamedOutputsWrongCountAndDestroysContext) {
    TmpModel mdl("y2");
    g.reset(); g.in_elems = 640 * 640 * 3; { RknnYuNetRunner r({mdl.path, 2, {mdl.sha}}); EXPECT_FALSE(r.init()); EXPECT_NE(r.last_error().find("640x384"), std::string::npos); EXPECT_EQ(g.destroy_calls, 1); }
    g.reset(); g.names = false; { RknnYuNetRunner r({mdl.path, 2, {mdl.sha}}); EXPECT_FALSE(r.init()); EXPECT_NE(r.last_error().find("named"), std::string::npos); }
    g.reset(); g.n_out = 3; { RknnYuNetRunner r({mdl.path, 2, {mdl.sha}}); EXPECT_FALSE(r.init()); }
    g.reset(); g.wrong_out = 5; { RknnYuNetRunner r({mdl.path, 2, {mdl.sha}}); EXPECT_FALSE(r.init()); EXPECT_NE(r.last_error().find("expected"), std::string::npos); }
    g.reset(); { RknnYuNetRunner r({"/tmp/does_not_exist_npu_smoke.bin", 2, {mdl.sha}}); EXPECT_FALSE(r.init()); EXPECT_EQ(g.init_calls, 0); }
}
