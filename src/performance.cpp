// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/performance.hpp"
#include "netease/storage.hpp"
#include <cstdio>
#include <nlohmann/json.hpp>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace netease {
namespace {
using Json = nlohmann::json;

std::string hex_rc(uint32_t rc) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%x", rc);
    return buf;
}

std::string active_features_label(const PerformanceState &s) {
    if (s.cpu_boost_active && s.wlan_priority_active)
        return "CPU 加速 + WLAN 优先";
    if (s.cpu_boost_active)
        return "CPU 加速";
    if (s.wlan_priority_active)
        return "WLAN 优先";
    return {};
}
} // namespace

RuntimePreferences load_runtime_preferences(const std::string &directory) {
    RuntimePreferences out;
    try {
        if (const auto raw = storage::read_file(directory + "/ui.json"); !raw.empty()) {
            const auto prefs = Json::parse(raw);
            if (prefs.is_object()) {
                if (auto it = prefs.find("performance_mode"); it != prefs.end() && it->is_boolean())
                    out.performance_mode = it->get<bool>();
                if (auto it = prefs.find("keep_awake_mode"); it != prefs.end() && it->is_string())
                    out.keep_awake_mode = parse_keep_awake_mode(it->get<std::string>());
                if (auto it = prefs.find("theme_mode"); it != prefs.end() && it->is_string())
                    out.theme_mode = ui::parse_theme_mode(it->get<std::string>());
            }
        }
    } catch (...) {}
    return out;
}

PerformanceBackend native_performance_backend() {
    PerformanceBackend b;
#ifdef __SWITCH__
    b.is_switch = true;
    b.is_application_mode = []() -> bool {
        const AppletType at = appletGetAppletType();
        return at == AppletType_Application || at == AppletType_SystemApplication;
    };
    b.is_in_focus = []() -> bool {
        const AppletFocusState fs = appletGetFocusState();
        return fs != AppletFocusState_OutOfFocus && fs != AppletFocusState_Background;
    };
    b.set_cpu_boost = [](bool boost) -> uint32_t {
        return static_cast<uint32_t>(
            appletSetCpuBoostMode(boost ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal));
    };
    b.set_wlan_priority = [](bool wlan_optimized) -> uint32_t {
        return static_cast<uint32_t>(appletSetWirelessPriorityMode(
            wlan_optimized ? AppletWirelessPriorityMode_OptimizedForWlan
                           : AppletWirelessPriorityMode_Default));
    };
    b.set_media_playback = [](bool active) -> uint32_t {
        return static_cast<uint32_t>(appletSetMediaPlaybackState(active));
    };
#else
    b.is_switch = false;
    b.is_application_mode = []() { return true; };
    b.is_in_focus = []() { return true; };
    b.set_cpu_boost = [](bool) -> uint32_t { return 0; };
    b.set_wlan_priority = [](bool) -> uint32_t { return 0; };
    b.set_media_playback = [](bool) -> uint32_t { return 0; };
#endif
    return b;
}

SwitchPerformance::SwitchPerformance(PerformanceBackend backend) : backend_(std::move(backend)) {
    state_.is_switch = backend_.is_switch;
}

SwitchPerformance::~SwitchPerformance() {
    shutdown();
}

void SwitchPerformance::initialize(bool enabled, KeepAwakeMode keep_awake) {
    std::lock_guard<std::mutex> lock(mutex_);
    shut_down_ = false;
    state_.initialized = true;
    state_.is_switch = backend_.is_switch;
    state_.enabled = enabled;
    state_.keep_awake_mode = keep_awake;
    state_.application_mode = backend_.is_application_mode ? backend_.is_application_mode() : true;
    state_.focused = backend_.is_in_focus ? backend_.is_in_focus() : true;
    state_.cpu_boost_supported = true;
    state_.wlan_priority_supported = true;
    state_.screen_awake_supported = true;
    apply_perf_locked(true);
    apply_awake_locked(true);
}

void SwitchPerformance::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.enabled = enabled;
    if (!state_.initialized || shut_down_)
        return;
    // Allow retrying previously failed capabilities when the user explicitly turns boost on.
    apply_perf_locked(enabled);
}

void SwitchPerformance::set_keep_awake_mode(KeepAwakeMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_.keep_awake_mode = mode;
    if (!state_.initialized || shut_down_)
        return;
    // Allow retrying previously failed wake-lock IPC when the user explicitly selects an active mode.
    apply_awake_locked(mode != KeepAwakeMode::Off);
}

void SwitchPerformance::set_playing(bool playing) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.playing == playing)
        return;
    state_.playing = playing;
    if (!state_.initialized || shut_down_)
        return;
    apply_awake_locked(false);
}

void SwitchPerformance::set_focused(bool focused) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_.focused == focused)
        return;
    state_.focused = focused;
    if (!state_.initialized || shut_down_)
        return;
    apply_perf_locked(false);
    apply_awake_locked(false);
}

void SwitchPerformance::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shut_down_)
        return;
    shut_down_ = true;
    release_perf_locked();
    release_awake_locked();
}

PerformanceState SwitchPerformance::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

bool SwitchPerformance::enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_.enabled;
}

KeepAwakeMode SwitchPerformance::keep_awake_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_.keep_awake_mode;
}

void SwitchPerformance::apply_perf_locked(bool allow_retry_unsupported) {
    const bool want_active =
        state_.is_switch && !shut_down_ && state_.enabled && state_.application_mode && state_.focused;
    if (!want_active) {
        release_perf_locked();
        return;
    }
    if (allow_retry_unsupported) {
        state_.cpu_boost_supported = true;
        state_.wlan_priority_supported = true;
    }
    if (!state_.cpu_boost_active && state_.cpu_boost_supported && backend_.set_cpu_boost) {
        const uint32_t rc = backend_.set_cpu_boost(true);
        state_.last_cpu_rc = rc;
        if (rc == 0) {
            state_.cpu_boost_active = true;
        } else {
            state_.cpu_boost_active = false;
            state_.cpu_boost_supported = false;
        }
    }
    if (!state_.wlan_priority_active && state_.wlan_priority_supported && backend_.set_wlan_priority) {
        const uint32_t rc = backend_.set_wlan_priority(true);
        state_.last_wlan_rc = rc;
        if (rc == 0) {
            state_.wlan_priority_active = true;
        } else {
            state_.wlan_priority_active = false;
            state_.wlan_priority_supported = false;
        }
    }
}

void SwitchPerformance::apply_awake_locked(bool allow_retry_unsupported) {
    // appletSetMediaPlaybackState supports both Application and LibraryApplet (Album) modes.
    const bool want_awake = state_.is_switch && !shut_down_ && state_.focused &&
                            resolve_keep_awake(state_.keep_awake_mode, state_.playing);
    if (!want_awake) {
        release_awake_locked();
        return;
    }
    if (allow_retry_unsupported)
        state_.screen_awake_supported = true;
    if (!state_.screen_awake_active && state_.screen_awake_supported && backend_.set_media_playback) {
        const uint32_t rc = backend_.set_media_playback(true);
        state_.last_awake_rc = rc;
        if (rc == 0) {
            state_.screen_awake_active = true;
        } else {
            state_.screen_awake_active = false;
            state_.screen_awake_supported = false;
        }
    }
}

void SwitchPerformance::release_perf_locked() {
    if (state_.cpu_boost_active) {
        if (backend_.set_cpu_boost)
            state_.last_cpu_rc = backend_.set_cpu_boost(false);
        state_.cpu_boost_active = false;
    }
    if (state_.wlan_priority_active) {
        if (backend_.set_wlan_priority)
            state_.last_wlan_rc = backend_.set_wlan_priority(false);
        state_.wlan_priority_active = false;
    }
}

void SwitchPerformance::release_awake_locked() {
    if (state_.screen_awake_active) {
        if (backend_.set_media_playback)
            state_.last_awake_rc = backend_.set_media_playback(false);
        state_.screen_awake_active = false;
    }
}

std::string SwitchPerformance::trace_line() const {
    const auto s = state();
    return "perf: switch=" + std::to_string(s.is_switch ? 1 : 0) +
           " app_mode=" + std::to_string(s.application_mode ? 1 : 0) +
           " focus=" + std::to_string(s.focused ? 1 : 0) +
           " enabled=" + std::to_string(s.enabled ? 1 : 0) +
           " cpu=" + std::to_string(s.cpu_boost_active ? 1 : 0) + "(" + hex_rc(s.last_cpu_rc) + ")" +
           " wlan=" + std::to_string(s.wlan_priority_active ? 1 : 0) + "(" + hex_rc(s.last_wlan_rc) + ")" +
           " awake=" + keep_awake_mode_id(s.keep_awake_mode) + "/" +
           std::to_string(s.playing ? 1 : 0) + "/" +
           std::to_string(s.screen_awake_active ? 1 : 0) + "(" + hex_rc(s.last_awake_rc) + ")";
}

std::string SwitchPerformance::summary_text() const {
    const auto s = state();
    if (!s.is_switch) {
        return s.enabled ? "已开启 · 桌面预览（Switch 完整应用模式自动加速）"
                         : "已关闭 · 桌面预览（标准功耗）";
    }
    if (!s.application_mode) {
        return s.enabled ? "相册受限模式 · 长按 R 或用 Forwarder 启动以启用加速"
                         : "已关闭 · 相册受限模式（建议完整应用模式启动）";
    }
    if (!s.enabled)
        return "已关闭 · 标准功耗模式（完整应用模式）";
    if (!s.focused)
        return "已开启 · 后台已自动回落标准功耗";
    if (const auto active = active_features_label(s); !active.empty())
        return "已开启 · 完整应用模式 · " + active;
    return "已开启 · 完整应用模式（系统固件不支持加速接口）";
}

std::string SwitchPerformance::detail_text() const {
    const auto s = state();
    std::string out = "Switch 启动性能提升模式\n";
    if (!s.is_switch) {
        out += "运行环境：桌面预览环境\n";
        out += std::string("偏好设置：") + (s.enabled ? "已开启（默认）" : "已关闭") + "\n";
        out += "在 Nintendo Switch 完整应用模式下启动时，将自动开启 CPU 加速与 WLAN 优先。";
        return out;
    }
    out += s.application_mode
               ? "运行环境：完整应用模式（完整内存 · 12 路网络会话）\n"
               : "运行环境：相册受限模式（内存与网络会话受限，无法激活加速）\n";
    if (!s.enabled) {
        out += "当前状态：已关闭（标准功耗）\n";
    } else if (!s.application_mode) {
        out += "当前状态：受限未激活（长按 R 打开任意游戏或使用 Forwarder 启动）\n";
    } else if (!s.focused) {
        out += "当前状态：已暂挂（切回前台自动恢复加速）\n";
    } else if (s.any_boost_active()) {
        std::string caps;
        if (s.cpu_boost_active)
            caps += "CPU 1785 MHz";
        if (s.wlan_priority_active) {
            if (!caps.empty())
                caps += " · ";
            caps += "WLAN 优先";
        }
        out += "当前状态：已激活（" + caps + "）\n";
    } else {
        out += "当前状态：当前系统环境不支持加速接口（CPU " + hex_rc(s.last_cpu_rc) +
               " / WLAN " + hex_rc(s.last_wlan_rc) + "）\n";
    }
    out += "切回 HOME 菜单或退出应用时会自动恢复标准功耗，不影响游戏性能与续航。";
    return out;
}

std::string SwitchPerformance::toggle_feedback() const {
    const auto s = state();
    if (!s.enabled)
        return "性能提升模式已关闭，已恢复标准功耗";
    if (!s.is_switch)
        return "性能提升模式已开启（将在 Switch 完整应用模式生效）";
    if (!s.application_mode)
        return "偏好已保存 · 请以完整应用模式启动以激活加速";
    if (const auto active = active_features_label(s); !active.empty())
        return "性能提升模式已开启（" + active + "）";
    return "性能提升模式已保存 · 当前系统暂不支持加速接口";
}

std::string SwitchPerformance::keep_awake_summary_text() const {
    const auto s = state();
    if (s.keep_awake_mode == KeepAwakeMode::Off)
        return "已关闭 · 跟随系统自动休屏";
    if (!s.is_switch) {
        if (s.keep_awake_mode == KeepAwakeMode::Always)
            return "始终常亮 · 桌面预览（Switch 前台不自动休屏）";
        return s.playing ? "播放时常亮 · 桌面预览（播放中）"
                         : "播放时常亮 · 桌面预览（暂停后允许休屏）";
    }
    if (!s.focused)
        return "后台暂挂 · 已恢复系统自动休屏";
    if (s.keep_awake_mode == KeepAwakeMode::Always) {
        return s.screen_awake_active
                   ? "始终常亮 · 生效中（防自动变暗与休屏）"
                   : "始终常亮 · 系统暂不支持防休屏接口 (" + hex_rc(s.last_awake_rc) + ")";
    }
    if (!s.playing)
        return "播放时常亮 · 待机中（暂停后允许休屏）";
    return s.screen_awake_active
               ? "播放时常亮 · 生效中（防自动变暗与休屏）"
               : "播放时常亮 · 系统暂不支持防休屏接口 (" + hex_rc(s.last_awake_rc) + ")";
}

std::string SwitchPerformance::keep_awake_feedback() const {
    const auto s = state();
    if (s.keep_awake_mode == KeepAwakeMode::Off)
        return "屏幕常亮已关闭，恢复系统自动休屏";
    if (s.keep_awake_mode == KeepAwakeMode::Always) {
        if (!s.is_switch)
            return "屏幕常亮：始终常亮（将在 Switch 前台生效）";
        return s.screen_awake_active
                   ? "屏幕常亮已设为始终常亮（防变暗与休屏）"
                   : "始终常亮已保存 · 当前系统暂不支持防休屏接口";
    }
    if (!s.is_switch)
        return "屏幕常亮：播放时常亮（暂停后允许休屏）";
    if (s.playing && !s.screen_awake_active && !s.screen_awake_supported)
        return "播放时常亮已保存 · 当前系统暂不支持防休屏接口";
    return s.screen_awake_active ? "屏幕常亮：播放时常亮（已激活）"
                                 : "屏幕常亮：播放时常亮（暂停后允许休屏）";
}

} // namespace netease
