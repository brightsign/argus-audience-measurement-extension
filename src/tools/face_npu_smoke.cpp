// SPDX-License-Identifier: MIT
// face_npu_smoke: the first XT5 NPU smoke test for Face Search, as an ISOLATED standalone program (not an extension, not vm_api_server, not part of any package).
//
//   face_npu_smoke --self-test                       generated tensors only; no file, no model, no NPU
//   face_npu_smoke --manifest M.json --describe      hash-gate and load the two RKNN models on NPU core 2 and print their tensors; no image, no inference
//   face_npu_smoke --manifest M.json                 the comparison (docs/FACE_XT5_NPU_SMOKE_PROCEDURE.md)
//   face_npu_smoke --realface R.json [--describe]    STAGE B: exact real-face tensors (NPUFAC01) behind the real-face gates; docs/FACE_STAGE_B_XT5_PACKAGE.md (separate hardware approval required)
//   face_npu_smoke --synthetic S.json [--describe]   GENERATED non-face tensors only (docs/FACE_XT5_SYNTHETIC_NPU_SMOKE_READINESS.md): hash gate, both approvals, 60 s Argus baseline, guarded inference, raw dump for the ONNX comparison
//
// What it never does: open faces.db / pop.db / any database, touch the camera, create or use an Argus RKNN context, use an NPU core other than 2, write anywhere except the one
// JSON report under /storage/sd/npu_smoke/, restart or signal any service. It loads only model and image files whose SHA-256 it has verified (models before rknn_init).
// Exit codes: 0 pass, 1 comparison failed, 2 usage / manifest (incl. incomplete approvals), 3 model gate or NPU init, 4 image / reference / inputs / report, 5 safety guard stop or abort.
#include "face_npu_smoke_core.h"
#include "face_npu_smoke_rknn.h"
#include "face_models_rknn.h"
#include "face_npu_smoke_guard.h"
#include "face_npu_smoke_synth.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace argus_npu_smoke;
using nlohmann::json;

namespace {
bool slurp(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary); if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); return !out.empty();
}
std::string read_text(const char* p) { std::ifstream f(p); std::stringstream s; if (f) s << f.rdbuf(); return s.str(); }
json resources() {
    json j; std::ifstream f("/proc/self/status"); std::string line;
    while (std::getline(f, line)) { if (line.rfind("VmRSS:", 0) == 0) j["rss_kb"] = std::atol(line.c_str() + 6); if (line.rfind("VmHWM:", 0) == 0) j["hwm_kb"] = std::atol(line.c_str() + 6); }
    for (const char* p : {"/sys/kernel/debug/rknpu/load", "/sys/class/devfreq/fdab0000.npu/load"}) { std::string t = read_text(p); if (!t.empty()) { j["npu_load"] = t.substr(0, 160); break; } }
    std::string th = read_text("/sys/class/thermal/thermal_zone0/temp"); if (!th.empty()) j["thermal_zone0_mC"] = std::atol(th.c_str());
    return j;
}
bool write_report(const std::string& path, const json& rep) {
    const std::string tmp = path + ".tmp"; { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return false; f << rep.dump(2) << "\n"; if (!f) return false; }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}
long proc_cpu_ticks() { std::ifstream f("/proc/self/stat"); std::string l; std::getline(f, l); const size_t p = l.rfind(')'); if (p == std::string::npos) return -1; std::istringstream is(l.substr(p + 2)); std::string tok; long ut = 0, st = 0; for (int i = 3; i <= 15; ++i) { is >> tok; if (i == 14) ut = std::atol(tok.c_str()); if (i == 15) st = std::atol(tok.c_str()); } return ut + st; }
int open_fds() { int n = 0; if (DIR* d = opendir("/proc/self/fd")) { while (readdir(d)) ++n; closedir(d); } return n - 2; }
double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
json snap() { json j = resources(); j["open_fds"] = open_fds(); return j; }

// Synthetic mode. Exit: 0 pass, 1 numerical/finite/shape failure, 2 manifest or approvals, 3 gate / init, 4 inputs / report, 5 guard stop or abort.
// `real` = Stage B (--realface): same guarded inference, but behind the RealFaceManifest gates (model-use approval covering real faces, media approval + media manifest hash/content, RAM-scratch data paths,
// exact NPUFAC01 inputs hash) and with owner-only file permissions. The Stage A path (real == false) behaves as before.
int run_synthetic_mode(const std::string& manifest, bool describe, bool any_path, bool real = false) {
    SynthManifest sm; RealFaceManifest rm; std::string err;
    if (real) { if (!rm.load(manifest, err)) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return 2; } }
    else if (!sm.load(manifest, err)) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return 2; }
    const SynthManifest& m = real ? static_cast<const SynthManifest&>(rm) : sm;
    if (!real) for (const std::string* p : {&m.report_path, &m.dump_path})
        if (!any_path && (p->rfind("/storage/sd/npu_smoke/", 0) != 0 || p->find("..") != std::string::npos)) { std::fprintf(stderr, "face_npu_smoke: report/dump path must be under /storage/sd/npu_smoke/\n"); return 2; }
    SynthInputs in;
    if (real) {
        umask(077);                                                                                          // report and dump: owner only
        const int rc = realface_gate(rm, in, err); if (rc != 0) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return rc; }
    } else {
        std::vector<uint8_t> raw; if (!slurp(m.inputs_path, raw)) { std::fprintf(stderr, "face_npu_smoke: cannot read inputs %s\n", m.inputs_path.c_str()); return 4; }
        if (visualmemory::face_model_sha256(raw) != m.inputs_sha256) { std::fprintf(stderr, "face_npu_smoke: inputs sha256 differs from the manifest: refusing\n"); return 4; }
        if (!in.parse(raw, err)) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return 4; }
    }
    { const int rc = verify_model_hashes(m, err); if (rc != 0) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return rc; } }   // model hashes BEFORE any NPU context
    // ---- guard thread: 1 Hz read-only polls; the 60 s baseline is taken BEFORE any model is loaded
    SafetyGuard guard; std::mutex gm; std::atomic<bool> quit{false}; const double t0 = now_s();
    auto poll_once = [&]() { GuardSample s; s.t = now_s() - t0; poll_local_status(m.api_port, s); std::lock_guard<std::mutex> lk(gm); guard.feed(s); };
    std::thread poller([&]() { while (!quit) { const double a = now_s(); poll_once(); while (!quit && now_s() - a < 1.0) std::this_thread::sleep_for(std::chrono::milliseconds(50)); } });
    auto state = [&]() { std::lock_guard<std::mutex> lk(gm); return guard.state(); };
    auto finish = [&](int rc, const json& rep) { quit = true; poller.join(); (void)rep; return rc; };
    std::fprintf(stderr, "face_npu_smoke: 60 s Argus FPS / temperature baseline (no model loaded yet)...\n");
    while (now_s() - t0 < 60.0 && state() == GuardAction::Continue) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    bool refused = false; json brep; std::string why;
    { std::lock_guard<std::mutex> lk(gm); const json sm = guard.summary(false);
      if (guard.state() != GuardAction::Continue || sm["polls"].get<int>() < 30 || sm["poll_failures_total"].get<int>() > 3) { refused = true; why = guard.reason().empty() ? "too few readable status polls in the baseline" : guard.reason(); brep = {{"format", "npu-synth-report-v1"}, {"result", "refused_before_load"}, {"reason", why}, {"guard", guard.summary(true)}}; } }
    if (refused) { quit = true; poller.join(); write_report(m.report_path, brep); std::fprintf(stderr, "face_npu_smoke: baseline not clean (%s): nothing loaded\n", why.c_str()); return 5; }

    json rep; rep["resources_before_init"] = snap(); const long cpu0 = proc_cpu_ticks(); const double w0 = now_s();
    auto det = std::make_shared<argus_faces::RknnYuNetRunner>(argus_faces::RknnOptions{m.yunet.path, 2, {m.yunet.sha256}});
    auto emb = std::make_shared<argus_faces::RknnSFaceRunner>(argus_faces::RknnOptions{m.sface.path, 2, {m.sface.sha256}});
    const double ta = now_s(); const bool dok = det->init(); const double tb = now_s(); const bool eok = dok && emb->init(); const double tc = now_s();
    rep["load_ms"] = {{"yunet", (tb - ta) * 1000}, {"sface", eok ? (tc - tb) * 1000 : -1}}; rep["resources_after_load"] = snap();
    if (!dok || !eok) { std::fprintf(stderr, "face_npu_smoke: init failed: %s\n", (!dok ? det->last_error() : emb->last_error()).c_str()); rep["result"] = "init_failed"; { std::lock_guard<std::mutex> lk(gm); rep["guard"] = guard.summary(true); } det.reset(); emb.reset(); write_report(m.report_path, rep); return finish(3, rep); }
    rep["yunet_tensors"] = det->describe(); rep["sface_output_dim"] = emb->output_dim();
    if (describe) { std::cout << "YuNet tensors:\n" << det->describe() << "SFace output dimension: " << emb->output_dim() << "\n"; det.reset(); emb.reset(); return finish(0, rep); }

    SynthHooks hooks;
    hooks.check = [&]() { return state(); };
    hooks.npu_error = [&](const std::string& w) { std::lock_guard<std::mutex> lk(gm); guard.note_npu_error(w); };
    SynthResult r = run_synthetic(m, in, *det, *emb, hooks);
    const double wall = now_s() - w0; const long cpu1 = proc_cpu_ticks(); rep["resources_after_run"] = snap();
    rep["cpu"] = {{"process_cpu_s", (cpu1 - cpu0) / 100.0}, {"wall_s", wall}, {"cpu_pct_of_one_core", wall > 0 ? 100.0 * ((cpu1 - cpu0) / 100.0) / wall : 0.0}, {"note", "includes model load, CLK_TCK assumed 100"}};
    const double u0 = now_s(); det.reset(); emb.reset(); rep["unload_ms"] = (now_s() - u0) * 1000; rep["resources_after_unload"] = snap();
    std::this_thread::sleep_for(std::chrono::seconds(5));                                                      // cool-down polls after the release
    quit = true; poller.join();
    GuardAction fa = guard.state();
    rep["run"] = r.report; rep["failures"] = r.failures; rep["stopped_early"] = r.stopped; rep["guard"] = guard.summary(true);
    rep["result"] = fa == GuardAction::Abort ? "aborted" : fa == GuardAction::Stop ? "stopped" : (r.pass ? "pass" : "fail");
    rep["no_database_opened"] = true; rep["no_camera_opened"] = true;
    int rc = fa != GuardAction::Continue ? 5 : (r.pass ? 0 : 1);
    if (r.pass) { std::string we; if (!write_npz(m.dump_path, r.dump, we)) { std::fprintf(stderr, "face_npu_smoke: dump: %s\n", we.c_str()); rc = 4; } else rep["dump"] = {{"path", m.dump_path}, {"arrays", r.dump.size()}}; }
    if (!write_report(m.report_path, rep)) { std::fprintf(stderr, "face_npu_smoke: cannot write the report\n"); return 4; }
    std::printf(real ? "face_npu_smoke --realface: %s (guard: %s), report %s\n" : "face_npu_smoke --synthetic: %s (guard: %s), report %s\n", rep["result"].get<std::string>().c_str(), guard.reason().empty() ? "clean" : guard.reason().c_str(), m.report_path.c_str());
    for (const auto& f : r.failures) std::printf("  - %s\n", f.c_str());
    return rc;
}
bool safe_name(const std::string& n) { return !n.empty() && n.find('/') == std::string::npos && n.find("..") == std::string::npos; }
}

int main(int argc, char** argv) {
    std::string manifest, synth, realface; bool self = false, describe = false, any_path = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--self-test") self = true; else if (a == "--describe") describe = true; else if (a == "--allow-any-report-path") any_path = true;       // host tests only
        else if (a == "--manifest" && i + 1 < argc) manifest = argv[++i];
        else if (a == "--synthetic" && i + 1 < argc) synth = argv[++i];
        else if (a == "--realface" && i + 1 < argc) realface = argv[++i];
        else { std::fprintf(stderr, "usage: face_npu_smoke --self-test | --manifest M.json [--describe] | --synthetic S.json [--describe] | --realface R.json [--describe]\n"); return 2; }
    }
    if (self) { auto r = run_self_test(); std::cout << r.report.dump(2) << "\n"; return r.pass ? 0 : 1; }
    if (!synth.empty() && !realface.empty()) { std::fprintf(stderr, "face_npu_smoke: --synthetic and --realface are mutually exclusive\n"); return 2; }
    if (!realface.empty()) return run_synthetic_mode(realface, describe, any_path, true);
    if (!synth.empty()) return run_synthetic_mode(synth, describe, any_path);
    if (manifest.empty()) { std::fprintf(stderr, "face_npu_smoke: --manifest or --self-test required\n"); return 2; }
    Manifest m; std::string err;
    if (!m.load(manifest, err)) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return 2; }
    if (!any_path && (m.report_path.rfind("/storage/sd/npu_smoke/", 0) != 0 || m.report_path.find("..") != std::string::npos)) { std::fprintf(stderr, "face_npu_smoke: report path must be under /storage/sd/npu_smoke/\n"); return 2; }

    // 1. model hashes BEFORE any NPU context
    json before = resources();
    for (const ManifestModel* mm : {&m.yunet, &m.sface}) {
        std::vector<uint8_t> b; if (!slurp(mm->path, b)) { std::fprintf(stderr, "face_npu_smoke: cannot read %s\n", mm->path.c_str()); return 3; }
        const std::string h = visualmemory::face_model_sha256(b);
        if (h != mm->sha256) { std::fprintf(stderr, "face_npu_smoke: %s sha256 %s != manifest %s: refusing (no rknn_init)\n", mm->path.c_str(), h.c_str(), mm->sha256.c_str()); return 3; }
    }
    auto det = std::make_shared<argus_faces::RknnYuNetRunner>(argus_faces::RknnOptions{m.yunet.path, 2, {m.yunet.sha256}});
    auto emb = std::make_shared<argus_faces::RknnSFaceRunner>(argus_faces::RknnOptions{m.sface.path, 2, {m.sface.sha256}});
    if (!det->init()) { std::fprintf(stderr, "face_npu_smoke: YuNet: %s\n", det->last_error().c_str()); return 3; }
    if (!emb->init()) { std::fprintf(stderr, "face_npu_smoke: SFace: %s\n", emb->last_error().c_str()); return 3; }
    if (describe) { std::cout << "YuNet tensors:\n" << det->describe() << "SFace output dimension: " << emb->output_dim() << "\n"; return 0; }

    // 2. reference + the approved images named in it (no directory scan)
    Reference ref; if (!ref.load(m.reference_path, err)) { std::fprintf(stderr, "face_npu_smoke: %s\n", err.c_str()); return 4; }
    if (ref.dim != emb->output_dim()) { std::fprintf(stderr, "face_npu_smoke: SFace dimension %d != reference %d\n", emb->output_dim(), ref.dim); return 4; }
    std::vector<ImageBytes> images;
    for (const auto& ri : ref.images) {
        if (!safe_name(ri.file)) { std::fprintf(stderr, "face_npu_smoke: unsafe image name in the reference\n"); return 4; }
        ImageBytes ib; ib.file = ri.file; if (!slurp(m.images_dir + "/" + ri.file, ib.jpeg)) { std::fprintf(stderr, "face_npu_smoke: cannot read image %s\n", ri.file.c_str()); return 4; }
        ib.sha256 = visualmemory::face_model_sha256(ib.jpeg); images.push_back(std::move(ib));
    }
    RunResult r = run_smoke(m, ref, Thresholds{}, images, det, emb);
    r.report["resources"] = {{"before_init", before}, {"after", resources()}};
    r.report["no_database_opened"] = true; r.report["models_loaded"] = {{"yunet_id", det->id().version}, {"sface_id", emb->id().version}, {"sface_dim", emb->output_dim()}};
    if (!write_report(m.report_path, r.report)) { std::fprintf(stderr, "face_npu_smoke: cannot write the report %s\n", m.report_path.c_str()); return 4; }
    std::printf("face_npu_smoke: %s, report %s\n", r.pass ? "PASS" : "FAIL", m.report_path.c_str());
    for (const auto& f : r.failures) std::printf("  - %s\n", f.c_str());
    return r.pass ? 0 : 1;
}
