// SPDX-License-Identifier: MIT
// vm_face_check: DEV/TEST tool (host only, never packaged, never on a player). Exposes the pure-C++ parts of the Face Search real-model adapters to the Python
// numerical-validation script (scripts/face/face_numeric_validation.py), which compares them with independent numpy implementations:
//
//   vm_face_check priors  IN.json OUT.json     {"input": 320}                                           -> {"count", "priors": [[cx,cy,w,h]...]}
//   vm_face_check letterbox IN.json OUT.json   {"sizes": [[w,h],...], "dst": 320}                       -> [{"scale","x_pad","y_pad","resize_w","resize_h"}...]
//   vm_face_check decode  IN.json OUT.json     {"tensors": "file.bin", "n": N, "model": 320, "src_w","src_h", "conf","nms","vis"}  (file = loc[n,4] scores[n,2] landms[n,10], float32)
//   vm_face_check align   IN.json OUT.json     {"image": "rgb.bin", "w","h", "landmarks": [[x,y]x5]}   -> transform, scale, rotation, aligned RGB written to "aligned_out"
//   vm_face_check sface_input IN.json OUT.json {"aligned": "rgb112.bin"}                                -> NCHW float written to "nchw_out"
//
// Inputs are synthetic (random tensors, synthetic pictures). No face image is ever read.
#include <3rdparty/nlohmann/json.hpp>

#include "visualmemory/face_interfaces.h"
#include "visualmemory/face_models.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using json = nlohmann::json;
using namespace visualmemory;

static std::vector<uint8_t> slurp(const std::string& p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
static void spit(const std::string& p, const void* d, size_t n) { std::ofstream f(p, std::ios::binary); f.write(static_cast<const char*>(d), static_cast<std::streamsize>(n)); }

int main(int argc, char** argv) {
    if (argc != 4) { std::fprintf(stderr, "usage: vm_face_check priors|letterbox|decode|align|sface_input IN.json OUT.json\n"); return 2; }
    const std::string cmd = argv[1];
    std::ifstream in(argv[2]); json j = json::parse(in, nullptr, false);
    if (j.is_discarded()) { std::fprintf(stderr, "bad json\n"); return 2; }
    json out;
    if (cmd == "priors") {
        const auto p = retina_priors(j.value("input", 320)); out["count"] = p.size(); out["priors"] = json::array();
        for (const auto& r : p) out["priors"].push_back({r.cx, r.cy, r.w, r.h});
    } else if (cmd == "letterbox") {
        out = json::array(); const int dst = j.value("dst", 320);
        for (const auto& s : j["sizes"]) { const Letterbox l = argus_letterbox(s[0], s[1], dst, dst); out.push_back({{"scale", l.scale}, {"x_pad", l.x_pad}, {"y_pad", l.y_pad}, {"resize_w", l.resize_w}, {"resize_h", l.resize_h}}); }
    } else if (cmd == "decode") {
        const size_t n = j["n"]; const auto raw = slurp(j["tensors"]);
        if (raw.size() != n * (4 + 2 + 10) * sizeof(float)) { std::fprintf(stderr, "tensor file has %zu bytes, expected %zu\n", raw.size(), n * 16 * sizeof(float)); return 2; }
        const float* f = reinterpret_cast<const float*>(raw.data());
        RetinaTensors t; t.loc = f; t.scores = f + n * 4; t.landms = f + n * 6; t.n = n;
        RetinaDecodeConfig c; c.conf_threshold = j.value("conf", 0.10f); c.nms_threshold = j.value("nms", 0.5f); c.vis_threshold = j.value("vis", 0.25f);
        const int model = j.value("model", 320), sw = j["src_w"], sh = j["src_h"];
        const Letterbox lb = argus_letterbox(sw, sh, model, model);
        out["letterbox"] = {{"scale", lb.scale}, {"x_pad", lb.x_pad}, {"y_pad", lb.y_pad}, {"resize_w", lb.resize_w}, {"resize_h", lb.resize_h}};
        out["faces"] = json::array();
        for (const auto& d : retina_decode(t, retina_priors(model), model, model, lb, sw, sh, c)) {
            json lm = json::array(); for (const auto& p : d.landmarks) lm.push_back({p.x, p.y});
            out["faces"].push_back({{"x", d.x}, {"y", d.y}, {"w", d.w}, {"h", d.h}, {"score", d.score}, {"landmarks", lm}});
        }
    } else if (cmd == "align") {
        const auto img = slurp(j["image"]); const int w = j["w"], h = j["h"];
        ImageView v; v.data = img.data(); v.width = w; v.height = h; v.stride = w * 3; v.format = PixelFormat::RGB24;
        DetectedFace face; face.has_landmarks = true; face.x = 0; face.y = 0; face.w = w; face.h = h;
        for (int i = 0; i < 5; ++i) face.landmarks[static_cast<size_t>(i)] = {j["landmarks"][static_cast<size_t>(i)][0], j["landmarks"][static_cast<size_t>(i)][1]};
        auto al = make_similarity_aligner(); AlignedFace a; std::string why;
        const bool ok = al->align(v, face, a, why);
        out["ok"] = ok; out["why"] = why;
        if (ok) { out["transform"] = a.transform; out["scale"] = a.scale; out["rotation_deg"] = a.rotation_deg; out["size"] = {a.width, a.height}; spit(j["aligned_out"], a.rgb.data(), a.rgb.size()); }
    } else if (cmd == "sface_input") {
        AlignedFace a; a.width = a.height = 112; a.rgb = slurp(j["aligned"]);
        std::vector<float> t; const bool ok = sface_input_nchw(a, t); out["ok"] = ok;
        if (ok) { out["count"] = t.size(); spit(j["nchw_out"], t.data(), t.size() * sizeof(float)); }
    } else { std::fprintf(stderr, "unknown command\n"); return 2; }
    std::ofstream(argv[3]) << out.dump();
    return 0;
}
