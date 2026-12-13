/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netease/api.hpp"
#include "netease/storage.hpp"
#include "runtime.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

using namespace netease;
static std::atomic<bool> allowWork{true};
static std::atomic<unsigned> trimCalls{0};
static bool canStartWork() {
    return allowWork.load();
}
static void trimMemory() {
    ++trimCalls;
}
static void check(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
static uint16_t availablePort() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    check(fd >= 0, "Cannot create test socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "Cannot bind port");
    socklen_t size = sizeof(address);
    check(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0, "Cannot read port");
    close(fd);
    return ntohs(address.sin_port);
}
int main() {
    char temporary[] = "/tmp/ctnx-airplay-runtime-XXXXXX";
    if (!mkdtemp(temporary)) return 1;
    const std::string directory = temporary;
    const std::string path = directory + "/airplay.json";
    int result = 0;
    try {
        Json preferences{{"address","127.0.0.1"}, {"port",availablePort()},
                         {"advertise",false}, {"name","CloudTune Test"}};
        storage::write_file(path, preferences.dump());
        playback::Runtime runtime({directory, ""});
        check(runtime.start(), "Runtime failed to start");
        auto status = runtime.airplay_status();
        check(!status.enabled && status.state == NcmAirplay_Disabled, "Default-off receiver was enabled");
        const auto first = Json::parse(storage::read_file(path));
        check(first.at("device_id").get<std::string>().size() == 12, "Stable receiver identity missing");
        check(first.at("enabled") == false && first.at("default_off_migrated") == true,
              "Default-off preference not persisted");
        check(runtime.disconnect_airplay(), "Disabled receiver failed to disconnect");
        check(runtime.set_airplay_enabled(true), "Enable failed");
        check(runtime.airplay_status().enabled &&
              runtime.airplay_status().state == NcmAirplay_Ready, "Enabled state mismatch");
        check(Json::parse(storage::read_file(path)).at("enabled") == true &&
              Json::parse(storage::read_file(path)).at("default_off_migrated") == true,
              "Enable not persisted");
        runtime.stop();
        check(runtime.start(), "Runtime restart failed");
        check(runtime.airplay_status().enabled &&
              runtime.airplay_status().state == NcmAirplay_Ready,
              "Restart ignored saved on preference");
        check(runtime.disconnect_airplay(), "Idle receiver failed to disconnect");
        check(runtime.set_airplay_enabled(false), "Disable failed");
        check(!runtime.airplay_status().enabled &&
              runtime.airplay_status().state == NcmAirplay_Disabled, "Disabled state mismatch");
        check(Json::parse(storage::read_file(path)).at("enabled") == false, "Disable not persisted");
        runtime.stop();
        check(runtime.start(), "Runtime restart failed");
        check(!runtime.airplay_status().enabled, "Restart ignored saved off preference");
        check(runtime.set_airplay_enabled(true), "Enable failed");
        check(runtime.airplay_status().state == NcmAirplay_Ready, "Receiver not restarted");
        check(Json::parse(storage::read_file(path)).at("device_id") == first.at("device_id"),
              "Receiver identity changed after restart");
        // Settings write failure must leave the running listener and preference
        // intact, including when another thread is polling its state.
        std::filesystem::create_directory(path + ".new");
        check(!runtime.set_airplay_enabled(false), "Failed settings write was accepted");
        check(runtime.airplay_status().enabled &&
              Json::parse(storage::read_file(path)).at("enabled") == true,
              "Failed toggle disabled the receiver or changed its saved preference");
        std::filesystem::remove(path + ".new");
        check(runtime.set_airplay_enabled(true), "Receiver did not recover from save failure");
        auto reader = std::async(std::launch::async, [&] {
            for (unsigned i = 0; i < 128; ++i) {
                check(runtime.airplay_status().version == NCM_AIRPLAY_VERSION,
                      "Concurrent AirPlay status was torn");
                check(runtime.status().version == NCM_PROTOCOL_VERSION,
                      "Concurrent music status was torn");
            }
        });
        auto toggler = std::async(std::launch::async, [&] {
            for (unsigned i = 0; i < 20; ++i) {
                check(runtime.set_airplay_enabled(false), "Concurrent receiver stop failed");
                check(runtime.set_airplay_enabled(true), "Concurrent receiver start failed");
            }
        });
        for (unsigned i = 0; i < 20; ++i)
            check(runtime.disconnect_airplay(), "Concurrent disconnect failed");
        reader.get();
        toggler.get();
        check(runtime.airplay_status().state == NcmAirplay_Ready,
              "Concurrent controls left the receiver unavailable");
        runtime.stop();

        // Legacy <= v0.3.8 configs auto-wrote {"enabled": true} without default_off_migrated;
        // migrate them once to default-off while keeping device_id and honoring later user enable.
        Json legacy{{"address", "127.0.0.1"}, {"port", availablePort()},
                    {"advertise", false}, {"name", "CloudTune Legacy"},
                    {"device_id", "021122334455"}, {"enabled", true}};
        storage::write_file(path, legacy.dump());
        playback::Runtime migrated({directory, ""});
        check(migrated.start(), "Migrated runtime failed to start");
        check(!migrated.airplay_status().enabled &&
              migrated.airplay_status().state == NcmAirplay_Disabled,
              "Legacy auto-enabled config was not migrated to default-off");
        const auto savedMigrated = Json::parse(storage::read_file(path));
        check(savedMigrated.at("enabled") == false &&
              savedMigrated.at("default_off_migrated") == true &&
              savedMigrated.at("device_id") == "021122334455",
              "Legacy migration did not persist flag or preserve device_id");
        check(migrated.set_airplay_enabled(true), "Post-migration enable failed");
        check(migrated.airplay_status().state == NcmAirplay_Ready, "Post-migration receiver not ready");
        migrated.stop();
        check(migrated.start(), "Post-migration restart failed");
        check(migrated.airplay_status().enabled &&
              migrated.airplay_status().state == NcmAirplay_Ready,
              "Post-migration user opt-in was not preserved");
        migrated.stop();

        preferences["enabled"] = false;
        preferences["default_off_migrated"] = true;
        storage::write_file(path, preferences.dump());
        playback::Runtime guarded({directory, "", canStartWork, trimMemory});
        allowWork = false;
        check(!guarded.start(), "Resource shortage still starts workers");
        allowWork = true;
        check(guarded.start(), "Runtime did not recover when headroom returned");
        allowWork = false;
        check(!guarded.set_airplay_enabled(true), "AirPlay ignored resource admission");
        check(guarded.status().version == NCM_PROTOCOL_VERSION, "Denied AirPlay broke music IPC");
        allowWork = true;
        check(guarded.set_airplay_enabled(true), "AirPlay retry after shortage failed");
        check(guarded.set_airplay_enabled(false) && trimCalls > 0,
              "Disable did not request unused memory release");
        guarded.stop();

        preferences["name"] = "";
        preferences["enabled"] = true;
        preferences["default_off_migrated"] = true;
        storage::write_file(path, preferences.dump());
        playback::Runtime invalid({directory, ""});
        check(invalid.start(), "Invalid tool config should not break music runtime");
        check(invalid.airplay_status().state == NcmAirplay_Error, "Invalid config not reported");
        const auto before = storage::read_file(path);
        check(!invalid.set_airplay_enabled(false), "Invalid configuration accepted");
        check(storage::read_file(path) == before, "Failed change modified saved preference");
        invalid.stop();
        preferences["name"] = "CloudTune Restored";
        storage::write_file(path, preferences.dump());
        check(invalid.start(), "Restart after config repair failed");
        check(invalid.airplay_status().state == NcmAirplay_Ready, "Stale error survived valid restart");
        invalid.stop();
        // Invalid numeric settings must not silently bind a truncated port.
        const auto port = availablePort();
        for (const auto& malformed : Json::array({
                 uint64_t(port) + (uint64_t(1) << 32), double(port) + 0.5,
                 uint64_t(-1), -1, "5000"})) {
            preferences["port"] = malformed;
            storage::write_file(path, preferences.dump());
            playback::Runtime malformed_port({directory, ""});
            check(malformed_port.start(), "Bad tool port prevented music startup");
            check(malformed_port.airplay_status().state == NcmAirplay_Error,
                  "Malformed AirPlay port was silently converted");
            malformed_port.stop();
        }
        std::cout << "PASS: default-off, legacy migration, persistent switch/identity, listener lifecycle and error recovery\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        result = 1;
    }
    std::filesystem::remove_all(directory);
    return result;
}
