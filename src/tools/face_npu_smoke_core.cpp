// SPDX-License-Identifier: MIT
#include "face_npu_smoke_core.h"

#include "jpeg_decoder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <map>
#include <sstream>

namespace argus_npu_smoke {
using json = nlohmann::json;
using namespace visualmemory;

namespace {
bool read_json(const std::string& path, json& j, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::stringstream ss; ss << f.rdbuf();
    j = json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = path + " is not a JSON object"; return false; }
    return true;
}
std::string lower(std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return s; }
bool model_from(const json& j, const char* key, ManifestModel& m, std::string& err) {
    if (!j.contains(key) || !j[key].is_object()) { err = std::string("manifest: missing object '") + key + "'"; return false; }
    const json& o = j[key];
    m.path = o.value("path", ""); m.sha256 = lower(o.value("sha256", "")); m.onnx_source_sha256 = lower(o.value("onnx_source_sha256", ""));
    if (m.path.empty() || m.sha256.size() != 64 || m.onnx_source_sha256.size() != 64) { err = std::string("manifest: '") + key + "' needs path, a 64-hex sha256 and a 64-hex onnx_source_sha256"; return false; }
    return true;
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
}

bool Manifest::load(const std::string& path, std::string& err) {
    json j; if (!read_json(path, j, err)) return false;
    if (!model_from(j, "yunet_rknn", yunet, err) || !model_from(j, "sface_rknn", sface, err)) return false;
    images_dir = j.value("images_dir", ""); reference_path = j.value("reference", ""); report_path = j.value("report", ""); approval_reference = j.value("approval_reference", "");
    npu_core = j.value("npu_core", 2); repeat = j.value("repeat", 5);
    if (images_dir.empty() || reference_path.empty() || report_path.empty()) { err = "manifest: images_dir, reference and report are required"; return false; }
    if (approval_reference.empty()) { err = "manifest: approval_reference (the written model-use and media approval) is required"; return false; }
    if (npu_core != 2) { err = "manifest: npu_core must be 2 (Face Search core); the smoke test never uses another core"; return false; }
    if (repeat < 1 || repeat > 50) { err = "manifest: repeat must be 1..50"; return false; }
    return true;
}

bool Reference::load(const std::string& path, std::string& err) {
    json j; if (!read_json(path, j, err)) return false;
    if (j.value("format", "") != "npu-smoke-reference-v1") { err = "reference: unsupported format"; return false; }
    yunet_onnx_sha256 = lower(j.value("yunet_onnx_sha256", "")); sface_onnx_sha256 = lower(j.value("sface_onnx_sha256", "")); dim = j.value("dim", 0);
    if (!j.contains("images") || !j["images"].is_array()) { err = "reference: images missing"; return false; }
    for (const auto& ji : j["images"]) {
        RefImage ri; ri.file = ji.value("file", ""); ri.sha256 = lower(ji.value("sha256", "")); ri.width = ji.value("width", 0); ri.height = ji.value("height", 0);
        for (const auto& jf : ji.value("faces", json::array())) {
            RefFace f; const auto& b = jf.at("box"); for (int k = 0; k < 4; ++k) f.box[k] = b.at(k).get<int>();
            f.score = jf.value("score", 0.0f);
            const auto& l = jf.at("landmarks"); for (int p = 0; p < 5; ++p) { f.lm[p][0] = l.at(p).at(0).get<float>(); f.lm[p][1] = l.at(p).at(1).get<float>(); }
            f.accepted = jf.value("accepted", false); f.reject_reason = jf.value("reject_reason", "");
            if (f.accepted) { f.embedding = jf.at("embedding").get<std::vector<float>>(); if (dim > 0 && static_cast<int>(f.embedding.size()) != dim) { err = "reference: embedding size != dim"; return false; } }
            ri.faces.push_back(std::move(f));
        }
        images.push_back(std::move(ri));
    }
    if (images.empty() || yunet_onnx_sha256.size() != 64 || sface_onnx_sha256.size() != 64) { err = "reference: needs images and both ONNX source hashes"; return false; }
    return true;
}

Stat stat_of(std::vector<double> v) {
    Stat s; s.n = v.size(); if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) { const double r = p * (v.size() - 1); const size_t i = static_cast<size_t>(r); const double f = r - i; return i + 1 < v.size() ? v[i] * (1 - f) + v[i + 1] * f : v[i]; };
    s.p50 = pct(0.5); s.p95 = pct(0.95); s.max = v.back(); return s;
}

double box_iou(const int a[4], const int b[4]) {
    const double x0 = std::max(a[0], b[0]), y0 = std::max(a[1], b[1]), x1 = std::min(a[0] + a[2], b[0] + b[2]), y1 = std::min(a[1] + a[3], b[1] + b[3]);
    const double iw = std::max(0.0, x1 - x0), ih = std::max(0.0, y1 - y0), inter = iw * ih, uni = static_cast<double>(a[2]) * a[3] + static_cast<double>(b[2]) * b[3] - inter;
    return uni > 0 ? inter / uni : 0.0;
}

double kendall_tau(const std::vector<double>& a, const std::vector<double>& b) {
    const size_t n = std::min(a.size(), b.size()); if (n < 2) return 1.0;
    double c = 0, d = 0;
    for (size_t i = 0; i < n; ++i) for (size_t j = i + 1; j < n; ++j) { const double s = (a[i] - a[j]) * (b[i] - b[j]); if (s > 0) ++c; else if (s < 0) ++d; }
    const double pairs = n * (n - 1) / 2.0; return (c - d) / pairs;
}

namespace {
struct Matched { int image = -1, dev = -1, ref = -1; std::vector<float> dev_emb, ref_emb; };

json stat_json(const Stat& s) { return {{"n", s.n}, {"p50_ms", s.p50}, {"p95_ms", s.p95}, {"max_ms", s.max}}; }
}

RunResult run_smoke(const Manifest& m, const Reference& ref, const Thresholds& th, const std::vector<ImageBytes>& images,
                    std::shared_ptr<YuNetRunner> det_runner, std::shared_ptr<FaceEmbedRunner> emb_runner) {
    RunResult R; json rep;
    auto fail = [&](const std::string& s) { R.failures.push_back(s); };
    rep["tool"] = "face_npu_smoke"; rep["format"] = "npu-smoke-report-v1";
    rep["approval_reference"] = m.approval_reference; rep["npu_core"] = m.npu_core; rep["repeat"] = m.repeat;
    rep["models"] = {{"yunet", {{"rknn_sha256", m.yunet.sha256}, {"onnx_source_sha256", m.yunet.onnx_source_sha256}, {"input", std::to_string(kYuNetInW) + "x" + std::to_string(kYuNetInH) + " fixed"}}},
                     {"sface", {{"rknn_sha256", m.sface.sha256}, {"onnx_source_sha256", m.sface.onnx_source_sha256}}}};
    rep["thresholds_proposed"] = {{"box_iou_min", th.box_iou_min}, {"landmark_px_max", th.landmark_px_max}, {"score_delta_max", th.score_delta_max}, {"embedding_cosine_min", th.embedding_cosine_min},
                                  {"pair_delta_max", th.pair_delta_max}, {"kendall_tau_min", th.kendall_tau_min}, {"must_match_score", th.must_match_score}};
    if (m.yunet.onnx_source_sha256 != ref.yunet_onnx_sha256) fail("YuNet ONNX source hash in the manifest differs from the reference's");
    if (m.sface.onnx_source_sha256 != ref.sface_onnx_sha256) fail("SFace ONNX source hash in the manifest differs from the reference's");

    auto det = std::make_shared<YuNetFaceDetector>(det_runner, YuNetDecodeConfig{}, false, YuNetPad::Symmetric);
    auto aligner = make_similarity_aligner();
    SFaceEmbedder emb(emb_runner);
    FaceQualityConfig q; q.make_crops = false;                                    // everything else = the defaults the host reference uses (min_det_score 0.60, 40 px, sharpness 8)
    FaceAnalyzer an(*det, *aligner, emb, q);

    std::vector<double> t_detect, t_align, t_embed, t_total, t_decode;
    std::vector<Matched> matched; json jimgs = json::array();
    double repeat_cos_min = 1.0; int invalid_out = 0;
    double iou_min = 1, lm_max = 0, score_dmax = 0, emb_cos_min = 1;

    for (size_t ii = 0; ii < images.size(); ++ii) {
        const ImageBytes& ib = images[ii]; json ji = {{"file", ib.file}, {"sha256", ib.sha256}};
        const RefImage* ri = nullptr; for (const auto& r : ref.images) if (r.file == ib.file) ri = &r;
        if (!ri) { fail(ib.file + ": not in the reference"); ji["error"] = "not in reference"; jimgs.push_back(ji); continue; }
        if (lower(ib.sha256) != ri->sha256) { fail(ib.file + ": image SHA-256 differs from the reference (not the approved file)"); ji["error"] = "image hash mismatch"; jimgs.push_back(ji); continue; }
        FaceAnalysis first; std::string err;
        if (an.analyze_jpeg(ib.jpeg, first, err, true) != FaceAnalyzer::Status::Ok) { fail(ib.file + ": analysis failed: " + err); ji["error"] = err; jimgs.push_back(ji); continue; }   // warm-up (not timed)
        FaceAnalysis a; std::vector<std::vector<float>> prev;
        for (int k = 0; k < m.repeat; ++k) {
            FaceAnalysis cur;
            if (an.analyze_jpeg(ib.jpeg, cur, err, true) != FaceAnalyzer::Status::Ok) { fail(ib.file + ": repeat analysis failed: " + err); break; }
            t_decode.push_back(cur.decode_ms); t_detect.push_back(cur.detect_ms); t_align.push_back(cur.align_ms); t_embed.push_back(cur.embed_ms);
            t_total.push_back(cur.decode_ms + cur.detect_ms + cur.align_ms + cur.embed_ms);
            if (k == 0) a = cur;
            else if (cur.faces.size() == a.faces.size())        // run-to-run determinism of the NPU
                for (size_t f = 0; f < cur.faces.size(); ++f) if (cur.faces[f].accepted && a.faces[f].accepted) repeat_cos_min = std::min(repeat_cos_min, face_cosine(cur.faces[f].embedding, a.faces[f].embedding));
        }
        invalid_out += a.invalid_embeddings + a.invalid_detections;
        ji["image_size"] = {a.image_width, a.image_height};
        // greedy match by IoU against ALL reference faces (accepted or rejected)
        std::vector<char> used(ri->faces.size(), 0); json jf = json::array();
        for (size_t d = 0; d < a.faces.size(); ++d) {
            const auto& o = a.faces[d]; int best = -1; double bi = th.match_iou; int db[4] = {o.face.x, o.face.y, o.face.w, o.face.h};
            for (size_t r = 0; r < ri->faces.size(); ++r) { if (used[r]) continue; const double v = box_iou(db, ri->faces[r].box); if (v > bi) { bi = v; best = static_cast<int>(r); } }
            json f = {{"device", {{"box", {o.face.x, o.face.y, o.face.w, o.face.h}}, {"score", o.face.score}, {"accepted", o.accepted}, {"reject_reason", o.reject_reason}}}};
            if (best < 0) {
                f["match"] = "no_reference_face";
                if (o.face.score >= th.must_match_score) fail(ib.file + ": device face " + std::to_string(d) + " (score " + std::to_string(o.face.score) + ") has no reference face");
                jf.push_back(f); continue;
            }
            used[best] = 1; const RefFace& rf = ri->faces[best];
            double lme = 0; for (int p = 0; p < 5; ++p) lme = std::max(lme, static_cast<double>(std::hypot(o.face.landmarks[p].x - rf.lm[p][0], o.face.landmarks[p].y - rf.lm[p][1])));
            const double sd = std::fabs(o.face.score - rf.score);
            f["reference"] = {{"box", {rf.box[0], rf.box[1], rf.box[2], rf.box[3]}}, {"score", rf.score}, {"accepted", rf.accepted}, {"reject_reason", rf.reject_reason}};
            f["box_iou"] = bi; f["landmark_max_px"] = lme; f["score_delta"] = sd;
            iou_min = std::min(iou_min, bi); lm_max = std::max(lm_max, lme); score_dmax = std::max(score_dmax, sd);
            if (bi < th.box_iou_min) fail(ib.file + ": box IoU " + std::to_string(bi) + " < " + std::to_string(th.box_iou_min));
            if (lme > th.landmark_px_max) fail(ib.file + ": landmark error " + std::to_string(lme) + " px > " + std::to_string(th.landmark_px_max));
            if (sd > th.score_delta_max) fail(ib.file + ": score delta " + std::to_string(sd) + " > " + std::to_string(th.score_delta_max));
            if (o.accepted != rf.accepted || (!o.accepted && o.reject_reason != rf.reject_reason)) fail(ib.file + ": gate verdict differs (device " + (o.accepted ? "accepted" : o.reject_reason) + ", reference " + (rf.accepted ? "accepted" : rf.reject_reason) + ")");
            if (o.accepted && rf.accepted) {
                const double c = face_cosine(o.embedding, rf.embedding); f["embedding_cosine"] = std::isfinite(c) ? json(c) : json(nullptr);
                if (!(c >= th.embedding_cosine_min)) fail(ib.file + ": embedding cosine to the ONNX embedding " + std::to_string(c) + " < " + std::to_string(th.embedding_cosine_min));
                else emb_cos_min = std::min(emb_cos_min, c);
                Matched mm; mm.image = static_cast<int>(ii); mm.dev = static_cast<int>(d); mm.ref = best; mm.dev_emb = o.embedding; mm.ref_emb = rf.embedding; matched.push_back(std::move(mm));
            }
            jf.push_back(f);
        }
        for (size_t r = 0; r < ri->faces.size(); ++r) if (!used[r]) {
            json f = {{"match", "reference_face_missing_on_device"}, {"reference", {{"box", {ri->faces[r].box[0], ri->faces[r].box[1], ri->faces[r].box[2], ri->faces[r].box[3]}}, {"score", ri->faces[r].score}}}};
            if (ri->faces[r].score >= th.must_match_score) fail(ib.file + ": reference face " + std::to_string(r) + " (score " + std::to_string(ri->faces[r].score) + ") not detected on the device");
            jf.push_back(f);
        }
        ji["faces"] = jf; ji["device_faces"] = a.faces.size(); ji["reference_faces"] = ri->faces.size(); jimgs.push_back(ji);
    }
    rep["images"] = jimgs;
    if (invalid_out > 0) fail("non-finite / zero / wrong-size model output rejected " + std::to_string(invalid_out) + " time(s)");
    if (repeat_cos_min < 0.99999) fail("device embeddings are not repeatable between runs (min cosine " + std::to_string(repeat_cos_min) + ")");

    // pairwise similarity agreement over all matched accepted faces
    json jp = {{"faces", matched.size()}};
    if (matched.size() >= 3) {
        std::vector<double> sd, sr; double dmax = 0; const size_t n = matched.size();
        std::vector<std::vector<double>> md(n, std::vector<double>(n, 0)), mr = md;
        for (size_t i = 0; i < n; ++i) for (size_t j = 0; j < n; ++j) { md[i][j] = face_cosine(matched[i].dev_emb, matched[j].dev_emb); mr[i][j] = face_cosine(matched[i].ref_emb, matched[j].ref_emb); }
        for (size_t i = 0; i < n; ++i) for (size_t j = i + 1; j < n; ++j) { sd.push_back(md[i][j]); sr.push_back(mr[i][j]); dmax = std::max(dmax, std::fabs(md[i][j] - mr[i][j])); }
        int nn_same = 0;
        for (size_t i = 0; i < n; ++i) {
            size_t bd = i == 0 ? 1 : 0, br = bd; for (size_t j = 0; j < n; ++j) { if (j == i) continue; if (md[i][j] > md[i][bd]) bd = j; if (mr[i][j] > mr[i][br]) br = j; }
            nn_same += bd == br;
        }
        const double tau = kendall_tau(sd, sr);
        jp.update({{"max_abs_pair_delta", dmax}, {"kendall_tau", tau}, {"nearest_neighbour_identical", nn_same}, {"of", n}});
        jp["cosine_matrix_device"] = md; jp["cosine_matrix_onnx"] = mr;
        if (!std::isfinite(dmax) || dmax > th.pair_delta_max) fail("pairwise similarity delta " + std::to_string(dmax) + " > " + std::to_string(th.pair_delta_max));
        if (!(tau >= th.kendall_tau_min)) fail("pairwise ranking agreement (Kendall tau) " + std::to_string(tau) + " < " + std::to_string(th.kendall_tau_min));
        if (nn_same != static_cast<int>(n)) fail("nearest neighbour differs for " + std::to_string(n - nn_same) + " face(s)");
    } else {
        jp["note"] = "fewer than 3 matched accepted faces: pairwise agreement not evaluated (a smoke dataset needs at least 3 accepted faces)";
        fail("fewer than 3 matched accepted faces: ranking agreement cannot be established");
    }
    rep["pairwise"] = jp;
    rep["summary"] = {{"box_iou_min", iou_min}, {"landmark_max_px", lm_max}, {"score_delta_max", score_dmax}, {"embedding_cosine_min", emb_cos_min}, {"repeat_cosine_min", repeat_cos_min}};
    rep["latency"] = {{"decode", stat_json(stat_of(t_decode))}, {"yunet_detect_incl_decode_post", stat_json(stat_of(t_detect))}, {"align", stat_json(stat_of(t_align))}, {"sface_embed", stat_json(stat_of(t_embed))}, {"total_per_image", stat_json(stat_of(t_total))}};
    R.pass = R.failures.empty(); rep["verdict"] = R.pass ? "PASS" : "FAIL"; rep["failures"] = R.failures;
    R.report = rep; return R;
}

// ------------------------------------------------------------------------------------------------ self test
namespace {
// deterministic 128-d embedder over the aligned pixels (fixed pseudo-random projection of an 8x8 downsample): similar crops -> similar vectors. NOT a face model.
class SelfEmbedRunner : public FaceEmbedRunner {
public:
    enum class Mode { Good, Nan, Jitter } mode = Mode::Good;
    bool ready() const override { return true; }
    std::string last_error() const override { return {}; }
    FaceModelId id() const override { return {"self_test_embedder", "1", "self"}; }
    int output_dim() const override { return 128; }
    bool is_mock() const override { return true; }
    bool run(const AlignedFace& f, std::vector<float>& out) override {
        std::vector<float> g(64, 0.f);
        for (int y = 0; y < 112; ++y) for (int x = 0; x < 112; ++x) g[(y / 14) * 8 + x / 14] += f.rgb[(static_cast<size_t>(y) * 112 + x) * 3 + 1] / 196.0f;
        out.assign(128, 0.f); uint32_t s = 12345;
        for (int i = 0; i < 128; ++i) for (int k = 0; k < 64; ++k) { s = s * 1664525u + 1013904223u; out[i] += (static_cast<int>(s >> 16) % 2001 - 1000) / 1000.0f * (g[k] - 127.5f); }
        if (mode == Mode::Nan) out[3] = std::nanf("");
        if (mode == Mode::Jitter) for (int i = 0; i < 128; ++i) out[i] += (i % 7 == 0 ? 400.0f : -400.0f);       // a different, wrong embedding space
        return true;
    }
};
std::vector<uint8_t> textured_jpeg(int w, int h, uint32_t seed) {
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3); uint32_t s = seed;
    for (size_t i = 0; i < rgb.size(); ++i) { s = s * 1664525u + 1013904223u; rgb[i] = static_cast<uint8_t>(80 + ((s >> 24) % 96)); }
    std::vector<uint8_t> jpg; std::string e; detail::encode_rgb_jpeg(rgb.data(), w, h, 92, jpg, e); return jpg;
}
SyntheticYuNetFace face_at(float x, float y, float w, float h, float score) {
    SyntheticYuNetFace f; f.x = x; f.y = y; f.w = w; f.h = h; f.score = score;
    f.landmarks = {{{x + 0.30f * w, y + 0.38f * h}, {x + 0.70f * w, y + 0.38f * h}, {x + 0.50f * w, y + 0.58f * h}, {x + 0.35f * w, y + 0.78f * h}, {x + 0.65f * w, y + 0.78f * h}}};
    return f;
}
std::string sha_of(const std::vector<uint8_t>& b) { return face_model_sha256(b); }
}

RunResult run_self_test() {
    RunResult out; json rep; rep["tool"] = "face_npu_smoke"; rep["mode"] = "self-test (generated tensors and generated texture images only: no file, no weights, no face)";
    auto faces_for = [](float dx, float dy) { return std::vector<SyntheticYuNetFace>{face_at(60 + dx, 40 + dy, 110, 130, 0.93f), face_at(300 + dx, 90 + dy, 120, 140, 0.88f), face_at(480 + dx, 150 + dy, 100, 120, 0.81f)}; };
    ImageBytes img; img.file = "selftest.jpg"; img.jpeg = textured_jpeg(640, 360, 7); img.sha256 = sha_of(img.jpeg);
    Manifest m; m.yunet = {"y", std::string(64, 'a'), std::string(64, 'b')}; m.sface = {"s", std::string(64, 'c'), std::string(64, 'd')}; m.approval_reference = "SELF-TEST (no approval involved)"; m.repeat = 2;
    Reference ref; ref.yunet_onnx_sha256 = m.yunet.onnx_source_sha256; ref.sface_onnx_sha256 = m.sface.onnx_source_sha256; ref.dim = 128;
    {   // build the reference from the clean runners (the role of make_npu_reference.py on the host)
        auto dr = std::make_shared<MockYuNetRunner>([&](const float*, int) { return faces_for(0, 0); }, kYuNetInW, kYuNetInH); auto er = std::make_shared<SelfEmbedRunner>();
        YuNetFaceDetector det(dr, YuNetDecodeConfig{}, false, YuNetPad::Symmetric); auto al = make_similarity_aligner(); SFaceEmbedder emb(er); FaceQualityConfig q; q.make_crops = false; FaceAnalyzer an(det, *al, emb, q);
        FaceAnalysis a; std::string e; an.analyze_jpeg(img.jpeg, a, e, true);
        RefImage ri; ri.file = img.file; ri.sha256 = img.sha256; ri.width = a.image_width; ri.height = a.image_height;
        for (const auto& o : a.faces) { RefFace f; f.box[0] = o.face.x; f.box[1] = o.face.y; f.box[2] = o.face.w; f.box[3] = o.face.h; f.score = o.face.score; for (int p = 0; p < 5; ++p) { f.lm[p][0] = o.face.landmarks[p].x; f.lm[p][1] = o.face.landmarks[p].y; }
            f.accepted = o.accepted; f.reject_reason = o.reject_reason; if (o.accepted) { f.embedding = o.embedding; validate_and_normalise_embedding(f.embedding, 128); } ri.faces.push_back(std::move(f)); }
        ref.images.push_back(std::move(ri));
    }
    struct Case { const char* name; float dx; SelfEmbedRunner::Mode mode; bool expect_pass; };
    const Case cases[] = {{"identical outputs", 0, SelfEmbedRunner::Mode::Good, true}, {"NaN embedding output", 0, SelfEmbedRunner::Mode::Nan, false},
                          {"boxes shifted by 40 px", 40, SelfEmbedRunner::Mode::Good, false}, {"wrong embedding space", 0, SelfEmbedRunner::Mode::Jitter, false}};
    bool all_ok = true; json jc = json::array();
    for (const auto& c : cases) {
        auto dr = std::make_shared<MockYuNetRunner>([&](const float*, int) { return faces_for(c.dx, 0); }, kYuNetInW, kYuNetInH); auto er = std::make_shared<SelfEmbedRunner>(); er->mode = c.mode;
        RunResult r = run_smoke(m, ref, Thresholds{}, {img}, dr, er);
        const bool ok = r.pass == c.expect_pass; all_ok = all_ok && ok;
        jc.push_back({{"case", c.name}, {"expected", c.expect_pass ? "PASS" : "FAIL"}, {"got", r.pass ? "PASS" : "FAIL"}, {"behaved", ok}, {"first_failure", r.failures.empty() ? json(nullptr) : json(r.failures[0])}});
        if (!ok) out.failures.push_back(std::string("self-test case '") + c.name + "' did not behave as expected");
    }
    rep["cases"] = jc; out.pass = all_ok; rep["verdict"] = all_ok ? "SELF-TEST OK" : "SELF-TEST FAILED"; out.report = rep; return out;
}

} // namespace argus_npu_smoke
