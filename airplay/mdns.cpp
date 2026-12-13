/* SPDX-License-Identifier: GPL-3.0-or-later */
#if defined(__SWITCH__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif
#include "mdns.hpp"
#include "udp.hpp"
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace cloudtune::airplay {
namespace {
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr size_t kPacketLimit = 1500, kQuestionLimit = 16;
constexpr const char *kService = "_raop._tcp.local", *kEnumeration = "_services._dns-sd._udp.local";
uint16_t read16(const uint8_t *b) { return uint16_t((b[0] << 8) | b[1]); }
void write16(Bytes &o, uint16_t v) { o.push_back(uint8_t(v >> 8)); o.push_back(uint8_t(v)); }
void write32(Bytes &o, uint32_t v) { write16(o, uint16_t(v >> 16)); write16(o, uint16_t(v)); }
std::string lower(std::string s) {
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
bool encodeName(Bytes &out, const std::string &v) {
    if (v.empty() || v.size() > 253) return false;
    for (size_t pos = 0; pos < v.size();) {
        size_t end = v.find('.', pos);
        if (end == std::string::npos) end = v.size();
        const size_t len = end - pos;
        if (!len || len > 63) return false;
        out.push_back(uint8_t(len));
        out.insert(out.end(), v.begin() + pos, v.begin() + end);
        pos = end + 1;
    }
    out.push_back(0);
    return true;
}
bool readName(const uint8_t *pkt, size_t len, size_t &pos, std::string &out) {
    out.clear();
    size_t cur = pos, cont = 0;
    unsigned jumps = 0, labels = 0;
    while (cur < len) {
        const uint8_t sz = pkt[cur++];
        if (!sz) { pos = cont ? cont : cur; return true; }
        if ((sz & 0xC0) == 0xC0) {
            if (cur >= len || ++jumps > 16) return false;
            const size_t target = (size_t(sz & 63) << 8) | pkt[cur++];
            if (target >= len) return false;
            if (!cont) cont = cur;
            cur = target;
            continue;
        }
        if ((sz & 0xC0) || sz > 63 || cur + sz > len || ++labels > 127) return false;
        if (!out.empty()) out.push_back('.');
        if (out.size() + sz > 253) return false;
        for (size_t i = 0; i < sz; ++i) {
            const char c = char(pkt[cur++]);
            if (!c || c == '.') return false;
            out.push_back(c);
        }
    }
    return false;
}
void addRecord(Bytes &out, const std::string &owner, uint16_t type, bool unique, uint32_t ttl,
               const Bytes &data) {
    encodeName(out, owner);
    write16(out, type); write16(out, unique ? 0x8001 : 1);
    write32(out, ttl); write16(out, uint16_t(data.size()));
    out.insert(out.end(), data.begin(), data.end());
}
} // namespace

struct MdnsAdvertiser::Impl {
    int socket = -1;
    uint16_t port = 0;
    uint32_t address = 0;
    std::string instance, instanceLower, host;
    Clock::time_point nextAnnouncement{}, lastReply{};
    unsigned announcements = 0;

    Bytes response(uint32_t ttl, uint16_t id, bool enumerate, const Bytes &questions,
                   uint16_t qcount, bool legacy) const {
        Bytes pkt; pkt.reserve(1200);
        write16(pkt, id); write16(pkt, 0x8400); write16(pkt, qcount);
        write16(pkt, enumerate ? 5 : 4); write16(pkt, 0); write16(pkt, 0);
        pkt.insert(pkt.end(), questions.begin(), questions.end());
        Bytes data;
        encodeName(data, instance);
        addRecord(pkt, kService, 12, false, ttl, data);
        data.clear(); write16(data, 0); write16(data, 0); write16(data, port);
        encodeName(data, host);
        addRecord(pkt, instance, 33, !legacy, ttl, data);
        data.clear();
        for (const char *e : {"txtvers=1", "ch=2", "cn=0,1", "et=0,1", "ek=1", "sr=44100",
                              "ss=16", "tp=UDP", "vn=65537", "vs=105.1", "md=0,2", "da=true",
                              "sv=false", "sf=0x4", "pw=false", "am=CloudTuneNX"}) {
            const size_t n = std::strlen(e);
            data.push_back(uint8_t(n));
            data.insert(data.end(), e, e + n);
        }
        addRecord(pkt, instance, 16, !legacy, ttl, data);
        const auto *ab = reinterpret_cast<const uint8_t *>(&address);
        data.assign(ab, ab + sizeof(address));
        addRecord(pkt, host, 1, !legacy, ttl, data);
        if (enumerate) {
            data.clear(); encodeName(data, kService);
            addRecord(pkt, kEnumeration, 12, false, ttl, data);
        }
        return pkt;
    }
    void send(uint32_t ttl, const sockaddr_in *dst = nullptr, uint16_t id = 0, bool enumerate = false,
              const Bytes &questions = {}, uint16_t qcount = 0, bool legacy = false) {
        sockaddr_in mc{}; mc.sin_family = AF_INET; mc.sin_port = htons(5353);
        inet_pton(AF_INET, "224.0.0.251", &mc.sin_addr);
        const Bytes pkt = response(ttl, id, enumerate, questions, qcount, legacy);
        if (pkt.size() <= kPacketLimit)
            ::sendto(socket, pkt.data(), pkt.size(), 0,
                     reinterpret_cast<const sockaddr *>(dst ? dst : &mc), sizeof(mc));
    }
};

MdnsAdvertiser::MdnsAdvertiser() : impl(std::make_unique<Impl>()) {}
MdnsAdvertiser::~MdnsAdvertiser() { stop(); }
bool MdnsAdvertiser::start(const std::string &friendly, uint16_t port,
                           const std::string &deviceId, uint32_t address) {
    stop();
    std::string id;
    for (char c : deviceId) {
        if (c == ':' || c == '-') continue;
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        id.push_back(char(std::toupper(static_cast<unsigned char>(c))));
    }
    if (id.size() != 12 || !port || !address || address == INADDR_NONE) return false;
    std::string label = friendly.empty() ? "CloudTune NX" : friendly;
    for (char &c : label) if (c == '.' || static_cast<unsigned char>(c) < 32 || c == 127) c = '-';
    if (label.size() > 50) {
        size_t end = 50;
        while (end && (static_cast<unsigned char>(label[end]) & 0xC0) == 0x80) --end;
        label.resize(end);
    }
    impl->instance = id + "@" + label + "." + kService;
    impl->instanceLower = lower(impl->instance);
    impl->host = "cloudtune-" + lower(id) + ".local";
    impl->address = address; impl->port = port;
    impl->socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl->socket < 0) return false;
    int rx = UdpDiscoveryBytes;
    const int yes = 1, uttl = 255;
    const unsigned char mttl = 255;
    sockaddr_in local{}; local.sin_family = AF_INET; local.sin_port = htons(5353); local.sin_addr.s_addr = htonl(INADDR_ANY);
    ip_mreq mem{}; inet_pton(AF_INET, "224.0.0.251", &mem.imr_multiaddr); mem.imr_interface.s_addr = address;
    if (configureUdpBuffers(impl->socket, rx, UdpDiscoveryBytes) ||
        ::setsockopt(impl->socket, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0 ||
        ::bind(impl->socket, reinterpret_cast<sockaddr *>(&local), sizeof(local)) < 0 ||
        ::setsockopt(impl->socket, IPPROTO_IP, IP_TTL, &uttl, sizeof(uttl)) < 0 ||
        ::setsockopt(impl->socket, IPPROTO_IP, IP_MULTICAST_TTL, &mttl, sizeof(mttl)) < 0 ||
        ::setsockopt(impl->socket, IPPROTO_IP, IP_MULTICAST_IF, &mem.imr_interface, sizeof(mem.imr_interface)) < 0 ||
        ::setsockopt(impl->socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mem, sizeof(mem)) < 0 ||
        ::fcntl(impl->socket, F_SETFL, O_NONBLOCK) < 0) {
        const int err = errno;
        ::close(impl->socket); impl->socket = -1; errno = err;
        return false;
    }
    impl->announcements = 0; impl->nextAnnouncement = Clock::now(); impl->lastReply = {};
    tick();
    return true;
}
void MdnsAdvertiser::tick() {
    if (impl->socket < 0) return;
    const auto now = Clock::now();
    if (now >= impl->nextAnnouncement) {
        impl->send(120);
        impl->nextAnnouncement = now + std::chrono::seconds(++impl->announcements < 3 ? 1 : 60);
    }
    std::array<uint8_t, kPacketLimit + 1> pkt{};
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        sockaddr_in sender{}; socklen_t sz = sizeof(sender);
        const ssize_t got = ::recvfrom(impl->socket, pkt.data(), pkt.size(), 0,
                                       reinterpret_cast<sockaddr *>(&sender), &sz);
        if (got < 0) break;
        if (got < 12 || got > ssize_t(kPacketLimit) || (pkt[2] & 0xF8) || (pkt[3] & 0x0F)) continue;
        const uint16_t questions = read16(pkt.data() + 4);
        if (!questions || questions > kQuestionLimit) continue;
        const bool legacy = ntohs(sender.sin_port) != 5353;
        bool relevant = false, unicast = legacy, enumerate = false, valid = true;
        Bytes qdata;
        size_t pos = 12;
        for (unsigned i = 0; i < questions; ++i) {
            std::string q;
            if (!readName(pkt.data(), size_t(got), pos, q) || pos + 4 > size_t(got)) { valid = false; break; }
            const uint16_t type = read16(pkt.data() + pos), cls = read16(pkt.data() + pos + 2);
            pos += 4;
            if (legacy) {
                encodeName(qdata, q); write16(qdata, type); write16(qdata, cls);
                if (qdata.size() > kPacketLimit) { valid = false; break; }
            }
            q = lower(std::move(q));
            if ((cls & 0x7FFF) != 1 && (cls & 0x7FFF) != 255) continue;
            bool match = (q == kService && (type == 12 || type == 255)) ||
                         (q == impl->instanceLower && (type == 16 || type == 33 || type == 255)) ||
                         (q == impl->host && (type == 1 || type == 255));
            if (q == kEnumeration && (type == 12 || type == 255)) { match = true; enumerate = true; }
            if (match) { relevant = true; unicast |= (cls & 0x8000) != 0; }
        }
        if (valid && relevant && now - impl->lastReply >= std::chrono::milliseconds(100)) {
            impl->send(legacy ? 10 : 120, unicast ? &sender : nullptr, legacy ? read16(pkt.data()) : 0,
                       enumerate, qdata, legacy ? questions : 0, legacy);
            impl->lastReply = now;
        }
    }
}
void MdnsAdvertiser::stop() noexcept {
    if (impl->socket >= 0) {
        try { impl->send(0); } catch (...) {}
        ::close(impl->socket); impl->socket = -1;
    }
}
int MdnsAdvertiser::fd() const { return impl->socket; }
} // namespace cloudtune::airplay
