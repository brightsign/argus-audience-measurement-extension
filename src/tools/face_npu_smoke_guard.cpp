// SPDX-License-Identifier: MIT
#include "face_npu_smoke_guard.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>

namespace argus_npu_smoke {
using json = nlohmann::json;

int parse_npu_core_load(const std::string& s, int core) {
    const std::string key = "Core" + std::to_string(core) + ":";
    const size_t p = s.find(key); if (p == std::string::npos) return -1;
    const char* q = s.c_str() + p + key.size(); while (*q == ' ') ++q;
    char* e = nullptr; const long v = std::strtol(q, &e, 10); return (e == q) ? -1 : static_cast<int>(v);
}

GuardSample parse_guard_sample(const json& vm, const json& disp, const json& sys) {
    GuardSample s;
    try { if (vm.is_object() && vm.contains("capture") && vm["capture"].is_object() && vm["capture"].contains("fps") && vm["capture"]["fps"].is_number()) s.cap_fps = vm["capture"]["fps"].get<double>(); } catch (...) {}
    try { if (disp.is_object()) { if (disp.contains("fps") && disp["fps"].is_number()) s.disp_fps = disp["fps"].get<double>(); if (disp.contains("display_health") && disp["display_health"].is_string()) s.disp_health = disp["display_health"].get<std::string>(); } } catch (...) {}
    try {
        if (sys.is_object()) {
            if (sys.contains("thermal") && sys["thermal"].is_array())
                for (const auto& z : sys["thermal"]) if (z.is_object() && z.contains("milli_c") && z["milli_c"].is_number() && z.contains("zone") && z["zone"].is_string()) s.temps_c.emplace_back(z["zone"].get<std::string>(), z["milli_c"].get<double>() / 1000.0);
            if (sys.contains("npu_load") && sys["npu_load"].is_string()) s.npu_load = sys["npu_load"].get<std::string>();
        }
    } catch (...) {}
    s.ok = s.cap_fps >= 0 && !s.temps_c.empty();
    return s;
}

void SafetyGuard::note_npu_error(const std::string& what) { stop(GuardAction::Stop, "NPU runtime error: " + what); }

GuardAction SafetyGuard::feed(const GuardSample& s) {
    hist_.push_back(s);
    if (action_ == GuardAction::Abort) return action_;
    if (s.t >= c_.baseline_s) baseline_done_ = true;
    if (!s.ok) { if (++failures_ >= c_.max_poll_failures) stop(GuardAction::Stop, "status API unreadable for " + std::to_string(failures_) + " consecutive polls (safety cannot be verified)"); return action_; }
    failures_ = 0;
    for (const auto& z : s.temps_c) {
        auto it = std::find_if(zone_max_.begin(), zone_max_.end(), [&](const auto& p) { return p.first == z.first; });
        if (it == zone_max_.end()) zone_max_.emplace_back(z.first, z.second); else it->second = std::max(it->second, z.second);
        if (z.second >= c_.abort_c) stop(GuardAction::Abort, "zone " + z.first + " " + std::to_string(z.second) + " C >= abort limit");
        else if (z.second >= c_.warn_c) stop(GuardAction::Stop, "zone " + z.first + " " + std::to_string(z.second) + " C >= warning limit");
    }
    const int c2 = parse_npu_core_load(s.npu_load, 2); npu_core2_max_ = std::max(npu_core2_max_, c2);
    if (baseline_done_ && action_ == GuardAction::Continue) {
        if (s.cap_fps < c_.fps_min) { if (++below_ >= c_.fps_consecutive) stop(GuardAction::Stop, "Argus capture fps " + std::to_string(s.cap_fps) + " < " + std::to_string(c_.fps_min) + " on " + std::to_string(below_) + " consecutive polls"); }
        else below_ = 0;
    }
    return action_;
}

json SafetyGuard::summary(bool include_history) const {
    auto stats = [](const std::vector<double>& v) { json j = {{"n", v.size()}}; if (!v.empty()) { j["min"] = *std::min_element(v.begin(), v.end()); j["mean"] = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size()); j["max"] = *std::max_element(v.begin(), v.end()); } return j; };
    std::vector<double> bc, bd, dc, dd;
    for (const auto& h : hist_) { if (!h.ok) continue; (h.t < c_.baseline_s ? bc : dc).push_back(h.cap_fps); if (h.disp_fps >= 0) (h.t < c_.baseline_s ? bd : dd).push_back(h.disp_fps); }
    json j; j["limits"] = {{"baseline_s", c_.baseline_s}, {"fps_min", c_.fps_min}, {"fps_consecutive", c_.fps_consecutive}, {"warn_c", c_.warn_c}, {"abort_c", c_.abort_c}};
    j["argus_fps"] = {{"baseline", stats(bc)}, {"during", stats(dc)}}; j["weston_fps"] = {{"baseline", stats(bd)}, {"during", stats(dd)}};
    json zm = json::object(); for (const auto& z : zone_max_) zm[z.first] = z.second; j["zone_max_c"] = zm;
    j["npu_core2_load_max_pct"] = npu_core2_max_;
    j["polls"] = hist_.size(); j["poll_failures_total"] = std::count_if(hist_.begin(), hist_.end(), [](const GuardSample& h) { return !h.ok; });
    j["final_action"] = action_ == GuardAction::Continue ? "continue" : action_ == GuardAction::Stop ? "stop" : "abort"; j["reason"] = reason_;
    if (include_history) {
        json h = json::array();
        for (const auto& s : hist_) { json t = json::object(); for (const auto& z : s.temps_c) t[z.first] = z.second; h.push_back({{"t", s.t}, {"ok", s.ok}, {"argus_fps", s.cap_fps}, {"weston_fps", s.disp_fps}, {"display_health", s.disp_health}, {"temps_c", t}, {"npu_load", s.npu_load}}); }
        j["history"] = h;
    }
    return j;
}

bool http_get_local(int port, const std::string& path, std::string& body) {
    body.clear();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return false;
    timeval tv{1, 500000}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(static_cast<uint16_t>(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { ::close(fd); return false; }
    const std::string req = "GET " + path + " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (::send(fd, req.data(), req.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(req.size())) { ::close(fd); return false; }
    std::string raw; char buf[4096]; ssize_t n;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) { raw.append(buf, static_cast<size_t>(n)); if (raw.size() > (1u << 20)) break; }
    ::close(fd);
    const size_t p = raw.find("\r\n\r\n"); if (raw.compare(0, 9, "HTTP/1.1 ") != 0 && raw.compare(0, 9, "HTTP/1.0 ") != 0) return false;
    if (raw.compare(9, 3, "200") != 0 || p == std::string::npos) return false;
    body = raw.substr(p + 4); return true;
}

bool poll_local_status(int port, GuardSample& s) {
    std::string a, b, c; json ja, jb, jc;
    if (http_get_local(port, "/api/vm/status", a)) ja = json::parse(a, nullptr, false);
    if (http_get_local(port, "/api/display/status", b)) jb = json::parse(b, nullptr, false);
    if (http_get_local(port, "/api/pop/system", c)) jc = json::parse(c, nullptr, false);
    const double t = s.t; s = parse_guard_sample(ja, jb, jc); s.t = t; return s.ok;
}

} // namespace argus_npu_smoke
