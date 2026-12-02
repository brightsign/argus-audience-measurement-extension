// Host tests of the synthetic NPU smoke mode (src/tools/face_npu_smoke_{synth,guard}.cpp): approvals gate, input file, npz writer, stub-runner run, safety guard. No NPU, no weights, no face.
#include "tools/face_npu_smoke_guard.h"
#include "tools/face_npu_smoke_synth.h"

#include <gtest/gtest.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>

using namespace argus_npu_smoke;
using nlohmann::json;
using namespace visualmemory;

namespace {
const char* kKind[4] = {"cls", "obj", "bbox", "kps"}; const int kWd[4] = {1, 1, 4, 10}; const int kSt[3] = {8, 16, 32};

struct StubYuNet : YuNetRunner {
    int runs = 0, fail_at = -1; bool nan = false; double ms = 0;
    bool ready() const override { return true; } std::string last_error() const override { return "stub failure"; }
    FaceModelId id() const override { return {"yunet", "stub", ""}; } int input_w() const override { return 640; } int input_h() const override { return 384; }
    bool run(const float* x, YuNetOutputs& o) override {
        if (runs++ == fail_at) return false;
        for (int s = 0; s < 3; ++s) { auto& so = o.s[s]; so.stride = kSt[s]; const size_t A = (384 / kSt[s]) * (640 / kSt[s]);
            so.cls.assign(A, x[0] / 255.0f); so.obj.assign(A, 0.5f); so.bbox.assign(A * 4, 1.0f); so.kps.assign(A * 10, 2.0f); if (nan) so.obj[0] = std::numeric_limits<float>::quiet_NaN(); }
        ms = 1.0; return true;
    }
    double last_latency_ms() const override { return ms; }
};
struct StubEmb : FaceEmbedRunner {
    int dim = 128; bool zero = false;
    bool ready() const override { return true; } std::string last_error() const override { return "stub"; } FaceModelId id() const override { return {"sface", "stub", ""}; }
    int output_dim() const override { return dim; }
    bool run(const AlignedFace& f, std::vector<float>& out) override { out.assign(static_cast<size_t>(dim), zero ? 0.0f : 0.1f); if (!zero) out[0] = 1.0f + f.rgb[0] / 255.0f; return true; }
    double last_latency_ms() const override { return 0.5; }
};
ApprovalRec good() { return {"A. Reviewer", "REF-001", "2026-11-20", {"xt5_smoke_test_standalone"}}; }
SynthManifest manifest() { SynthManifest m; m.yunet = {"y.rknn", std::string(64, 'a'), ""}; m.sface = {"s.rknn", std::string(64, 'b'), ""}; m.inputs_sha256 = std::string(64, 'c'); m.model_approval = good(); m.hardware_approval = {"A. Reviewer", "HW-1", "2026-11-21", {}}; m.repeat = 2; return m; }
SynthInputs inputs(int ny, int ns) { SynthInputs i; i.ny = ny; i.ns = ns; i.yunet.assign(static_cast<size_t>(ny) * 3 * 384 * 640, 100); i.sface.assign(static_cast<size_t>(ns) * 3 * 112 * 112, 50); return i; }
std::string tmp_json(const std::string& name, const json& j) { const std::string p = "/tmp/vm_synth_" + name + ".json"; std::ofstream(p) << j.dump(); return p; }
json manifest_json() {
    return {{"yunet_rknn", {{"path", "y.rknn"}, {"sha256", std::string(64, 'a')}}}, {"sface_rknn", {{"path", "s.rknn"}, {"sha256", std::string(64, 'b')}}}, {"inputs", "i.bin"}, {"inputs_sha256", std::string(64, 'c')}, {"report", "/tmp/r.json"}, {"dump", "/tmp/d.npz"},
            {"model_approval", {{"approved_by", "A. Reviewer"}, {"reference", "REF-001"}, {"date", "2026-11-20"}, {"scope", {"xt5_smoke_test_standalone"}}}}, {"hardware_approval", {{"approved_by", "A. Reviewer"}, {"reference", "HW-1"}, {"date", "2026-11-21"}}}};
}
GuardSample S(double t, double fps, double temp = 40.0, bool ok = true) { GuardSample s; s.t = t; s.ok = ok; s.cap_fps = fps; s.disp_fps = 5.0; s.temps_c = {{"npu-thermal", temp}, {"soc-thermal", temp - 2}}; s.npu_load = "NPU load:  Core0: 77%, Core1:  0%, Core2: 31%,\n"; return s; }
}

TEST(NpuSynthApproval, RefusesEmptyPlaceholderFutureAndMissingScope) {
    std::string why;
    EXPECT_TRUE(approval_complete(good(), "xt5_smoke_test_standalone", why)) << why;
    ApprovalRec a = good(); a.approved_by = ""; EXPECT_FALSE(approval_complete(a, "", why));
    a = good(); a.reference = "PENDING"; EXPECT_FALSE(approval_complete(a, "", why));
    a = good(); a.approved_by = "__name__"; EXPECT_FALSE(approval_complete(a, "", why));
    a = good(); a.date = "2999-01-01"; EXPECT_FALSE(approval_complete(a, "", why)); EXPECT_NE(why.find("future"), std::string::npos);
    a = good(); a.date = "20-11-2026"; EXPECT_FALSE(approval_complete(a, "", why));
    a = good(); a.scope = {"host_evaluation"}; EXPECT_FALSE(approval_complete(a, "xt5_smoke_test_standalone", why));
}

TEST(NpuSynthManifest, PendingApprovalsRefuseAndCompleteApprovalsLoad) {
    SynthManifest m; std::string err;
    json j = manifest_json(); EXPECT_TRUE(m.load(tmp_json("ok", j), err)) << err; EXPECT_EQ(m.npu_core, 2);
    j = manifest_json(); j["model_approval"] = {{"approved_by", ""}, {"reference", ""}, {"date", ""}, {"scope", {"xt5_smoke_test_standalone"}}};     // exactly what the PENDING approvals.json holds
    EXPECT_FALSE(m.load(tmp_json("pending", j), err)); EXPECT_NE(err.find("model_approval"), std::string::npos);
    j = manifest_json(); j.erase("hardware_approval"); EXPECT_FALSE(m.load(tmp_json("nohw", j), err)); EXPECT_NE(err.find("hardware_approval"), std::string::npos);
    j = manifest_json(); j["npu_core"] = 1; EXPECT_FALSE(m.load(tmp_json("core", j), err));
    j = manifest_json(); j["yunet_rknn"]["sha256"] = "abc"; EXPECT_FALSE(m.load(tmp_json("sha", j), err));
}

TEST(NpuSynthInputs, ParseValidatesMagicCountsAndSize) {
    std::vector<uint8_t> f(16 + 3 * 384 * 640 + 2 * 3 * 112 * 112, 7); std::memcpy(f.data(), "NPUSYN01", 8); uint32_t a = 1, b = 2; std::memcpy(f.data() + 8, &a, 4); std::memcpy(f.data() + 12, &b, 4);
    SynthInputs in; std::string err; EXPECT_TRUE(in.parse(f, err)) << err; EXPECT_EQ(in.ny, 1); EXPECT_EQ(in.ns, 2);
    f.pop_back(); EXPECT_FALSE(in.parse(f, err)); f.push_back(0); f[0] = 'X'; EXPECT_FALSE(in.parse(f, err));
}

TEST(NpuSynthNpz, WritesStoredZipWithNpyMembers) {
    std::string err; ASSERT_TRUE(write_npz("/tmp/vm_synth_test.npz", {{"fc1", {2, 3}, {1, 2, 3, 4, 5, 6}}}, err)) << err;
    std::ifstream f("/tmp/vm_synth_test.npz", std::ios::binary); std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    EXPECT_EQ(s.compare(0, 4, "PK\x03\x04", 4), 0); EXPECT_NE(s.find("fc1.npy"), std::string::npos); EXPECT_NE(s.find("\x93NUMPY"), std::string::npos); EXPECT_NE(s.find("(2, 3)"), std::string::npos);
    EXPECT_FALSE(write_npz("/tmp/vm_synth_bad.npz", {{"x", {2, 2}, {1}}}, err)); std::remove("/tmp/vm_synth_test.npz");
}

TEST(NpuSynthRun, StubRunnersPassAndDumpAllTwelveYuNetOutputsAndFc1) {
    StubYuNet y; StubEmb e; const auto r = run_synthetic(manifest(), inputs(3, 4), y, e, SynthHooks{});
    EXPECT_TRUE(r.pass) << (r.failures.empty() ? "" : r.failures[0]);
    ASSERT_EQ(r.dump.size(), 13u);
    EXPECT_EQ(r.dump[0].name, "cls_8"); EXPECT_EQ(r.dump[0].shape, (std::vector<long>{3, 48 * 80, 1})); EXPECT_EQ(r.dump[11].name, "kps_32"); EXPECT_EQ(r.dump[11].shape, (std::vector<long>{3, 12 * 20, 10}));
    EXPECT_EQ(r.dump[12].name, "fc1"); EXPECT_EQ(r.dump[12].shape, (std::vector<long>{4, 128}));
    EXPECT_EQ(r.report["yunet"]["inferences"].get<int>(), 6); EXPECT_EQ(r.report["sface"]["inferences"].get<int>(), 8);   // 3x2 and 4x2 timed runs (warm-ups excluded)
    EXPECT_EQ(r.report["yunet"]["max_abs_diff_between_repeats"].get<double>(), 0.0); EXPECT_NEAR(r.report["sface"]["raw_l2_min"].get<double>(), 1.8, 0.5);
    EXPECT_EQ(r.report["yunet"]["wall_latency"]["n"].get<int>(), 6);
}

TEST(NpuSynthRun, NonFiniteOutputsZeroEmbeddingsAndWrongDimensionFail) {
    { StubYuNet y; y.nan = true; StubEmb e; const auto r = run_synthetic(manifest(), inputs(1, 1), y, e, SynthHooks{}); EXPECT_FALSE(r.pass); EXPECT_GT(r.report["yunet"]["non_finite_values"].get<long>(), 0); EXPECT_TRUE(r.dump.empty()); }
    { StubYuNet y; StubEmb e; e.zero = true; const auto r = run_synthetic(manifest(), inputs(1, 1), y, e, SynthHooks{}); EXPECT_FALSE(r.pass); EXPECT_EQ(r.report["sface"]["invalid_embeddings"].get<long>(), 1); }
    { StubYuNet y; StubEmb e; e.dim = 64; const auto r = run_synthetic(manifest(), inputs(1, 1), y, e, SynthHooks{}); EXPECT_FALSE(r.pass); }
}

TEST(NpuSynthRun, RunnerFailureNotifiesTheGuardHookAndFails) {
    StubYuNet y; y.fail_at = 2; StubEmb e; std::string seen; SynthHooks h; h.npu_error = [&](const std::string& w) { seen = w; };
    const auto r = run_synthetic(manifest(), inputs(2, 1), y, e, h); EXPECT_FALSE(r.pass); EXPECT_NE(seen.find("YuNet"), std::string::npos); EXPECT_TRUE(r.dump.empty());
}

TEST(NpuSynthRun, StopAndAbortHooksEndTheRunWithoutADump) {
    for (GuardAction a : {GuardAction::Stop, GuardAction::Abort}) {
        StubYuNet y; StubEmb e; int calls = 0; SynthHooks h; h.check = [&]() { return ++calls > 3 ? a : GuardAction::Continue; };
        const auto r = run_synthetic(manifest(), inputs(4, 4), y, e, h); EXPECT_TRUE(r.stopped); EXPECT_FALSE(r.pass); EXPECT_TRUE(r.dump.empty()); EXPECT_LE(y.runs, 4);
    }
}

TEST(NpuGuard, TwoConsecutiveLowFpsAfterBaselineStopsOneDoesNot) {
    SafetyGuard g; for (int t = 0; t < 60; ++t) EXPECT_EQ(g.feed(S(t, t % 7 == 0 ? 20 : 29)), GuardAction::Continue);   // dips during the baseline are only recorded
    EXPECT_TRUE(g.feed(S(60, 29)) == GuardAction::Continue && g.baseline_done());
    EXPECT_EQ(g.feed(S(61, 21)), GuardAction::Continue); EXPECT_EQ(g.feed(S(62, 29)), GuardAction::Continue);            // one glitch resets the count
    EXPECT_EQ(g.feed(S(63, 26.9)), GuardAction::Continue); EXPECT_EQ(g.feed(S(64, 26.0)), GuardAction::Stop); EXPECT_NE(g.reason().find("consecutive"), std::string::npos);
    const json j = g.summary(); EXPECT_EQ(j["final_action"], "stop"); EXPECT_EQ(j["history"].size(), 65u); EXPECT_EQ(j["npu_core2_load_max_pct"], 31); EXPECT_GE(j["zone_max_c"]["npu-thermal"].get<double>(), 40.0);
}

TEST(NpuGuard, ThermalWarningStopsAndLimitAborts) {
    { SafetyGuard g; EXPECT_EQ(g.feed(S(1, 29, 54.9)), GuardAction::Continue); EXPECT_EQ(g.feed(S(2, 29, 55.0)), GuardAction::Stop); EXPECT_NE(g.reason().find("npu-thermal"), std::string::npos); EXPECT_EQ(g.feed(S(3, 29, 60.0)), GuardAction::Stop); EXPECT_EQ(g.feed(S(4, 29, 70.5)), GuardAction::Abort); EXPECT_EQ(g.feed(S(5, 29, 30)), GuardAction::Abort); }
    { SafetyGuard g; EXPECT_EQ(g.feed(S(1, 29, 71.0)), GuardAction::Abort); }
    { SafetyGuard g; g.feed(S(1, 29)); g.note_npu_error("rknn_run failed"); EXPECT_EQ(g.state(), GuardAction::Stop); EXPECT_NE(g.reason().find("NPU"), std::string::npos); }
}

TEST(NpuGuard, UnreadableStatusStopsAfterThreeConsecutiveFailures) {
    SafetyGuard g; EXPECT_EQ(g.feed(S(1, 29, 40, false)), GuardAction::Continue); EXPECT_EQ(g.feed(S(2, 29, 40, false)), GuardAction::Continue); EXPECT_EQ(g.feed(S(3, 29)), GuardAction::Continue);
    for (int i = 4; i < 6; ++i) EXPECT_EQ(g.feed(S(i, 0, 40, false)), GuardAction::Continue); EXPECT_EQ(g.feed(S(6, 0, 40, false)), GuardAction::Stop);
}

TEST(NpuGuard, ParsesThePlayerStatusDocumentsAndCoreLoad) {
    const json vm = {{"capture", {{"fps", 29.0}}}}, disp = {{"fps", 4.8}, {"display_health", "available"}};
    const json sys = {{"thermal", {{{"zone", "npu-thermal"}, {"milli_c", 41600}}, {{"zone", "soc-thermal"}, {"milli_c", 43500}}}}, {"npu_load", "NPU load:  Core0: 73%, Core1:  0%, Core2: 12%,\n"}};
    const GuardSample s = parse_guard_sample(vm, disp, sys); EXPECT_TRUE(s.ok); EXPECT_DOUBLE_EQ(s.cap_fps, 29.0); EXPECT_DOUBLE_EQ(s.disp_fps, 4.8); ASSERT_EQ(s.temps_c.size(), 2u); EXPECT_DOUBLE_EQ(s.temps_c[0].second, 41.6);
    EXPECT_EQ(parse_npu_core_load(s.npu_load, 2), 12); EXPECT_EQ(parse_npu_core_load(s.npu_load, 0), 73); EXPECT_EQ(parse_npu_core_load("none", 2), -1);
    EXPECT_FALSE(parse_guard_sample(json{{"_error", "x"}}, json(), sys).ok);                                           // capture fps unknown => not ok
}
