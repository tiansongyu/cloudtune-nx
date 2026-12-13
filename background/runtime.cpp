/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "runtime.hpp"
#include "airplay/diagnostics.hpp"
#include "airplay/receiver.hpp"
#include "netease/api.hpp"
#include "netease/storage.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string_view>

namespace netease::playback {
namespace {
template <size_t N> void text(char (&dst)[N], std::string_view v) {
    size_t len = std::min(v.size(), N - 1);
    while (len && len < v.size() && (static_cast<unsigned char>(v[len]) & 0xc0) == 0x80) --len;
    std::memcpy(dst, v.data(), len); dst[len] = 0;
}
} // namespace

struct Runtime::Impl {
    explicit Impl(EngineConfig cfg) : config(std::move(cfg)), engine(config) {}
    EngineConfig config;
    Engine engine;
    mutable std::mutex control;
    std::unique_ptr<cloudtune::airplay::Receiver> receiver;
    std::atomic<bool> accepting{false};
    bool running = false, enabled = false;
    char settingsError[160]{};
    Json preferences = Json::object();
    cloudtune::airplay::Config airplay;

    void save() {
        preferences["enabled"] = enabled;
        preferences["default_off_migrated"] = true;
        storage::write_file(config.directory + "/airplay.json", preferences.dump(2) + "\n");
    }
    void configure() {
        preferences = Json::object();
        if (const auto bytes = storage::read_file(config.directory + "/airplay.json"); !bytes.empty()) {
            preferences = Json::parse(bytes, nullptr, false);
            if (!preferences.is_object()) throw std::runtime_error("Invalid airplay.json");
        }
        const bool savedEnabled = preferences.value("enabled", false);
        const bool migrated = preferences.value("default_off_migrated", false);
        enabled = migrated ? savedEnabled : false;
        std::string id = preferences.value("device_id", "");
        bool valid = id.size() == 12 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        });
        if (!valid) {
            std::random_device rd;
            for (auto &b : airplay.device_id) b = static_cast<uint8_t>(rd());
            airplay.device_id[0] = (airplay.device_id[0] | 2) & 0xfe;
            char hex[13];
            for (size_t i = 0; i < 6; ++i) std::snprintf(hex + i * 2, 3, "%02X", airplay.device_id[i]);
            id = hex;
            preferences["device_id"] = id;
        }
        for (size_t i = 0; i < 6; ++i)
            airplay.device_id[i] = static_cast<uint8_t>(std::stoul(id.substr(i * 2, 2), nullptr, 16));
        airplay.name = preferences.value("name", std::string("CloudTune NX"));
        if (airplay.name.empty() || airplay.name.size() > 40 || airplay.name.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Invalid AirPlay device name");
        const auto port = preferences.value("port", Json(5000));
        if (!port.is_number_integer() || port < 1024 || port > 65535)
            throw std::runtime_error("Invalid AirPlay port");
        airplay.port = port.get<uint16_t>();
        airplay.address = preferences.value("address", std::string{});
        airplay.advertise = preferences.value("advertise", true);
        airplay.diagnostic_path = config.directory + "/airplay.log";
    }
    void makeReceiver() {
        if (config.can_start_work && !config.can_start_work())
            throw std::runtime_error("System resources low; retry AirPlay later");
        cloudtune::airplay::Callbacks cb;
        cb.can_start_work = config.can_start_work;
        cb.begin = [this](uint32_t rate) {
            const bool allowed = accepting.load(), ok = !config.can_start_work || config.can_start_work();
            cloudtune::airplay::diagnostic(airplay.diagnostic_path, "record-admission", allowed, ok);
            return allowed && ok && engine.begin_external(rate);
        };
        cb.audio = [this](const int16_t *pcm, size_t n) { return accepting.load() && engine.write_external(pcm, n); };
        cb.end = [this] { engine.end_external(); };
        cb.flush = [this] { engine.flush_external(); };
        cb.volume = [this](float db) {
            engine.external_volume(db <= -144 || !std::isfinite(db) ? 0u
                : static_cast<uint32_t>(1000.0 * std::pow(10.0, std::clamp(db, -30.f, 0.f) / 20.0)));
        };
        receiver = std::make_unique<cloudtune::airplay::Receiver>(airplay, std::move(cb));
    }
};

Runtime::Runtime(EngineConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Runtime::~Runtime() { stop(); }
bool Runtime::start() {
    std::lock_guard<std::mutex> lock(impl_->control);
    if (impl_->running) return true;
    if (!impl_->engine.start()) return false;
    impl_->running = true;
    try {
        impl_->settingsError[0] = 0;
        impl_->configure(); impl_->save();
        impl_->accepting = impl_->enabled;
        if (impl_->enabled) { impl_->makeReceiver(); impl_->receiver->start(); }
    } catch (const std::exception &e) { impl_->accepting = false; text(impl_->settingsError, e.what()); }
    return true;
}
void Runtime::stop() {
    std::lock_guard<std::mutex> lock(impl_->control);
    if (!impl_->running) return;
    impl_->accepting = false;
    if (impl_->receiver) impl_->receiver->stop();
    impl_->engine.stop();
    impl_->running = false;
}
bool Runtime::command(NcmCommand cmd, uint32_t arg) {
    std::lock_guard<std::mutex> lock(impl_->control);
    if (!impl_->running) return false;
    if (cmd == NcmCommand_LoadQueue || cmd == NcmCommand_Next || cmd == NcmCommand_Previous || cmd == NcmCommand_Stop) {
        impl_->accepting = false;
        const bool disconnected = !impl_->receiver || impl_->receiver->disconnect();
        const bool ok = disconnected && impl_->engine.command(cmd, arg);
        impl_->accepting = impl_->enabled;
        return ok;
    }
    return impl_->engine.command(cmd, arg);
}
NcmPlaybackStatus Runtime::status() const {
    std::lock_guard<std::mutex> lock(impl_->control);
    auto st = impl_->engine.status();
    if (impl_->receiver && impl_->engine.external_active()) {
        const auto rx = impl_->receiver->status();
        text(st.title, rx.title[0] ? rx.title : "AirPlay 1");
        text(st.artist, rx.artist[0] ? rx.artist : rx.name);
    }
    return st;
}
NcmAirplayStatus Runtime::airplay_status() const {
    std::lock_guard<std::mutex> lock(impl_->control);
    NcmAirplayStatus st{};
    st.version = NCM_AIRPLAY_VERSION; st.port = impl_->airplay.port;
    st.state = impl_->enabled ? NcmAirplay_Starting : NcmAirplay_Disabled;
    text(st.name, impl_->airplay.name);
    if (impl_->receiver) st = impl_->receiver->status();
    st.enabled = impl_->enabled;
    if (!impl_->enabled) st.state = NcmAirplay_Disabled;
    const auto audio = impl_->engine.status();
    if (st.state == NcmAirplay_Playing && !audio.track_id && audio.state == NcmPlayback_Error) {
        st.state = NcmAirplay_Error; st.error_code = audio.error_code; text(st.message, audio.message);
    }
    if (impl_->settingsError[0]) {
        st.state = NcmAirplay_Error; st.error_code = 1; text(st.message, impl_->settingsError);
    }
    return st;
}
bool Runtime::set_airplay_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->control);
    if (!impl_->running) return false;
    const bool prev = impl_->enabled;
    const auto prevPrefs = impl_->preferences;
    const bool hadReceiver = static_cast<bool>(impl_->receiver);
    try {
        if (!impl_->receiver) { impl_->configure(); if (enabled) impl_->makeReceiver(); }
        impl_->enabled = enabled; impl_->save(); impl_->settingsError[0] = 0;
    } catch (const std::exception &e) {
        if (!hadReceiver) impl_->receiver.reset();
        impl_->enabled = prev; impl_->preferences = prevPrefs; text(impl_->settingsError, e.what());
        return false;
    }
    impl_->accepting = enabled;
    if (enabled) {
        if (impl_->config.can_start_work && !impl_->config.can_start_work()) {
            impl_->accepting = false;
            text(impl_->settingsError, "System resources low; retry AirPlay later");
            return false;
        }
        return impl_->receiver->start();
    }
    if (impl_->receiver) impl_->receiver->stop();
    impl_->receiver.reset();
    if (impl_->config.release_unused_memory) impl_->config.release_unused_memory();
    return true;
}
bool Runtime::disconnect_airplay() {
    std::lock_guard<std::mutex> lock(impl_->control);
    impl_->accepting = false;
    const bool ok = !impl_->receiver || impl_->receiver->disconnect();
    impl_->accepting = impl_->enabled;
    return ok;
}
} // namespace netease::playback
