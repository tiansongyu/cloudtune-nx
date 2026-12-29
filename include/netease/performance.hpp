// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "netease/airplay_protocol.h"
#include "netease/playback_protocol.h"
#include "netease/ui_layout.hpp"
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace netease {

enum class KeepAwakeMode { WhilePlaying = 0, Always = 1, Off = 2 };

constexpr bool resolve_keep_awake(KeepAwakeMode mode, bool playing) {
    return mode == KeepAwakeMode::Always ||
           (mode == KeepAwakeMode::WhilePlaying && playing);
}

constexpr bool is_media_playback_active(const NcmPlaybackStatus &playback,
                                        const NcmAirplayStatus &airplay) {
    return playback.state == NcmPlayback_Playing || playback.state == NcmPlayback_Buffering ||
           (airplay.version == NCM_AIRPLAY_VERSION && airplay.state == NcmAirplay_Playing);
}

constexpr const char *keep_awake_mode_id(KeepAwakeMode mode) {
    return mode == KeepAwakeMode::Always ? "always"
         : mode == KeepAwakeMode::Off    ? "off"
                                         : "playing";
}

constexpr KeepAwakeMode parse_keep_awake_mode(std::string_view value) {
    if (value == "always")
        return KeepAwakeMode::Always;
    if (value == "off")
        return KeepAwakeMode::Off;
    return KeepAwakeMode::WhilePlaying;
}

struct RuntimePreferences {
    bool performance_mode = true;
    KeepAwakeMode keep_awake_mode = KeepAwakeMode::WhilePlaying;
    ui::ThemeMode theme_mode = ui::ThemeMode::Dark;
};

struct PerformanceBackend {
    bool is_switch = false;
    std::function<bool()> is_application_mode;
    std::function<bool()> is_in_focus;
    std::function<uint32_t(bool boost)> set_cpu_boost;
    std::function<uint32_t(bool wlan_optimized)> set_wlan_priority;
    std::function<uint32_t(bool active)> set_media_playback;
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

    KeepAwakeMode keep_awake_mode = KeepAwakeMode::WhilePlaying;
    bool playing = false;
    bool screen_awake_active = false;
    bool screen_awake_supported = true;
    uint32_t last_awake_rc = 0;

    bool any_boost_active() const {
        return cpu_boost_active || wlan_priority_active;
    }
};

// Reads startup runtime preferences from <directory>/ui.json in a single pass.
RuntimePreferences load_runtime_preferences(const std::string &directory);

// Returns the platform-native backend (libnx on Switch, no-op preview backend on desktop).
PerformanceBackend native_performance_backend();

class SwitchPerformance {
  public:
    explicit SwitchPerformance(PerformanceBackend backend = native_performance_backend());
    ~SwitchPerformance();

    SwitchPerformance(const SwitchPerformance &) = delete;
    SwitchPerformance &operator=(const SwitchPerformance &) = delete;

    void initialize(bool enabled, KeepAwakeMode keep_awake = KeepAwakeMode::WhilePlaying);
    void set_enabled(bool enabled);
    void set_keep_awake_mode(KeepAwakeMode mode);
    void set_playing(bool playing);
    void set_focused(bool focused);
    void shutdown();

    PerformanceState state() const;
    bool enabled() const;
    KeepAwakeMode keep_awake_mode() const;

    std::string trace_line() const;
    std::string summary_text() const;
    std::string detail_text() const;
    std::string toggle_feedback() const;
    std::string keep_awake_summary_text() const;
    std::string keep_awake_feedback() const;

  private:
    void apply_perf_locked(bool allow_retry_unsupported);
    void apply_awake_locked(bool allow_retry_unsupported);
    void release_perf_locked();
    void release_awake_locked();

    PerformanceBackend backend_;
    mutable std::mutex mutex_;
    PerformanceState state_{};
    bool shut_down_ = false;
};

} // namespace netease
