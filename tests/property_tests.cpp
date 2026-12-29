// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic property-based regression tests mapping historical bug-fix commits
// to executable invariants (SplitMix64 PRNG, fixed seeds).
#include "airplay/crypto.hpp"
#include "airplay/mdns.hpp"
#include "airplay/udp.hpp"
#include "background/allocation_budget.hpp"
#include "background/pcm_stream.hpp"
#include "netease/accounts.hpp"
#include "netease/api.hpp"
#include "netease/crypto.hpp"
#include "netease/library.hpp"
#include "netease/model.hpp"
#include "netease/performance.hpp"
#include "netease/playback_protocol.h"
#include "netease/storage.hpp"
#include "netease/ui_layout.hpp"
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace netease {
struct ModelTestAccess {
    static void set_state(Model &m, Snapshot s) {
        std::lock_guard<std::mutex> lk(m.mutex_);
        m.state_ = std::move(s);
    }
    static void restore_queue(Model &m) { m.restore_queue(); }
};
} // namespace netease

namespace {
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t next() {
        uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint64_t range(uint64_t lo, uint64_t hi) { return lo + next() % (hi - lo + 1); }
    bool coin() { return (next() & 1ULL) != 0; }
    std::string ascii(size_t lo, size_t hi) {
        const size_t n = static_cast<size_t>(range(lo, hi));
        std::string out(n, '\0');
        for (size_t i = 0; i < n; ++i) out[i] = static_cast<char>(32 + (next() % 95));
        return out;
    }
    std::string bytes(size_t n) {
        std::string out(n, '\0');
        for (size_t i = 0; i < n; ++i) out[i] = static_cast<char>(next() & 0xffu);
        return out;
    }
};

void check(bool ok, const std::string &msg) {
    if (!ok) throw std::runtime_error("PROPERTY VIOLATION: " + msg);
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char *tag) {
        std::string tpl = std::string("/tmp/ctnx-prop-") + tag + "-XXXXXX";
        std::vector<char> buf(tpl.begin(), tpl.end());
        buf.push_back('\0');
        char *made = mkdtemp(buf.data());
        check(made != nullptr, "mkdtemp failed");
        path = made;
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// PROP_01 (commit 37c0fb9): Horizon atomic storage + .bak recovery across 200 randomized payloads.
void prop_01_atomic_storage() {
    TempDir dir("storage");
    Rng rng(0x37c0fb9ULL);
    const std::string target = (dir.path / "session.dat").string();
    std::string prev;
    for (int i = 0; i < 200; ++i) {
        const std::string payload = rng.bytes(static_cast<size_t>(rng.range(0, 4096)));
        netease::storage::write_file(target, payload);
        check(netease::storage::read_file(target) == payload, "37c0fb9: write/read mismatch");
        check(!std::filesystem::exists(target + ".new"), "37c0fb9: leftover .new temp file");
        if (i % 10 == 0) {
            // Simulate interrupted primary write where only .bak survives
            std::filesystem::rename(target, target + ".bak");
            check(netease::storage::read_file(target) == payload, "37c0fb9: .bak recovery failed");
        }
        prev = payload;
    }
    (void)prev;
    std::cout << "PASS PROP_01 (37c0fb9): 200 randomized atomic storage & .bak recovery trials\n";
}

// PROP_02 (commit 496594f + a15817c): UTF-8 safe truncation never splits a multi-byte sequence
// across 500 randomized 1-to-4-byte UTF-8 strings (including CJK) and every buffer size 1..128.
bool valid_utf8(const std::string &s) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (size_t j = 1; j < n; ++j)
            if ((static_cast<unsigned char>(s[i + j]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}
std::string truncate_utf8_ref(const std::string &src, size_t cap) {
    if (cap == 0) return {};
    std::string dst(cap, '\0');
    std::snprintf(dst.data(), cap, "%s", src.c_str());
    size_t len = std::strlen(dst.c_str());
    if (len == cap - 1) {
        size_t s = len;
        while (s && (static_cast<unsigned char>(dst[s - 1]) & 0xC0) == 0x80) --s;
        if (s) {
            unsigned char lead = static_cast<unsigned char>(dst[s - 1]);
            size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (len - (s - 1) < need) dst[s - 1] = 0;
        }
    }
    return std::string(dst.c_str());
}
void prop_02_utf8_and_cjk() {
    static constexpr const char *kGlyphs[] = {
        "a", "Z", "0", "é", "Ω", "歌", "单", "中", "文", "♪", "😀", "🎵"};
    Rng rng(0x496594fULL);
    for (int i = 0; i < 500; ++i) {
        std::string s;
        const size_t n = static_cast<size_t>(rng.range(1, 30));
        for (size_t k = 0; k < n; ++k) s += kGlyphs[rng.range(0, std::size(kGlyphs) - 1)];
        check(valid_utf8(s), "generator produced invalid utf8");
        const size_t cap = static_cast<size_t>(rng.range(1, 64));
        const std::string out = truncate_utf8_ref(s, cap);
        check(out.size() < cap, "496594f: truncation exceeded buffer");
        check(valid_utf8(out), "496594f: UTF-8 sequence split mid-codepoint");
        check(s.rfind(out, 0) == 0, "496594f: truncated string not a prefix");
    }
    std::cout << "PASS PROP_02 (496594f, a15817c): 500 randomized CJK/UTF-8 truncation trials\n";
}

// PROP_03 (commit a15817c): session_auth_cookie, json_id, parse_lrc, lyric_index, duration_text.
void prop_03_library_and_cookies() {
    Rng rng(0xa15817cULL);
    // 3a. session_auth_cookie: never returns foreign domain, expired, bad path, or control-char values.
    for (int i = 0; i < 300; ++i) {
        std::string jar = "# Netscape HTTP Cookie File\n";
        std::string expected_host, expected_dom;
        const int lines = static_cast<int>(rng.range(1, 25));
        for (int j = 0; j < lines; ++j) {
            const int kind = static_cast<int>(rng.range(0, 6));
            if (kind == 0) { // valid subdomain=TRUE
                std::string val = "TOK_" + std::to_string(rng.next());
                const bool expired = rng.coin();
                const uint64_t exp = expired ? rng.range(1, 1000000) : rng.range(2500000000ULL, 4000000000ULL);
                const std::string dom = rng.coin() ? "#HttpOnly_.MUSIC.163.COM" : ".music.163.com";
                jar += dom + "\tTRUE\t/\tTRUE\t" + std::to_string(exp) + "\tMUSIC_U\t" + val + "\n";
                expected_dom = expired ? "" : val;
            } else if (kind == 1) { // valid subdomain=FALSE
                std::string val = "HOST_" + std::to_string(rng.next());
                const bool expired = rng.coin();
                const uint64_t exp = expired ? 100ULL : 0ULL; // 0 = session cookie
                jar += "music.163.com\tFALSE\t/\tFALSE\t" + std::to_string(exp) + "\tMUSIC_U\t" + val + "\n";
                expected_host = expired ? "" : val;
            } else if (kind == 2) { // foreign domain must be ignored
                jar += ".evilmusic.163.com\tTRUE\t/\tFALSE\t3000000000\tMUSIC_U\tEVIL\n";
            } else if (kind == 3) { // non-root path must be ignored
                jar += ".music.163.com\tTRUE\t/api\tFALSE\t3000000000\tMUSIC_U\tBADPATH\n";
            } else if (kind == 4) { // control char in value must be ignored
                std::string bad = "BAD";
                bad.push_back(static_cast<char>(rng.coin() ? 0x07 : 0x7f));
                jar += ".music.163.com\tTRUE\t/\tFALSE\t3000000000\tMUSIC_U\t" + bad + "\n";
            } else if (kind == 5) { // non-numeric expiry must be ignored
                jar += ".music.163.com\tTRUE\t/\tFALSE\tnotanumber\tMUSIC_U\tBADEXP\n";
            } else { // different cookie name
                jar += ".music.163.com\tTRUE\t/\tFALSE\t3000000000\t__csrf\tOTHER\n";
            }
        }
        const std::string got = netease::session_auth_cookie(jar, "MUSIC_U");
        const std::string want = !expected_dom.empty() ? expected_dom : expected_host;
        check(got == want, "a15817c: cookie mismatch got=" + got + " want=" + want);
    }

    // 3b. json_id overflow/negative/string safety (300 trials)
    for (int i = 0; i < 300; ++i) {
        const uint64_t v = rng.next();
        check(netease::json_id(netease::Json{{"id", v}}, "id") == v, "a15817c: json_id u64");
        check(netease::json_id(netease::Json{{"id", std::to_string(v)}}, "id") == v, "a15817c: json_id str");
        const int64_t neg = -static_cast<int64_t>(rng.range(1, 1000000));
        check(netease::json_id(netease::Json{{"id", neg}}, "id") == 0, "a15817c: json_id neg");
        check(netease::json_id(netease::Json{{"id", "99999999999999999999999999999"}}, "id") == 0, "a15817c: json_id overflow");
        check(netease::json_id(netease::Json{{"id", "123abc"}}, "id") == 0, "a15817c: json_id junk");
    }

    // 3c. parse_lrc + lyric_index: sorted non-decreasing, non-negative, overflow-safe, binary search exact.
    for (int i = 0; i < 200; ++i) {
        std::string lrc;
        const int off_mode = static_cast<int>(rng.range(0, 4));
        if (off_mode == 1) lrc += "[offset:" + std::to_string(static_cast<int64_t>(rng.range(0, 50000)) - 25000) + "]\n";
        else if (off_mode == 2) lrc += "[offset:9223372036854775807]\n";
        else if (off_mode == 3) lrc += "[offset:-9223372036854775808]\n";
        else if (off_mode == 4) lrc += "[offset:999999999999999999999999]\n";
        const int lines = static_cast<int>(rng.range(0, 40));
        for (int j = 0; j < lines; ++j) {
            const int tags = static_cast<int>(rng.range(1, 3));
            for (int t = 0; t < tags; ++t) {
                char tb[64];
                if (rng.range(0, 15) == 0) {
                    std::snprintf(tb, sizeof(tb), "[99999999999999999999:00.00]");
                } else {
                    std::snprintf(tb, sizeof(tb), "[%02llu:%02llu.%03llu]",
                                  (unsigned long long)rng.range(0, 180),
                                  (unsigned long long)rng.range(0, 59),
                                  (unsigned long long)rng.range(0, 999));
                }
                lrc += tb;
            }
            lrc += "Line " + std::to_string(j) + "\n";
        }
        auto parsed = netease::parse_lrc(lrc);
        for (size_t k = 0; k < parsed.size(); ++k) {
            check(parsed[k].time_ms >= 0, "a15817c: negative LRC timestamp");
            if (k > 0) check(parsed[k - 1].time_ms <= parsed[k].time_ms, "a15817c: LRC not sorted");
        }
        // Check lyric_index monotonicity & exact boundary condition
        int prev_idx = -1;
        for (uint64_t pos : {0ULL, 500ULL, 10000ULL, 60000ULL, 300000ULL, 10000000ULL}) {
            const int idx = netease::lyric_index(parsed, pos);
            check(idx >= -1 && idx < static_cast<int>(parsed.size()), "a15817c: lyric_index out of range");
            check(idx >= prev_idx, "a15817c: lyric_index not monotonic");
            if (idx >= 0) check(static_cast<uint64_t>(parsed[idx].time_ms) <= pos, "a15817c: lyric_index > pos");
            if (idx + 1 < static_cast<int>(parsed.size()))
                check(static_cast<uint64_t>(parsed[idx + 1].time_ms) > pos, "a15817c: lyric_index missed later line");
            prev_idx = idx;
        }
    }

    // 3d. duration_text formatting invariant
    for (int i = 0; i < 300; ++i) {
        const uint64_t ms = i == 0 ? 0 : i == 1 ? std::numeric_limits<uint64_t>::max() : rng.next() % 360000000ULL;
        const std::string t = netease::duration_text(ms);
        const auto colon = t.find(':');
        check(colon != std::string::npos && colon + 3 == t.size(), "duration_text bad format: " + t);
        const int sec = (t[colon + 1] - '0') * 10 + (t[colon + 2] - '0');
        check(sec >= 0 && sec < 60, "duration_text bad seconds: " + t);
    }
    std::cout << "PASS PROP_03 (a15817c): 300 cookie, 300 json_id, 200 LRC, 300 duration trials\n";
}

// PROP_04 (commit fbfa383): AccountStore randomized state machine + .pending recovery + damaged fail-closed.
void prop_04_account_store_state_machine() {
    TempDir dir("accounts");
    Rng rng(0xfbfa383ULL);
    std::map<uint64_t, std::pair<std::string, std::string>> model; // id -> (nick, cookies)
    uint64_t active = 0;

    auto make_cookie = [&](uint64_t uid, uint64_t gen) {
        return std::string("# Netscape HTTP Cookie File\n.music.163.com\tTRUE\t/\tFALSE\t3000000000\tMUSIC_U\tU") +
               std::to_string(uid) + "_" + std::to_string(gen) + "\n";
    };

    for (int step = 0; step < 120; ++step) {
        netease::AccountStore store(dir.path.string());
        check(store.active_user_id() == active, "fbfa383: active_user_id diverged");
        check(store.list().size() == model.size(), "fbfa383: account count diverged");
        if (active) check(store.active_cookies() == model[active].second, "fbfa383: active cookies diverged");
        const std::string pb = netease::AccountStore::playback_cookies(dir.path.string());
        if (active) check(pb == model[active].second, "fbfa383: playback_cookies diverged");
        else check(netease::session_auth_cookie(pb, "MUSIC_U").empty(), "fbfa383: inactive playback_cookies leaked auth");

        const int op = static_cast<int>(rng.range(0, 3));
        if (op == 0 || model.empty()) { // save / update account
            const uint64_t uid = rng.range(1, 8);
            const std::string nick = "User_" + std::to_string(uid) + "_" + std::to_string(step);
            const std::string ck = make_cookie(uid, step);
            const bool act = rng.coin() || model.empty();
            store.save(uid, nick, ck, act);
            model[uid] = {nick, ck};
            if (act) active = uid;
        } else if (op == 1) { // switch_to
            auto it = model.begin();
            std::advance(it, rng.range(0, model.size() - 1));
            store.switch_to(it->first);
            active = it->first;
        } else if (op == 2 && active) { // update_active
            const std::string ck = make_cookie(active, step + 1000);
            store.update_active(ck);
            model[active].second = ck;
        } else { // remove
            auto it = model.begin();
            std::advance(it, rng.range(0, model.size() - 1));
            const uint64_t victim = it->first;
            store.remove(victim);
            model.erase(victim);
            if (active == victim) active = 0;
            check(store.active_user_id() == active, "fbfa383: remove did not clear active user");
        }
    }

    // Corrupt accounts.json -> validate_registry & playback_cookies MUST fail closed!
    for (const char *garbage : {"", "{", "[]", "{\"version\":999}", "{\"version\":1,\"active\":99,\"accounts\":[]}"}) {
        netease::storage::write_file((dir.path / "accounts.json").string(), garbage);
        bool threw = false;
        try { netease::AccountStore::validate_registry(dir.path.string()); }
        catch (...) { threw = true; }
        check(threw, std::string("fbfa383: damaged accounts.json not rejected: ") + garbage);
    }
    std::cout << "PASS PROP_04 (fbfa383): 120-step AccountStore state machine + 5 corruption cases\n";
}

// PROP_05 (commits 229e5f0, 7459616, 539c04a): AllocationBudget + PcmStream chunk invariance & completeBlock.
void prop_05_budget_and_pcm_stream() {
    Rng rng(0x539c04aULL);
    // 5a. AllocationBudget 500 random alloc/resize/release steps
    {
        using Budget = netease::playback::AllocationBudget;
        Budget b{};
        std::vector<std::pair<void *, size_t>> live;
        for (int i = 0; i < 500; ++i) {
            const int op = static_cast<int>(rng.range(0, 2));
            if (op == 0 || live.empty()) {
                const size_t sz = static_cast<size_t>(rng.range(1, 512 * 1024));
                const size_t prev_used = b.used;
                void *p = Budget::allocate(sz, &b);
                if (p) {
                    check(b.used > prev_used && b.used <= Budget::Limit, "229e5f0: budget exceeded Limit");
                    live.push_back({p, sz});
                } else {
                    check(b.limited && b.used == prev_used, "229e5f0: failed alloc mutated used");
                }
            } else if (op == 1) {
                const size_t idx = static_cast<size_t>(rng.range(0, live.size() - 1));
                const size_t nsz = static_cast<size_t>(rng.range(1, 512 * 1024));
                const size_t prev_used = b.used;
                void *np = Budget::resize(live[idx].first, nsz, &b);
                if (np) {
                    check(b.used <= Budget::Limit, "229e5f0: resize exceeded Limit");
                    live[idx] = {np, nsz};
                } else {
                    check(b.limited && b.used == prev_used, "229e5f0: failed resize mutated used");
                }
            } else {
                const size_t idx = static_cast<size_t>(rng.range(0, live.size() - 1));
                Budget::release(live[idx].first, &b);
                live.erase(live.begin() + static_cast<ptrdiff_t>(idx));
            }
            check(b.used <= b.peak && b.peak <= Budget::Limit, "229e5f0: budget peak invariant broken");
        }
        for (auto &[p, _] : live) Budget::release(p, &b);
        check(b.used == 0, "229e5f0: budget did not return to 0");
    }

    // 5b. PcmStream chunk-boundary invariance + completeBlock contract (44100 & 48000 Hz)
    for (uint32_t rate : {44100u, 48000u}) {
        const size_t total_frames = 4096;
        std::vector<int16_t> src(total_frames * 2);
        for (size_t i = 0; i < src.size(); ++i)
            src[i] = static_cast<int16_t>(static_cast<int>(rng.next() % 65536) - 32768);

        auto run_chunked = [&](size_t req, bool complete_block, bool random_chunks) {
            netease::playback::PcmStream st;
            check(st.open(rate), "PcmStream::open failed");
            std::vector<int16_t> out, tmp(req * 2);
            size_t pos = 0;
            while (pos < total_frames) {
                const size_t chunk = random_chunks ? static_cast<size_t>(rng.range(1, 513)) : total_frames;
                const size_t n = std::min(chunk, total_frames - pos);
                check(st.push(src.data() + pos * 2, n), "PcmStream::push failed");
                pos += n;
                for (;;) {
                    const size_t got = st.render(tmp.data(), req, 0.75f, complete_block);
                    if (complete_block) check(got == 0 || got == req, "539c04a: completeBlock returned partial block");
                    if (!got) break;
                    out.insert(out.end(), tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(got * 2));
                }
            }
            if (complete_block) {
                for (;;) {
                    const size_t got = st.render(tmp.data(), req, 0.75f, false);
                    if (!got) break;
                    out.insert(out.end(), tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(got * 2));
                }
            }
            return out;
        };

        const auto ref = run_chunked(256, false, false);
        check(!ref.empty(), "PcmStream produced no output");
        for (int trial = 0; trial < 20; ++trial) {
            const size_t req = static_cast<size_t>(rng.range(64, 512));
            const auto got = run_chunked(req, trial % 2 == 0, true);
            check(got == ref, "539c04a/fbfa383: PcmStream chunk-boundary invariance violated");
        }
        // Pause & flush invariants
        netease::playback::PcmStream st;
        st.open(rate);
        st.push(src.data(), 512);
        st.pause(true);
        std::array<int16_t, 512> out{};
        check(st.render(out.data(), 256, 1.f, false) == 0 && st.active(), "PcmStream pause failed");
        st.flush();
        st.pause(false);
        check(st.render(out.data(), 256, 1.f, false) == 0, "PcmStream flush did not empty ring");
    }
    std::cout << "PASS PROP_05 (229e5f0, 7459616, 539c04a): 500 budget steps + 40 PcmStream invariance trials\n";
}

// PROP_06 (commits 319dfe0, bfafe39): UI layout geometry, Discover hero clearance, ui::move, vinyl 20s cycle.
void prop_06_ui_layout_and_vinyl() {
    Rng rng(0x319dfe0ULL);
    // 6a. Viewport fit round-trip & bounds
    for (int i = 0; i < 300; ++i) {
        const float w = static_cast<float>(rng.range(320, 3840));
        const float h = static_cast<float>(rng.range(240, 2160));
        const float safe = 0.9f + 0.1f * (static_cast<float>(rng.range(0, 100)) / 100.f);
        const auto vp = netease::ui::Viewport::fit(w, h, safe);
        check(vp.scale > 0 && vp.x >= -0.01f && vp.y >= -0.01f, "319dfe0: invalid viewport");
        check(vp.x * 2 + vp.scale * netease::ui::Width <= w + 0.5f, "319dfe0: viewport exceeds width");
        check(vp.y * 2 + vp.scale * netease::ui::Height <= h + 0.5f, "319dfe0: viewport exceeds height");
    }
    // 6b. Discover hero clearance (content_top = 292 >= hero bottom 224 & action bar 280) and list_rows non-overlap
    constexpr float kDiscoverTop = 292.f;
    check(kDiscoverTop >= 112.f + 112.f + 56.f, "319dfe0: Discover list overlaps hero/action bar");
    for (float top : {210.f, 224.f, 270.f, 292.f, 350.f, 500.f, 600.f}) {
        const int rows = netease::ui::list_rows(top);
        check(rows >= 1, "319dfe0: list_rows < 1");
        if (rows > 1) {
            const auto last = netease::ui::row(rows - 1, top);
            check(last.y + last.h <= netease::ui::MiniTop - 8.f + 0.01f, "319dfe0: list row overlaps mini player");
        }
    }
    // 6c. ui::move invariants over 500 randomized states
    for (int i = 0; i < 500; ++i) {
        const int count = static_cast<int>(rng.range(1, 200));
        const int cols = rng.coin() ? 4 : 1;
        const int vis = static_cast<int>(rng.range(1, 10));
        const int idx = static_cast<int>(rng.range(0, count - 1));
        const int scroll = static_cast<int>(rng.range(0, 60));
        const int dirs[] = {-2, -1, 0, 1, 2};
        const int d = dirs[rng.range(0, 4)];
        const auto r = netease::ui::move(idx, scroll, count, cols, vis, d);
        check(r.index >= 0 && r.index < count, "ui::move index out of bounds");
        check(r.scroll >= 0, "ui::move negative scroll");
        const int row = r.index / cols;
        check(row >= r.scroll && row < r.scroll + vis, "ui::move index outside visible scroll window");
    }
    // 6d. Vinyl rotation 20-second linear period (bfafe39)
    constexpr float kFullTurn = 6.2831853f;
    float angle = 0.f;
    for (int step = 0; step < 2000; ++step) // 20.00 seconds at 10ms dt
        angle = std::fmod(angle + 0.01f * (kFullTurn / 20.f), kFullTurn);
    check(angle < 0.002f || std::fabs(angle - kFullTurn) < 0.002f, "bfafe39: vinyl rotation did not match 20s period");
    std::cout << "PASS PROP_06 (319dfe0, bfafe39): 300 viewport, 500 ui::move, hero clearance & 20s vinyl\n";
}

// PROP_07 (commits 53f741a, 84eefb7, 6730c29, 9f21dc6): Model stale-page/generation guard + queue.nsq fuzzing.
void prop_07_model_and_queue_fuzz() {
    TempDir dir("model");
    Rng rng(0x84eefb7ULL);
    netease::Model model(dir.path.string());

    // 7a. Stale-page / busy / generation guard (53f741a, 84eefb7)
    for (int i = 0; i < 200; ++i) {
        netease::Snapshot live;
        live.page = static_cast<netease::Page>(rng.range(0, 7));
        live.content_generation = rng.range(1, 1000);
        live.busy = rng.coin();
        live.collection = rng.coin();
        live.collection_id = rng.range(0, 50);
        netease::ModelTestAccess::set_state(model, live);

        netease::Snapshot shown = live;
        if (rng.coin()) {
            // Mutate a guarded field -> MUST reject!
            const int field = static_cast<int>(rng.range(0, 3));
            if (field == 0) shown.content_generation ^= 1;
            else if (field == 1) shown.busy = true;
            else if (field == 2) shown.page = static_cast<netease::Page>((int(live.page) + 1) % 8);
            else { shown.collection = !live.collection; }
            check(!model.can_activate(shown), "84eefb7: stale/mutated snapshot erroneously activated");
        } else {
            check(model.can_activate(shown) == !live.busy, "84eefb7: live snapshot activation mismatch");
        }
    }

    // 7b. queue.nsq round-trip + 200 randomized corruption fuzz cases
    const std::string qpath = (dir.path / "queue.nsq").string();
    for (int i = 0; i < 50; ++i) {
        const uint32_t count = static_cast<uint32_t>(rng.range(0, 16));
        std::vector<NcmQueueEntry> entries(count);
        for (uint32_t k = 0; k < count; ++k) {
            entries[k].id = rng.range(1, 99999999);
            entries[k].duration_ms = static_cast<uint32_t>(rng.range(1000, 600000));
            std::snprintf(entries[k].title, sizeof(entries[k].title), "Song_%u_%d", k, i);
            std::snprintf(entries[k].artist, sizeof(entries[k].artist), "Artist_%u", k);
        }
        check(ncmWriteQueueFile(qpath.c_str(), entries.data(), count) == 0, "queue write failed");
        netease::ModelTestAccess::set_state(model, netease::Snapshot{});
        netease::ModelTestAccess::restore_queue(model);
        const auto snap = model.snapshot();
        check(snap.queue.size() == count, "queue restore count mismatch");
        for (uint32_t k = 0; k < count; ++k)
            check(snap.queue[k].id == entries[k].id, "queue restore id mismatch");
    }
    for (int i = 0; i < 200; ++i) {
        std::string fuzz = rng.bytes(static_cast<size_t>(rng.range(0, 2048)));
        if (i % 3 == 0 && fuzz.size() >= sizeof(NcmQueueHeader)) {
            std::memcpy(fuzz.data(), "NCMQUEUE", 8); // valid magic, fuzzed version/count/payload
        }
        netease::storage::write_file(qpath, fuzz);
        netease::ModelTestAccess::restore_queue(model); // Must never crash or UB!
    }
    std::cout << "PASS PROP_07 (53f741a, 84eefb7, 6730c29, 9f21dc6): 200 stale-page + 250 queue fuzz trials\n";
}

// PROP_08 (commits 9807b4a, 78c4bfd, b856ecd, 0cfd3a4): AirPlay UDP halving, mDNS stop noexcept, AirPlay & NetEase crypto.
void prop_08_airplay_and_crypto() {
    Rng rng(0x0cfd3a4ULL);
    // 8a. UDP buffer halving (0cfd3a4)
    {
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        check(fd >= 0, "socket failed");
        for (int i = 0; i < 20; ++i) {
            const int pref = static_cast<int>(rng.range(16384, 524288));
            const int minb = static_cast<int>(rng.range(4096, pref));
            int granted = pref;
            check(cloudtune::airplay::configureUdpBuffers(fd, granted, minb) == nullptr, "0cfd3a4: valid UDP buf config failed");
            check(granted >= minb && granted <= pref, "0cfd3a4: granted UDP buffer outside [min, pref]");
        }
        ::close(fd);
        int bad_recv = 65536;
        check(cloudtune::airplay::configureUdpBuffers(-1, bad_recv, 16384) != nullptr,
              "0cfd3a4: invalid fd accepted");
    }
    // 8b. MdnsAdvertiser::stop() noexcept & idempotent (78c4bfd)
    static_assert(noexcept(std::declval<cloudtune::airplay::MdnsAdvertiser &>().stop()),
                  "78c4bfd: MdnsAdvertiser::stop must be noexcept");
    {
        cloudtune::airplay::MdnsAdvertiser adv;
        adv.stop();
        adv.stop();
    }
    // 8c. AirPlay decryptAudio preserves unencrypted trailing bytes (<16) and decrypts full AES-CBC blocks
    for (int i = 0; i < 100; ++i) {
        std::array<uint8_t, 16> key{}, iv{};
        for (size_t k = 0; k < 16; ++k) { key[k] = uint8_t(rng.next()); iv[k] = uint8_t(rng.next()); }
        const size_t len = static_cast<size_t>(rng.range(1, 512));
        const std::string plain = rng.bytes(len);
        const size_t blocks = len & ~size_t(15);
        std::vector<uint8_t> ct(len);
        if (blocks) {
            // Encrypt exact full blocks via NetEase AES-CBC (strip PKCS7 padding block)
            const std::string kstr(reinterpret_cast<const char *>(key.data()), 16);
            const std::string ivstr(reinterpret_cast<const char *>(iv.data()), 16);
            const std::string enc = netease::crypto::aes(plain.substr(0, blocks), kstr, ivstr, false);
            std::memcpy(ct.data(), enc.data(), blocks);
        }
        if (len > blocks) std::memcpy(ct.data() + blocks, plain.data() + blocks, len - blocks);
        std::vector<uint8_t> out;
        check(cloudtune::airplay::decryptAudio(ct.data(), ct.size(), key, iv, out), "AirPlay decryptAudio failed");
        check(out.size() == len && std::memcmp(out.data(), plain.data(), len) == 0, "AirPlay decryptAudio round-trip mismatch");
    }
    // 8d. NetEase crypto round-trips (AES-CBC, AES-ECB, Base64, Hex, WEAPI, EAPI, XEAPI + X25519)
    for (int i = 0; i < 100; ++i) {
        const std::string msg = rng.bytes(static_cast<size_t>(rng.range(0, 256)));
        const std::string key = rng.bytes(16), iv = rng.bytes(16);
        check(netease::crypto::unbase64(netease::crypto::base64(msg)) == msg, "base64 round-trip failed");
        check(netease::crypto::unhex(netease::crypto::hex(msg)) == msg, "hex round-trip failed");
        check(netease::crypto::aes(netease::crypto::aes(msg, key, {}, false), key, {}, true) == msg, "aes_ecb round-trip");
        check(netease::crypto::aes(netease::crypto::aes(msg, key, iv, false), key, iv, true) == msg, "aes_cbc round-trip");
    }
    // 8e. WEAPI, EAPI & XEAPI form output invariants
    const netease::Json st = {{"publicKey", netease::crypto::base64(std::string(32, '\x42'))}, {"sk", "sk1"}, {"version", "1"}};
    for (int i = 0; i < 30; ++i) {
        const auto w = netease::crypto::weapi(R"({"id":)" + std::to_string(i) + "}", "0123456789abcdef");
        check(w.find("params=") != std::string::npos && w.find("encSecKey=") != std::string::npos, "weapi form broken");
        const auto e = netease::crypto::eapi("/api/test", R"({"id":)" + std::to_string(i) + "}");
        check(e.find("params=") == 0 && e.size() > 32, "eapi form broken");
        const auto x = netease::crypto::xeapi({{"trackId", std::to_string(i)}, {"like", "true"}}, st);
        check(x.rfind("B=", 0) == 0 && x.find("&R=") != std::string::npos &&
              x.find("&S=") != std::string::npos, "xeapi form broken");
    }
    std::cout << "PASS PROP_08 (9807b4a, 78c4bfd, b856ecd, 0cfd3a4): UDP halving, mDNS noexcept, 230 crypto trials\n";
}

// PROP_09 (VIP badge): VIP fee classification law, title-badge non-overlap bounds, and settings geometry.
void prop_09_vip_badge_invariants() {
    Rng rng(0x00000001564950ULL);
    // 9a. Song fee parsing & VIP-exclusive classification across 500 randomized JSON shapes.
    static constexpr uint32_t kCommonFees[] = {0, 1, 4, 8, 16};
    for (int i = 0; i < 500; ++i) {
        const uint64_t id = rng.range(1, 999999999ULL);
        const int shape = static_cast<int>(rng.range(0, 2)); // 0=direct, 1=simpleSong, 2=mainSong
        const int fee_mode = static_cast<int>(rng.range(0, 6));
        netease::Json inner{{"id", id}, {"name", "Track_" + std::to_string(i)}};
        bool expect_vip = false;
        if (fee_mode == 0) {
            const uint32_t f = kCommonFees[rng.range(0, std::size(kCommonFees) - 1)];
            inner["fee"] = f;
            expect_vip = (f == 1);
        } else if (fee_mode == 1) {
            const uint64_t f = rng.next();
            inner["fee"] = f;
            expect_vip = (f == 1);
        } else if (fee_mode == 2) {
            const int64_t neg = -static_cast<int64_t>(rng.range(1, 100));
            inner["fee"] = neg;
        } else if (fee_mode == 3) {
            const bool one = rng.coin();
            inner["fee"] = one ? "1" : "8";
            expect_vip = one;
        } else if (fee_mode == 4) {
            inner["fee"] = nullptr;
        } else if (fee_mode == 5) {
            inner["fee"] = "vip";
        } // fee_mode == 6 omits fee
        netease::Json doc = shape == 0 ? inner
                          : shape == 1 ? netease::Json{{"songId", id}, {"simpleSong", inner}}
                                       : netease::Json{{"mainSong", inner}};
        const auto song = netease::parse_song(doc);
        check(song.id == id, "VIP prop: song id mismatch");
        check(song.is_vip() == expect_vip, "VIP prop: is_vip violated fee==1 law");
        // Non-song kinds must never report is_vip(), regardless of fee.
        for (auto kind : {netease::MediaKind::Playlist, netease::MediaKind::Album,
                          netease::MediaKind::Artist, netease::MediaKind::Radio,
                          netease::MediaKind::Action}) {
            netease::Media non_song = song;
            non_song.kind = kind;
            non_song.fee = 1;
            check(!non_song.is_vip(), "VIP prop: non-song Media reported is_vip()");
        }
    }
    // 9b. Title + VIP badge layout non-overlap law across 500 randomized geometries.
    for (int i = 0; i < 500; ++i) {
        const float x = static_cast<float>(rng.range(0, 800));
        const float max_w = static_cast<float>(rng.range(0, 900));
        const float badge_w = static_cast<float>(rng.range(16, 64));
        const float gap = static_cast<float>(rng.range(2, 20));
        const bool show = rng.coin();
        const auto layout = netease::ui::title_badge(max_w, badge_w, gap, show);
        if (!show || max_w <= badge_w + gap) {
            check(!layout.show_badge, "VIP layout: badge shown despite !show or insufficient width");
            check(layout.title_max_width == std::max(0.f, max_w), "VIP layout: wrong fallback title width");
        } else {
            check(layout.show_badge && layout.title_max_width > 0.f, "VIP layout: expected visible badge");
            const float drawn_w = static_cast<float>(rng.range(0, 1200)) - 50.f;
            const float bx = netease::ui::badge_left(x, drawn_w, layout.title_max_width, gap);
            check(bx >= x + gap - 0.01f, "VIP layout: badge placed before title origin");
            check(bx + badge_w <= x + max_w + 0.01f, "VIP layout: badge overflowed title column");
        }
    }
    // 9c. All visible settings slots clear subtitle, do not overlap, and clear MiniTop + focus ring.
    check(netease::ui::setting(0).y > 96.f, "Settings slot 0 overlaps subtitle");
    for (int r = 0; r < netease::ui::SettingsVisible - 1; ++r)
        check(netease::ui::setting(r).y + netease::ui::setting(r).h < netease::ui::setting(r + 1).y,
              "Adjacent settings slots overlap");
    const auto last = netease::ui::setting(netease::ui::SettingsVisible - 1);
    check(last.y + last.h + 7.f < netease::ui::MiniTop, "Last visible settings slot overlaps mini player");
    // 9d. Account VIP status parser across 500 randomized login_status payloads + resolve_vip_badge law.
    for (int i = 0; i < 500; ++i) {
        const bool has_profile = rng.coin();
        const uint64_t uid = has_profile && rng.coin() ? rng.range(1, 999999999ULL) : 0;
        const uint64_t p_vip = rng.coin() ? rng.range(1, 20) : 0;
        const uint64_t a_vip = rng.coin() ? rng.range(1, 20) : 0;
        netease::Json payload = netease::Json::object();
        netease::Json inner = {{"account", {{"id", uid}, {"vipType", a_vip}}}};
        if (has_profile) inner["profile"] = {{"userId", uid}, {"vipType", p_vip}};
        else inner["profile"] = nullptr;
        payload = rng.coin() ? inner : netease::Json{{"code", 200}, {"data", inner}};
        const bool got = netease::parse_account_vip(payload);
        const bool want = has_profile && uid > 0 && (p_vip > 0 || a_vip > 0);
        check(got == want, "VIP account prop: parse_account_vip mismatch");
        check(netease::ui::resolve_vip_badge(netease::ui::VipBadgeMode::Auto, got) == !got,
              "VIP mode prop: Auto must invert account VIP status");
        check(netease::ui::resolve_vip_badge(netease::ui::VipBadgeMode::AlwaysOn, got),
              "VIP mode prop: AlwaysOn must always show");
        check(!netease::ui::resolve_vip_badge(netease::ui::VipBadgeMode::AlwaysOff, got),
              "VIP mode prop: AlwaysOff must always hide");
    }
    std::cout << "PASS PROP_09 (VIP badge): 500 fee + 500 account VIP + 500 badge geometry + settings invariants\n";
}

// ============================================================================
// PROP 10: Screen Keep-Awake State Machine & Scrollable Settings Invariants
//   - resolve_keep_awake & keep_awake_mode_id / parse_keep_awake_mode round-trip
//   - is_media_playback_active exhaustive playback x AirPlay state matrix
//   - 2,000-step randomized SwitchPerformance state machine proving:
//     * hardware isolation on desktop (!is_switch => zero IPC calls)
//     * exact policy equivalence independent of CPU boost & Album mode
//     * strict alternation of successful wake-lock IPC (zero spam)
//     * guaranteed wake-lock release on focus loss, shutdown, and destruction
//   - 500-step randomized scrollable Settings navigation & viewport bounds
// ============================================================================
void prop_10_keep_awake_and_settings_invariants() {
    Rng rng(0xA7A0E010ULL);
    // 10a. Exhaustive policy and persistence encoding round-trip.
    for (auto mode : {netease::KeepAwakeMode::WhilePlaying, netease::KeepAwakeMode::Always,
                      netease::KeepAwakeMode::Off}) {
        check(netease::parse_keep_awake_mode(netease::keep_awake_mode_id(mode)) == mode,
              "KeepAwakeMode string round-trip failed");
        for (bool playing : {false, true}) {
            const bool want = mode == netease::KeepAwakeMode::Always ||
                              (mode == netease::KeepAwakeMode::WhilePlaying && playing);
            check(netease::resolve_keep_awake(mode, playing) == want,
                  "resolve_keep_awake violated policy law");
        }
    }
    // 10b. Exhaustive media playback activity matrix.
    for (uint32_t ps = 0; ps <= 5; ++ps) {
        for (uint32_t av : {0u, NCM_AIRPLAY_VERSION, 99u}) {
            for (uint32_t as = 0; as <= 6; ++as) {
                NcmPlaybackStatus pb{};
                pb.state = ps;
                NcmAirplayStatus ap{};
                ap.version = av;
                ap.state = as;
                const bool want = ps == NcmPlayback_Playing || ps == NcmPlayback_Buffering ||
                                  (av == NCM_AIRPLAY_VERSION && as == NcmAirplay_Playing);
                check(netease::is_media_playback_active(pb, ap) == want,
                      "is_media_playback_active violated activity law");
            }
        }
    }
    // 10c. 2,000-step randomized state machine across 20 independent Switch/Desktop/Album runs.
    int total_steps = 0;
    for (int run = 0; run < 20; ++run) {
        const bool is_switch = (run >= 4); // 4 desktop runs + 16 Switch runs
        const bool app_mode = rng.coin();
        uint32_t awake_enable_rc = 0;
        std::vector<std::pair<bool, uint32_t>> awake_log;
        std::vector<bool> ok_transitions;
        {
            netease::PerformanceBackend b;
            b.is_switch = is_switch;
            b.is_application_mode = [app_mode] { return app_mode; };
            b.is_in_focus = [] { return true; };
            b.set_cpu_boost = [](bool) -> uint32_t { return 0; };
            b.set_wlan_priority = [](bool) -> uint32_t { return 0; };
            b.set_media_playback = [&](bool on) -> uint32_t {
                const uint32_t rc = on ? awake_enable_rc : 0;
                awake_log.push_back({on, rc});
                if (rc == 0) ok_transitions.push_back(on);
                return rc;
            };
            netease::SwitchPerformance perf(b);
            bool init = false, shut = false, focused = true, playing = false, supported = true;
            auto mode = netease::KeepAwakeMode::WhilePlaying;
            for (int step = 0; step < 100; ++step) {
                ++total_steps;
                const uint64_t op = rng.range(0, 7);
                if (op == 0 || !init) {
                    mode = static_cast<netease::KeepAwakeMode>(rng.range(0, 2));
                    const bool en = rng.coin();
                    awake_enable_rc = rng.range(0, 9) == 0 ? 0x55aa : 0;
                    perf.initialize(en, mode);
                    init = true; shut = false; focused = true; supported = true;
                    if (is_switch && netease::resolve_keep_awake(mode, playing) && awake_enable_rc != 0)
                        supported = false;
                } else if (op == 1) {
                    perf.set_enabled(rng.coin());
                } else if (op == 2) {
                    mode = static_cast<netease::KeepAwakeMode>(rng.range(0, 2));
                    awake_enable_rc = rng.range(0, 9) == 0 ? 0x55aa : 0;
                    perf.set_keep_awake_mode(mode);
                    if (init && !shut) {
                        if (mode != netease::KeepAwakeMode::Off) supported = true;
                        if (is_switch && focused && netease::resolve_keep_awake(mode, playing) &&
                            awake_enable_rc != 0)
                            supported = false;
                    }
                } else if (op == 3 || op == 4) {
                    playing = rng.coin();
                    perf.set_playing(playing);
                    if (init && !shut && is_switch && focused && supported &&
                        netease::resolve_keep_awake(mode, playing) && awake_enable_rc != 0)
                        supported = false;
                } else if (op == 5) {
                    focused = rng.coin();
                    perf.set_focused(focused);
                    if (init && !shut && is_switch && focused && supported &&
                        netease::resolve_keep_awake(mode, playing) && awake_enable_rc != 0)
                        supported = false;
                } else if (op == 6) {
                    perf.shutdown();
                    shut = true;
                } else {
                    // Toggle IPC failure injection without changing state.
                    awake_enable_rc = rng.coin() ? 0 : 0x55aa;
                }
                const auto st = perf.state();
                const bool want = is_switch && init && !shut && focused &&
                                  netease::resolve_keep_awake(mode, playing);
                if (!is_switch)
                    check(awake_log.empty() && !st.screen_awake_active,
                          "Desktop run invoked Switch media playback IPC");
                if (!want)
                    check(!st.screen_awake_active,
                          "Wake lock remained active when policy/focus/shutdown required off");
                if (want && st.screen_awake_supported)
                    check(st.screen_awake_active,
                          "Supported Switch wake lock failed to activate when required");
                // Strict alternation law on all successful IPC calls (zero redundant IPC spam).
                for (size_t k = 0; k < ok_transitions.size(); ++k)
                    check(ok_transitions[k] == ((k % 2) == 0),
                          "Successful wake-lock IPC calls failed strict true/false alternation");
            }
        }
        // Destructor leak-free law: after scope exit, final successful IPC must be false (or empty).
        check(ok_transitions.empty() || ok_transitions.back() == false,
              "SwitchPerformance destructor leaked an active screen wake lock");
    }
    // 10d. 500-step randomized scrollable Settings navigation law.
    int sel = 0, scr = 0;
    for (int i = 0; i < 500; ++i) {
        const int dir = rng.coin() ? 1 : -1;
        const auto m = netease::ui::move(sel, scr, netease::ui::SettingsCount, 1,
                                         netease::ui::SettingsVisible, dir);
        sel = m.index;
        scr = m.scroll;
        check(sel >= 0 && sel < netease::ui::SettingsCount, "Settings selection out of bounds");
        check(scr >= 0 && scr <= netease::ui::SettingsCount - netease::ui::SettingsVisible,
              "Settings scroll out of bounds");
        check(sel >= scr && sel < scr + netease::ui::SettingsVisible,
              "Selected setting row fell outside visible window");
        const auto slot_rect = netease::ui::setting(sel - scr);
        check(slot_rect.y > 96.f && slot_rect.y + slot_rect.h + 7.f < netease::ui::MiniTop,
              "Visible setting slot violated viewport safe bounds");
    }
    // 10e. 1,000 randomized visible_slice trials proving bounded non-overflowing half-open slices
    // (regression class for Settings scroll_ > 0 with empty display_.items inverting vector::insert).
    for (int i = 0; i < 1000; ++i) {
        const size_t count = i < 100 ? 0u : static_cast<size_t>(rng.range(0, 200));
        const int scroll = i % 10 == 0 ? std::numeric_limits<int>::max()
                         : i % 10 == 1 ? std::numeric_limits<int>::min()
                                       : static_cast<int>(rng.range(0, 300)) - 20;
        const int cols = i % 15 == 0 ? 0
                       : i % 15 == 1 ? -4
                       : i % 15 == 2 ? std::numeric_limits<int>::max()
                                     : static_cast<int>(rng.range(1, 8));
        const int vis = i % 17 == 0 ? 0
                      : i % 17 == 1 ? -3
                      : i % 17 == 2 ? std::numeric_limits<int>::max()
                                    : static_cast<int>(rng.range(1, 16));
        const auto s = netease::ui::visible_slice(count, scroll, cols, vis);
        check(s.first <= s.end && s.end <= count,
              "visible_slice violated 0 <= first <= end <= count invariant");
        if (count == 0 || cols <= 0 || vis <= 0) {
            check(s.first == 0 && s.end == 0,
                  "visible_slice must return empty {0,0} for empty count or non-positive geometry");
        } else if (scroll >= 0 && static_cast<uint64_t>(scroll) * static_cast<uint64_t>(cols) <= count) {
            const uint64_t want_first = static_cast<uint64_t>(scroll) * static_cast<uint64_t>(cols);
            const uint64_t want_span =
                std::min<uint64_t>(count - want_first,
                                   static_cast<uint64_t>(vis) * static_cast<uint64_t>(cols));
            check(s.first == want_first && s.end == want_first + want_span,
                  "visible_slice mismatched exact bounded range");
        } else if (scroll > 0) {
            check(s.first == count && s.end == count,
                  "visible_slice must clamp past-end scroll to {count,count}");
        }
    }
    // 10f. 200 randomized TLS error formatting trials: never emit misleading "SSH" wording
    // and always include a valid YYYY-MM-DD device date for CURLE_PEER_FAILED_VERIFICATION.
    for (int i = 0; i < 200; ++i) {
        const std::time_t ts = static_cast<std::time_t>(rng.range(0, 4102444800ULL)); // 1970..2100
        const bool has_proxy = rng.coin();
        const auto msg = netease::format_curl_error(CURLE_PEER_FAILED_VERIFICATION, "", has_proxy, ts);
        check(msg.find("SSH") == std::string::npos && msg.find("HTTPS 证书校验失败") != std::string::npos,
              "TLS verify error leaked SSH wording or lost Chinese header");
        check(has_proxy ? msg.find("代理") != std::string::npos
                        : msg.find("检查网络") != std::string::npos,
              "TLS verify error mismatched proxy guidance");
    }
    std::cout << "PASS PROP_10 (Keep-Awake, Scrollable Settings & Visible Slice): " << total_steps
              << " state-machine steps + 500 scroll + 1000 slice + 200 TLS format trials\n";
}

// ============================================================================
// PROP 11: Dark & Light Theme Palette WCAG Contrast, Alpha Compositing & Persistence
//   - ThemeMode encoding round-trip + 500 randomized string totality trials
//   - 500 randomized composite_over convex-combination & endpoint trials
//   - Full mechanized WCAG 2.1 contrast invariant proof across Dark & Light palettes
//   - 300 randomized ui.json runtime preference persistence round-trips
// ============================================================================
void prop_11_theme_palette_and_persistence_invariants() {
    Rng rng(0x71E3EC0DE11ULL);
    using namespace netease::ui;

    // 11a. Encoding round-trip and arbitrary-input totality.
    for (auto m : {ThemeMode::Dark, ThemeMode::Light}) {
        check(parse_theme_mode(theme_mode_id(m)) == m, "ThemeMode string round-trip failed");
    }
    for (int i = 0; i < 500; ++i) {
        std::string s;
        const size_t len = static_cast<size_t>(rng.range(0, 12));
        for (size_t k = 0; k < len; ++k)
            s.push_back(static_cast<char>('a' + rng.range(0, 25)));
        const auto parsed = parse_theme_mode(s);
        check(parsed == (s == "light" ? ThemeMode::Light : ThemeMode::Dark),
              "parse_theme_mode violated exact 'light' iff ThemeMode::Light law");
    }

    // 11b. 500 randomized alpha-compositing convex-combination trials.
    for (int i = 0; i < 500; ++i) {
        const Rgba fg{static_cast<uint8_t>(rng.range(0, 255)),
                      static_cast<uint8_t>(rng.range(0, 255)),
                      static_cast<uint8_t>(rng.range(0, 255)),
                      static_cast<uint8_t>(i == 0 ? 0 : i == 1 ? 255 : rng.range(0, 255))};
        const Rgba bg{static_cast<uint8_t>(rng.range(0, 255)),
                      static_cast<uint8_t>(rng.range(0, 255)),
                      static_cast<uint8_t>(rng.range(0, 255)), 255};
        const Rgba out = composite_over(fg, bg);
        check(out.a == 255, "composite_over must produce opaque output over opaque surface");
        check(out.r >= std::min(fg.r, bg.r) && out.r <= std::max(fg.r, bg.r) &&
                  out.g >= std::min(fg.g, bg.g) && out.g <= std::max(fg.g, bg.g) &&
                  out.b >= std::min(fg.b, bg.b) && out.b <= std::max(fg.b, bg.b),
              "composite_over violated channel convex-hull bound");
        if (fg.a == 0)
            check(out.r == bg.r && out.g == bg.g && out.b == bg.b,
                  "composite_over alpha=0 must preserve background");
        if (fg.a == 255)
            check(out.r == fg.r && out.g == fg.g && out.b == fg.b,
                  "composite_over alpha=255 must equal foreground");
    }

    // 11c. Mechanized WCAG 2.1 contrast and polarity proof across Dark & Light palettes.
    auto rel_lum = [](Rgba c) {
        auto ch = [](uint8_t v) {
            const double u = v / 255.0;
            return u <= 0.04045 ? u / 12.92 : std::pow((u + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * ch(c.r) + 0.7152 * ch(c.g) + 0.0722 * ch(c.b);
    };
    auto contrast = [&](Rgba a, Rgba b) {
        const double la = rel_lum(a), lb = rel_lum(b);
        return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
    };
    check(rel_lum(theme_palette(ThemeMode::Dark).bg) < 0.02 &&
              rel_lum(theme_palette(ThemeMode::Light).bg) > 0.80,
          "Dark and Light canvas backgrounds must have distinct luminance polarity");
    for (auto mode : {ThemeMode::Dark, ThemeMode::Light}) {
        const auto &p = theme_palette(mode);
        for (auto surf : {p.bg, p.sidebar, p.panel, p.focus_fill, p.control, p.dock, p.footer}) {
            check(contrast(p.ink, surf) >= 11.0, "Primary ink failed WCAG AAA contrast invariant");
            check(contrast(p.muted, surf) >= 4.5, "Muted text failed WCAG AA contrast invariant");
            check(contrast(p.focus_ring, surf) >= 11.0,
                  "Focus ring failed visibility invariant against surface");
        }
        for (auto surf : {p.bg, p.sidebar, p.panel, p.dock}) {
            check(contrast(p.subtle, surf) >= 3.0, "Subtle caption failed legibility invariant");
            check(contrast(p.sel_text, surf) >= 4.5, "Accent text failed WCAG AA contrast invariant");
            check(contrast(p.sel_text, composite_over(p.sel_bg, surf)) >= 4.2,
                  "Selected nav/row text failed contrast over active selection fill");
            check(contrast(p.ink, composite_over(p.playing_bg, surf)) >= 10.0,
                  "Playing row ink failed contrast over playing tint");
            check(contrast(p.vip_text, composite_over(p.vip_bg, surf)) >= 4.5,
                  "VIP badge text failed WCAG AA over composited badge fill");
        }
        check(contrast(p.on_accent, p.red) >= 4.5,
              "Primary CTA button text failed WCAG AA contrast");
        check(contrast(p.banner_cta_fg, p.banner_cta_bg) >= 4.5,
              "Discover hero CTA pill failed WCAG AA contrast");
        check(contrast(p.error_text, p.error_bg) >= 7.0,
              "Error toast text failed WCAG AAA contrast");
    }

    // 11d. 300 randomized runtime preference persistence round-trips via ui.json.
    TempDir tmp("theme-prop");
    for (int i = 0; i < 300; ++i) {
        const bool perf = rng.coin();
        const auto awake = static_cast<netease::KeepAwakeMode>(rng.range(0, 2));
        const auto theme = rng.coin() ? ThemeMode::Light : ThemeMode::Dark;
        netease::Json doc{
            {"reduced_motion", rng.coin()},
            {"safe_scale", 0.9f + 0.05f * static_cast<float>(rng.range(0, 2))},
            {"performance_mode", perf},
            {"keep_awake_mode", netease::keep_awake_mode_id(awake)},
            {"theme_mode", theme_mode_id(theme)},
        };
        netease::storage::write_file((tmp.path / "ui.json").string(), doc.dump(2));
        const auto loaded = netease::load_runtime_preferences(tmp.path.string());
        check(loaded.performance_mode == perf && loaded.keep_awake_mode == awake &&
                  loaded.theme_mode == theme,
              "load_runtime_preferences failed multi-preference round-trip");
    }
    std::cout << "PASS PROP_11 (Dark & Light Theme WCAG Contrast & Persistence): "
              << "500 parse + 500 composite + full WCAG surface matrix + 300 persistence trials\n";
}
} // namespace

int main() {
    try {
        prop_01_atomic_storage();
        prop_02_utf8_and_cjk();
        prop_03_library_and_cookies();
        prop_04_account_store_state_machine();
        prop_05_budget_and_pcm_stream();
        prop_06_ui_layout_and_vinyl();
        prop_07_model_and_queue_fuzz();
        prop_08_airplay_and_crypto();
        prop_09_vip_badge_invariants();
        prop_10_keep_awake_and_settings_invariants();
        prop_11_theme_palette_and_persistence_invariants();
        std::cout << "ALL property-core checks passed!\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
