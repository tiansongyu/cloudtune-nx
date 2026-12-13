/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "host_protocol.h"
#include "netease/playback_client.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kRpcTimeout = std::chrono::milliseconds(350);
std::atomic<bool> active{false};
struct Socket {
    const int fd;
    explicit Socket(int d) : fd(d) {}
    ~Socket() { if (fd >= 0) ::close(fd); }
};
Result transport_error(int e) {
    active.store(false);
    if (e == ETIMEDOUT || e == EAGAIN || e == EWOULDBLOCK) return MAKERESULT(Module_Libnx, LibnxError_Timeout);
    if (e == ENOENT || e == ECONNREFUSED) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    return MAKERESULT(Module_Libnx, LibnxError_IoError);
}
bool wait_ready(int fd, short ev, Clock::time_point deadline) {
    for (;;) {
        const auto rem = deadline - Clock::now();
        if (rem <= Clock::duration::zero()) { errno = ETIMEDOUT; return false; }
        pollfd d{fd, ev, 0};
        const int r = ::poll(&d, 1, int(std::chrono::duration_cast<std::chrono::milliseconds>(rem).count() + 1));
        if (r > 0) { if (d.revents & (ev | POLLHUP)) return true; errno = EIO; return false; }
        if (r == 0) { errno = ETIMEDOUT; return false; }
        if (errno != EINTR) return false;
    }
}
bool transfer(int fd, void *buf, size_t sz, bool sendMode, Clock::time_point deadline) {
    auto *p = static_cast<unsigned char *>(buf);
    for (size_t off = 0; off < sz;) {
        if (!wait_ready(fd, sendMode ? POLLOUT : POLLIN, deadline)) return false;
        const ssize_t n = sendMode ? ::send(fd, p + off, sz - off, MSG_NOSIGNAL) : ::recv(fd, p + off, sz - off, 0);
        if (n > 0) off += size_t(n);
        else if (n == 0) { errno = ECONNRESET; return false; }
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return false;
    }
    return true;
}
Result exchange(NcmCommand cmd, uint32_t arg, NcmPlaybackStatus *out = nullptr) {
    const char *dir = std::getenv("CLOUDTUNE_PREVIEW_DIRECTORY");
    std::string path = dir && *dir ? dir : ".runtime/overlay-preview";
    if (path.back() != '/') path += '/';
    path += NCM_HOST_SOCKET_NAME;
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) { active.store(false); return MAKERESULT(Module_Libnx, LibnxError_BadInput); }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const Socket s(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (s.fd < 0) return transport_error(errno);
    const timeval tv{0, 350000};
    if (::setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0 ||
        ::setsockopt(s.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0)
        return transport_error(errno);
    const auto dl = Clock::now() + kRpcTimeout;
    if (::connect(s.fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        if (errno != EINPROGRESS || !wait_ready(s.fd, POLLOUT, dl)) return transport_error(errno);
        int err = 0; socklen_t len = sizeof(err);
        if (::getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) return transport_error(errno);
        if (err) return transport_error(err);
    }
    NcmHostRequest req{NCM_HOST_MAGIC, NCM_HOST_VERSION, uint32_t(cmd), arg};
    NcmHostResponse resp{};
    if (!transfer(s.fd, &req, sizeof(req), true, dl) || !transfer(s.fd, &resp, sizeof(resp), false, dl))
        return transport_error(errno);
    if (resp.result != NCM_HOST_RESULT_OK) return resp.result;
    NcmPlaybackStatus st{}; std::memcpy(&st, &resp.status, sizeof(st));
    if (st.version != NCM_PROTOCOL_VERSION) { active.store(false); return MAKERESULT(421, 1); }
    st.title[sizeof(st.title) - 1] = st.artist[sizeof(st.artist) - 1] = st.message[sizeof(st.message) - 1] = '\0';
    if (out) *out = st;
    return 0;
}
Result sendCmd(NcmCommand k, uint32_t a = 0) {
    return active.load() ? exchange(k, a) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
}
} // namespace

extern "C" {
Result ncmPlaybackInitialize(void) {
    active.store(false);
    Result rc = exchange(NcmCommand_Version, 0);
    if (R_SUCCEEDED(rc)) rc = exchange(NcmCommand_Status, 0);
    active.store(R_SUCCEEDED(rc));
    return rc;
}
void ncmPlaybackExit(void) { active.store(false); }
void ncmPlaybackShutdown(void) { ncmPlaybackExit(); }
bool ncmPlaybackIsActive(void) { return active.load(); }
void ncmPlaybackConnectionMessage(char *out, size_t sz) { if (out && sz) std::snprintf(out, sz, "本机预览服务未连接"); }
Result ncmPlaybackGetStatus(NcmPlaybackStatus *st) {
    if (!st) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    std::memset(st, 0, sizeof(*st));
    return active.load() ? exchange(NcmCommand_Status, 0, st) : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
}
Result ncmPlaybackLoadQueue(uint32_t i) { return sendCmd(NcmCommand_LoadQueue, i); }
Result ncmPlaybackPlayPause(void) { return sendCmd(NcmCommand_PlayPause); }
Result ncmPlaybackPlay(void) { return sendCmd(NcmCommand_Play); }
Result ncmPlaybackPause(void) { return sendCmd(NcmCommand_Pause); }
Result ncmPlaybackNext(void) { return sendCmd(NcmCommand_Next); }
Result ncmPlaybackPrevious(void) { return sendCmd(NcmCommand_Previous); }
Result ncmPlaybackSetVolume(uint32_t v) { return sendCmd(NcmCommand_Volume, v); }
Result ncmPlaybackSeek(uint32_t ms) { return sendCmd(NcmCommand_Seek, ms); }
Result ncmPlaybackSetRepeat(NcmRepeatMode m) { return sendCmd(NcmCommand_Repeat, uint32_t(m)); }
Result ncmPlaybackSetShuffle(bool on) { return sendCmd(NcmCommand_Shuffle, on ? 1u : 0u); }
Result ncmPlaybackStop(void) { return sendCmd(NcmCommand_Stop); }
Result ncmPlaybackLaunchBackground(void) { return ncmPlaybackInitialize(); }
}
