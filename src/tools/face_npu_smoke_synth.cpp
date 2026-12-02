// SPDX-License-Identifier: MIT
#include "face_npu_smoke_synth.h"

#include "visualmemory/face_yunet.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

namespace argus_npu_smoke {
using json = nlohmann::json;
using namespace visualmemory;

namespace {
std::string lower(std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return s; }
bool read_json(const std::string& path, json& j, std::string& err) {
    std::ifstream f(path, std::ios::binary); if (!f) { err = "cannot open " + path; return false; }
    std::stringstream ss; ss << f.rdbuf(); j = json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = path + " is not a JSON object"; return false; } return true;
}
ApprovalRec approval_from(const json& j, const char* key) {
    ApprovalRec a; if (!j.contains(key) || !j[key].is_object()) return a; const json& o = j[key];
    a.approved_by = o.value("approved_by", ""); a.reference = o.value("reference", ""); a.date = o.value("date", "");
    if (o.contains("scope") && o["scope"].is_array()) for (const auto& s : o["scope"]) if (s.is_string()) a.scope.push_back(s.get<std::string>());
    return a;
}
bool model_from(const json& j, const char* key, ManifestModel& m, std::string& err) {
    if (!j.contains(key) || !j[key].is_object()) { err = std::string("manifest: missing object '") + key + "'"; return false; }
    m.path = j[key].value("path", ""); m.sha256 = lower(j[key].value("sha256", "")); m.onnx_source_sha256 = lower(j[key].value("onnx_source_sha256", ""));
    if (m.path.empty() || m.sha256.size() != 64) { err = std::string("manifest: '") + key + "' needs path and a 64-hex sha256"; return false; } return true;
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t tab[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; ++i) { uint32_t c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; tab[i] = c; } init = true; }
    uint32_t c = 0xFFFFFFFFu; for (size_t i = 0; i < n; ++i) c = tab[(c ^ p[i]) & 0xFF] ^ (c >> 8); return c ^ 0xFFFFFFFFu;
}
void le16(std::string& s, uint16_t v) { s.push_back(static_cast<char>(v & 0xFF)); s.push_back(static_cast<char>(v >> 8)); }
void le32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>((v >> (8 * i)) & 0xFF)); }
std::string npy_bytes(const NpyArray& a) {
    std::string shape = "("; for (size_t i = 0; i < a.shape.size(); ++i) { shape += std::to_string(a.shape[i]); shape += (a.shape.size() == 1) ? "," : (i + 1 < a.shape.size() ? ", " : ""); } shape += ")";
    std::string h = "{'descr': '<f4', 'fortran_order': False, 'shape': " + shape + ", }";
    while ((10 + h.size() + 1) % 64 != 0) h.push_back(' '); h.push_back('\n');
    std::string out("\x93NUMPY", 6); out.push_back(1); out.push_back(0); le16(out, static_cast<uint16_t>(h.size())); out += h;
    out.append(reinterpret_cast<const char*>(a.data.data()), a.data.size() * sizeof(float)); return out;
}
Stat lat(const std::vector<double>& v) { return stat_of(v); }
json jstat(const Stat& s) { return {{"p50_ms", s.p50}, {"p95_ms", s.p95}, {"max_ms", s.max}, {"n", s.n}}; }
}

bool approval_complete(const ApprovalRec& a, const std::string& required_scope, std::string& why) {
    auto bad = [](const std::string& s) { const std::string l = lower(s); return s.empty() || s.find("__") != std::string::npos || l.find("pending") != std::string::npos || l.find("unsigned") != std::string::npos || l.find("replace_me") != std::string::npos || l.find("todo") != std::string::npos; };
    if (bad(a.approved_by)) { why = "approved_by is empty or a placeholder"; return false; }
    if (bad(a.reference)) { why = "reference is empty or a placeholder"; return false; }
    if (bad(a.date)) { why = "date is empty or a placeholder"; return false; }
    int y = 0, mo = 0, d = 0; char tail = 0;
    if (a.date.size() != 10 || std::sscanf(a.date.c_str(), "%4d-%2d-%2d%c", &y, &mo, &d, &tail) != 3 || mo < 1 || mo > 12 || d < 1 || d > 31) { why = "date is not ISO yyyy-mm-dd"; return false; }
    const std::time_t now = std::time(nullptr); std::tm g{}; gmtime_r(&now, &g);
    if (y * 10000 + mo * 100 + d > (g.tm_year + 1900) * 10000 + (g.tm_mon + 1) * 100 + g.tm_mday) { why = "date is in the future"; return false; }
    if (!required_scope.empty() && std::find(a.scope.begin(), a.scope.end(), required_scope) == a.scope.end()) { why = "scope does not include " + required_scope; return false; }
    return true;
}

bool SynthManifest::load(const std::string& path, std::string& err) {
    json j; if (!read_json(path, j, err)) return false;
    if (!model_from(j, "yunet_rknn", yunet, err) || !model_from(j, "sface_rknn", sface, err)) return false;
    inputs_path = j.value("inputs", ""); inputs_sha256 = lower(j.value("inputs_sha256", "")); report_path = j.value("report", ""); dump_path = j.value("dump", "");
    model_approval = approval_from(j, "model_approval"); hardware_approval = approval_from(j, "hardware_approval");
    npu_core = j.value("npu_core", 2); repeat = j.value("repeat", 5); api_port = j.value("api_port", 20300);
    if (inputs_path.empty() || inputs_sha256.size() != 64 || report_path.empty() || dump_path.empty()) { err = "manifest: inputs, a 64-hex inputs_sha256, report and dump are required"; return false; }
    std::string why;
    if (!approval_complete(model_approval, "xt5_smoke_test_standalone", why)) { err = "manifest: model_approval incomplete (" + why + "): model-use approval for the XT5 standalone smoke test is required; refusing"; return false; }
    if (!approval_complete(hardware_approval, "", why)) { err = "manifest: hardware_approval incomplete (" + why + "): the explicit hardware-test approval is required; refusing"; return false; }
    if (npu_core != 2) { err = "manifest: npu_core must be 2"; return false; }
    if (repeat < 1 || repeat > 100) { err = "manifest: repeat must be 1..100"; return false; }
    return true;
}

bool SynthInputs::parse(const std::vector<uint8_t>& f, std::string& err, const char* magic) {
    constexpr size_t Y = 3u * 384 * 640, S = 3u * 112 * 112;
    if (f.size() < 16 || std::memcmp(f.data(), magic, 8) != 0) { err = std::string("inputs: bad magic (not an ") + magic + " file)"; return false; }
    uint32_t a = 0, b = 0; std::memcpy(&a, f.data() + 8, 4); std::memcpy(&b, f.data() + 12, 4);   // little-endian host (aarch64 / x86)
    if (a < 1 || a > 64 || b < 1 || b > 256) { err = "inputs: tensor counts out of range"; return false; }
    if (f.size() != 16 + a * Y + b * S) { err = "inputs: file size does not match the counts"; return false; }
    ny = static_cast<int>(a); ns = static_cast<int>(b);
    yunet.assign(f.begin() + 16, f.begin() + 16 + a * Y); sface.assign(f.begin() + 16 + a * Y, f.end()); return true;
}

// ---------------------------------------------------------------------------------------------------- Stage B gates
bool path_is_ram_scratch(const std::string& p) {
    if (p.empty() || p[0] != '/' || p.find("..") != std::string::npos) return false;
    return p.rfind("/usr/local/", 0) == 0 || p.rfind("/tmp/", 0) == 0;
}

namespace {
bool iso_date_ok(const std::string& s, int& key) {
    int y = 0, mo = 0, d = 0; char tail = 0;
    if (s.size() != 10 || std::sscanf(s.c_str(), "%4d-%2d-%2d%c", &y, &mo, &d, &tail) != 3 || mo < 1 || mo > 12 || d < 1 || d > 31) return false;
    key = y * 10000 + mo * 100 + d; return true;
}
int today_key(const std::string& today_iso) {
    int k = 0; if (!today_iso.empty() && iso_date_ok(today_iso, k)) return k;
    const std::time_t now = std::time(nullptr); std::tm g{}; gmtime_r(&now, &g); return (g.tm_year + 1900) * 10000 + (g.tm_mon + 1) * 100 + g.tm_mday;
}
bool placeholder(const std::string& s) { const std::string l = lower(s); return s.empty() || s.find("__") != std::string::npos || l.find("pending") != std::string::npos || l.find("unsigned") != std::string::npos || l.find("replace_me") != std::string::npos || l.find("todo") != std::string::npos; }
bool str_field(const json& o, const char* k, std::string& why, const char* where) {
    if (!o.contains(k) || !o[k].is_string() || placeholder(o[k].get<std::string>())) { why = std::string(where) + "." + k + " is empty or a placeholder"; return false; } return true;
}
}

bool media_manifest_check(const json& m, const std::string& today_iso, std::string& why) {
    if (!m.is_object()) { why = "media manifest is not a JSON object"; return false; }
    if (m.value("synthetic", false)) { why = "media manifest is flagged synthetic: a real-face run refuses it"; return false; }
    if (m.value("kind", "") != "smoke_functional") { why = "media manifest kind must be smoke_functional"; return false; }
    if (!m.contains("approval") || !m["approval"].is_object()) { why = "media manifest has no approval block"; return false; }
    const json& a = m["approval"];
    for (const char* k : {"approved_by", "approval_ref", "date", "consent_basis", "permitted_use", "delete_by", "storage_path", "custodian"}) if (!str_field(a, k, why, "approval")) return false;
    if (lower(a["permitted_use"].get<std::string>()).find("evaluation") == std::string::npos) { why = "approval.permitted_use must be internal evaluation"; return false; }
    if (!a.contains("retention_days") || !a["retention_days"].is_number_integer() || a["retention_days"].get<long>() <= 0) { why = "approval.retention_days must be a positive integer"; return false; }
    if (!a.contains("encrypted_storage") || !a["encrypted_storage"].is_boolean()) { why = "approval.encrypted_storage must be true or an explicit false with an owner waiver"; return false; }
    if (a["encrypted_storage"] != true) {
        // Explicit, recorded project-owner waiver only (internal engineering test asset): the manifest must state plainly that storage is NOT encrypted and who accepted that.
        if (!a.contains("encrypted_storage_owner_waiver") || !a["encrypted_storage_owner_waiver"].is_object()) { why = "approval.encrypted_storage is false and there is no encrypted_storage_owner_waiver"; return false; }
        const json& w = a["encrypted_storage_owner_waiver"];
        for (const char* k : {"approved_by", "reference", "date", "statement"}) if (!str_field(w, k, why, "approval.encrypted_storage_owner_waiver")) return false;
    }
    if (!a.contains("access_list") || !a["access_list"].is_array() || a["access_list"].empty()) { why = "approval.access_list must be a non-empty list of named people"; return false; }
    for (const auto& x : a["access_list"]) if (!x.is_string() || placeholder(x.get<std::string>())) { why = "approval.access_list contains an empty or placeholder entry"; return false; }
    int dk = 0, ak = 0; const int tk = today_key(today_iso);
    if (!iso_date_ok(a["delete_by"].get<std::string>(), dk) || !iso_date_ok(a["date"].get<std::string>(), ak)) { why = "approval.date / delete_by are not ISO yyyy-mm-dd"; return false; }
    if (ak > tk) { why = "approval.date is in the future"; return false; }
    if (dk <= tk) { why = "approval.delete_by has passed: the data must be deleted, not processed"; return false; }
    if (!m.contains("participants") || !m["participants"].is_array() || m["participants"].size() < 2) { why = "media manifest needs at least two participants"; return false; }
    for (const auto& p : m["participants"]) {
        if (!p.is_object()) { why = "participant entry is not an object"; return false; }
        for (const char* k : {"name", "full_name", "email", "phone"}) if (p.contains(k)) { why = "participant record contains a personal identifier field"; return false; }
        const std::string id = p.value("identity", "");
        if (id.size() < 2 || id[0] != 'P' || !std::all_of(id.begin() + 1, id.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) { why = "participant identity is not a pseudonymous label (P001...)"; return false; }
        if (p.value("adult_confirmed", false) != true) { why = "participant " + id + ": adult not confirmed"; return false; }
        if (p.value("withdrawn", false)) { why = "participant " + id + " withdrew consent"; return false; }
        if (!str_field(p, "consent_ref", why, "participant") || !str_field(p, "consent_date", why, "participant")) return false;
    }
    return true;
}

namespace {
bool slurp_file(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary); if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); return !out.empty();
}
}

int realface_gate(const RealFaceManifest& m, SynthInputs& in, std::string& err) {
    std::vector<uint8_t> mm; if (!slurp_file(m.media_manifest_path, mm)) { err = "cannot read the media manifest"; return 2; }
    if (face_model_sha256(mm) != m.media_manifest_sha256) { err = "media manifest sha256 differs from the manifest: refusing"; return 2; }
    const json mj = json::parse(std::string(mm.begin(), mm.end()), nullptr, false); std::string why;
    if (mj.is_discarded()) { err = "media manifest not authorised for use (not valid JSON): refusing"; return 2; }
    if (!media_manifest_check(mj, "", why)) { err = "media manifest not authorised for use (" + why + "): refusing"; return 2; }
    std::vector<uint8_t> raw; if (!slurp_file(m.inputs_path, raw)) { err = "cannot read inputs"; return 4; }
    if (face_model_sha256(raw) != m.inputs_sha256) { err = "inputs sha256 differs from the manifest: refusing"; return 4; }
    if (!in.parse(raw, err, "NPUFAC01")) return 4;
    return 0;
}

int verify_model_hashes(const SynthManifest& m, std::string& err) {
    for (const ManifestModel* mm : {&m.yunet, &m.sface}) {
        std::vector<uint8_t> b; if (!slurp_file(mm->path, b)) { err = "cannot read " + mm->path; return 3; }
        const std::string h = face_model_sha256(b);
        if (h != mm->sha256) { err = mm->path + " sha256 " + h + " != manifest " + mm->sha256 + ": refusing (no rknn_init)"; return 3; }
    }
    return 0;
}

bool RealFaceManifest::load(const std::string& path, std::string& err) {
    real_face = true;
    json j; if (!read_json(path, j, err)) return false;
    if (!model_from(j, "yunet_rknn", yunet, err) || !model_from(j, "sface_rknn", sface, err)) return false;
    inputs_path = j.value("inputs", ""); inputs_sha256 = lower(j.value("inputs_sha256", "")); report_path = j.value("report", ""); dump_path = j.value("dump", "");
    media_manifest_path = j.value("media_manifest", ""); media_manifest_sha256 = lower(j.value("media_manifest_sha256", ""));
    model_approval = approval_from(j, "model_approval"); hardware_approval = approval_from(j, "hardware_approval"); media_approval = approval_from(j, "media_approval"); sd_storage_approval = approval_from(j, "sd_storage_approval");
    npu_core = j.value("npu_core", 2); repeat = j.value("repeat", 5); api_port = j.value("api_port", 20300);
    if (inputs_path.empty() || inputs_sha256.size() != 64 || report_path.empty() || dump_path.empty()) { err = "manifest: inputs, a 64-hex inputs_sha256, report and dump are required"; return false; }
    if (media_manifest_path.empty() || media_manifest_sha256.size() != 64) { err = "manifest: media_manifest and a 64-hex media_manifest_sha256 are required for real-face mode"; return false; }
    std::string why;
    if (!approval_complete(model_approval, kRealFaceModelScope, why)) { err = "manifest: model_approval does not cover real-face evaluation (" + why + "): refusing"; return false; }
    if (!approval_complete(media_approval, kRealFaceMediaScope, why)) { err = "manifest: media_approval incomplete (" + why + "): refusing"; return false; }
    if (!approval_complete(hardware_approval, "", why)) { err = "manifest: hardware_approval incomplete (" + why + "): the explicit hardware-test approval is required; refusing"; return false; }
    if (npu_core != 2) { err = "manifest: npu_core must be 2"; return false; }
    if (repeat < 1 || repeat > 100) { err = "manifest: repeat must be 1..100"; return false; }
    // Real-face data may live only in RAM scratch, unless a specific approval names the VFAT card.
    for (const std::string* p : {&inputs_path, &report_path, &dump_path, &media_manifest_path}) {
        if (p->find("..") != std::string::npos || p->empty() || (*p)[0] != '/') { err = "manifest: data paths must be absolute and contain no '..'"; return false; }
        if (!path_is_ram_scratch(*p)) {
            if (p->rfind("/storage/sd/", 0) != 0) { err = "manifest: data path " + *p + " is outside /usr/local, /tmp and /storage/sd: refusing"; return false; }
            if (!approval_complete(sd_storage_approval, kSdStorageScope, why)) { err = "manifest: " + *p + " is on the unencrypted VFAT card and no complete sd_storage_approval (scope " + std::string(kSdStorageScope) + ") exists (" + why + "): refusing"; return false; }
        }
    }
    return true;
}

bool write_npz(const std::string& path, const std::vector<NpyArray>& arrays, std::string& err) {
    std::string body, central; uint16_t n = 0;
    for (const auto& a : arrays) {
        size_t cnt = 1; for (long d : a.shape) cnt *= static_cast<size_t>(d);
        if (cnt != a.data.size()) { err = "npz: shape does not match data for " + a.name; return false; }
        const std::string data = npy_bytes(a), fname = a.name + ".npy";
        const uint32_t crc = crc32(reinterpret_cast<const uint8_t*>(data.data()), data.size()), off = static_cast<uint32_t>(body.size());
        std::string lh; le32(lh, 0x04034b50); le16(lh, 20); le16(lh, 0); le16(lh, 0); le16(lh, 0); le16(lh, 0x21); le32(lh, crc); le32(lh, static_cast<uint32_t>(data.size())); le32(lh, static_cast<uint32_t>(data.size())); le16(lh, static_cast<uint16_t>(fname.size())); le16(lh, 0);
        body += lh; body += fname; body += data;
        le32(central, 0x02014b50); le16(central, 20); le16(central, 20); le16(central, 0); le16(central, 0); le16(central, 0); le16(central, 0x21); le32(central, crc); le32(central, static_cast<uint32_t>(data.size())); le32(central, static_cast<uint32_t>(data.size()));
        le16(central, static_cast<uint16_t>(fname.size())); le16(central, 0); le16(central, 0); le16(central, 0); le16(central, 0); le32(central, 0); le32(central, off); central += fname; ++n;
    }
    std::string eocd; le32(eocd, 0x06054b50); le16(eocd, 0); le16(eocd, 0); le16(eocd, n); le16(eocd, n); le32(eocd, static_cast<uint32_t>(central.size())); le32(eocd, static_cast<uint32_t>(body.size())); le16(eocd, 0);
    const std::string tmp = path + ".tmp"; { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) { err = "cannot write " + tmp; return false; } f << body << central << eocd; if (!f) { err = "write failed"; return false; } }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) { err = "rename failed"; return false; } return true;
}

SynthResult run_synthetic(const SynthManifest& m, const SynthInputs& in, YuNetRunner& det, FaceEmbedRunner& emb, const SynthHooks& hooks) {
    SynthResult R; json rep; auto fail = [&](const std::string& s) { R.failures.push_back(s); };
    rep["tool"] = "face_npu_smoke"; rep["format"] = m.real_face ? "npu-realface-report-v1" : "npu-synth-report-v1"; rep["inputs"] = {{"yunet_tensors", in.ny}, {"sface_tensors", in.ns}, {"sha256", m.inputs_sha256}}; rep["repeat"] = m.repeat; rep["npu_core"] = m.npu_core;
    rep["models"] = {{"yunet", {{"rknn_sha256", m.yunet.sha256}}}, {"sface", {{"rknn_sha256", m.sface.sha256}}}};
    rep["model_approval"] = {{"approved_by", m.model_approval.approved_by}, {"reference", m.model_approval.reference}, {"date", m.model_approval.date}};
    rep["hardware_approval"] = {{"approved_by", m.hardware_approval.approved_by}, {"reference", m.hardware_approval.reference}, {"date", m.hardware_approval.date}};
    rep["note"] = m.real_face ? "REAL-FACE (Stage B) smoke test, n=2 people: functional only, no accuracy claim, no threshold; the dump holds biometric-derived tensors (PII); numerical comparison against ONNX is done on the host by scripts/face/compare_realface_dump.py"
                              : "generated non-face tensors only; no accuracy claim; numerical comparison against ONNX is done on the host by scripts/face/compare_device_dump.py from the dump";
    GuardAction act = GuardAction::Continue; std::string stop_reason;
    auto gate = [&]() { if (hooks.check) act = hooks.check(); return act == GuardAction::Continue; };
    const int W = det.input_w(), H = det.input_h();
    if (W != 640 || H != 384) { fail("YuNet runner geometry is not 640x384"); R.report = rep; return R; }
    const size_t Yn = 3u * 384 * 640, Sn = 3u * 112 * 112; const char* kinds[4] = {"cls", "obj", "bbox", "kps"}; const int width[4] = {1, 1, 4, 10}; const int strides[3] = {8, 16, 32};

    // ---------------- YuNet
    std::vector<double> y_ms, y_rt; std::vector<float> in_f(Yn);
    std::vector<std::vector<float>> y_out(12), y_all(12); long y_nonfinite = 0, y_done = 0; double repeat_diff_max = 0; json y_range = json::object();
    std::vector<float> y_min(12, 1e30f), y_max(12, -1e30f);
    auto fill_yunet = [&](int i) { const uint8_t* p = in.yunet.data() + static_cast<size_t>(i) * Yn; for (size_t k = 0; k < Yn; ++k) in_f[k] = static_cast<float>(p[k]); };
    YuNetOutputs o;
    if (gate()) { fill_yunet(0); if (!det.run(in_f.data(), o)) { if (hooks.npu_error) hooks.npu_error("YuNet warm-up: " + det.last_error()); fail("YuNet warm-up run failed: " + det.last_error()); } }
    for (int i = 0; i < in.ny && R.failures.empty(); ++i) {
        fill_yunet(i); std::vector<std::vector<float>> first(12);
        for (int r = 0; r < m.repeat; ++r) {
            if (!gate()) { R.stopped = true; break; }
            const auto t0 = std::chrono::steady_clock::now();
            if (!det.run(in_f.data(), o)) { if (hooks.npu_error) hooks.npu_error("YuNet: " + det.last_error()); fail("YuNet run failed: " + det.last_error()); break; }
            y_ms.push_back(ms_since(t0)); y_rt.push_back(det.last_latency_ms()); ++y_done;
            for (int k = 0; k < 4; ++k) for (int s = 0; s < 3; ++s) {
                const YuNetStrideOutput& so = o.s[s]; const std::vector<float>* v = k == 0 ? &so.cls : k == 1 ? &so.obj : k == 2 ? &so.bbox : &so.kps;
                const size_t A = static_cast<size_t>((384 / strides[s]) * (640 / strides[s])), idx = static_cast<size_t>(k * 3 + s);
                if (v->size() != A * static_cast<size_t>(width[k])) { fail(std::string("YuNet ") + kinds[k] + "_" + std::to_string(strides[s]) + " has " + std::to_string(v->size()) + " values, expected " + std::to_string(A * width[k])); continue; }
                for (float x : *v) { if (!std::isfinite(x)) ++y_nonfinite; else { y_min[idx] = std::min(y_min[idx], x); y_max[idx] = std::max(y_max[idx], x); } }
                if (r == 0) first[idx] = *v; else for (size_t q = 0; q < v->size(); ++q) repeat_diff_max = std::max(repeat_diff_max, static_cast<double>(std::fabs((*v)[q] - first[idx][q])));
                if (r == m.repeat - 1) y_out[idx] = *v;
            }
        }
        if (R.stopped || !R.failures.empty()) break;
        for (size_t k = 0; k < 12; ++k) y_all[k].insert(y_all[k].end(), y_out[k].begin(), y_out[k].end());
    }
    if (y_nonfinite) fail("YuNet produced " + std::to_string(y_nonfinite) + " non-finite output values");
    for (int k = 0; k < 4; ++k) for (int s = 0; s < 3; ++s) { const size_t idx = static_cast<size_t>(k * 3 + s); y_range[std::string(kinds[k]) + "_" + std::to_string(strides[s])] = {{"min", y_min[idx]}, {"max", y_max[idx]}}; }
    rep["yunet"] = {{"inferences", y_done}, {"wall_latency", jstat(lat(y_ms))}, {"runner_latency", jstat(lat(y_rt))}, {"non_finite_values", y_nonfinite}, {"max_abs_diff_between_repeats", repeat_diff_max}, {"output_range", y_range}};
    if (repeat_diff_max != 0.0 && !R.stopped) rep["yunet"]["warning"] = "outputs differ between repeats of the same input (non-deterministic)";

    // ---------------- SFace
    std::vector<double> s_ms, s_rt; std::vector<std::vector<float>> s_raw; long s_bad = 0; double norm_min = 1e30, norm_max = 0, rep_diff = 0; const int dim = emb.output_dim();
    json s_norm = json::array();
    if (!R.stopped && R.failures.empty()) {
        AlignedFace f; f.width = f.height = 112; f.rgb.resize(Sn);
        auto fill_sface = [&](int i) { const uint8_t* p = in.sface.data() + static_cast<size_t>(i) * Sn; const size_t plane = 112u * 112; for (size_t px = 0; px < plane; ++px) for (int c = 0; c < 3; ++c) f.rgb[px * 3 + c] = p[c * plane + px]; };
        std::vector<float> out;
        if (gate()) { fill_sface(0); if (!emb.run(f, out)) { if (hooks.npu_error) hooks.npu_error("SFace warm-up: " + emb.last_error()); fail("SFace warm-up run failed: " + emb.last_error()); } }
        for (int i = 0; i < in.ns && R.failures.empty(); ++i) {
            fill_sface(i); std::vector<float> first, last;
            for (int r = 0; r < m.repeat; ++r) {
                if (!gate()) { R.stopped = true; break; }
                const auto t0 = std::chrono::steady_clock::now();
                if (!emb.run(f, out)) { if (hooks.npu_error) hooks.npu_error("SFace: " + emb.last_error()); fail("SFace run failed: " + emb.last_error()); break; }
                s_ms.push_back(ms_since(t0)); s_rt.push_back(emb.last_latency_ms());
                if (static_cast<int>(out.size()) != dim || dim != 128) { fail("SFace output has " + std::to_string(out.size()) + " values (expected 128)"); break; }
                if (r == 0) first = out; else for (int q = 0; q < dim; ++q) rep_diff = std::max(rep_diff, static_cast<double>(std::fabs(out[q] - first[q])));
                last = out;
            }
            if (R.stopped || !R.failures.empty()) break;
            std::vector<float> n = last; double sq = 0; for (float x : last) sq += static_cast<double>(x) * x;
            const EmbeddingCheck c = validate_and_normalise_embedding(n, dim);
            double nn = 0; for (float x : n) nn += static_cast<double>(x) * x;
            if (!c.ok) { ++s_bad; fail("SFace embedding " + std::to_string(i) + " rejected: " + c.why); }
            norm_min = std::min(norm_min, std::sqrt(sq)); norm_max = std::max(norm_max, std::sqrt(sq)); s_norm.push_back({{"raw_l2", std::sqrt(sq)}, {"normalised_l2", std::sqrt(nn)}});
            s_raw.push_back(last);
        }
    }
    rep["sface"] = {{"inferences", s_ms.size()}, {"wall_latency", jstat(lat(s_ms))}, {"runner_latency", jstat(lat(s_rt))}, {"embedding_dim", dim}, {"invalid_embeddings", s_bad}, {"raw_l2_min", s_raw.empty() ? 0.0 : norm_min}, {"raw_l2_max", norm_max}, {"per_tensor_norms", s_norm}, {"max_abs_diff_between_repeats", rep_diff}};

    // ---------------- dump (complete data only; names = the ONNX output names, shapes [N,A,C] like the ONNX outputs stacked over N)
    if (!R.stopped && R.failures.empty()) {
        for (int k = 0; k < 4; ++k) for (int s = 0; s < 3; ++s) {
            NpyArray a; a.name = std::string(kinds[k]) + "_" + std::to_string(strides[s]); a.shape = {static_cast<long>(in.ny), static_cast<long>((384 / strides[s]) * (640 / strides[s])), static_cast<long>(width[k])};
            a.data = y_all[static_cast<size_t>(k * 3 + s)]; R.dump.push_back(std::move(a));
        }
        NpyArray f; f.name = "fc1"; f.shape = {static_cast<long>(s_raw.size()), static_cast<long>(dim)}; for (const auto& e : s_raw) f.data.insert(f.data.end(), e.begin(), e.end()); R.dump.push_back(std::move(f));
    }
    R.stopped = R.stopped || act != GuardAction::Continue;
    rep["guard_action_at_end"] = act == GuardAction::Continue ? "continue" : act == GuardAction::Stop ? "stop" : "abort";
    R.report = rep; R.pass = R.failures.empty() && !R.stopped;
    return R;
}

} // namespace argus_npu_smoke
