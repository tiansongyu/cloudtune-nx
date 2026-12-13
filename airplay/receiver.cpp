/* SPDX-License-Identifier: GPL-3.0-or-later */
// Classic RAOP wire formats/latency conventions are based on shairport-sync
// cf6998daa1876c5a8f97128a960c8afc0e731841 (MIT; vendor/SHAIRPORT-LICENSE).
#include "receiver.hpp"
#include "codec.hpp"
#include "crypto.hpp"
#include "diagnostics.hpp"
#include "mdns.hpp"
#include "udp.hpp"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __SWITCH__
extern "C" {
#include <switch/kernel/svc.h>
#include <switch/services/nifm.h>
}
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace cloudtune::airplay {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t MaxHeader = 16 * 1024, MaxBody = 512 * 1024, MaxMetadata = 16 * 1024;
constexpr size_t MaxPacket = 65536, Slots = 512, MaxPcmBytes = 1024 * 1024;
constexpr uint32_t DefaultLatency = 88200;
#if defined(MSG_NOSIGNAL) && !defined(__SWITCH__)
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0;
#endif
int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
uint16_t read16(const uint8_t *p) { return uint16_t(p[0]) << 8 | p[1]; }
uint32_t read32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void write16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void write32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
int64_t ntpNs(const uint8_t *p) { return int64_t(read32(p)) * 1000000000LL + (uint64_t(read32(p + 4)) * 1000000000ULL >> 32); }
void writeNtp(uint8_t *p, int64_t ns) {
    write32(p, uint32_t(ns / 1000000000LL));
    write32(p + 4, uint32_t((uint64_t(ns % 1000000000LL) << 32) / 1000000000ULL));
}
template <size_t N> void text(char (&dst)[N], std::string_view v) {
    std::memset(dst, 0, N);
    for (size_t in = 0, out = 0; in < v.size() && out < N - 1;) {
        const uint8_t b0 = uint8_t(v[in]);
        if (b0 < 0x80) { dst[out++] = b0 < 32 || b0 == 127 ? ' ' : char(b0); ++in; continue; }
        const size_t w = b0 >= 0xc2 && b0 <= 0xdf ? 2 : b0 >= 0xe0 && b0 <= 0xef ? 3 : b0 >= 0xf0 && b0 <= 0xf4 ? 4 : 0;
        bool ok = w && w <= v.size() - in;
        for (size_t k = 1; ok && k < w; ++k) ok = (uint8_t(v[in + k]) & 0xc0) == 0x80;
        if (ok) {
            const uint8_t b1 = uint8_t(v[in + 1]);
            ok = !(b0 == 0xe0 && b1 < 0xa0) && !(b0 == 0xed && b1 >= 0xa0) &&
                 !(b0 == 0xf0 && b1 < 0x90) && !(b0 == 0xf4 && b1 >= 0x90);
        }
        if (!ok) { dst[out++] = '?'; ++in; }
        else { if (w > N - 1 - out) break; std::memcpy(dst + out, v.data() + in, w); out += w; in += w; }
    }
}
std::string_view trimSv(std::string_view v) {
    const auto a = v.find_first_not_of(" \t\r\n");
    return a == std::string_view::npos ? std::string_view{} : v.substr(a, v.find_last_not_of(" \t\r\n") - a + 1);
}
std::string lower(std::string_view v) {
    std::string s(v);
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
    return s;
}
bool integer(std::string_view s, uint32_t &v) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t r = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        r = r * 10 + unsigned(c - '0');
        if (r > UINT32_MAX) return false;
    }
    v = uint32_t(r);
    return true;
}
bool parameter(std::string_view src, std::string_view name, uint32_t &v) {
    for (size_t off = 0; off < src.size();) {
        const auto end = src.find(';', off);
        const auto piece = trimSv(src.substr(off, end == std::string_view::npos ? end : end - off));
        if (const auto eq = piece.find('='); eq != std::string_view::npos && lower(trimSv(piece.substr(0, eq))) == name)
            return integer(trimSv(piece.substr(eq + 1)), v);
        if (end == std::string_view::npos) break;
        off = end + 1;
    }
    return false;
}
void closeFd(int &fd) { if (fd >= 0) ::close(fd); fd = -1; }
bool nonblocking(int fd) { const int f = fcntl(fd, F_GETFL, 0); return f >= 0 && fcntl(fd, F_SETFL, f | O_NONBLOCK) == 0; }
uint32_t platformAddress() {
#ifdef __SWITCH__
    uint32_t addr = 0;
    if (R_FAILED(nifmInitialize(NifmServiceType_User))) return 0;
    const Result rc = nifmGetCurrentIpAddress(&addr);
    nifmExit();
    return R_SUCCEEDED(rc) ? addr : 0;
#else
    ifaddrs *ifs = nullptr; uint32_t addr = 0;
    if (getifaddrs(&ifs) == 0) {
        for (auto *r = ifs; r; r = r->ifa_next)
            if (r->ifa_addr && r->ifa_addr->sa_family == AF_INET && (r->ifa_flags & IFF_UP) && !(r->ifa_flags & IFF_LOOPBACK)) {
                addr = reinterpret_cast<sockaddr_in *>(r->ifa_addr)->sin_addr.s_addr; break;
            }
        freeifaddrs(ifs);
    }
    return addr;
#endif
}
std::string addressText(uint32_t addr) {
    char out[INET_ADDRSTRLEN]{}; in_addr v{addr};
    return inet_ntop(AF_INET, &v, out, sizeof(out)) ? out : "";
}
struct Request {
    std::string method, path, body;
    std::map<std::string, std::string> headers;
    std::string header(const char *k) const { auto i = headers.find(k); return i == headers.end() ? "" : i->second; }
};
int parseHeader(std::string &input, Request &req, size_t &remaining) {
    const auto end = input.find("\r\n\r\n");
    if (end == std::string::npos) return input.size() > MaxHeader ? -413 : 0;
    if (end > MaxHeader || input.find('\0') < end) return -400;
    std::string_view block(input.data(), end);
    const auto firstNl = block.find('\n');
    std::string_view line0 = trimSv(firstNl == std::string_view::npos ? block : block.substr(0, firstNl));
    auto nextTok = [&](std::string_view &sv) -> std::string_view {
        sv = trimSv(sv);
        const auto sp = sv.find_first_of(" \t");
        auto tok = sp == std::string_view::npos ? sv : sv.substr(0, sp);
        sv = sp == std::string_view::npos ? std::string_view{} : trimSv(sv.substr(sp));
        return tok;
    };
    const auto m = nextTok(line0), p = nextTok(line0), ver = nextTok(line0);
    if (m.empty() || p.empty() || ver != "RTSP/1.0" || !line0.empty() || m.size() > 32 || p.size() > 1024)
        return -400;
    req.method.assign(m); req.path.assign(p);
    size_t pos = firstNl == std::string_view::npos ? block.size() : firstNl + 1;
    while (pos < block.size()) {
        const auto nl = block.find('\n', pos);
        std::string_view ln = block.substr(pos, nl == std::string_view::npos ? nl : nl - pos);
        if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
        pos = nl == std::string_view::npos ? block.size() : nl + 1;
        const auto col = ln.find(':');
        if (col == std::string_view::npos || col == 0) return -400;
        const auto name = lower(trimSv(ln.substr(0, col)));
        if (name.empty() || req.headers.size() >= 64 || req.headers.count(name)) return -400;
        req.headers.emplace(name, std::string(trimSv(ln.substr(col + 1))));
    }
    uint32_t seq = 0, len = 0;
    if (!integer(req.header("cseq"), seq)) return -400;
    if ((req.headers.count("content-length") && !integer(req.header("content-length"), len)) || len > MaxBody)
        return -413;
    if (req.headers.count("transfer-encoding")) return -400;
    remaining = len;
    input.erase(0, end + 4);
    return 1;
}
const char *responseReason(unsigned code) {
    switch (code) {
    case 200: return "OK"; case 400: return "Bad Request"; case 413: return "Request Entity Too Large";
    case 451: return "Parameter Not Understood"; case 453: return "Not Enough Bandwidth";
    case 454: return "Session Not Found"; case 455: return "Method Not Valid in This State";
    case 456: return "Header Field Not Valid for Resource"; case 461: return "Unsupported Transport";
    case 501: return "Not Implemented"; default: return "Internal Server Error";
    }
}
} // namespace

struct Receiver::Impl {
    Config config;
    Callbacks callbacks;
    mutable std::mutex mutex;
    std::condition_variable ready;
    NcmAirplayStatus snapshot{};
    std::atomic<bool> running{false}, connected{false};
    std::atomic<uint64_t> disconnectRequest{0}, disconnectAck{0};
    std::thread worker;
    bool initialized = false, initializationSucceeded = false;
    int listener = -1, client = -1, audio = -1, control = -1, timing = -1;
    uint16_t audioPort = 0, controlPort = 0, timingPort = 0;
    uint32_t interfaceAddress = 0, connectionAddress = 0;
    sockaddr_in peer{}, remoteControl{}, remoteTiming{};
    std::string input, output, session, deviceId;
    Request pendingRequest;
    size_t remainingBody = 0, bufferedBytes = 0;
    bool pendingRequestActive = false, discardBody = false, closing = false;
    bool announced = false, setup = false, recording = false, encrypted = false, paused = false, pcm = false;
    bool haveSequence = false, haveFallback = false, haveTiming = false, haveSync = false;
    bool flushBoundary = false, flushSequencePresent = false;
    bool loggedDatagram = false, loggedDecoded = false, loggedOutput = false;
    uint32_t rate = 44100, frameLength = 352, latency = DefaultLatency, minimumLatency = 0, maximumLatency = 0, airplayVersion = 0;
    uint16_t nextSequence = 0, highestSequence = 0, flushSequence = 0;
    uint32_t expectedTimestamp = 0, firstTimestamp = 0, syncTimestamp = 0, flushTimestamp = 0;
    float volumeDb = -18.0f;
    std::array<uint8_t, 16> aesKey{}, aesIv{};
    std::array<uint8_t, 8> timingOrigin{};
    AlacDecoder decoder;
    MdnsAdvertiser mdns;
    std::array<int16_t, 4096 * 2> decoded{};
    std::vector<uint8_t> decrypted, datagram;
    struct Packet { uint16_t sequence = 0; uint32_t timestamp = 0; std::vector<int16_t> samples; };
    struct Gap { uint16_t sequence = 0; int64_t since = 0, requested = 0; };
    std::array<Packet, Slots> packets;
    std::array<Gap, Slots> gaps{};
    int64_t fallbackTime = 0, syncRemoteTime = 0, remoteOffset = 0, lastActivity = 0, lastAudio = 0;
    int64_t partialSince = 0, pendingSince = 0, nextTiming = 0, timingDeparture = 0, bestRoundTrip = INT64_MAX, nextAddressCheck = 0;
    unsigned timingCount = 0, diagnosticEvents = 0, rejectedAudio = 0;

    void trace(const char *ev, uint64_t a = 0, uint64_t b = 0) noexcept {
        if (diagnosticEvents++ < 96) diagnostic(config.diagnostic_path, ev, a, b);
    }
    Impl(Config val, Callbacks cb) : config(std::move(val)), callbacks(std::move(cb)) {
        snapshot.version = NCM_AIRPLAY_VERSION; text(snapshot.name, config.name); snapshot.port = config.port;
        for (uint8_t b : config.device_id) { char pair[3]; std::snprintf(pair, sizeof(pair), "%02X", b); deviceId += pair; }
    }
    void state(NcmAirplayState v, std::string_view msg, uint32_t err = 0) {
        std::lock_guard<std::mutex> l(mutex); snapshot.state = v; snapshot.error_code = err; text(snapshot.message, msg);
    }
    void count(bool lost, uint32_t n = 1) {
        std::lock_guard<std::mutex> l(mutex);
        (lost ? snapshot.lost_packets : snapshot.received_packets) += n;
        snapshot.buffered_frames = bufferedBytes / 4;
    }
    void clearQueue() {
        for (auto &p : packets) std::vector<int16_t>().swap(p.samples);
        bufferedBytes = 0; haveSequence = haveFallback = false; gaps.fill({});
        std::lock_guard<std::mutex> l(mutex); snapshot.buffered_frames = 0;
    }
    void resetStream() {
        if (recording) { recording = false; try { if (callbacks.end) callbacks.end(); } catch (...) {} }
        clearQueue(); decoder.close();
        closeFd(audio); closeFd(control); closeFd(timing);
        std::vector<uint8_t>().swap(datagram);
        announced = setup = encrypted = pcm = paused = haveTiming = haveSync = flushBoundary = flushSequencePresent = false;
        aesKey.fill(0); aesIv.fill(0); decrypted.clear(); session.clear();
        rate = 44100; frameLength = 352; latency = DefaultLatency;
        minimumLatency = maximumLatency = airplayVersion = timingCount = 0;
        nextTiming = timingDeparture = 0; bestRoundTrip = INT64_MAX; volumeDb = -18.0f;
        std::lock_guard<std::mutex> l(mutex); snapshot.title[0] = snapshot.artist[0] = '\0';
    }
    void closeClient() {
        if (client >= 0) trace("session-close", snapshot.received_packets, snapshot.lost_packets);
        resetStream(); closeFd(client); connected = false;
        input.clear(); output.clear(); closing = pendingRequestActive = discardBody = false;
        pendingRequest = {}; remainingBody = 0; partialSince = pendingSince = lastAudio = 0;
        if (running && listener >= 0) state(NcmAirplay_Ready, "Ready for AirPlay");
    }
    bool openListener() {
        if (callbacks.can_start_work && !callbacks.can_start_work()) return false;
        if (config.name.empty() || config.name.size() > 48 || !config.port) return false;
        if (config.address.empty()) interfaceAddress = platformAddress();
        else { in_addr a{}; if (inet_pton(AF_INET, config.address.c_str(), &a) != 1) return false; interfaceAddress = a.s_addr; }
        if (!interfaceAddress) return false;
        listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) return false;
        int reuse = 1; setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(config.port);
        addr.sin_addr.s_addr = config.address.empty() ? htonl(INADDR_ANY) : interfaceAddress;
        if (!nonblocking(listener) || bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(listener, 4) != 0)
            return false;
        if (config.advertise && !mdns.start(config.name, config.port, deviceId, interfaceAddress)) {
            const int err = errno; trace("discovery-open-error", err); errno = err; return false;
        }
        std::lock_guard<std::mutex> l(mutex); text(snapshot.address, addressText(interfaceAddress));
        return true;
    }
    void acceptClient() {
        sockaddr_in addr{}; socklen_t len = sizeof(addr);
        const int inc = accept(listener, reinterpret_cast<sockaddr *>(&addr), &len);
        if (inc < 0) return;
        if (!nonblocking(inc)) { ::close(inc); return; }
        if (client >= 0 && !recording && peer.sin_addr.s_addr == addr.sin_addr.s_addr) {
            trace("idle-session-replaced"); closeClient();
        }
        if (client >= 0) {
            trace("active-session-busy");
            constexpr char busy[] = "RTSP/1.0 453 Not Enough Bandwidth\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            send(inc, busy, sizeof(busy) - 1, SendFlags); ::close(inc); return;
        }
        client = inc; peer = addr; connected = true;
        diagnosticEvents = rejectedAudio = 0; loggedDatagram = loggedDecoded = loggedOutput = false;
        trace("session-accept");
        sockaddr_in local{}; len = sizeof(local);
        connectionAddress = getsockname(client, reinterpret_cast<sockaddr *>(&local), &len) == 0 ? local.sin_addr.s_addr : interfaceAddress;
        lastActivity = nowNs();
        state(NcmAirplay_Connected, "Sender connected");
    }
    void respond(const Request &req, unsigned code, const std::string &hdrs = "", const std::string &body = "") {
        static constexpr const char *kM[] = {"OPTIONS", "ANNOUNCE", "SETUP", "RECORD", "FLUSH",
                                             "PAUSE", "SET_PARAMETER", "GET_PARAMETER", "TEARDOWN"};
        unsigned m = 0;
        for (unsigned i = 0; i < std::size(kM); ++i) if (req.method == kM[i]) m = i + 1;
        trace("rtsp-reply", m, code);
        std::string resp; resp.reserve(hdrs.size() + body.size() + 192);
        resp += "RTSP/1.0 " + std::to_string(code) + " " + responseReason(code) + "\r\n";
        if (auto cseq = req.header("cseq"); !cseq.empty()) resp += "CSeq: " + cseq + "\r\n";
        resp += "Server: AirTunes/105.1\r\n";
        if (auto chal = req.header("apple-challenge"); !chal.empty()) {
            const auto ans = challengeResponse(chal, connectionAddress, config.device_id);
            trace("apple-challenge", !ans.empty());
            if (!ans.empty()) resp += "Apple-Response: " + ans + "\r\n";
        }
        resp += hdrs + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        if (output.empty()) pendingSince = nowNs();
        output += resp;
        if (output.size() > 64 * 1024) closing = true;
    }
    bool announce(const Request &req) {
        if (recording) return false;
        resetStream();
        std::array<uint32_t, 12> fmt{{96, 352, 0, 16, 40, 10, 14, 2, 255, 0, 0, 44100}};
        bool haveFmt = false, havePcm = false;
        std::string encKey, encIv;
        std::string_view sdp(req.body);
        for (size_t pos = 0; pos < sdp.size();) {
            const auto nl = sdp.find('\n', pos);
            auto ln = trimSv(sdp.substr(pos, nl == std::string_view::npos ? nl : nl - pos));
            pos = nl == std::string_view::npos ? sdp.size() : nl + 1;
            if (ln == "a=rtpmap:96 L16/44100/2") havePcm = true;
            else if (ln.rfind("a=fmtp:", 0) == 0) {
                auto vals = trimSv(ln.substr(7));
                for (auto &f : fmt) {
                    const auto sp = vals.find_first_of(" \t");
                    auto tok = sp == std::string_view::npos ? vals : vals.substr(0, sp);
                    vals = sp == std::string_view::npos ? std::string_view{} : trimSv(vals.substr(sp));
                    if (tok.empty() || !integer(tok, f)) return false;
                }
                if (!vals.empty()) return false;
                haveFmt = true;
            } else if (ln.rfind("a=rsaaeskey:", 0) == 0) encKey.assign(ln.substr(12));
            else if (ln.rfind("a=aesiv:", 0) == 0) encIv.assign(ln.substr(8));
            else if (ln.rfind("a=min-latency:", 0) == 0 && !integer(ln.substr(14), minimumLatency)) return false;
            else if (ln.rfind("a=max-latency:", 0) == 0 && !integer(ln.substr(14), maximumLatency)) return false;
        }
        if (minimumLatency > 192000 || maximumLatency > 192000 || (maximumLatency && minimumLatency > maximumLatency)) return false;
        if (encKey.empty() != encIv.empty()) return false;
        if (!encKey.empty()) {
            std::vector<uint8_t> iv;
            if (!decodeBase64(encIv, iv) || iv.size() != 16 || !unwrapSessionKey(encKey, aesKey)) return false;
            std::copy(iv.begin(), iv.end(), aesIv.begin()); encrypted = true;
        }
        if (havePcm) { pcm = true; rate = 44100; frameLength = 352; }
        else if (haveFmt && fmt[0] == 96 && fmt[1] > 0 && fmt[1] <= 4096 && fmt[3] == 16 && fmt[7] == 2 &&
                 (fmt[11] == 44100 || fmt[11] == 48000) && decoder.configure(fmt)) {
            rate = fmt[11]; frameLength = fmt[1];
        } else return false;
        if (minimumLatency > rate * 4 || maximumLatency > rate * 4) return false;
        latency = rate * 2;
        const auto ua = req.header("user-agent");
        if (const auto ap = ua.find("AirPlay/"); ap != std::string::npos) {
            const auto e = ua.find_first_not_of("0123456789", ap + 8);
            integer(std::string_view(ua).substr(ap + 8, e == std::string::npos ? e : e - ap - 8), airplayVersion);
        }
        announced = true;
        trace("format", rate, frameLength); trace("encoding", pcm, encrypted);
        state(NcmAirplay_Connected, "Audio session announced");
        return true;
    }
    int udpSocket(uint16_t &port, unsigned role, int rx, int minRx) {
        port = 0;
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        auto fail = [&](const char *op) { const int e = errno; trace(op, role, e); closeFd(fd); errno = e; return -1; };
        if (fd < 0) return fail("udp-socket-error");
        if (const char *err = configureUdpBuffers(fd, rx, minRx)) return fail(err);
        if (!nonblocking(fd)) return fail("udp-nonblocking-error");
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) return fail("udp-bind-error");
        socklen_t len = sizeof(a);
        if (getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len) != 0) return fail("udp-name-error");
        port = ntohs(a.sin_port);
        trace("udp-receive-buffer", role, rx);
        return fd;
    }
    unsigned setupTransport(const Request &req) {
        if (!announced || recording) return 455;
        const auto tr = req.header("transport");
        uint32_t rCtrl = 0, rTime = 0;
        if (tr.find("RTP/AVP/UDP") == std::string::npos || !parameter(tr, "control_port", rCtrl) ||
            !parameter(tr, "timing_port", rTime) || !rCtrl || rCtrl > 65535 || !rTime || rTime > 65535)
            return 461;
        setup = false; session.clear(); closeFd(audio); closeFd(control); closeFd(timing);
        for (int ab = UdpAudioBytes;; ab /= 2) {
            audio = udpSocket(audioPort, 1, ab, 16 * 1024);
            if (audio >= 0) control = udpSocket(controlPort, 2, UdpControlBytes, 8 * 1024);
            if (control >= 0) timing = udpSocket(timingPort, 3, UdpTimingBytes, UdpTimingBytes);
            if (audio >= 0 && control >= 0 && timing >= 0) break;
            const int err = errno;
            closeFd(audio); closeFd(control); closeFd(timing); audioPort = controlPort = timingPort = 0;
            if ((err == ENOBUFS || err == ENOMEM) && ab > 16 * 1024) { trace("udp-budget-retry", ab / 2, err); continue; }
            state(NcmAirplay_Connected, "UDP buffers unavailable; retry", err);
            return 453;
        }
        datagram.resize(MaxPacket);
        remoteControl = peer; remoteControl.sin_port = htons(uint16_t(rCtrl));
        remoteTiming = peer; remoteTiming.sin_port = htons(uint16_t(rTime));
        session = "1"; setup = true; nextTiming = nowNs(); timingCount = 0;
        trace("udp-ports", audioPort, controlPort); trace("timing-port", timingPort);
        return 200;
    }
    void flush(const Request &req) {
        clearQueue(); decoder.reset();
        const auto info = req.header("rtp-info");
        flushBoundary = parameter(info, "rtptime", flushTimestamp);
        uint32_t seq = 0;
        flushSequencePresent = parameter(info, "seq", seq) && seq <= 65535;
        flushSequence = uint16_t(seq);
        if (recording && callbacks.flush) callbacks.flush();
        state(NcmAirplay_Connected, "Stream flushed");
    }
    void metadata(const uint8_t *data, size_t len, unsigned depth = 0) {
        if (depth > 6) return;
        for (size_t off = 0; len - off >= 8;) {
            const auto *rec = data + off;
            const uint32_t sz = read32(rec + 4);
            if (sz > len - off - 8) return;
            const std::string_view tag(reinterpret_cast<const char *>(rec), 4);
            if (tag == "mlit" || tag == "mdcl") metadata(rec + 8, sz, depth + 1);
            else if (tag == "minm" || tag == "asar") {
                std::lock_guard<std::mutex> l(mutex);
                const std::string_view val(reinterpret_cast<const char *>(rec + 8), std::min<size_t>(sz, 4096));
                if (tag == "minm") text(snapshot.title, val); else text(snapshot.artist, val);
            }
            off += 8 + sz;
        }
    }
    unsigned setParameter(const Request &req) {
        const auto type = lower(req.header("content-type"));
        if (type.rfind("text/parameters", 0) == 0) {
            std::string_view body(req.body);
            for (size_t pos = 0; pos < body.size();) {
                const auto nl = body.find('\n', pos);
                auto ln = body.substr(pos, nl == std::string_view::npos ? nl : nl - pos);
                pos = nl == std::string_view::npos ? body.size() : nl + 1;
                if (ln.rfind("volume:", 0) != 0) continue;
                const std::string raw(trimSv(ln.substr(7)));
                if (raw.size() > 32) return 451;
                char *end = nullptr;
                const float v = std::strtof(raw.c_str(), &end);
                if (end == raw.c_str() || *end || !std::isfinite(v) || v < -144 || v > 0) return 451;
                volumeDb = v == -144 ? v : std::max(-30.0f, v);
                if (recording && callbacks.volume) callbacks.volume(volumeDb);
            }
        } else if (type.rfind("application/x-dmap-tagged", 0) == 0)
            metadata(reinterpret_cast<const uint8_t *>(req.body.data()), req.body.size());
        return 200;
    }
    void handle(const Request &req) {
        lastActivity = nowNs();
        if (auto s = req.header("session"); !s.empty() && setup && s != session) { respond(req, 454); return; }
        if (req.method == "OPTIONS")
            respond(req, 200, "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER\r\n");
        else if (req.method == "ANNOUNCE") respond(req, announce(req) ? 200 : 456);
        else if (req.method == "SETUP") {
            if (!announced) { respond(req, 455); return; }
            if (const unsigned rc = setupTransport(req); rc != 200) { respond(req, rc); return; }
            respond(req, 200, "Transport: RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;control_port=" +
                    std::to_string(controlPort) + ";timing_port=" + std::to_string(timingPort) +
                    ";server_port=" + std::to_string(audioPort) + "\r\nSession: " + session + "\r\n");
        } else if (req.method == "RECORD") {
            if (!setup) { respond(req, 455); return; }
            if (!recording) {
                if (!callbacks.begin || !callbacks.audio || !callbacks.begin(rate)) {
                    trace("record-rejected"); respond(req, 453); return;
                }
                recording = true; trace("record-accepted");
                if (callbacks.volume) callbacks.volume(volumeDb);
            }
            paused = false;
            if (!req.header("rtp-info").empty()) flush(req);
            respond(req, 200, "Audio-Latency: 11025\r\nSession: " + session + "\r\n");
        } else if (req.method == "FLUSH" || req.method == "PAUSE") {
            if (!setup) { respond(req, 455); return; }
            flush(req); paused = req.method == "PAUSE"; respond(req, 200);
        } else if (req.method == "SET_PARAMETER") respond(req, setParameter(req));
        else if (req.method == "GET_PARAMETER") {
            if (req.body.find("volume") != std::string::npos) {
                char b[64]; std::snprintf(b, sizeof(b), "volume: %.6f\r\n", double(volumeDb));
                respond(req, 200, "Content-Type: text/parameters\r\n", b);
            } else respond(req, 200);
        } else if (req.method == "TEARDOWN") { resetStream(); respond(req, 200, "Connection: close\r\n"); closing = true; }
        else respond(req, 501);
    }
    void consumeInput(unsigned &budget) {
        while (client >= 0 && !closing && budget) {
            if (!pendingRequestActive) {
                Request req;
                const int parsed = parseHeader(input, req, remainingBody);
                if (!parsed) return;
                if (parsed < 0) {
                    trace("rtsp-parse-error", unsigned(-parsed), input.find(" HTTP/1.1\r\n") != std::string::npos);
                    respond(req, unsigned(-parsed)); closing = true; return;
                }
                const auto type = lower(req.header("content-type"));
                discardBody = req.method != "ANNOUNCE" && req.method != "GET_PARAMETER" &&
                              !(req.method == "SET_PARAMETER" &&
                                (type.rfind("text/parameters", 0) == 0 || type.rfind("application/x-dmap-tagged", 0) == 0));
                if (!discardBody && remainingBody > MaxMetadata) { respond(req, 413); closing = true; return; }
                pendingRequest = std::move(req); pendingRequestActive = true;
            }
            const size_t n = std::min(remainingBody, input.size());
            if (!discardBody) pendingRequest.body.append(input.data(), n);
            input.erase(0, n); remainingBody -= n;
            if (remainingBody) return;
            handle(pendingRequest);
            pendingRequest = {}; pendingRequestActive = false; --budget;
            partialSince = input.empty() ? 0 : nowNs();
            if (disconnectRequest.load() != disconnectAck.load()) return;
        }
    }
    void readClient() {
        std::array<char, 4096> buf{}; unsigned budget = 8;
        consumeInput(budget);
        for (unsigned i = 0; client >= 0 && !closing && budget && i < 8; ++i) {
            const ssize_t sz = recv(client, buf.data(), buf.size(), 0);
            if (sz == 0) { trace("tcp-eof"); closeClient(); return; }
            if (sz < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) { trace("tcp-read-error", errno); closeClient(); }
                break;
            }
            if (!partialSince) partialSince = nowNs();
            input.append(buf.data(), sz);
            if (input.size() > MaxHeader + buf.size()) { respond(Request{}, 413); closing = true; return; }
            consumeInput(budget);
            if (disconnectRequest.load() != disconnectAck.load()) break;
        }
    }
    void writeClient() {
        if (output.empty()) { if (closing) closeClient(); return; }
        const auto sent = send(client, output.data(), output.size(), SendFlags);
        if (sent > 0) output.erase(0, size_t(sent));
        else if (sent == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            trace("tcp-write-error", errno); closeClient(); return;
        }
        if (output.empty()) { pendingSince = 0; if (closing) closeClient(); }
    }
    void receiveAudio(const uint8_t *pkt, size_t len) {
        if (!loggedDatagram) { loggedDatagram = true; trace("first-udp-audio", len, len > 1 ? pkt[1] : 0); }
        if (!setup || paused || len < 12) return;
        const uint8_t type = pkt[1] & 0x7f;
        if (type == 0x56) { if (len < 16) return; pkt += 4; len -= 4; }
        else if (type != 0x60) return;
        if ((pkt[0] >> 6) != 2 || (pkt[1] & 0x7f) != 0x60) return;
        size_t hdr = 12 + size_t(pkt[0] & 15) * 4;
        if (hdr > len) return;
        if (pkt[0] & 0x10) {
            if (len - hdr < 4) return;
            const size_t ext = 4 + size_t(read16(pkt + hdr + 2)) * 4;
            if (ext > len - hdr) return;
            hdr += ext;
        }
        if (pkt[0] & 0x20) {
            const size_t pad = pkt[len - 1];
            if (!pad || pad > len - hdr) return;
            len -= pad;
        }
        if (hdr >= len) return;
        const uint16_t seq = read16(pkt + 2);
        const uint32_t ts = read32(pkt + 4);
        if ((flushBoundary && int32_t(ts - flushTimestamp) < 0) ||
            (flushSequencePresent && int16_t(seq - flushSequence) < 0))
            return;
        if (haveSequence) {
            const int16_t dist = int16_t(seq - nextSequence);
            if (dist < 0) return;
            if (dist >= int(Slots)) {
                if (lastAudio && nowNs() - lastAudio > 500000000) {
                    clearQueue(); if (recording && callbacks.flush) callbacks.flush();
                } else { count(true); return; }
            }
        }
        const uint8_t *payload = pkt + hdr;
        const size_t plen = len - hdr;
        if (encrypted) {
            if (!decryptAudio(payload, plen, aesKey, aesIv, decrypted)) { count(true); return; }
            payload = decrypted.data();
        }
        size_t frames = 0;
        if (pcm) {
            if (plen % 4 || plen > decoded.size() * sizeof(int16_t)) { count(true); return; }
            frames = plen / 4;
            for (size_t i = 0; i < frames * 2; ++i) decoded[i] = int16_t(read16(payload + i * 2));
        } else frames = decoder.decode(payload, plen, decoded.data(), decoded.size() / 2);
        if (!frames || frames > 4096) {
            if (rejectedAudio++ < 4) trace("decode-rejected", plen, frames);
            count(true); return;
        }
        if (!loggedDecoded) { loggedDecoded = true; trace("first-decoded", frames, plen); }
        auto &slot = packets[seq % Slots];
        if (!slot.samples.empty() && slot.sequence == seq) return;
        const size_t bytes = frames * 4;
        if (bufferedBytes - slot.samples.size() * 2 + bytes > MaxPcmBytes) { count(true); return; }
        bufferedBytes -= slot.samples.size() * 2;
        slot.samples.assign(decoded.begin(), decoded.begin() + frames * 2);
        slot.sequence = seq; slot.timestamp = ts; bufferedBytes += bytes;
        if (!haveSequence) {
            nextSequence = highestSequence = seq; expectedTimestamp = ts;
            if (flushSequencePresent && flushBoundary && int16_t(seq - flushSequence) >= 0 && int16_t(seq - flushSequence) < int(Slots)) {
                nextSequence = flushSequence; expectedTimestamp = flushTimestamp;
            }
            haveSequence = true;
        }
        if (int16_t(seq - highestSequence) > 0) highestSequence = seq;
        gaps[seq % Slots] = {};
        if (!haveFallback) { firstTimestamp = ts; fallbackTime = nowNs() + int64_t(latency) * 1000000000LL / rate; haveFallback = true; }
        lastActivity = lastAudio = nowNs(); count(false);
    }
    void receiveControl(const uint8_t *pkt, size_t len) {
        if (len < 2 || !setup) return;
        if (pkt[1] == 0xd6) { receiveAudio(pkt, len); return; }
        if (pkt[1] != 0xd4 || len < 20) return;
        const uint32_t ts = read32(pkt + 16);
        uint32_t req = ts - read32(pkt + 4);
        const uint16_t flags = read16(pkt + 2);
        if (flags == 7 || (airplayVersion && (airplayVersion <= 353 || airplayVersion >= 371))) {
            if (req > UINT32_MAX - 11025) return;
            req += 11025;
        }
        if (minimumLatency) req = std::max(req, minimumLatency);
        if (maximumLatency) req = std::min(req, maximumLatency);
        if (req > rate * 4 || req < frameLength) return;
        if (!haveSync) trace("first-sync", req, flags);
        latency = req; syncTimestamp = ts; syncRemoteTime = ntpNs(pkt + 8); haveSync = true;
        lastActivity = nowNs();
    }
    void sendTiming(int64_t now) {
        if (!setup || now < nextTiming) return;
        std::array<uint8_t, 32> pkt{}; pkt[0] = 0x80; pkt[1] = 0xd2; write16(pkt.data() + 2, 7); writeNtp(pkt.data() + 24, now);
        if (sendto(timing, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&remoteTiming), sizeof(remoteTiming)) >= 0) {
            timingDeparture = now; std::copy_n(pkt.data() + 24, timingOrigin.size(), timingOrigin.begin());
        }
        nextTiming = now + (++timingCount <= 3 ? 300000000LL : 3000000000LL);
    }
    void receiveTiming(const uint8_t *pkt, size_t len) {
        if (len < 32 || pkt[1] != 0xd3 || !timingDeparture || std::memcmp(pkt + 8, timingOrigin.data(), 8) != 0) return;
        const int64_t now = nowNs(), rx = ntpNs(pkt + 16), tx = ntpNs(pkt + 24);
        const int64_t el = now - timingDeparture, rem = tx - rx, rtt = el - rem;
        if (el <= 0 || el > 200000000 || rem < 0 || rtt < 0) return;
        const int64_t off = (rx - timingDeparture) / 2 + (tx - now) / 2;
        if (!haveTiming || rtt <= bestRoundTrip + 2000000) {
            if (!haveTiming) trace("first-timing", rtt / 1000);
            remoteOffset = haveTiming && std::llabs(off - remoteOffset) < 100000000 ? remoteOffset + (off - remoteOffset) / 8 : off;
            bestRoundTrip = rtt; haveTiming = true;
        } else bestRoundTrip = std::min<int64_t>(200000000, bestRoundTrip + 1000000);
        timingDeparture = 0; lastActivity = now;
    }
    void readDatagrams(int fd, unsigned type) {
        for (unsigned i = 0; i < 32; ++i) {
            sockaddr_in sender{}; socklen_t al = sizeof(sender);
            const auto len = recvfrom(fd, datagram.data(), datagram.size(), 0, reinterpret_cast<sockaddr *>(&sender), &al);
            if (len < 0) { if (errno == EINTR) continue; break; }
            if (sender.sin_family != AF_INET || sender.sin_addr.s_addr != peer.sin_addr.s_addr) continue;
            if (type == 0) receiveAudio(datagram.data(), size_t(len));
            else if (type == 1) receiveControl(datagram.data(), size_t(len));
            else receiveTiming(datagram.data(), size_t(len));
        }
    }
    int64_t presentationTime(uint32_t ts) const {
        if (haveTiming && haveSync)
            return syncRemoteTime - remoteOffset + int64_t(int32_t(ts - syncTimestamp)) * 1000000000LL / rate +
                   int64_t(latency) * 1000000000LL / rate;
        return fallbackTime + int64_t(int32_t(ts - firstTimestamp)) * 1000000000LL / rate;
    }
    void requestResends(int64_t now) {
        if (!haveSequence || !bufferedBytes) return;
        const int span = int16_t(highestSequence - nextSequence);
        if (span < 0 || span >= int(Slots)) return;
        auto dueGap = [&](uint16_t seq) {
            const auto &p = packets[seq % Slots];
            if (!p.samples.empty() && p.sequence == seq) return false;
            auto &g = gaps[seq % Slots];
            if (!g.since || g.sequence != seq) g = Gap{seq, now, 0};
            return now - g.since >= 100000000 && (!g.requested || now - g.requested >= 150000000);
        };
        for (int off = 0, reqs = 0; off <= span && reqs < 2; ++off) {
            const uint16_t seq = uint16_t(nextSequence + off);
            if (!dueGap(seq)) continue;
            gaps[seq % Slots].requested = now;
            uint16_t cnt = 1;
            for (; cnt < 128 && off + cnt <= span && dueGap(uint16_t(seq + cnt)); ++cnt)
                gaps[uint16_t(seq + cnt) % Slots].requested = now;
            std::array<uint8_t, 8> req{{0x80, 0xd5, 0, 1, 0, 0, 0, 0}};
            write16(req.data() + 4, seq); write16(req.data() + 6, cnt);
            sendto(control, req.data(), req.size(), 0, reinterpret_cast<sockaddr *>(&remoteControl), sizeof(remoteControl));
            off += cnt - 1; ++reqs;
        }
    }
    void pumpAudio(int64_t now) {
        if (!recording || paused || !haveSequence || !haveFallback) return;
        for (unsigned i = 0; i < 8; ++i) {
            auto &pkt = packets[nextSequence % Slots];
            const bool present = !pkt.samples.empty() && pkt.sequence == nextSequence;
            const uint32_t ts = present ? pkt.timestamp : expectedTimestamp;
            const int64_t due = presentationTime(ts);
            if (now + 15000000 < due || (!present && !bufferedBytes) || due > now + 5000000000LL) break;
            if (present) {
                const size_t frames = pkt.samples.size() / 2;
                if (now - due > 500000000 || !callbacks.audio(pkt.samples.data(), frames)) count(true);
                else {
                    if (!loggedOutput) { loggedOutput = true; trace("first-pcm-handoff", frames, latency); }
                    state(NcmAirplay_Playing, "AirPlay audio");
                }
                expectedTimestamp = ts + uint32_t(frames);
                bufferedBytes -= pkt.samples.size() * 2;
                std::vector<int16_t>().swap(pkt.samples);
            } else {
                std::fill(decoded.begin(), decoded.begin() + frameLength * 2, 0);
                if (now - due <= 500000000) callbacks.audio(decoded.data(), frameLength);
                expectedTimestamp += frameLength; count(true);
            }
            gaps[nextSequence % Slots] = {};
            ++nextSequence;
            std::lock_guard<std::mutex> l(mutex); snapshot.buffered_frames = bufferedBytes / 4;
        }
    }
    void run() {
        diagnosticEvents = 0; trace("receiver-start");
#ifdef __SWITCH__
        svcSetThreadPriority(CUR_THREAD_HANDLE, 52);
#endif
        try {
            int64_t retryAt = 0;
            while (running) {
                if (const uint64_t req = disconnectRequest.load(); req != disconnectAck.load()) {
                    closeClient(); disconnectAck = req; ready.notify_all();
                }
                if (listener < 0) {
                    if (nowNs() < retryAt) { std::this_thread::sleep_for(20ms); continue; }
                    const bool opened = openListener();
                    if (opened) state(NcmAirplay_Ready, "Ready for AirPlay");
                    else { mdns.stop(); closeFd(listener); state(NcmAirplay_Error, "Waiting for network / port", 1); retryAt = nowNs() + 2000000000LL; }
                    { std::lock_guard<std::mutex> l(mutex); initialized = true; initializationSucceeded = opened; }
                    ready.notify_all();
                    if (!opened) continue;
                }
                std::array<pollfd, 6> fds{{{listener, POLLIN, 0}, {client, short(POLLIN | (output.empty() ? 0 : POLLOUT)), 0},
                                           {audio, POLLIN, 0}, {control, POLLIN, 0}, {timing, POLLIN, 0}, {mdns.fd(), POLLIN, 0}}};
                std::array<pollfd, 6> active{}; std::array<size_t, 6> slots{}; nfds_t cnt = 0;
                for (size_t s = 0; s < fds.size(); ++s) if (fds[s].fd >= 0) { slots[cnt] = s; active[cnt++] = fds[s]; }
                if (poll(active.data(), cnt, recording ? 5 : 50) < 0 && errno != EINTR)
                    throw std::runtime_error("AirPlay poll failed");
                for (nfds_t i = 0; i < cnt; ++i) fds[slots[i]].revents = active[i].revents;
                try {
                    if (fds[0].revents & POLLIN) acceptClient();
                    if (client >= 0 && fds[1].fd == client) {
                        if ((fds[1].revents & POLLIN) || (!input.empty() && input.find("\r\n\r\n") != std::string::npos)) readClient();
                        if (client >= 0 && (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) closeClient();
                        if (client >= 0 && !output.empty()) writeClient();
                    }
                    if (disconnectRequest.load() != disconnectAck.load()) continue;
                    if (audio >= 0 && fds[2].fd == audio && (fds[2].revents & POLLIN)) readDatagrams(audio, 0);
                    if (control >= 0 && fds[3].fd == control && (fds[3].revents & POLLIN)) readDatagrams(control, 1);
                    if (timing >= 0 && fds[4].fd == timing && (fds[4].revents & POLLIN)) readDatagrams(timing, 2);
                    if (config.advertise) mdns.tick();
                    const auto now = nowNs();
                    sendTiming(now); requestResends(now); pumpAudio(now);
                    if (client >= 0 && ((lastActivity && now - lastActivity > 60000000000LL) ||
                                        (partialSince && now - partialSince > 5000000000LL) ||
                                        (pendingSince && now - pendingSince > 5000000000LL))) {
                        trace("session-timeout", partialSince != 0, pendingSince != 0); closeClient();
                    }
                    if (recording && lastAudio && now - lastAudio > 2000000000LL && !bufferedBytes)
                        state(NcmAirplay_Connected, "Waiting for sender audio");
                    if (config.address.empty() && now > nextAddressCheck) {
                        nextAddressCheck = now + 3000000000LL;
                        if (const auto addr = platformAddress(); addr != interfaceAddress) {
                            trace("network-address-changed", addr != 0);
                            closeClient(); mdns.stop(); closeFd(listener);
                            state(NcmAirplay_Starting, "Network changed; reconnecting"); retryAt = now;
                            std::lock_guard<std::mutex> l(mutex); snapshot.address[0] = '\0';
                        }
                    }
                } catch (const std::bad_alloc &) {
                    trace("session-memory-limit"); closeClient();
                    state(NcmAirplay_Ready, "Session memory limit; retry", 12);
                    std::this_thread::sleep_for(20ms);
                }
            }
        } catch (const std::exception &e) { trace("receiver-exception"); state(NcmAirplay_Error, e.what(), 1); }
        catch (...) { state(NcmAirplay_Error, "AirPlay receiver failed", 1); }
        running = false;
        try { closeClient(); } catch (...) {}
        mdns.stop(); closeFd(listener);
        { std::lock_guard<std::mutex> l(mutex); initialized = true; }
        disconnectAck = disconnectRequest.load(); ready.notify_all();
    }
};

Receiver::Receiver(Config cfg, Callbacks cb) : impl_(std::make_unique<Impl>(std::move(cfg), std::move(cb))) {}
Receiver::~Receiver() { stop(); }
bool Receiver::start() {
    if (impl_->running.exchange(true)) {
        const auto st = status().state;
        return st == NcmAirplay_Ready || st == NcmAirplay_Connected || st == NcmAirplay_Playing;
    }
    if (impl_->worker.joinable()) impl_->worker.join();
    {
        std::lock_guard<std::mutex> l(impl_->mutex);
        impl_->initialized = impl_->initializationSucceeded = false;
        impl_->snapshot.enabled = 1; impl_->snapshot.state = NcmAirplay_Starting; impl_->snapshot.error_code = 0;
    }
    try { impl_->worker = std::thread([this] { impl_->run(); }); }
    catch (...) { impl_->running = false; impl_->state(NcmAirplay_Error, "Cannot start AirPlay thread", 1); return false; }
    std::unique_lock<std::mutex> l(impl_->mutex);
    impl_->ready.wait_for(l, 1s, [this] { return impl_->initialized; });
    return impl_->initialized && impl_->initializationSucceeded;
}
void Receiver::stop() {
    impl_->running = false;
    if (impl_->worker.joinable() && impl_->worker.get_id() != std::this_thread::get_id()) impl_->worker.join();
    std::lock_guard<std::mutex> l(impl_->mutex);
    impl_->snapshot.enabled = 0; impl_->snapshot.state = NcmAirplay_Disabled; impl_->snapshot.error_code = 0;
    text(impl_->snapshot.message, "AirPlay disabled");
}
bool Receiver::disconnect(uint32_t timeout) {
    const uint64_t req = impl_->disconnectRequest.fetch_add(1) + 1;
    if (!impl_->running || !impl_->connected) return true;
    if (impl_->worker.get_id() == std::this_thread::get_id()) return false;
    std::unique_lock<std::mutex> l(impl_->mutex);
    return impl_->ready.wait_for(l, std::chrono::milliseconds(std::min<uint32_t>(timeout, 5000)),
                                 [this, req] { return !impl_->running || impl_->disconnectAck.load() >= req; });
}
NcmAirplayStatus Receiver::status() const { std::lock_guard<std::mutex> l(impl_->mutex); return impl_->snapshot; }
} // namespace cloudtune::airplay
