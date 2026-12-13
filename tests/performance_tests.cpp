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

struct MockCalls {
    bool app_mode = true;
    bool in_focus = true;
    uint32_t cpu_enable_rc = 0;
    uint32_t cpu_disable_rc = 0;
    uint32_t wlan_enable_rc = 0;
    uint32_t wlan_disable_rc = 0;
    std::vector<bool> cpu_calls;
    std::vector<bool> wlan_calls;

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

    require(load_performance_preference(dir.string()),
            "Missing ui.json must default performance_mode to true");

    storage::write_file((dir / "ui.json").string(), "{not valid json");
    require(load_performance_preference(dir.string()),
            "Corrupt ui.json must safely default performance_mode to true");

    storage::write_file((dir / "ui.json").string(), R"({"reduced_motion":true,"safe_scale":0.95})");
    require(load_performance_preference(dir.string()),
            "Legacy ui.json without performance_mode must default to true");

    storage::write_file((dir / "ui.json").string(), R"({"performance_mode":false})");
    require(!load_performance_preference(dir.string()),
            "Explicit performance_mode=false must be respected");

    storage::write_file((dir / "ui.json").string(), R"({"performance_mode":true})");
    require(load_performance_preference(dir.string()),
            "Explicit performance_mode=true must be respected");
}

void test_full_application_lifecycle() {
    MockCalls mock;
    {
        SwitchPerformance perf(mock.backend(true));
        perf.initialize(true);
        auto st = perf.state();
        require(st.is_switch && st.application_mode && st.focused && st.enabled,
                "Switch full application mode state mismatch");
        require(st.cpu_boost_active && st.wlan_priority_active && st.any_boost_active(),
                "Both CPU boost and WLAN priority must activate on startup");
        require(mock.cpu_calls == std::vector<bool>({true}),
                "Startup must invoke set_cpu_boost(true) exactly once");
        require(mock.wlan_calls == std::vector<bool>({true}),
                "Startup must invoke set_wlan_priority(true) exactly once");
        require(perf.summary_text().find("完整应用模式") != std::string::npos &&
                    perf.summary_text().find("CPU 加速 + WLAN 优先") != std::string::npos,
                "Summary must truthfully report active full-mode boosts");

        // Idempotency: repeated enable / focus calls must not spam IPC.
        perf.set_enabled(true);
        perf.set_focused(true);
        require(mock.cpu_calls.size() == 1 && mock.wlan_calls.size() == 1,
                "Redundant enable/focus must not trigger extra IPC calls");

        // Focus loss (HOME menu / background) must immediately drop boost.
        perf.set_focused(false);
        perf.set_focused(false);
        st = perf.state();
        require(!st.cpu_boost_active && !st.wlan_priority_active && !st.focused,
                "Out-of-focus must release both CPU boost and WLAN priority");
        require(mock.cpu_calls == std::vector<bool>({true, false}) &&
                    mock.wlan_calls == std::vector<bool>({true, false}),
                "Out-of-focus must release each boost exactly once");

        // Returning to foreground must automatically restore boost.
        perf.set_focused(true);
        st = perf.state();
        require(st.cpu_boost_active && st.wlan_priority_active,
                "Returning to focus must re-enable boost");
        require(mock.cpu_calls == std::vector<bool>({true, false, true}) &&
                    mock.wlan_calls == std::vector<bool>({true, false, true}),
                "Returning to focus must re-apply both boosts");
    }
    // RAII destructor must release active boosts cleanly.
    require(mock.cpu_calls == std::vector<bool>({true, false, true, false}) &&
                mock.wlan_calls == std::vector<bool>({true, false, true, false}),
            "Destructor must release active boosts on exit");
}

void test_disabled_stays_off_across_focus() {
    MockCalls mock;
    SwitchPerformance perf(mock.backend(true));
    perf.initialize(true);
    perf.set_enabled(false);
    require(!perf.state().any_boost_active(), "Disabling must release active boosts");
    perf.set_focused(false);
    perf.set_focused(true);
    require(!perf.state().any_boost_active(),
            "Focus transitions must not re-enable boost when user disabled it");
    require(mock.cpu_calls == std::vector<bool>({true, false}) &&
                mock.wlan_calls == std::vector<bool>({true, false}),
            "Disabled boost must stay quiet across focus transitions");
}

void test_applet_mode_restricted() {
    MockCalls mock;
    mock.app_mode = false;
    SwitchPerformance perf(mock.backend(true));
    perf.initialize(true);
    auto st = perf.state();
    require(!st.application_mode && !st.any_boost_active(),
            "Applet mode must not report active boosts");
    require(mock.cpu_calls.empty() && mock.wlan_calls.empty(),
            "Applet mode must not invoke privileged boost IPCs");
    perf.set_focused(false);
    perf.set_focused(true);
    perf.set_enabled(false);
    perf.set_enabled(true);
    require(mock.cpu_calls.empty() && mock.wlan_calls.empty(),
            "Applet mode toggles must never invoke privileged boost IPCs");
    require(perf.summary_text().find("相册受限模式") != std::string::npos,
            "Applet mode summary must explain the restriction");
    require(perf.detail_text().find("Forwarder") != std::string::npos,
            "Applet mode detail must guide user toward Forwarder/R-hold");
}

void test_partial_degradation_and_cleanup() {
    MockCalls mock;
    mock.wlan_enable_rc = 0x4b59; // e.g., unsupported firmware or stub
    mock.cpu_disable_rc = 0x1234; // even if CPU disable returns an error, WLAN must still clean up
    SwitchPerformance perf(mock.backend(true));
    perf.initialize(true);
    auto st = perf.state();
    require(st.cpu_boost_active && !st.wlan_priority_active && st.last_wlan_rc == 0x4b59,
            "WLAN failure must degrade gracefully while keeping CPU boost active");
    require(perf.summary_text().find("CPU 加速") != std::string::npos &&
                perf.summary_text().find("WLAN 优先") == std::string::npos,
            "Summary must report only the actually active capability");

    // Focus cycle must not keep hammering the unsupported WLAN IPC.
    perf.set_focused(false);
    perf.set_focused(true);
    require(mock.wlan_calls.size() == 1,
            "Focus cycle must not spam previously unsupported WLAN IPC");
    require(mock.cpu_calls == std::vector<bool>({true, false, true}),
            "Focus cycle must still toggle supported CPU boost");

    // Explicit user toggle ON allows retry.
    mock.wlan_enable_rc = 0;
    perf.set_enabled(false);
    perf.set_enabled(true);
    require(perf.state().cpu_boost_active && perf.state().wlan_priority_active,
            "Explicit user re-enable must retry previously unsupported capability");

    // Shutdown must clean up both even when CPU release returns non-zero, and stay shut down.
    perf.shutdown();
    perf.shutdown();
    perf.set_enabled(true);
    perf.set_focused(true);
    require(!perf.state().any_boost_active(), "Boost must stay off after shutdown");
    require(mock.wlan_calls.back() == false,
            "WLAN priority must still be released even if CPU release failed");
}

void test_desktop_noop() {
    MockCalls mock;
    SwitchPerformance perf(mock.backend(false));
    perf.initialize(true);
    require(!perf.state().is_switch && !perf.state().any_boost_active(),
            "Desktop mode must not report hardware boost active");
    require(mock.cpu_calls.empty() && mock.wlan_calls.empty(),
            "Desktop mode must never call Switch boost IPCs");
    perf.set_enabled(false);
    require(!perf.enabled(), "Desktop mode must still persist user preference state");
}
} // namespace

int main() try {
    test_preferences();
    test_full_application_lifecycle();
    test_disabled_stays_off_across_focus();
    test_applet_mode_restricted();
    test_partial_degradation_and_cleanup();
    test_desktop_noop();
    std::cout << "Switch performance boost tests passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << "performance test failed: " << e.what() << '\n';
    return 1;
}
