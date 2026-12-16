// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/player.hpp"
#include "netease/storage.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#ifdef __SWITCH__
#include "netease/playback_client.h"
#endif

namespace netease {
Player::Player(std::string directory) : directory_(std::move(directory)) {}
Player::~Player() { shutdown(); }
void Player::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    if (local_) { local_->stop(); local_.reset(); }
#ifdef __SWITCH__
    ncmPlaybackShutdown();
#endif
    background_ = false;
}
bool Player::background() const { std::lock_guard<std::mutex> l(mutex_); return background_; }
bool Player::waiting_for_background() const {
    std::lock_guard<std::mutex> l(mutex_); return remote_seen_ && !background_ && !local_ && !stopped_;
}
std::string Player::error() const { std::lock_guard<std::mutex> l(mutex_); return error_; }
bool Player::start_tools() { std::lock_guard<std::mutex> l(mutex_); return ensure_runtime(); }

bool Player::connect_background() {
#ifdef __SWITCH__
    if (stopped_ || local_) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now < reconnect_at_) return false;
    reconnect_at_ = now + std::chrono::milliseconds(500);
    const Result conn = ncmPlaybackInitialize();
    if (R_SUCCEEDED(conn)) { background_ = remote_seen_ = true; error_.clear(); return true; }
    u64 pid = 0;
    if (conn == MAKERESULT(Module_Libnx, LibnxError_NotFound) &&
        ncmPlaybackGetBackgroundProcessId(&pid) == MAKERESULT(15, 1)) {
        remote_seen_ = false;
        start_local_runtime();
        return false;
    }
    char diag[256]; ncmPlaybackConnectionMessage(diag, sizeof(diag));
    error_ = std::string("后台尚未就绪，正在重连。") + diag;
#endif
    return false;
}
bool Player::ensure_runtime() {
    if (stopped_) { error_ = "播放器正在退出"; return false; }
    if (background_ || local_) return true;
#ifdef __SWITCH__
    const Result conn = ncmPlaybackInitialize();
    if (R_SUCCEEDED(conn)) { background_ = remote_seen_ = true; error_.clear(); return true; }
    const bool env = ncmPlaybackEnvironmentSupported();
    if (conn != MAKERESULT(Module_Libnx, LibnxError_NotFound) && env) remote_seen_ = true;
    if (env) {
        if (R_SUCCEEDED(ncmPlaybackLaunchBackground())) remote_seen_ = true;
        for (int i = 0; i < 15; ++i) {
            if (R_SUCCEEDED(ncmPlaybackInitialize())) { background_ = remote_seen_ = true; error_.clear(); return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        u64 pid = 0;
        remote_seen_ = ncmPlaybackGetBackgroundProcessId(&pid) != MAKERESULT(15, 1);
    }
    if (remote_seen_) {
        char diag[256]; ncmPlaybackConnectionMessage(diag, sizeof(diag));
        error_ = std::string("后台尚未就绪，正在重连。") + diag;
        return false;
    }
#endif
    return start_local_runtime();
}
bool Player::start_local_runtime() {
    playback::EngineConfig c;
    c.directory = directory_;
#ifdef __SWITCH__
    c.ca_bundle = "romfs:/certs/cacert.pem";
#endif
    try {
        local_ = std::make_unique<playback::Runtime>(c);
        if (local_->start()) { error_.clear(); return true; }
    } catch (...) {}
    error_ = "无法初始化播放与工具服务";
    if (local_) { local_->stop(); local_.reset(); }
    return false;
}
bool Player::play(const std::vector<Media> &tracks, size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_ || index >= tracks.size()) return false;
    const size_t begin = index >= NCM_MAX_QUEUE ? (index / NCM_MAX_QUEUE) * NCM_MAX_QUEUE : 0;
    const size_t count = std::min<size_t>(tracks.size() - begin, NCM_MAX_QUEUE);
    std::vector<NcmQueueEntry> queue(count);
    auto copy = [](char *d, size_t n, const std::string &s) {
        size_t len = std::min(n - 1, s.size());
        while (len && len < s.size() && (static_cast<unsigned char>(s[len]) & 0xc0) == 0x80) --len;
        std::memcpy(d, s.data(), len); d[len] = '\0';
    };
    for (size_t i = 0; i < count; ++i) {
        const auto &t = tracks[begin + i]; auto &e = queue[i];
        e.id = t.id; e.duration_ms = t.duration_ms;
        copy(e.title, sizeof(e.title), t.title); copy(e.artist, sizeof(e.artist), t.artist);
        copy(e.album, sizeof(e.album), t.album); copy(e.url, sizeof(e.url), t.url);
    }
    if (ncmWriteQueueFile((directory_ + "/queue.nsq").c_str(), queue.data(), queue.size()) != 0) {
        error_ = "无法保存播放队列，请检查 SD 卡空间"; return false;
    }
    return ensure_runtime() && command_locked(NcmCommand_LoadQueue, static_cast<uint32_t>(index - begin));
}
bool Player::command(NcmCommand cmd, uint32_t arg) {
    std::lock_guard<std::mutex> l(mutex_); return !stopped_ && command_locked(cmd, arg);
}
bool Player::clear_account() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return false;
    try {
        const NcmQueueHeader empty{{'N', 'C', 'M', 'Q', 'U', 'E', 'U', 'E'}, NCM_PROTOCOL_VERSION, 0};
        storage::write_file(directory_ + "/queue.nsq", std::string(reinterpret_cast<const char *>(&empty), sizeof(empty)));
        if (!ensure_runtime()) return false;
#ifdef __SWITCH__
        if (background_) {
            if (R_SUCCEEDED(ncmPlaybackClearQueue())) return true;
            error_ = "无法清除后台播放队列；请更新后台服务后重试账号切换"; return false;
        }
#endif
        if (local_ && local_->command(NcmCommand_ClearQueue)) return true;
        error_ = "播放队列尚未清除，请稍后重试账号切换";
    } catch (...) { error_ = "无法清除账号播放队列，请检查存储空间"; }
    return false;
}
bool Player::command_locked(NcmCommand cmd, uint32_t arg) {
#ifdef __SWITCH__
    if (!background_ && remote_seen_ && !local_) connect_background();
    if (background_) {
        Result rc = 0;
        switch (cmd) {
        case NcmCommand_LoadQueue: rc = ncmPlaybackLoadQueue(arg); break;
        case NcmCommand_PlayPause: rc = ncmPlaybackPlayPause(); break;
        case NcmCommand_Play: rc = ncmPlaybackPlay(); break;
        case NcmCommand_Pause: rc = ncmPlaybackPause(); break;
        case NcmCommand_Next: rc = ncmPlaybackNext(); break;
        case NcmCommand_Previous: rc = ncmPlaybackPrevious(); break;
        case NcmCommand_Volume: rc = ncmPlaybackSetVolume(arg); break;
        case NcmCommand_Seek: rc = ncmPlaybackSeek(arg); break;
        case NcmCommand_Repeat: rc = ncmPlaybackSetRepeat(static_cast<NcmRepeatMode>(arg)); break;
        case NcmCommand_Shuffle: rc = ncmPlaybackSetShuffle(arg != 0); break;
        case NcmCommand_Stop: rc = ncmPlaybackStop(); break;
        case NcmCommand_ClearQueue: rc = ncmPlaybackClearQueue(); break;
        default: return false;
        }
        if (R_FAILED(rc)) {
            background_ = ncmPlaybackIsActive();
            char msg[128];
            std::snprintf(msg, sizeof(msg), "%s（0x%08X）",
                          background_ ? "后台未接受此操作，请稍后重试" : "后台连接中断，正在重连", rc);
            error_ = msg; return false;
        }
        return true;
    }
#endif
    return local_ && local_->command(cmd, arg);
}
NcmPlaybackStatus Player::status() {
    std::lock_guard<std::mutex> lock(mutex_);
    NcmPlaybackStatus s{}; s.volume_permille = NCM_VOLUME_DEFAULT;
#ifdef __SWITCH__
    if (!background_ && remote_seen_ && !local_) connect_background();
    if (background_) {
        if (const Result rc = ncmPlaybackGetStatus(&s); R_FAILED(rc)) {
            background_ = ncmPlaybackIsActive(); s.state = NcmPlayback_Error; s.error_code = rc;
            std::strncpy(s.message, background_ ? "Background status temporarily unavailable"
                                                : "Background disconnected; reconnecting", sizeof(s.message) - 1);
        }
        return s;
    }
#endif
    if (!local_ && remote_seen_ && !stopped_) {
        s.state = NcmPlayback_Error; std::snprintf(s.message, sizeof(s.message), "后台未就绪，请稍后重试");
    }
    return local_ ? local_->status() : s;
}
NcmAirplayStatus Player::airplay_status() { std::lock_guard<std::mutex> l(mutex_); return airplay_status_locked(); }
NcmAirplayStatus Player::airplay_status_locked() {
    NcmAirplayStatus res{}; res.version = NCM_AIRPLAY_VERSION; res.state = NcmAirplay_Error;
#ifdef __SWITCH__
    if (!background_ && remote_seen_ && !local_) connect_background();
    if (background_) {
        const Result rc = ncmAirplayGetStatus(&res);
        if (R_SUCCEEDED(rc)) return res;
        NcmPlaybackStatus music{};
        res = {}; res.state = NcmAirplay_Error; res.error_code = rc;
        if (R_SUCCEEDED(ncmPlaybackGetStatus(&music))) {
            std::snprintf(res.message, sizeof(res.message), "Update background service");
            error_ = "当前后台服务不支持 AirPlay，请更新后台服务";
        } else if (rc == MAKERESULT(Module_Libnx, LibnxError_Timeout) && ncmPlaybackIsActive()) {
            res.version = NCM_AIRPLAY_VERSION;
            std::snprintf(res.message, sizeof(res.message), "Background busy");
        } else {
            ncmPlaybackExit(); background_ = false; res.version = NCM_AIRPLAY_VERSION;
            std::snprintf(res.message, sizeof(res.message), "Background disconnected");
            error_ = "后台服务连接中断，请稍后重试";
        }
        return res;
    }
#endif
    if (local_) return local_->airplay_status();
    std::snprintf(res.message, sizeof(res.message), stopped_ ? "Application stopped" : "Playback service unavailable");
    return res;
}
bool Player::set_airplay_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensure_runtime()) return false;
#ifdef __SWITCH__
    if (background_) {
        if (airplay_status_locked().version != NCM_AIRPLAY_VERSION || !background_) return false;
        if (R_SUCCEEDED(ncmAirplaySetEnabled(enabled))) return true;
        error_ = "AirPlay 操作未完成，请查看接收状态并检查网络与存储"; return false;
    }
#endif
    try { if (local_ && local_->set_airplay_enabled(enabled)) return true; } catch (...) {}
    error_ = "AirPlay 操作未完成，请查看接收状态并检查网络与存储";
    return false;
}
bool Player::disconnect_airplay() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopped_) return false;
#ifdef __SWITCH__
    if (background_) {
        if (airplay_status_locked().version != NCM_AIRPLAY_VERSION || !background_) return false;
        if (R_SUCCEEDED(ncmAirplayDisconnect())) return true;
        error_ = "无法断开 AirPlay 会话"; return false;
    }
#endif
    if (!local_) { error_ = "AirPlay 服务尚未启动"; return false; }
    try { if (local_->disconnect_airplay()) return true; } catch (...) {}
    error_ = "AirPlay 会话未在限定时间内断开，请重试";
    return false;
}
} // namespace netease
