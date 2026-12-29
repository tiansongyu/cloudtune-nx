// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/ota.hpp"
#include "netease/performance.hpp"
#include "netease/ui.hpp"
#include <borealis.hpp>
#include <cstdlib>
#include <curl/curl.h>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
void startup_trace(const std::string &dir, const std::string &msg, bool reset = false) {
#ifdef __SWITCH__
    if (dir.empty()) return;
    if (FILE *f = std::fopen((dir + "/app-startup.log").c_str(), reset ? "w" : "a")) {
        std::fprintf(f, "%s\n", msg.c_str());
        std::fclose(f);
    }
#else
    (void)dir; (void)msg; (void)reset;
#endif
}
} // namespace

int main(int argc, char **argv) {
#ifdef __SWITCH__
    std::string directory = "sdmc:/config/netease-switch";
    std::string sd_root = "sdmc:";
#else
    const char *custom = std::getenv("CLOUDTUNE_DATA");
    if (!custom || !*custom)
        custom = std::getenv("NETEASE_SWITCH_DATA");
    std::string directory = custom ? custom
                                   : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") +
                                         "/.local/share/netease-switch";
    std::string sd_root = directory + "/ota-sd";
#endif
    try {
        std::error_code dir_ec;
        std::filesystem::create_directories(directory, dir_ec);
        startup_trace(directory, "start v" CLOUDTUNE_VERSION, true);
        netease::SwitchPerformance performance;
        const auto runtime_prefs = netease::load_runtime_preferences(directory);
        performance.initialize(runtime_prefs.performance_mode, runtime_prefs.keep_awake_mode);
        startup_trace(directory, performance.trace_line());
        brls::Logger::setLogLevel(brls::LogLevel::LOG_INFO);
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
            startup_trace(directory, "fail: curl_global_init");
            return 1;
        }
        struct CurlCleanup {
            ~CurlCleanup() { curl_global_cleanup(); }
        } curl_cleanup;
        startup_trace(directory, "curl_ok");
        brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_ZH_HANS;
        if (!brls::Application::init()) {
            startup_trace(directory, "fail: brls::Application::init");
            return 1;
        }
        startup_trace(directory, "brls_init_ok");
#ifdef __SWITCH__
        brls::FontLoader::USER_FONT_PATH = BRLS_ASSET("font/chinese_fallback.ttf");
#endif
        brls::Application::createWindow("CloudTune NX");
        startup_trace(directory, "window_ok");
        brls::Application::getPlatform()->setThemeVariant(
            runtime_prefs.theme_mode == netease::ui::ThemeMode::Light
                ? brls::ThemeVariant::LIGHT
                : brls::ThemeVariant::DARK);
        brls::Application::setGlobalQuit(false);
        brls::Application::setLimitedFPS(60);
        if (brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED) == brls::FONT_INVALID) {
            startup_trace(directory, "fail: CJK font");
            std::cerr << "CJK font failed to load\n";
            return 1;
        }
        startup_trace(directory, "font_ok");
        netease::ota::Config ota_config;
        ota_config.sd_root = sd_root;
        ota_config.state_dir = directory;
        ota_config.current_version = CLOUDTUNE_VERSION;
#ifdef CLOUDTUNE_OTA_BUILD
        ota_config.current_build = CLOUDTUNE_OTA_BUILD;
#else
        ota_config.current_build = 1;
#endif
        std::unique_ptr<netease::ota::Updater> ota_updater;
        std::string boot_notice;
        try {
            ota_updater = std::make_unique<netease::ota::Updater>(ota_config);
            if (ota_updater->begin_boot_check(&boot_notice) == netease::ota::BootAction::RolledBack) {
                startup_trace(directory, "ota_rolled_back");
                if (netease::ota::arm_switch_relaunch())
                    return 0;
            }
            startup_trace(directory, "ota_boot_ok");
        } catch (const std::exception &e) {
            startup_trace(directory, std::string("ota_init_err: ") + e.what());
            ota_updater.reset();
        } catch (...) {
            startup_trace(directory, "ota_init_unknown_err");
            ota_updater.reset();
        }
        netease::Player player(directory);
        startup_trace(directory, "player_ok");
        netease::Model model(directory);
        startup_trace(directory, "model_ok");
        if (!boot_notice.empty())
            model.report(boot_notice);
        else if (const auto ps = performance.state(); ps.is_switch && !ps.application_mode)
            model.report("相册受限模式：长按 R 打开任意游戏或用 Forwarder 启用完整性能");
        if (!player.start_tools())
            model.report(player.error());
        startup_trace(directory, "tools_ok");
        model.set_play_callback([&](const std::vector<netease::Media> &list, size_t index) {
            if (!player.play(list, index))
                model.report(player.error());
            else
                model.report(player.background() ? "已交由后台播放，可返回 HOME 开始游戏"
                                                 : "前台播放：游戏内 BGM 需要安装后台服务");
        });
        model.set_account_change_callback([&] {
            if (!player.clear_account())
                throw std::runtime_error(player.error());
        });
        auto *music_view = new netease::MusicView(model, player, ota_updater.get(), &performance);
        auto focus_sub = brls::Application::getWindowFocusChangedEvent()->subscribe([&](bool focused) {
            performance.set_focused(focused);
            startup_trace(directory, performance.trace_line());
        });
        bool shut_down = false;
        auto shutdown = [&] {
            if (shut_down) return;
            shut_down = true;
            brls::Application::getWindowFocusChangedEvent()->unsubscribe(focus_sub);
            music_view->stop_ota();
            player.shutdown();
            model.stop();
            performance.shutdown();
        };
        brls::Application::getExitEvent()->subscribe(shutdown);
        brls::Application::pushActivity(new brls::Activity(music_view));
        model.start();
        startup_trace(directory, "entering_loop");
        int frame_limit = 0;
#ifndef __SWITCH__
        for (int i = 1; i + 1 < argc; ++i)
            if (std::string(argv[i]) == "--frames")
                frame_limit = std::atoi(argv[i + 1]);
#endif
        int frames = 0;
        bool logged_frame = false;
        while (brls::Application::mainLoop()) {
            if (!logged_frame) {
                logged_frame = true;
                startup_trace(directory, "first_frame_ok");
            }
            if (frame_limit > 0 && ++frames >= frame_limit)
                brls::Application::quit();
        }
        shutdown();
        startup_trace(directory, "clean_exit");
        return 0;
    } catch (const std::exception &error) {
        startup_trace(directory, std::string("exception: ") + error.what());
        std::cerr << "CloudTune NX cannot continue: " << error.what() << '\n';
        return 1;
    } catch (...) {
        startup_trace(directory, "unknown_exception");
        return 1;
    }
}
