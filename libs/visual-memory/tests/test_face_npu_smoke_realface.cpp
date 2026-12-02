// Host tests of the Stage B (real-face) mode of face_npu_smoke (src/tools/face_npu_smoke_synth.cpp): input-mode gate, media-manifest refusal, model-use approval scope, hash refusals,
// invalid tensor files, NaN handling, report labelling. GENERATED NON-FACE data only: no NPU, no weights, no face, no real media.
#include "tools/face_npu_smoke_synth.h"

#include <gtest/gtest.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <sys/stat.h>

using namespace argus_npu_smoke;
using nlohmann::json;
using namespace visualmemory;

namespace {
const int kSt[3] = {8, 16, 32};
struct StubYuNet : YuNetRunner {
    bool nan = false;
    bool ready() const override { return true; } std::string last_error() const override { return "stub"; } FaceModelId id() const override { return {"yunet", "stub", ""}; }
    int input_w() const override { return 640; } int input_h() const override { return 384; }
    bool run(const float*, YuNetOutputs& o) override {
        for (int s = 0; s < 3; ++s) { auto& so = o.s[s]; so.stride = kSt[s]; const size_t A = (384 / kSt[s]) * (640 / kSt[s]); so.cls.assign(A, 0.1f); so.obj.assign(A, 0.5f); so.bbox.assign(A * 4, 1.0f); so.kps.assign(A * 10, 2.0f); if (nan) so.cls[1] = std::numeric_limits<float>::infinity(); }
        return true;
    }
    double last_latency_ms() const override { return 1.0; }
};
struct StubEmb : FaceEmbedRunner {
    bool ready() const override { return true; } std::string last_error() const override { return "stub"; } FaceModelId id() const override { return {"sface", "stub", ""}; } int output_dim() const override { return 128; }
    bool run(const AlignedFace&, std::vector<float>& out) override { out.assign(128, 0.1f); out[0] = 1.0f; return true; } double last_latency_ms() const override { return 0.5; }
};

std::string W(const std::string& name, const std::string& body) { const std::string p = "/tmp/vm_rf_" + name; std::ofstream(p, std::ios::binary) << body; return p; }
std::string sha(const std::string& s) { return face_model_sha256(std::vector<uint8_t>(s.begin(), s.end())); }
json ap(const char* who, const char* ref, const char* scope) { json a = {{"approved_by", who}, {"reference", ref}, {"date", "2026-11-20"}}; if (scope) a["scope"] = {scope}; return a; }

json media() {
    return {{"kind", "smoke_functional"}, {"synthetic", false},
            {"approval", {{"approved_by", "Custodian A"}, {"approval_ref", "MEDIA-1"}, {"date", "2026-11-20"}, {"consent_basis", "signed consent"}, {"permitted_use", "internal offline evaluation"}, {"retention_days", 30},
                          {"delete_by", "2999-01-01"}, {"storage_path", "/data/eval"}, {"access_list", {"Reviewer A"}}, {"encrypted_storage", true}, {"custodian", "Custodian A"}}},
            {"participants", {{{"identity", "P001"}, {"adult_confirmed", true}, {"consent_ref", "C-1"}, {"consent_date", "2026-11-19"}, {"withdrawn", false}},
                              {{"identity", "P002"}, {"adult_confirmed", true}, {"consent_ref", "C-2"}, {"consent_date", "2026-11-19"}, {"withdrawn", false}}}}};
}
std::string inputs_blob(const char* magic, uint32_t ny, uint32_t ns) {
    std::string s(magic, 8); s.append(reinterpret_cast<const char*>(&ny), 4); s.append(reinterpret_cast<const char*>(&ns), 4);
    s.append(static_cast<size_t>(ny) * 3 * 384 * 640, '\x20'); s.append(static_cast<size_t>(ns) * 3 * 112 * 112, '\x30'); return s;
}
struct Rig {   // a complete, consistent Stage B manifest on /tmp
    std::string media_p, inputs_p, yn_p, sf_p, man_p; json j;
    explicit Rig(const std::string& tag, json mm = media(), const std::string& inputs = inputs_blob("NPUFAC01", 2, 3)) {
        const std::string mt = mm.dump(); media_p = W(tag + "_media.json", mt); inputs_p = W(tag + "_inputs.bin", inputs); yn_p = W(tag + "_y.rknn", "yunet-bytes-" + tag); sf_p = W(tag + "_s.rknn", "sface-bytes-" + tag);
        j = {{"yunet_rknn", {{"path", yn_p}, {"sha256", sha("yunet-bytes-" + tag)}}}, {"sface_rknn", {{"path", sf_p}, {"sha256", sha("sface-bytes-" + tag)}}},
             {"inputs", inputs_p}, {"inputs_sha256", sha(inputs)}, {"report", "/tmp/vm_rf_report.json"}, {"dump", "/tmp/vm_rf_dump.npz"}, {"media_manifest", media_p}, {"media_manifest_sha256", sha(mt)},
             {"model_approval", ap("Owner", "REF-M", kRealFaceModelScope)}, {"media_approval", ap("Custodian A", "MEDIA-1", kRealFaceMediaScope)}, {"hardware_approval", ap("Owner", "HW-2", nullptr)}};
        man_p = W(tag + "_manifest.json", j.dump());
    }
    void rewrite() { man_p = W("rewrite_manifest.json", j.dump()); }
};
SynthManifest sm(bool real) { SynthManifest m; m.yunet = {"y", std::string(64, 'a'), ""}; m.sface = {"s", std::string(64, 'b'), ""}; m.inputs_sha256 = std::string(64, 'c'); m.model_approval = {"O", "R", "2026-11-20", {}}; m.hardware_approval = m.model_approval; m.repeat = 1; m.real_face = real; return m; }
SynthInputs in_(int ny, int ns) { SynthInputs i; i.ny = ny; i.ns = ns; i.yunet.assign(static_cast<size_t>(ny) * 3 * 384 * 640, 100); i.sface.assign(static_cast<size_t>(ns) * 3 * 112 * 112, 50); return i; }
}

TEST(RealFaceManifestGate, CompleteManifestLoadsAndMarksRealFace) {
    Rig r("ok"); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)) << err; EXPECT_TRUE(m.real_face); EXPECT_EQ(m.npu_core, 2);
    SynthManifest a; EXPECT_FALSE(a.real_face);                                    // the Stage A loader never sets it
}
TEST(RealFaceManifestGate, StageAModelScopeDoesNotCoverRealFaces) {
    Rig r("scope"); r.j["model_approval"] = ap("Owner", "REF-M", "xt5_smoke_test_standalone"); r.rewrite(); RealFaceManifest m; std::string err;
    EXPECT_FALSE(m.load(r.man_p, err)); EXPECT_NE(err.find("real-face"), std::string::npos);
}
TEST(RealFaceManifestGate, MissingOrPendingApprovalsRefuse) {
    for (const char* k : {"model_approval", "media_approval", "hardware_approval"}) {
        Rig r(std::string("miss_") + k); r.j.erase(k); r.rewrite(); RealFaceManifest m; std::string err; EXPECT_FALSE(m.load(r.man_p, err)) << k; EXPECT_NE(err.find(std::string(k).substr(0, 5)), std::string::npos) << err;
        Rig p(std::string("pend_") + k); p.j[k]["approved_by"] = "PENDING"; p.rewrite(); EXPECT_FALSE(m.load(p.man_p, err)) << k;
    }
    Rig f("future"); f.j["model_approval"]["date"] = "2999-01-01"; f.rewrite(); RealFaceManifest m; std::string err; EXPECT_FALSE(m.load(f.man_p, err));
}
TEST(RealFaceManifestGate, MediaManifestFieldsAreRequired) {
    Rig r("nomedia"); r.j.erase("media_manifest"); r.rewrite(); RealFaceManifest m; std::string err; EXPECT_FALSE(m.load(r.man_p, err));
    Rig h("badhashfmt"); h.j["media_manifest_sha256"] = "abc"; h.rewrite(); EXPECT_FALSE(m.load(h.man_p, err));
}
TEST(RealFaceManifestGate, DataMustStayInRamScratchUnlessSdStorageIsSpecificallyApproved) {
    EXPECT_TRUE(path_is_ram_scratch("/usr/local/npu_smoke_x/a.bin")); EXPECT_TRUE(path_is_ram_scratch("/tmp/a")); EXPECT_FALSE(path_is_ram_scratch("/storage/sd/a")); EXPECT_FALSE(path_is_ram_scratch("/tmp/../storage/sd/a"));
    EXPECT_FALSE(path_is_ram_scratch("relative")); EXPECT_FALSE(path_is_ram_scratch("")); EXPECT_FALSE(path_is_ram_scratch("/usr/localx/a"));
    Rig r("sd"); RealFaceManifest m; std::string err;
    r.j["dump"] = "/storage/sd/npu_smoke/d.npz"; r.rewrite(); EXPECT_FALSE(m.load(r.man_p, err)); EXPECT_NE(err.find("VFAT"), std::string::npos) << err;
    r.j["sd_storage_approval"] = ap("Owner", "SD-1", kSdStorageScope); r.rewrite(); EXPECT_TRUE(m.load(r.man_p, err)) << err;
    r.j["sd_storage_approval"] = ap("Owner", "SD-1", "host_evaluation"); r.rewrite(); EXPECT_FALSE(m.load(r.man_p, err));                       // wrong scope
    r.j.erase("sd_storage_approval"); r.j["report"] = "/etc/r.json"; r.rewrite(); EXPECT_FALSE(m.load(r.man_p, err)); EXPECT_NE(err.find("outside"), std::string::npos);
    r.j["report"] = "/tmp/../etc/r.json"; r.rewrite(); EXPECT_FALSE(m.load(r.man_p, err));
}

TEST(MediaManifestCheck, AcceptsCompleteAndRefusesEachDefect) {
    std::string why; EXPECT_TRUE(media_manifest_check(media(), "", why)) << why;
    auto bad = [&](auto mut, const char* needle) { json m = media(); mut(m); EXPECT_FALSE(media_manifest_check(m, "", why)) << needle; EXPECT_NE(why.find(needle), std::string::npos) << why; };
    bad([](json& m) { m["synthetic"] = true; }, "synthetic");
    bad([](json& m) { m["kind"] = "other"; }, "kind");
    bad([](json& m) { m["approval"]["approved_by"] = ""; }, "approved_by");
    bad([](json& m) { m["approval"]["custodian"] = "REPLACE_ME"; }, "custodian");
    bad([](json& m) { m["approval"]["encrypted_storage"] = false; }, "encrypted_storage");
    bad([](json& m) { m["approval"]["access_list"] = json::array(); }, "access_list");
    bad([](json& m) { m["approval"]["permitted_use"] = "marketing"; }, "permitted_use");
    bad([](json& m) { m["approval"]["delete_by"] = "2020-01-01"; }, "delete_by");
    bad([](json& m) { m["approval"]["date"] = "2999-01-01"; }, "future");
    bad([](json& m) { m["participants"].erase(1); }, "two participants");
    bad([](json& m) { m["participants"][0]["adult_confirmed"] = false; }, "adult");
    bad([](json& m) { m["participants"][1]["withdrawn"] = true; }, "withdrew");
    bad([](json& m) { m["participants"][0]["email"] = "x@y"; }, "identifier");
    bad([](json& m) { m["participants"][0]["identity"] = "Alice"; }, "pseudonymous");
    bad([](json& m) { m["participants"][0]["consent_ref"] = ""; }, "consent_ref");
    EXPECT_FALSE(media_manifest_check(json::array(), "", why));
    EXPECT_FALSE(media_manifest_check(media(), "2999-06-01", why)); EXPECT_NE(why.find("passed"), std::string::npos);     // injected "today" after delete_by
}

TEST(MediaManifestCheck, UnencryptedStorageNeedsAnExplicitOwnerWaiver) {
    std::string why; json m = media(); m["approval"]["encrypted_storage"] = false;
    EXPECT_FALSE(media_manifest_check(m, "", why)); EXPECT_NE(why.find("waiver"), std::string::npos) << why;
    m["approval"]["encrypted_storage_owner_waiver"] = {{"approved_by", "Project owner"}, {"reference", "REF"}, {"date", "2026-11-28"}, {"statement", ""}};
    EXPECT_FALSE(media_manifest_check(m, "", why)); EXPECT_NE(why.find("statement"), std::string::npos) << why;
    m["approval"]["encrypted_storage_owner_waiver"]["statement"] = "internal test asset, storage not encrypted, owner accepts";
    EXPECT_TRUE(media_manifest_check(m, "", why)) << why;
    m["approval"]["encrypted_storage_owner_waiver"]["reference"] = "PENDING";
    EXPECT_FALSE(media_manifest_check(m, "", why));
    json n = media(); n["approval"]["encrypted_storage"] = "yes"; EXPECT_FALSE(media_manifest_check(n, "", why));     // not a boolean
    json o = media(); o["approval"]["encrypted_storage_owner_waiver"] = {{"approved_by", "x"}};                       // waiver does not matter when storage is encrypted
    EXPECT_TRUE(media_manifest_check(o, "", why)) << why;
}

TEST(RealFaceGate, AcceptsMatchingFilesAndRefusesEachMismatch) {
    { Rig r("g_ok"); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)) << err; SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 0) << err; EXPECT_EQ(in.ny, 2); EXPECT_EQ(in.ns, 3); EXPECT_EQ(verify_model_hashes(m, err), 0) << err; }
    { Rig r("g_mh"); r.j["media_manifest_sha256"] = std::string(64, '0'); r.rewrite(); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 2); EXPECT_NE(err.find("media manifest sha256"), std::string::npos); }
    { json mm = media(); mm["participants"][0]["withdrawn"] = true; Rig r("g_wd", mm); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 2); EXPECT_NE(err.find("withdrew"), std::string::npos); }
    { Rig r("g_ih"); r.j["inputs_sha256"] = std::string(64, '1'); r.rewrite(); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 4); EXPECT_NE(err.find("inputs sha256"), std::string::npos); EXPECT_EQ(in.ny, 0); }
    { Rig r("g_syn", media(), inputs_blob("NPUSYN01", 1, 1)); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 4); EXPECT_NE(err.find("NPUFAC01"), std::string::npos); }   // Stage A tensors are not accepted as real-face inputs
    { Rig r("g_nomedia"); std::remove(r.media_p.c_str()); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); SynthInputs in; EXPECT_EQ(realface_gate(m, in, err), 2); }
    { Rig r("g_mdl"); r.j["yunet_rknn"]["sha256"] = std::string(64, '2'); r.rewrite(); RealFaceManifest m; std::string err; ASSERT_TRUE(m.load(r.man_p, err)); EXPECT_EQ(verify_model_hashes(m, err), 3); EXPECT_NE(err.find("no rknn_init"), std::string::npos); }
}
TEST(RealFaceGate, InvalidTensorFilesAreRefused) {
    std::string good = inputs_blob("NPUFAC01", 1, 1);
    auto try_blob = [&](const std::string& tag, const std::string& blob) { Rig r(tag, media(), blob); RealFaceManifest m; std::string err; EXPECT_TRUE(m.load(r.man_p, err)) << err; SynthInputs in; const int rc = realface_gate(m, in, err); EXPECT_EQ(rc, 4) << tag; return err; };
    EXPECT_NE(try_blob("t_trunc", good.substr(0, good.size() - 1)).find("size"), std::string::npos);                     // wrong shape / count: size mismatch
    EXPECT_NE(try_blob("t_extra", good + "x").find("size"), std::string::npos);
    { std::string z = good; uint32_t zero = 0; std::memcpy(&z[8], &zero, 4); EXPECT_NE(try_blob("t_zero", z).find("range"), std::string::npos); }
    EXPECT_NE(try_blob("t_short", "NPUFAC01").find("magic"), std::string::npos);
    { SynthInputs in; std::string err; std::vector<uint8_t> f(good.begin(), good.end()); EXPECT_FALSE(in.parse(f, err)); EXPECT_NE(err.find("NPUSYN01"), std::string::npos); }   // the Stage A default refuses NPUFAC01
}

TEST(RealFaceRun, ReportIsLabelledRealFaceAndStageAIsUnchanged) {
    StubYuNet y; StubEmb e;
    const auto a = run_synthetic(sm(false), in_(1, 2), y, e, SynthHooks{}); EXPECT_TRUE(a.pass); EXPECT_EQ(a.report["format"], "npu-synth-report-v1"); EXPECT_NE(a.report["note"].get<std::string>().find("generated non-face"), std::string::npos);
    const auto b = run_synthetic(sm(true), in_(1, 2), y, e, SynthHooks{}); EXPECT_TRUE(b.pass); EXPECT_EQ(b.report["format"], "npu-realface-report-v1"); EXPECT_NE(b.report["note"].get<std::string>().find("no threshold"), std::string::npos);
    ASSERT_EQ(b.dump.size(), 13u); EXPECT_EQ(b.dump[4].name, "obj_16");   // all twelve YuNet tensors + fc1, same names and shapes as Stage A
    EXPECT_FALSE(b.report.dump().find("embedding") != std::string::npos && b.report.dump().find("\"values\"") != std::string::npos);   // the report carries no embedding values
}
TEST(RealFaceRun, NonFiniteOutputsFailWithoutADump) {
    StubYuNet y; y.nan = true; StubEmb e; const auto r = run_synthetic(sm(true), in_(1, 1), y, e, SynthHooks{}); EXPECT_FALSE(r.pass); EXPECT_GT(r.report["yunet"]["non_finite_values"].get<long>(), 0); EXPECT_TRUE(r.dump.empty());
}
