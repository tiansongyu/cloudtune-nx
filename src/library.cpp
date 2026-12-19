// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/library.hpp"
#include <algorithm>
#include <cstdio>
#include <limits>
#include <string_view>

namespace netease {
namespace {
uint32_t bounded_count(uint64_t v) {
    return static_cast<uint32_t>(std::min<uint64_t>(v, std::numeric_limits<uint32_t>::max()));
}
std::string artists(const nlohmann::json &j) {
    std::string s;
    if (j.is_array())
        for (const auto &a : j) {
            auto n = json_text(a, "name");
            if (!n.empty()) {
                if (!s.empty()) s += " / ";
                s += n;
            }
        }
    return s;
}
bool parse_u64_digits(const char *p, const char *end, uint64_t &out) {
    if (p == end) return false;
    uint64_t v = 0;
    for (; p != end; ++p) {
        unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*p) - '0');
        if (d > 9 || v > (std::numeric_limits<uint64_t>::max() - d) / 10) return false;
        v = v * 10 + d;
    }
    out = v;
    return true;
}
} // namespace

std::string json_text(const nlohmann::json &j, const char *key, std::string fallback) {
    auto i = j.find(key);
    return i != j.end() && i->is_string() ? i->get<std::string>() : std::move(fallback);
}
uint64_t json_id(const nlohmann::json &j, const char *key) {
    auto i = j.find(key);
    if (i == j.end() || i->is_null()) return 0;
    if (i->is_number_unsigned()) return i->get<uint64_t>();
    if (i->is_number_integer()) return static_cast<uint64_t>(std::max<int64_t>(0, i->get<int64_t>()));
    if (i->is_string()) {
        const auto &t = i->get_ref<const std::string &>();
        uint64_t v = 0;
        return parse_u64_digits(t.data(), t.data() + t.size(), v) ? v : 0;
    }
    return 0;
}
Media parse_song(const nlohmann::json &source) {
    const auto &s =
        source.contains("simpleSong") && source["simpleSong"].is_object() ? source["simpleSong"]
        : source.contains("mainSong") && source["mainSong"].is_object()   ? source["mainSong"]
                                                                          : source;
    Media m;
    m.id = json_id(s, "id");
    if (!m.id) m.id = json_id(source, "songId");
    m.title = json_text(s, "name", json_text(source, "songName", "未知歌曲"));
    m.duration_ms = bounded_count(json_id(s, "dt"));
    if (!m.duration_ms) m.duration_ms = bounded_count(json_id(s, "duration"));
    m.fee = bounded_count(json_id(s, "fee"));
    if (s.contains("ar")) m.artist = artists(s["ar"]);
    else if (s.contains("artists")) m.artist = artists(s["artists"]);
    if (m.artist.empty()) m.artist = json_text(source, "artist", "未知艺术家");
    auto al = s.find("al");
    if (al == s.end()) al = s.find("album");
    if (al != s.end() && al->is_object()) {
        m.album = json_text(*al, "name");
        m.cover = json_text(*al, "picUrl");
    }
    if (m.cover.empty()) m.cover = json_text(source, "coverUrl", json_text(source, "picUrl"));
    return m;
}
Media parse_collection(const nlohmann::json &j, MediaKind kind) {
    Media m;
    m.kind = kind;
    m.id = json_id(j, "id");
    m.title = json_text(j, "name", "未命名");
    m.cover = json_text(j, "coverImgUrl", json_text(j, "picUrl"));
    m.count = bounded_count(json_id(j, "trackCount"));
    if (!m.count) m.count = bounded_count(json_id(j, "size"));
    if (j.contains("creator")) m.artist = json_text(j["creator"], "nickname");
    if (j.contains("artist")) m.artist = json_text(j["artist"], "name");
    if (m.artist.empty() && j.contains("artists")) m.artist = artists(j["artists"]);
    if (m.artist.empty()) m.artist = json_text(j, "updateFrequency", json_text(j, "copywriter"));
    if (kind == MediaKind::Radio && j.contains("dj")) m.artist = json_text(j["dj"], "nickname");
    return m;
}
std::vector<Media> parse_songs(const nlohmann::json &array) {
    std::vector<Media> out;
    if (array.is_array()) {
        out.reserve(array.size());
        for (const auto &s : array)
            if (auto m = parse_song(s); m.id) out.push_back(std::move(m));
    }
    return out;
}
std::vector<Media> parse_collections(const nlohmann::json &array, MediaKind kind) {
    std::vector<Media> out;
    if (array.is_array()) {
        out.reserve(array.size());
        for (const auto &s : array)
            if (auto m = parse_collection(s, kind); m.id) out.push_back(std::move(m));
    }
    return out;
}
bool parse_account_vip(const nlohmann::json &j) {
    if (!j.is_object()) return false;
    auto obj = [](const nlohmann::json &root, const char *key) -> const nlohmann::json * {
        auto it = root.find(key);
        return it != root.end() && it->is_object() ? &*it : nullptr;
    };
    const auto *data = obj(j, "data");
    const auto *profile = obj(j, "profile");
    if (!profile && data) profile = obj(*data, "profile");
    if (!profile || !json_id(*profile, "userId")) return false;
    if (json_id(*profile, "vipType") > 0) return true;
    const auto *account = obj(j, "account");
    if (!account && data) account = obj(*data, "account");
    return account && json_id(*account, "vipType") > 0;
}
std::vector<LyricLine> parse_lrc(const std::string &source) {
    constexpr int64_t kMaxI64 = std::numeric_limits<int64_t>::max();
    constexpr uint64_t kMaxNeg = static_cast<uint64_t>(kMaxI64) + 1ULL;
    const char *base = source.data(), *end = base + source.size();
    int64_t offset = 0;
    // Match the first valid [offset:([+-]?\d+)] tag (using memchr for '[').
    for (const char *p = base; p + 9 < end;) {
        p = static_cast<const char *>(std::memchr(p, '[', static_cast<size_t>(end - p)));
        if (!p || p + 9 >= end) break;
        if (std::memcmp(p + 1, "offset:", 7) == 0) {
            const char *q = p + 8;
            bool neg = false;
            if (q < end && (*q == '+' || *q == '-')) neg = (*q++ == '-');
            const char *digits = q;
            while (q < end && *q >= '0' && *q <= '9') ++q;
            if (q > digits && q < end && *q == ']') {
                uint64_t mag = 0;
                if (parse_u64_digits(digits, q, mag)) {
                    if (!neg && mag <= static_cast<uint64_t>(kMaxI64))
                        offset = static_cast<int64_t>(mag);
                    else if (neg && mag <= kMaxNeg)
                        offset = mag == kMaxNeg ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(mag);
                }
                break;
            }
        }
        ++p;
    }
    std::vector<LyricLine> result;
    result.reserve(source.size() / 24 + 8);
    int64_t times_buf[16];
    std::vector<int64_t> times_extra;
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    bool sorted = true;
    int64_t prev_t = -1;
    for (const char *line = base; line < end;) {
        const char *nl = static_cast<const char *>(std::memchr(line, '\n', static_cast<size_t>(end - line)));
        const char *lend = nl ? nl : end;
        const char *next_line = nl ? nl + 1 : end;
        if (lend > line && lend[-1] == '\r') --lend;
        size_t ntimes = 0;
        times_extra.clear();
        const char *text_start = line;
        for (const char *p = line; p < lend;) {
            p = static_cast<const char *>(std::memchr(p, '[', static_cast<size_t>(lend - p)));
            if (!p) break;
            const char *m0 = p + 1, *q = m0;
            while (q < lend && is_digit(*q)) ++q;
            if (q == m0 || q >= lend || *q != ':') { ++p; continue; }
            const char *m1 = q++;
            const char *s0 = q;
            while (q < lend && is_digit(*q) && q - s0 < 2) ++q;
            if (q == s0) { ++p; continue; }
            const char *s1 = q;
            int64_t frac = 0;
            if (q < lend && (*q == '.' || *q == ':')) {
                const char *f0 = ++q;
                while (q < lend && is_digit(*q) && q - f0 < 3) ++q;
                if (q == f0) { ++p; continue; }
                int mult = 100;
                for (const char *f = f0; f < q; ++f, mult /= 10) frac += (*f - '0') * mult;
            }
            if (q >= lend || *q != ']') { ++p; continue; }
            uint64_t mins = 0;
            if (parse_u64_digits(m0, m1, mins) && mins <= static_cast<uint64_t>(kMaxI64)) {
                int64_t secs = 0;
                for (const char *s = s0; s < s1; ++s) secs = secs * 10 + (*s - '0');
                const int64_t rem = secs * 1000 + frac;
                if (static_cast<int64_t>(mins) <= (kMaxI64 - rem) / 60000) {
                    const int64_t ms = static_cast<int64_t>(mins) * 60000 + rem;
                    if (!(offset > 0 && ms > kMaxI64 - offset)) {
                        const int64_t adj = (offset < 0 && ms < -offset - 1) ? 0 : ms + offset;
                        const int64_t t = adj < 0 ? 0 : adj;
                        if (ntimes < 16) times_buf[ntimes++] = t;
                        else times_extra.push_back(t);
                        text_start = q + 1;
                    }
                }
            }
            p = q + 1;
        }
        if (text_start < lend && ntimes) {
            const size_t tlen = static_cast<size_t>(lend - text_start);
            auto emit = [&](int64_t t) {
                if (t < prev_t) sorted = false;
                prev_t = t;
                result.push_back({t, std::string(text_start, tlen)});
            };
            for (size_t i = 0; i < ntimes; ++i) emit(times_buf[i]);
            for (int64_t t : times_extra) emit(t);
        }
        line = next_line;
    }
    if (!sorted)
        std::stable_sort(result.begin(), result.end(),
                         [](const auto &a, const auto &b) { return a.time_ms < b.time_ms; });
    return result;
}
int lyric_index(const std::vector<LyricLine> &lines, uint64_t position) {
    auto it = std::upper_bound(lines.begin(), lines.end(), position, [](uint64_t t, const LyricLine &l) {
        return t < static_cast<uint64_t>(l.time_ms);
    });
    return static_cast<int>(it - lines.begin()) - 1;
}
std::string duration_text(uint64_t ms) {
    const uint64_t total = ms / 1000;
    uint64_t mins = total / 60;
    const unsigned secs = static_cast<unsigned>(total % 60);
    char buf[32];
    char *p = buf + sizeof(buf);
    *--p = static_cast<char>('0' + secs % 10);
    *--p = static_cast<char>('0' + secs / 10);
    *--p = ':';
    do {
        *--p = static_cast<char>('0' + mins % 10);
        mins /= 10;
    } while (mins);
    return std::string(p, static_cast<size_t>((buf + sizeof(buf)) - p));
}
} // namespace netease
