// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace netease {

struct PerformanceBackend {
    bool is_switch = false;
    std::function<bool()> is_application_mode;
    std::function<bool()> is_in_focus;
    std::function<uint32_t(bool boost)> set_cpu_boost;
    std::function<uint32_t(bool wlan_optimized)> set_wlan_priority;
};

struct PerformanceState {
    bool is_switch = false;
    bool initialized = false;
    bool enabled = true;
    bool application_mode = true;
    bool focused = true;
    bool cpu_boost_active = false;
    bool wlan_priority_active = false;
    bool cpu_boost_supported = true;
    bool wlan_priority_supported = true;
    uint32_t last_cpu_rc = 0;
    uint32_t last_wlan_rc = 0;

    bool any_boost_active() const {
        return cpu_boost_active || wlan_priority_active;
    }
};

// Reads "performance_mode" from <directory>/ui.json. Defaults to true when absent or invalid.
bool load_performance_preference(const std::string &directory);

// Returns the platform-native backend (libnx on Switch, no-op preview backend on desktop).
PerformanceBackend native_performance_backend();

class SwitchPerformance {
  public:
    explicit SwitchPerformance(PerformanceBackend backend = native_performance_backend());
    ~SwitchPerformance();

    SwitchPerformance(const SwitchPerformance &) = delete;
    SwitchPerformance &operator=(const SwitchPerformance &) = delete;

    void initialize(bool enabled);
    void set_enabled(bool enabled);
    void set_focused(bool focused);
    void shutdown();

    PerformanceState state() const;
    bool enabled() const;

    std::string trace_line() const;
    std::string summary_text() const;
    std::string detail_text() const;
    std::string toggle_feedback() const;

  private:
    void apply_locked(bool allow_retry_unsupported);
    void release_locked();

    PerformanceBackend backend_;
    mutable std::mutex mutex_;
    PerformanceState state_{};
    bool shut_down_ = false;
};

} // namespace netease
