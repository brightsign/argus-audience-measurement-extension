// SPDX-License-Identifier: MIT
// Hardware safeguards of the isolated NPU smoke test (owner decision 2026-11-27): pure decision logic (unit-tested on the host) plus a READ-ONLY poller of the player's own status API.
//   * 60 s Argus FPS baseline, FPS polled once per second; stop if FPS < 27 on two consecutive polls after the baseline.
//   * any thermal zone >= 55 C: graceful stop (record zone + temperature); >= 70 C: abort immediately (next inference boundary, contexts released).
//   * stop on NPU runtime error / sustained capture failure (poll failures) / serious instability (the caller reports it through note_npu_error()).
// Nothing here changes any configuration: the poller only issues GET requests to 127.0.0.1:20300 (/api/vm/status, /api/display/status, /api/pop/system).
#ifndef ARGUS_TOOLS_FACE_NPU_SMOKE_GUARD_H
#define ARGUS_TOOLS_FACE_NPU_SMOKE_GUARD_H

#include <3rdparty/nlohmann/json.hpp>

#include <string>
#include <utility>
#include <vector>

namespace argus_npu_smoke {

struct GuardConfig {
    double baseline_s = 60.0;
    double fps_min = 27.0;
    int    fps_consecutive = 2;       // consecutive polls below fps_min (after the baseline) that stop the workload
    double warn_c = 55.0;             // graceful stop
    double abort_c = 70.0;            // immediate abort
    int    max_poll_failures = 3;     // consecutive unreadable polls => stop (safety cannot be verified)
};

struct GuardSample {
    double t = 0;                     // seconds since guard start
    bool   ok = false;                // false: the poll failed (no usable data)
    double cap_fps = -1;              // Argus capture fps (/api/vm/status capture.fps); <0 unknown
    double disp_fps = -1;             // Weston preview fps (/api/display/status fps)
    std::string disp_health;          // display_health
    std::vector<std::pair<std::string, double>> temps_c;   // every thermal zone, degrees C
    std::string npu_load;             // raw "NPU load:  Core0: 77%, Core1: 0%, Core2: 0%,"
};

enum class GuardAction { Continue, Stop, Abort };

class SafetyGuard {
public:
    explicit SafetyGuard(GuardConfig c = {}) : c_(c) {}
    // Feed one poll. Baseline phase = t < baseline_s: FPS only recorded, a thermal limit still stops. Returns the action; after Stop/Abort every later call returns the same action.
    GuardAction feed(const GuardSample& s);
    // Called by the workload on an NPU runtime failure.
    void note_npu_error(const std::string& what);
    bool baseline_done() const { return baseline_done_; }
    GuardAction state() const { return action_; }
    const std::string& reason() const { return reason_; }
    // Everything recorded: baseline/during FPS stats, per-zone max, full history, NPU core2 load max, final action and reason.
    nlohmann::json summary(bool include_history = true) const;
private:
    GuardConfig c_; GuardAction action_ = GuardAction::Continue; std::string reason_;
    bool baseline_done_ = false; int below_ = 0, failures_ = 0;
    std::vector<GuardSample> hist_;
    std::vector<std::pair<std::string, double>> zone_max_;
    int npu_core2_max_ = -1;
    void stop(GuardAction a, const std::string& why) { if (action_ == GuardAction::Continue || (a == GuardAction::Abort && action_ == GuardAction::Stop)) { action_ = a; reason_ = why; } }
};

// Parse the three status documents into one sample (any may be an error object / empty: the fields stay unknown). `ok` = the capture fps and at least one thermal zone were read.
GuardSample parse_guard_sample(const nlohmann::json& vm_status, const nlohmann::json& display_status, const nlohmann::json& pop_system);
// Parse "Core2: 37%" out of the NPU load string; -1 when absent.
int parse_npu_core_load(const std::string& npu_load, int core);

// Minimal HTTP/1.0 GET to 127.0.0.1:port (read-only status polling; 1.5 s connect/IO timeout). Returns false on any failure.
bool http_get_local(int port, const std::string& path, std::string& body);
// One poll of the three endpoints; fills `s` (s.t set by the caller).
bool poll_local_status(int port, GuardSample& s);

} // namespace argus_npu_smoke
#endif
