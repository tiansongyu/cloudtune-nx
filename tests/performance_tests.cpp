// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/performance.hpp"
#include "netease/storage.hpp"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace netease;

namespace {
void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct RecordedHardware {
    bool app_mode = true;
    bool in_focus = true;
    uint32_t cpu_enable_rc = 0;
    uint32_t cpu_disable_rc = 0;
    uint32_t wlan_enable_rc = 0;
    uint32_t wlan_disable_rc = 0;
    uint32_t awake_enable_rc = 0;
    uint32_t awake_disable_rc = 0;
    std::vector<bool> cpu_calls;
    std::vector<bool> wlan_calls;
    std::vector<bool> awake_calls;

    PerformanceBackend backend(bool is_switch = true) {
        PerformanceBackend b;
        b.is_switch = is_switch;
        b.is_application_mode = [this] { return app_mode; };
        b.is_in_focus = [this] { return in_focus; };
        b.set_cpu_boost = [this](bool on) -> uint32_t {
            cpu_calls.push_back(on);
            return on ? cpu_enable_rc : cpu_disable_rc;
        };
        b.set_wlan_priority = [this](bool on) -> uint32_t {
            wlan_calls.push_back(on);
            return on ? wlan_enable_rc : wlan_disable_rc;
        };
        b.set_media_playback = [this](bool on) -> uint32_t {
            awake_calls.push_back(on);
            return on ? awake_enable_rc : awake_disable_rc;
        };
        return b;
    }
};

void test_preferences() {
    const auto suffix = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto dir = std::filesystem::temp_directory_path() / ("cloudtune-perf-test-" + suffix);
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    } cleanup{dir};

    auto prefs = load_runtime_preferences(dir.string());
    require(prefs.performance_mode && prefs.keep_awake_mode == KeepAwakeMode::WhilePlaying &&
                prefs.theme_mode == ui::ThemeMode::Dark,
            "Missing ui.json must default performance_mode=true, keep_awake=WhilePlaying, theme=Dark");

    storage::write_file((dir / "ui.json").string(), "{not valid json");
    prefs = load_runtime_preferences(dir.string());
    require(prefs.performance_mode && prefs.keep_awake_mode == KeepAwakeMode::WhilePlaying &&
                prefs.theme_mode == ui::ThemeMode::Dark,
            "Corrupt ui.json must default runtime preferences cleanly");

    storage::write_file((dir / "ui.json").string(), R"({"reduced_motion":true,"safe_scale":0.95})");
    prefs = load_runtime_preferences(dir.string());
    require(prefs.performance_mode && prefs.keep_awake_mode == KeepAwakeMode::WhilePlaying &&
                prefs.theme_mode == ui::ThemeMode::Dark,
            "Legacy ui.json without runtime keys must use defaults");

    storage::write_file((dir / "ui.json").string(),
                        R"({"performance_mode":false,"keep_awake_mode":"always","theme_mode":"light"})");
    prefs = load_runtime_preferences(dir.string());
    require(!prefs.performance_mode && prefs.keep_awake_mode == KeepAwakeMode::Always &&
                prefs.theme_mode == ui::ThemeMode::Light,
            "Explicit performance_mode=false, keep_awake_mode=always, theme_mode=light must be respected");

    storage::write_file((dir / "ui.json").string(),
                        R"({"performance_mode":true,"keep_awake_mode":"off","theme_mode":"dark"})");
    prefs = load_runtime_preferences(dir.string());
    require(prefs.performance_mode && prefs.keep_awake_mode == KeepAwakeMode::Off &&
                prefs.theme_mode == ui::ThemeMode::Dark,
            "Explicit performance_mode=true, keep_awake_mode=off, theme_mode=dark must be respected");

    storage::write_file((dir / "ui.json").string(), R"({"keep_awake_mode":"playing"})");
    prefs = load_runtime_preferences(dir.string());
    require(prefs.keep_awake_mode == KeepAwakeMode::WhilePlaying,
            "Explicit keep_awake_mode=playing must be respected");
}

void test_full_application_lifecycle() {
    RecordedHardware hw;
    {
        SwitchPerformance perf(hw.backend(true));
        perf.initialize(true);
        auto st = perf.state();
        require(st.is_switch && st.application_mode && st.focused && st.enabled,
                "Switch full application mode state mismatch");
        require(st.cpu_boost_active && st.wlan_priority_active && st.any_boost_active(),
                "Both CPU boost and WLAN priority must activate on startup");
        require(!st.screen_awake_active && hw.awake_calls.empty(),
                "Default WhilePlaying keep-awake must stay inactive while not playing");
        require(hw.cpu_calls == std::vector<bool>({true}),
                "Startup must invoke set_cpu_boost(true) exactly once");
        require(hw.wlan_calls == std::vector<bool>({true}),
                "Startup must invoke set_wlan_priority(true) exactly once");
        require(perf.summary_text().find("完整应用模式") != std::string::npos &&
                    perf.summary_text().find("CPU 加速 + WLAN 优先") != std::string::npos,
                "Summary must truthfully report active full-mode boosts");

        // Idempotency: repeated enable / focus calls must not spam IPC.
        perf.set_enabled(true);
        perf.set_focused(true);
        require(hw.cpu_calls.size() == 1 && hw.wlan_calls.size() == 1,
                "Redundant enable/focus must not trigger extra IPC calls");

        // Focus loss (HOME menu / background) must immediately drop boost.
        perf.set_focused(false);
        perf.set_focused(false);
        st = perf.state();
        require(!st.cpu_boost_active && !st.wlan_priority_active && !st.focused,
                "Out-of-focus must release both CPU boost and WLAN priority");
        require(hw.cpu_calls == std::vector<bool>({true, false}) &&
                    hw.wlan_calls == std::vector<bool>({true, false}),
                "Out-of-focus must release each boost exactly once");

        // Returning to foreground must automatically restore boost.
        perf.set_focused(true);
        st = perf.state();
        require(st.cpu_boost_active && st.wlan_priority_active,
                "Returning to focus must re-enable boost");
        require(hw.cpu_calls == std::vector<bool>({true, false, true}) &&
                    hw.wlan_calls == std::vector<bool>({true, false, true}),
                "Returning to focus must re-apply both boosts");
    }
    // RAII destructor must release active boosts cleanly.
    require(hw.cpu_calls == std::vector<bool>({true, false, true, false}) &&
                hw.wlan_calls == std::vector<bool>({true, false, true, false}),
            "Destructor must release active boosts on exit");
}

void test_keep_awake_lifecycle_and_independence() {
    // 1. WhilePlaying works even in Album mode and with performance boost disabled.
    RecordedHardware hw;
    hw.app_mode = false;
    {
        SwitchPerformance perf(hw.backend(true));
        perf.initialize(false, KeepAwakeMode::WhilePlaying);
        require(!perf.state().screen_awake_active && hw.awake_calls.empty(),
                "WhilePlaying must stay inactive until playback starts");
        require(hw.cpu_calls.empty() && hw.wlan_calls.empty(),
                "Disabled perf + Album mode must never call boost IPCs");

        perf.set_playing(true);
        perf.set_playing(true); // idempotent
        require(perf.state().screen_awake_active && hw.awake_calls == std::vector<bool>({true}),
                "Playback start must activate screen wake lock exactly once even in Album mode");
        require(perf.keep_awake_summary_text().find("生效中") != std::string::npos,
                "Keep-awake summary must report active state");

        // Focus loss releases wake lock; returning restores it while still playing.
        perf.set_focused(false);
        require(!perf.state().screen_awake_active &&
                    hw.awake_calls == std::vector<bool>({true, false}),
                "Focus loss must release wake lock immediately");
        perf.set_focused(true);
        require(perf.state().screen_awake_active &&
                    hw.awake_calls == std::vector<bool>({true, false, true}),
                "Returning to focus while playing must re-acquire wake lock");

        // Pausing releases wake lock immediately.
        perf.set_playing(false);
        perf.set_playing(false);
        require(!perf.state().screen_awake_active &&
                    hw.awake_calls == std::vector<bool>({true, false, true, false}),
                "Pausing in WhilePlaying mode must release wake lock");

        // Switching to Always acquires wake lock even while paused.
        perf.set_keep_awake_mode(KeepAwakeMode::Always);
        require(perf.state().screen_awake_active &&
                    hw.awake_calls == std::vector<bool>({true, false, true, false, true}),
                "Always mode must acquire wake lock even when paused");

        // Playback transitions in Always mode must not cause extra IPC calls.
        perf.set_playing(true);
        perf.set_playing(false);
        require(hw.awake_calls.size() == 5,
                "Always mode must keep wake lock steady across play/pause transitions");

        // Switching to Off releases wake lock and stays off during playback.
        perf.set_keep_awake_mode(KeepAwakeMode::Off);
        perf.set_playing(true);
        require(!perf.state().screen_awake_active &&
                    hw.awake_calls == std::vector<bool>({true, false, true, false, true, false}),
                "Off mode must release wake lock and ignore playback");

        // Re-enable Always so destructor release is verified.
        perf.set_keep_awake_mode(KeepAwakeMode::Always);
        require(perf.state().screen_awake_active, "Always mode must re-acquire wake lock");
    }
    require(hw.awake_calls.back() == false && hw.awake_calls.size() == 8,
            "Destructor must release active screen wake lock on exit");
}

void test_keep_awake_error_and_retry() {
    RecordedHardware hw;
    hw.awake_enable_rc = 0x55aa;
    hw.cpu_disable_rc = 0x1234;
    SwitchPerformance perf(hw.backend(true));
    perf.initialize(true, KeepAwakeMode::WhilePlaying);

    // Unsupported wake-lock IPC must fail truthfully without spamming on focus/play churn.
    perf.set_playing(true);
    require(!perf.state().screen_awake_active && !perf.state().screen_awake_supported &&
                perf.state().last_awake_rc == 0x55aa && hw.awake_calls == std::vector<bool>({true}),
            "Failed wake-lock IPC must mark unsupported without reporting active");
    perf.set_focused(false);
    perf.set_focused(true);
    perf.set_playing(false);
    perf.set_playing(true);
    require(hw.awake_calls.size() == 1,
            "Unsupported wake-lock IPC must not be spammed across focus or playback transitions");

    // Explicit user mode change retries the IPC.
    hw.awake_enable_rc = 0;
    perf.set_keep_awake_mode(KeepAwakeMode::Always);
    require(perf.state().screen_awake_active && perf.state().screen_awake_supported &&
                hw.awake_calls == std::vector<bool>({true, true}),
            "Explicit user mode change must retry previously failed wake-lock IPC");

    // Shutdown must still release wake lock even if CPU boost release returns non-zero.
    perf.shutdown();
    perf.set_playing(true);
    perf.set_keep_awake_mode(KeepAwakeMode::Always);
    require(!perf.state().screen_awake_active && hw.awake_calls.back() == false,
            "Shutdown must release wake lock even if perf release failed and keep it off");
}

void test_disabled_stays_off_across_focus() {
    RecordedHardware hw;
    SwitchPerformance perf(hw.backend(true));
    perf.initialize(true);
    perf.set_enabled(false);
    require(!perf.state().any_boost_active(), "Disabling must release active boosts");
    perf.set_focused(false);
    perf.set_focused(true);
    require(!perf.state().any_boost_active(),
            "Focus transitions must not re-enable boost when user disabled it");
    require(hw.cpu_calls == std::vector<bool>({true, false}) &&
                hw.wlan_calls == std::vector<bool>({true, false}),
            "Disabled boost must stay quiet across focus transitions");
}

void test_applet_mode_restricted() {
    RecordedHardware hw;
    hw.app_mode = false;
    SwitchPerformance perf(hw.backend(true));
    perf.initialize(true);
    auto st = perf.state();
    require(!st.application_mode && !st.any_boost_active(),
            "Applet mode must not report active boosts");
    require(hw.cpu_calls.empty() && hw.wlan_calls.empty(),
            "Applet mode must not invoke privileged boost IPCs");
    perf.set_focused(false);
    perf.set_focused(true);
    perf.set_enabled(false);
    perf.set_enabled(true);
    require(hw.cpu_calls.empty() && hw.wlan_calls.empty(),
            "Applet mode toggles must never invoke privileged boost IPCs");
    require(perf.summary_text().find("相册受限模式") != std::string::npos,
            "Applet mode summary must explain the restriction");
    require(perf.detail_text().find("Forwarder") != std::string::npos,
            "Applet mode detail must guide user toward Forwarder/R-hold");
}

void test_partial_degradation_and_cleanup() {
    RecordedHardware hw;
    hw.wlan_enable_rc = 0x4b59;
    hw.cpu_disable_rc = 0x1234;
    SwitchPerformance perf(hw.backend(true));
    perf.initialize(true);
    auto st = perf.state();
    require(st.cpu_boost_active && !st.wlan_priority_active && st.last_wlan_rc == 0x4b59,
            "WLAN failure must degrade gracefully while keeping CPU boost active");
    require(perf.summary_text().find("CPU 加速") != std::string::npos &&
                perf.summary_text().find("WLAN 优先") == std::string::npos,
            "Summary must report only the actually active capability");

    perf.set_focused(false);
    perf.set_focused(true);
    require(hw.wlan_calls.size() == 1,
            "Focus cycle must not spam previously unsupported WLAN IPC");
    require(hw.cpu_calls == std::vector<bool>({true, false, true}),
            "Focus cycle must still toggle supported CPU boost");

    hw.wlan_enable_rc = 0;
    perf.set_enabled(false);
    perf.set_enabled(true);
    require(perf.state().cpu_boost_active && perf.state().wlan_priority_active,
            "Explicit user re-enable must retry previously unsupported capability");

    perf.shutdown();
    perf.shutdown();
    perf.set_enabled(true);
    perf.set_focused(true);
    require(!perf.state().any_boost_active(), "Boost must stay off after shutdown");
    require(hw.wlan_calls.back() == false,
            "WLAN priority must still be released even if CPU release failed");
}

void test_desktop_noop_and_media_activity() {
    RecordedHardware hw;
    SwitchPerformance perf(hw.backend(false));
    perf.initialize(true, KeepAwakeMode::Always);
    perf.set_playing(true);
    require(!perf.state().is_switch && !perf.state().any_boost_active() &&
                !perf.state().screen_awake_active,
            "Desktop mode must not report hardware boost or Switch wake lock active");
    require(hw.cpu_calls.empty() && hw.wlan_calls.empty() && hw.awake_calls.empty(),
            "Desktop mode must never call Switch applet IPCs");
    perf.set_enabled(false);
    perf.set_keep_awake_mode(KeepAwakeMode::Off);
    require(!perf.enabled() && perf.keep_awake_mode() == KeepAwakeMode::Off,
            "Desktop mode must still track user preference state");

    NcmPlaybackStatus pb{};
    NcmAirplayStatus ap{};
    require(!is_media_playback_active(pb, ap), "Stopped playback and empty AirPlay must be inactive");
    pb.state = NcmPlayback_Buffering;
    require(is_media_playback_active(pb, ap), "Buffering track must keep screen awake");
    pb.state = NcmPlayback_Playing;
    require(is_media_playback_active(pb, ap), "Playing track must keep screen awake");
    pb.state = NcmPlayback_Paused;
    require(!is_media_playback_active(pb, ap), "Paused track without AirPlay must allow sleep");
    pb.state = NcmPlayback_Error;
    require(!is_media_playback_active(pb, ap), "Errored track without AirPlay must allow sleep");
    ap.state = NcmAirplay_Playing;
    require(!is_media_playback_active(pb, ap), "AirPlay state with uninitialized version must be ignored");
    ap.version = NCM_AIRPLAY_VERSION;
    require(is_media_playback_active(pb, ap), "Active AirPlay playback must keep screen awake");
}
} // namespace

int main() try {
    test_preferences();
    test_full_application_lifecycle();
    test_keep_awake_lifecycle_and_independence();
    test_keep_awake_error_and_retry();
    test_disabled_stays_off_across_focus();
    test_applet_mode_restricted();
    test_partial_degradation_and_cleanup();
    test_desktop_noop_and_media_activity();
    std::cout << "Switch performance and screen keep-awake tests passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << "performance test failed: " << e.what() << '\n';
    return 1;
}
