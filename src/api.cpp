// SPDX-License-Identifier: GPL-3.0-or-later
// Endpoint compatibility based on gmg137/netease-cloud-music-api 2.2.0,
// Copyright (C) 2019-2026 gmg137. See THIRD_PARTY_NOTICES.md.
#include "netease/api.hpp"
#include "netease/crypto.hpp"
#include "netease/storage.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string_view>

namespace netease {
namespace {
const std::vector<std::string> kMethods = {
    "fetch_xeapi_public_key", "login_qr_create", "login_qr_check", "login_status", "logout",
    "daily_task", "user_song_id_list", "user_song_list", "album_sublist", "user_cloud_disk",
    "song_list_detail", "songs_detail", "songs_url", "songs_url_v1", "recommend_resource",
    "recommend_songs", "personal_fm", "like", "like_v1", "fm_trash", "search", "search_song",
    "search_singer", "search_album", "search_songlist", "search_lyrics", "singer_songs",
    "singer_all_songs", "new_albums", "album", "songlist_detail_dynamic", "album_detail_dynamic",
    "top_song_list", "top_song_list_highquality", "toplist", "top_songs", "song_lyric",
    "song_list_like", "album_like", "homepage", "banners", "download_img", "download_song",
    "user_radio_sublist", "radio_program", "playmode_intelligence_list"};
std::string scalar(const Json &v) {
    if (v.is_null()) throw ApiError("An API argument was null");
    return v.is_string() ? v.get<std::string>() : v.dump();
}
std::string req(const Json &args, const char *key, const char *alias = nullptr) {
    auto it = args.find(key);
    if (it == args.end() && alias) it = args.find(alias);
    if (it == args.end() || it->is_null()) throw ApiError(std::string("Missing API argument: ") + key);
    return scalar(*it);
}
std::string opt(const Json &args, const char *key, std::string fallback) {
    auto it = args.find(key);
    return it == args.end() || it->is_null() ? std::move(fallback) : scalar(*it);
}
bool liked(const Json &args) { auto v = opt(args, "like", "true"); return v == "true" || v == "1"; }
Json ids_arg(const Json &args) {
    auto it = args.find("ids");
    if (it == args.end() || !it->is_array() || it->empty()) throw ApiError("ids must be a non-empty array");
    if (it->size() > 1000) throw ApiError("At most 1000 song ids per request");
    for (const auto &id : *it)
        if ((!id.is_number_unsigned() && !id.is_number_integer()) || id.get<int64_t>() <= 0)
            throw ApiError("Song ids must be positive integers");
    return *it;
}
std::string millis() {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}
std::string service_msg(const Json &j) {
    for (const auto *k : {"message", "msg"})
        if (j.contains(k) && j[k].is_string()) return j[k].get<std::string>();
    return "Netease service rejected the request";
}
int service_code(const Json &j) {
    if (!j.is_object() || !j.contains("code")) return 200;
    const auto &c = j["code"];
    if (!c.is_number_integer() && !c.is_string()) throw ApiError("Unexpected API status code");
    const auto text = c.is_string() ? c.get<std::string>() : c.dump();
    int res = 0;
    const auto p = std::from_chars(text.data(), text.data() + text.size(), res);
    if (p.ec != std::errc{} || p.ptr != text.data() + text.size())
        throw ApiError("Unexpected API status code");
    return res;
}
void check_url(const std::string &url) {
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0)
        throw ApiError("Only HTTP(S) download URLs are accepted");
}
bool ieq_music_domain(std::string_view d) {
    if (d.size() >= 10 && d.substr(0, 10) == "#HttpOnly_") d.remove_prefix(10);
    if (!d.empty() && d.front() == '.') d.remove_prefix(1);
    constexpr std::string_view kTarget = "music.163.com";
    if (d.size() != kTarget.size()) return false;
    for (size_t i = 0; i < kTarget.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(d[i]);
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != static_cast<unsigned char>(kTarget[i])) return false;
    }
    return true;
}
std::string format_utc_date(std::time_t now) {
    std::tm utc{};
    if (gmtime_r(&now, &utc) == nullptr)
        return "未知";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday);
    return buf;
}
} // namespace

std::string format_curl_error(int curl_code, const char *detail, bool has_proxy, std::time_t now) {
    if (curl_code == CURLE_PEER_FAILED_VERIFICATION) {
        const std::string date = format_utc_date(now);
        return has_proxy
            ? "HTTPS 证书校验失败（日期 " + date + "）：请核对系统时间或关闭代理"
            : "HTTPS 证书校验失败（日期 " + date + "）：请核对系统时间或检查网络";
    }
    if (curl_code == CURLE_SSL_CACERT_BADFILE)
        return "HTTPS 根证书加载失败：请重新解压完整安装包的 cacert.pem";
    if (detail && detail[0])
        return std::string(detail);
    return curl_easy_strerror(static_cast<CURLcode>(curl_code));
}

std::vector<std::string> api_methods() { return kMethods; }

std::string session_auth_cookie(const std::string &cookies, const std::string &name) {
    const auto now = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    std::array<std::string_view, 2> candidates{};
    const char *p = cookies.data(), *end = p + cookies.size();
    while (p < end) {
        const char *nl = static_cast<const char *>(std::memchr(p, '\n', static_cast<size_t>(end - p)));
        const char *lend = nl ? nl : end;
        const char *next = nl ? nl + 1 : end;
        if (lend > p && lend[-1] == '\r') --lend;
        std::string_view line(p, static_cast<size_t>(lend - p));
        p = next;
        if (line.find(name) == std::string_view::npos) continue;
        std::array<std::string_view, 7> f{};
        size_t pos = 0, idx = 0;
        while (idx < 6) {
            const auto tab = line.find('\t', pos);
            if (tab == std::string_view::npos) break;
            f[idx++] = line.substr(pos, tab - pos);
            pos = tab + 1;
        }
        if (idx != 6 || line.find('\t', pos) != std::string_view::npos) continue;
        f[6] = line.substr(pos);
        if (f[5] != name || f[2] != "/" ||
            (f[1] != "TRUE" && f[1] != "FALSE") || (f[3] != "TRUE" && f[3] != "FALSE") ||
            !ieq_music_domain(f[0]))
            continue;
        uint64_t exp = 0;
        const auto parsed = std::from_chars(f[4].data(), f[4].data() + f[4].size(), exp);
        if (parsed.ec != std::errc{} || parsed.ptr != f[4].data() + f[4].size() ||
            std::any_of(f[6].begin(), f[6].end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
            continue;
        auto &cand = candidates[f[1] == "TRUE" ? 1 : 0];
        cand = (exp && exp <= static_cast<uint64_t>(now)) ? std::string_view{} : f[6];
    }
    const auto chosen = candidates[1].empty() ? candidates[0] : candidates[1];
    return std::string(chosen);
}

RequestSpec plan_request(const std::string &m, Json args) {
    if (!args.is_object()) throw ApiError("API arguments must be an object");
    RequestSpec r;
    auto &p = r.params;
    auto paged = [&] {
        p["offset"] = opt(args, "offset", "0");
        p["limit"] = opt(args, "limit", "30");
        auto num = [](const Json &v) {
            const auto &t = v.get_ref<const std::string &>();
            int64_t n = 0;
            const auto pr = std::from_chars(t.data(), t.data() + t.size(), n);
            if (pr.ec != std::errc{} || pr.ptr != t.data() + t.size())
                throw ApiError("Pagination must be an integer");
            return n;
        };
        const auto off = num(p["offset"]), lim = num(p["limit"]);
        if (off < 0 || lim < 1 || lim > 10000) throw ApiError("Invalid pagination");
    };
    if (m == "login_qr_create") { r.path = "/weapi/login/qrcode/unikey"; p["type"] = "1"; }
    else if (m == "login_qr_check") { r.path = "/weapi/login/qrcode/client/login"; p = {{"type", "1"}, {"key", req(args, "key")}}; }
    else if (m == "login_status") r.path = "/weapi/nuser/account/get";
    else if (m == "logout") r.path = "/weapi/logout";
    else if (m == "daily_task") { r.path = "/weapi/point/dailyTask"; p["type"] = "0"; }
    else if (m == "user_song_id_list") { r.path = "/weapi/song/like/get"; p["uid"] = req(args, "uid"); }
    else if (m == "user_song_list") { r.path = "/weapi/user/playlist"; p["uid"] = req(args, "uid"); paged(); }
    else if (m == "album_sublist" || m == "user_radio_sublist") {
        r.path = m == "album_sublist" ? "/weapi/album/sublist" : "/weapi/djradio/get/subed";
        p["total"] = "true"; paged();
    } else if (m == "user_cloud_disk") { r.path = "/weapi/v1/cloud/get"; paged(); }
    else if (m == "song_list_detail" || m == "top_songs") {
        r.path = "/weapi/v6/playlist/detail";
        p = {{"id", req(args, m == "top_songs" ? "list_id" : "songlist_id", "id")},
             {"total", "true"}, {"n", opt(args, "n", "1000")}};
        paged();
        p["limit"] = opt(args, "limit", "1000");
    } else if (m == "songs_detail") {
        r.path = "/weapi/v3/song/detail";
        auto c = Json::array();
        for (const auto &id : ids_arg(args)) c.push_back({{"id", id}});
        p["c"] = c.dump();
    } else if (m == "songs_url" || m == "songs_url_v1") {
        r.path = m == "songs_url" ? "/api/song/enhance/player/url" : "/api/song/enhance/player/url/v1";
        r.crypto = CryptoMode::Eapi;
        p["ids"] = ids_arg(args).dump();
        if (m == "songs_url") p["br"] = opt(args, "br", "320000");
        else {
            const auto lv = opt(args, "level", "standard");
            static constexpr const char *kLevels[] = {"standard", "higher", "exhigh", "lossless",
                                                      "hires", "jyeffect", "sky", "jymaster"};
            if (std::find(std::begin(kLevels), std::end(kLevels), lv) == std::end(kLevels))
                throw ApiError("Unknown audio quality");
            p["level"] = lv;
            p["encodeType"] = opt(args, "encodeType",
                lv == "standard" || lv == "higher" || lv == "exhigh" ? "mp3" : "flac");
            if (lv == "sky") p["immerseType"] = "c51";
        }
    } else if (m == "recommend_resource") r.path = "/weapi/v1/discovery/recommend/resource";
    else if (m == "recommend_songs") { r.path = "/weapi/v3/discovery/recommend/songs"; p["afresh"] = "false"; }
    else if (m == "personal_fm") r.path = "/weapi/v1/radio/get";
    else if (m == "like" || m == "like_v1") {
        r.path = m == "like" ? "/weapi/radio/like" : "/api/v1/radio/like";
        p = {{"alg", "itembased"}, {"trackId", req(args, "songid", "id")},
             {"like", liked(args) ? "true" : "false"}, {"time", m == "like" ? "25" : "3"}};
        if (m == "like_v1") { r.crypto = CryptoMode::Xeapi; r.append_csrf = false; }
    } else if (m == "fm_trash") {
        r.path = "/weapi/radio/trash/add";
        p = {{"alg", "RT"}, {"songId", req(args, "songid", "id")}, {"time", "25"}};
    } else if (m.rfind("search", 0) == 0 && (m == "search" || m == "search_song" || m == "search_singer" ||
               m == "search_album" || m == "search_songlist" || m == "search_lyrics")) {
        r.path = "/weapi/search/get";
        std::string type = m == "search_singer" ? "100" : m == "search_album" ? "10"
                         : m == "search_songlist" ? "1000" : m == "search_lyrics" ? "1006"
                         : m == "search" ? opt(args, "types", opt(args, "type", "1")) : "1";
        p = {{"s", req(args, "keywords", "s")}, {"type", std::move(type)}}; paged();
    } else if (m == "singer_songs") { r.path = "/weapi/v1/artist/" + req(args, "id"); r.append_csrf = false; }
    else if (m == "singer_all_songs") {
        r.path = "/weapi/v1/artist/songs"; r.append_csrf = false;
        p = {{"id", req(args, "id")}, {"private_cloud", "true"}, {"work_type", "1"},
             {"order", opt(args, "order", "hot")}}; paged();
    } else if (m == "new_albums") {
        r.path = "/weapi/album/new"; p = {{"area", opt(args, "area", "ALL")}, {"total", "true"}}; paged();
    } else if (m == "album") r.path = "/weapi/v1/album/" + req(args, "album_id", "id");
    else if (m == "songlist_detail_dynamic" || m == "album_detail_dynamic") {
        r.path = m == "songlist_detail_dynamic" ? "/weapi/playlist/detail/dynamic" : "/weapi/album/detail/dynamic";
        p["id"] = req(args, m == "songlist_detail_dynamic" ? "songlist_id" : "album_id", "id");
    } else if (m == "top_song_list") {
        r.path = "/weapi/playlist/list";
        p = {{"cat", opt(args, "cat", "全部")}, {"order", opt(args, "order", "hot")}, {"total", "true"}}; paged();
    } else if (m == "top_song_list_highquality") {
        r.path = "/weapi/playlist/highquality/list";
        p = {{"cat", opt(args, "cat", "全部")}, {"total", "true"},
             {"lasttime", opt(args, "lasttime", "0")}, {"limit", opt(args, "limit", "30")}};
    } else if (m == "toplist") r.path = "/weapi/toplist";
    else if (m == "song_lyric") {
        r.path = "/weapi/song/lyric";
        p = {{"id", req(args, "music_id", "id")}, {"lv", "-1"}, {"tv", "-1"}, {"rv", "-1"}};
    } else if (m == "song_list_like" || m == "album_like") {
        r.path = m == "song_list_like" ? (liked(args) ? "/weapi/playlist/subscribe" : "/weapi/playlist/unsubscribe")
                                       : (liked(args) ? "/weapi/album/sub" : "/weapi/album/unsub");
        p["id"] = req(args, "id");
    } else if (m == "homepage") {
        r.path = "/weapi/homepage/block/page";
        p = {{"refresh", "false"}, {"cursor", opt(args, "cursor", "null")}};
    } else if (m == "banners") { r.path = "/weapi/v2/banner/get"; p["clientType"] = opt(args, "clientType", "pc"); }
    else if (m == "radio_program") {
        r.path = "/weapi/dj/program/byradio";
        p = {{"radioId", req(args, "rid", "id")}, {"asc", "false"}}; paged();
    } else if (m == "playmode_intelligence_list") {
        r.path = "/weapi/playmode/intelligence/list";
        const auto id = req(args, "sid", "song_id");
        p = {{"songId", id}, {"type", "fromPlayOne"}, {"playlistId", req(args, "pid", "playlist_id")},
             {"startMusicId", id}, {"count", opt(args, "count", "1")}};
    } else throw ApiError("Unknown request method: " + m);
    return r;
}

struct ApiClient::Impl {
    ApiConfig config;
    CURL *curl = nullptr;
    std::mutex mutex;
    Json xeapi_key;
    std::string device_id, saved_cookies;

    explicit Impl(ApiConfig c) : config(std::move(c)) {
        static std::once_flag init;
        std::call_once(init, [] {
            if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
                throw ApiError("curl initialization failed");
        });
        curl = curl_easy_init();
        if (!curl) throw ApiError("curl allocation failed");
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> pending(curl, curl_easy_cleanup);
        if (!config.cookie_file.empty()) {
            auto parent = std::filesystem::path(config.cookie_file).parent_path();
            if (!parent.empty()) std::filesystem::create_directories(parent);
        }
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
        reload_cookies();
        device_id = crypto::hex(crypto::random_bytes(16));
        pending.release();
    }
    ~Impl() {
        if (curl) { try { flush(); } catch (...) {} curl_easy_cleanup(curl); }
    }
    std::string export_cookies() {
        curl_slist *raw = nullptr;
        if (curl_easy_getinfo(curl, CURLINFO_COOKIELIST, &raw) != CURLE_OK)
            throw ApiError("Cannot export the login session");
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> list(raw, curl_slist_free_all);
        std::string out = "# Netscape HTTP Cookie File\n# CloudTune NX session. Keep private.\n\n";
        for (auto *n = list.get(); n; n = n->next) { out += n->data; out += '\n'; }
        return out;
    }
    void flush() {
        if (!config.persist_cookies || config.cookie_file.empty()) return;
        auto serialized = export_cookies();
        if (serialized == saved_cookies && std::filesystem::exists(config.cookie_file)) return;
        storage::write_file(config.cookie_file, serialized);
        saved_cookies = std::move(serialized);
    }
    void reload_cookies() {
        if (config.cookie_file.empty()) return;
        auto serialized = storage::read_file(config.cookie_file);
        if (serialized.empty() && !saved_cookies.empty()) return;
        import_cookies(serialized);
    }
    void import_cookies(const std::string &serialized) {
        curl_easy_setopt(curl, CURLOPT_COOKIELIST, "ALL");
        const char *p = serialized.data(), *end = p + serialized.size();
        while (p < end) {
            const char *nl = static_cast<const char *>(std::memchr(p, '\n', static_cast<size_t>(end - p)));
            const char *lend = nl ? nl : end;
            const char *next = nl ? nl + 1 : end;
            if (lend > p && lend[-1] == '\r') --lend;
            std::string_view line(p, static_cast<size_t>(lend - p));
            p = next;
            if (line.empty() || (line[0] == '#' && line.rfind("#HttpOnly_", 0) != 0)) continue;
            std::string owned(line);
            curl_easy_setopt(curl, CURLOPT_COOKIELIST, owned.c_str());
        }
        saved_cookies = serialized;
    }
    std::string cookie(const std::string &name) { return session_auth_cookie(export_cookies(), name); }
    static size_t write_string(char *ptr, size_t size, size_t count, void *data) {
        auto *text = static_cast<std::string *>(data);
        const size_t len = size * count;
        if (text->size() + len > 32 * 1024 * 1024) return 0;
        try { text->append(ptr, len); } catch (...) { return 0; }
        return len;
    }
    static size_t write_file(char *ptr, size_t size, size_t count, void *data) {
        return std::fwrite(ptr, 1, size * count, static_cast<FILE *>(data));
    }
    std::string http(const std::string &url, const std::string *post,
                     const std::vector<std::string> &extra = {}, FILE *file = nullptr) {
        check_url(url);
        std::string output, extra_cookies;
        char error[CURL_ERROR_SIZE]{};
        curl_slist *raw = nullptr;
        for (const auto &h : extra) {
            if (h.rfind("Cookie: ", 0) == 0) extra_cookies = h.substr(8);
            else raw = curl_slist_append(raw, h.c_str());
        }
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(raw, curl_slist_free_all);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_PROXY, config.proxy.empty() ? nullptr : config.proxy.c_str());
        curl_easy_setopt(curl, CURLOPT_CAINFO, config.ca_bundle.empty() ? nullptr : config.ca_bundle.c_str());
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, config.timeout_seconds);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, std::min(15L, config.timeout_seconds));
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 32L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, post ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
        curl_easy_setopt(curl, CURLOPT_REFERER, "https://music.163.com/");
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/124.0.0.0 Safari/537.36");
        curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(curl, CURLOPT_COOKIE, extra_cookies.empty() ? nullptr : extra_cookies.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers.get());
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file ? write_file : write_string);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, file ? static_cast<void *>(file) : static_cast<void *>(&output));
        if (post) {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(post->size()));
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post->c_str());
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, nullptr);
            curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        }
        const auto rc = curl_easy_perform(curl);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
        if (rc != CURLE_OK) {
            const std::string msg = format_curl_error(rc, error, !config.proxy.empty());
            throw ApiError((rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE)
                               ? msg
                               : "Network: " + msg);
        }
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300) throw ApiError("HTTP " + std::to_string(status), static_cast<int>(status));
        flush();
        return output;
    }
    Json fetch_key() {
        if (xeapi_key.is_object()) return xeapi_key;
        const auto ts = millis();
        std::string nonce;
        nonce.reserve(16);
        for (unsigned char c : crypto::random_bytes(16)) nonce += static_cast<char>('0' + c % 10);
        const auto body = crypto::form_encode({
            {"appVersion", "9.5.61"}, {"currentKeyVersion", ""}, {"deviceId", device_id}, {"nonce", nonce},
            {"os", "android"}, {"requestType", "active"}, {"signature", crypto::xeapi_signature(ts, nonce)},
            {"t1", ""}, {"t2", ""}, {"timestamp", ts}, {"uid", ""}});
        const auto text = http("https://interface.music.163.com/api/gorilla/anti/crawler/security/key/get", &body,
            {"Content-Type: application/x-www-form-urlencoded;charset=utf-8",
             "User-Agent: NeteaseMusic/9.5.61.260802021928(9005061);Dalvik/2.1.0 (Linux; U; Android 12; HBN-AL00 Build/cd737a2.0)",
             "Cookie: os=android; appver=9.5.61; osver=16"});
        auto resp = Json::parse(text);
        if (!resp.contains("data") || !resp["data"].is_object() || !resp["data"].contains("encryptedData"))
            throw ApiError(service_msg(resp), service_code(resp));
        xeapi_key = crypto::xeapi_public_key(resp["data"]["encryptedData"].get<std::string>());
        return xeapi_key;
    }
    Json request(RequestSpec spec) {
        const auto csrf = cookie("__csrf");
        std::string url, body;
        std::vector<std::string> headers{"Content-Type: application/x-www-form-urlencoded", "Accept: */*"};
        if (spec.crypto == CryptoMode::Weapi) {
            spec.params["csrf_token"] = csrf;
            url = "https://music.163.com" + spec.path + (spec.append_csrf ? "?csrf_token=" + csrf : "");
            body = crypto::weapi(spec.params.dump());
            headers.push_back("Cookie: os=pc; appver=2.7.1.198277; __remember_me=true");
        } else if (spec.crypto == CryptoMode::Eapi) {
            const auto now = millis();
            spec.params["csrf_token"] = csrf;
            spec.params["header"] = {{"osver", "16.2"}, {"deviceId", device_id}, {"os", "iPhone OS"},
                {"appver", "9.0.90"}, {"versioncode", "140"}, {"mobilename", ""}, {"buildver", now.substr(0, 10)},
                {"resolution", "1920x1080"}, {"__csrf", csrf}, {"channel", ""}, {"requestId", now + "_0001"}};
            if (auto u = cookie("MUSIC_U"); !u.empty()) spec.params["header"]["MUSIC_U"] = u;
            url = "https://interface.music.163.com/eapi" + spec.path.substr(4);
            body = crypto::eapi(spec.path, spec.params.dump());
            headers.push_back("Cookie: os=iphone; appver=9.0.90; osver=16.2");
        } else {
            fetch_key();
            url = "https://interface3.music.163.com/xeapi/" + spec.path.substr(5);
            body = crypto::xeapi(spec.params, xeapi_key);
            headers.insert(headers.end(), {
                "X-Client-Enc-State: ENCRYPTED", "x-aeapi: true", "x-deviceid: " + device_id,
                "x-sdeviceid: " + device_id, "x-os: android", "x-osver: 16",
                "x-appver: 9.5.61", "x-buildver: " + millis().substr(0, 10),
                "User-Agent: NeteaseMusic/9.5.61.260802021928(9005061);Dalvik/2.1.0 (Linux; U; Android 12; HBN-AL00 Build/cd737a2.0)",
                "Cookie: os=android; appver=9.5.61; osver=16"});
            if (auto u = cookie("MUSIC_U"); !u.empty()) headers.push_back("x-music-u: " + u);
        }
        auto response = http(url, &body, headers);
        if (spec.crypto == CryptoMode::Xeapi && !Json::accept(response))
            response = crypto::xeapi_response(response);
        return Json::parse(response);
    }
    void download(const std::string &url, const std::string &path) {
        if (path.empty()) throw ApiError("Download path is empty");
        auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        const auto temp = path + ".part";
        std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(temp.c_str(), "wb"), std::fclose);
        if (!file) throw ApiError("Cannot open download destination");
        try {
            http(url, nullptr, {}, file.get());
            storage::sync_file(file.get());
            auto *completed = file.release();
            if (std::fclose(completed) != 0) throw ApiError("Download close failed");
            storage::install_file(temp, path);
        } catch (...) {
            file.reset();
            std::remove(temp.c_str());
            throw;
        }
    }
};

ApiClient::ApiClient(ApiConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
ApiClient::~ApiClient() = default;
Json ApiClient::call(const std::string &method, Json arguments) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    try {
        if (!impl_->config.persist_cookies && !impl_->config.cookie_file.empty()) impl_->reload_cookies();
        if (method == "fetch_xeapi_public_key") { impl_->fetch_key(); return {{"code", 200}}; }
        if (method == "download_img" || method == "download_song") {
            auto url = req(arguments, "url");
            if (method == "download_img")
                url += (url.find('?') == std::string::npos ? "?" : "&") +
                       std::string("param=") + opt(arguments, "width", "300") + "y" + opt(arguments, "high", "300");
            impl_->download(url, req(arguments, "path"));
            return {{"code", 200}};
        }
        auto resp = impl_->request(plan_request(method, std::move(arguments)));
        const int code = service_code(resp);
        if (code != 200 && code != 0 && !(method == "login_qr_check" && code >= 800 && code <= 803))
            throw ApiError(service_msg(resp), code);
        if (method == "login_qr_create") {
            auto key = resp.value("unikey", "");
            if (key.empty() && resp.contains("data") && resp["data"].is_object())
                key = resp["data"].value("unikey", "");
            if (key.empty()) throw ApiError("QR response did not contain a key");
            resp["unikey"] = key;
            resp["qr_url"] = "https://music.163.com/login?codekey=" + key;
        }
        if (method == "logout") {
            curl_easy_setopt(impl_->curl, CURLOPT_COOKIELIST, "ALL");
            impl_->xeapi_key = nullptr;
            impl_->flush();
        }
        return resp;
    } catch (const Json::exception &) {
        throw ApiError("Unexpected API response");
    }
}
Json ApiClient::search(std::string keywords, int type, int offset, int limit) {
    return call("search", {{"keywords", std::move(keywords)}, {"types", type}, {"offset", offset}, {"limit", limit}});
}
Json ApiClient::song_urls(const std::vector<uint64_t> &ids, std::string level) {
    if (level == "standard" || level == "higher" || level == "exhigh")
        return call("songs_url", {{"ids", ids}, {"br", level == "higher" ? 192000 : level == "exhigh" ? 320000 : 128000}});
    return call("songs_url_v1", {{"ids", ids}, {"level", std::move(level)}});
}
Json ApiClient::song_details(const std::vector<uint64_t> &ids) { return call("songs_detail", {{"ids", ids}}); }
Json ApiClient::playlist(uint64_t id) { return call("song_list_detail", {{"songlist_id", id}}); }
Json ApiClient::login_status() { return call("login_status"); }
Json ApiClient::qr_create() { return call("login_qr_create"); }
Json ApiClient::qr_check(const std::string &key) { return call("login_qr_check", {{"key", key}}); }
void ApiClient::download(const std::string &url, const std::string &path) {
    std::lock_guard<std::mutex> lock(impl_->mutex); impl_->download(url, path);
}
void ApiClient::set_proxy(const std::string &proxy) {
    std::lock_guard<std::mutex> lock(impl_->mutex); impl_->config.proxy = proxy;
}
void ApiClient::flush_cookies() { std::lock_guard<std::mutex> lock(impl_->mutex); impl_->flush(); }
void ApiClient::clear_session() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    curl_easy_setopt(impl_->curl, CURLOPT_COOKIELIST, "ALL"); impl_->xeapi_key = nullptr; impl_->flush();
}
std::string ApiClient::session_cookies() { std::lock_guard<std::mutex> lock(impl_->mutex); return impl_->export_cookies(); }
void ApiClient::adopt_session(const std::string &cookies) {
    std::lock_guard<std::mutex> lock(impl_->mutex); impl_->import_cookies(cookies); impl_->xeapi_key = nullptr;
}
} // namespace netease
