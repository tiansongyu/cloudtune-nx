// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/ota.hpp"
#include "netease/api.hpp"
#include "netease/storage.hpp"
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <utility>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace netease::ota {
namespace {
using Json = nlohmann::json;

constexpr std::array<const char *, 5> kAllowedPaths = {
    "switch/CloudTune/CloudTune.nro",
    "switch/.overlays/CloudTune.ovl",
    "atmosphere/contents/42000000004E434D/exefs.nsp",
    "atmosphere/contents/42000000004E434D/toolbox.json",
    "config/netease-switch/cacert.pem",
};

std::string to_hex(const unsigned char digest[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2] = kHex[digest[i] >> 4];
        out[i * 2 + 1] = kHex[digest[i] & 0xF];
    }
    return out;
}

bool parse_int_part(std::string_view sv, int &out) {
    if (sv.empty() || sv.size() > 6) return false;
    for (char c : sv)
        if (c < '0' || c > '9') return false;
    int val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || val < 0) return false;
    out = val;
    return true;
}

uint32_t read_le32(const unsigned char *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool configure_curl_common(CURL *curl, const Config &cfg, const std::string &ca_bundle,
                           const std::string &url, std::string &err) {
    if (!is_allowed_url(url, cfg.allow_insecure_http_for_tests)) {
        err = "已拒绝非 HTTPS 更新地址";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CloudTuneNX-OTA/1.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, cfg.connect_timeout_s);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, cfg.transfer_timeout_s);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    const long protos = cfg.allow_insecure_http_for_tests ? (CURLPROTO_HTTP | CURLPROTO_HTTPS) : CURLPROTO_HTTPS;
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, protos);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, protos);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    if (!ca_bundle.empty())
        curl_easy_setopt(curl, CURLOPT_CAINFO, ca_bundle.c_str());
    if (!cfg.proxy.empty())
        curl_easy_setopt(curl, CURLOPT_PROXY, cfg.proxy.c_str());
    return true;
}

bool http_get_text(const Config &cfg, const std::string &ca_bundle, const std::string &url,
                   std::string &body, std::string &err, const std::atomic<bool> *cancel) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) {
        err = "无法初始化网络客户端";
        return false;
    }
    if (!configure_curl_common(curl.get(), cfg, ca_bundle, url, err))
        return false;
    // Manifest requests should bypass stale intermediate caches.
    struct curl_slist *hdrs = curl_slist_append(nullptr, "Cache-Control: no-cache");
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> hdr_guard(hdrs, curl_slist_free_all);
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, hdrs);

    struct MemCtx {
        std::string *out;
        const std::atomic<bool> *cancel;
        bool too_large = false;
    } ctx{&body, cancel, false};

    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,
                     +[](char *ptr, size_t size, size_t nmemb, void *ud) -> size_t {
                         auto *c = static_cast<MemCtx *>(ud);
                         if (c->cancel && c->cancel->load()) return 0;
                         const size_t n = size * nmemb;
                         if (c->out->size() + n > kMaxManifestBytes) {
                             c->too_large = true;
                             return 0;
                         }
                         c->out->append(ptr, n);
                         return n;
                     });
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &ctx);

    char errbuf[CURL_ERROR_SIZE]{};
    curl_easy_setopt(curl.get(), CURLOPT_ERRORBUFFER, errbuf);
    const CURLcode rc = curl_easy_perform(curl.get());
    if (cancel && cancel->load()) {
        err = "更新检查已取消";
        return false;
    }
    if (ctx.too_large) {
        err = "更新清单体积超出限制";
        return false;
    }
    if (rc != CURLE_OK) {
        const std::string detail = format_curl_error(rc, errbuf, !cfg.proxy.empty());
        err = (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE)
                  ? detail
                  : "获取更新清单失败：" + detail;
        return false;
    }
    return true;
}

struct DownloadResult {
    bool ok = false;
    uint64_t bytes = 0;
    std::string sha256;
    std::string error;
};

bool ensure_parent_dirs(const std::string &file_path);

DownloadResult http_download_and_hash(const Config &cfg, const std::string &ca_bundle,
                                      const std::string &url, const std::string &dest_path,
                                      uint64_t expected_bytes,
                                      const std::function<void(uint64_t)> &on_chunk,
                                      const std::atomic<bool> *cancel) {
    DownloadResult res;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) {
        res.error = "无法初始化下载句柄";
        return res;
    }
    if (!configure_curl_common(curl.get(), cfg, ca_bundle, url, res.error))
        return res;

    ensure_parent_dirs(dest_path);

    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(dest_path.c_str(), "wb"), std::fclose);
    if (!file) {
        res.error = "无法创建暂存文件：" + dest_path;
        return res;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts_ret(&sha, 0);

    struct DlCtx {
        FILE *fp;
        mbedtls_sha256_context *sha;
        uint64_t written = 0;
        uint64_t limit = 0;
        const std::function<void(uint64_t)> *on_chunk;
        const std::atomic<bool> *cancel;
        bool write_error = false;
        bool size_overflow = false;
    } ctx{file.get(), &sha, 0, expected_bytes, &on_chunk, cancel, false, false};

    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,
                     +[](char *ptr, size_t size, size_t nmemb, void *ud) -> size_t {
                         auto *c = static_cast<DlCtx *>(ud);
                         if (c->cancel && c->cancel->load()) return 0;
                         const size_t n = size * nmemb;
                         if (c->written + n > c->limit || c->written + n > kMaxArtifactBytes) {
                             c->size_overflow = true;
                             return 0;
                         }
                         if (std::fwrite(ptr, 1, n, c->fp) != n) {
                             c->write_error = true;
                             return 0;
                         }
                         mbedtls_sha256_update_ret(c->sha, reinterpret_cast<const unsigned char *>(ptr), n);
                         c->written += n;
                         if (c->on_chunk && *c->on_chunk) (*c->on_chunk)(c->written);
                         return n;
                     });
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &ctx);

    const CURLcode rc = curl_easy_perform(curl.get());
    unsigned char digest[32] = {};
    mbedtls_sha256_finish_ret(&sha, digest);
    mbedtls_sha256_free(&sha);

    if (cancel && cancel->load()) {
        file.reset();
        std::remove(dest_path.c_str());
        res.error = "更新下载已取消";
        return res;
    }
    if (ctx.write_error) {
        file.reset();
        std::remove(dest_path.c_str());
        res.error = "写入 SD 卡失败（请检查剩余空间）";
        return res;
    }
    if (ctx.size_overflow) {
        file.reset();
        std::remove(dest_path.c_str());
        res.error = "下载体积超出清单声明大小";
        return res;
    }
    if (rc != CURLE_OK) {
        file.reset();
        std::remove(dest_path.c_str());
        const std::string detail = format_curl_error(rc, nullptr, !cfg.proxy.empty());
        res.error = (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE)
                        ? detail
                        : "下载更新包失败：" + detail;
        return res;
    }

    try {
        storage::sync_file(file.get());
        FILE *raw = file.release();
        if (std::fclose(raw) != 0) {
            std::remove(dest_path.c_str());
            res.error = "关闭暂存文件失败";
            return res;
        }
    } catch (const std::exception &e) {
        file.reset();
        std::remove(dest_path.c_str());
        res.error = e.what();
        return res;
    }

    res.ok = true;
    res.bytes = ctx.written;
    res.sha256 = to_hex(digest);
    return res;
}

void ota_log(const std::string &state_dir, const std::string &line, bool reset = false) {
    if (state_dir.empty()) return;
    if (FILE *f = std::fopen((state_dir + "/ota.log").c_str(), reset ? "w" : "a")) {
        std::fprintf(f, "%s\n", line.c_str());
        std::fclose(f);
    }
}

// Create parent directories safely on both POSIX and Horizon OS ("sdmc:/..."),
// avoiding libstdc++ std::filesystem::create_directories treating "sdmc:" as a relative dir.
bool ensure_directory_path(const std::string &dir_path) {
    if (dir_path.empty()) return true;
    size_t start = 0;
    const size_t colon = dir_path.find(':');
    if (colon != std::string::npos) {
        start = colon + 1;
        while (start < dir_path.size() && dir_path[start] == '/') ++start;
    } else if (dir_path[0] == '/') {
        start = 1;
    }
    for (size_t pos = start; pos <= dir_path.size(); ++pos) {
        if (pos == dir_path.size() || dir_path[pos] == '/') {
            if (pos > start) {
                const std::string sub = dir_path.substr(0, pos);
                if (::mkdir(sub.c_str(), 0755) != 0 && errno != EEXIST) {
                    struct stat st{};
                    if (::stat(sub.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
                        return false;
                }
            }
        }
    }
    return true;
}

bool ensure_parent_dirs(const std::string &file_path) {
    const size_t slash = file_path.rfind('/');
    if (slash == std::string::npos) return true;
    const std::string parent = file_path.substr(0, slash);
    if (parent.empty() || parent.back() == ':') return true;
    return ensure_directory_path(parent);
}

bool file_exists_stat(const std::string &path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

bool is_regular_file_stat(const std::string &path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool copy_file_synced(const std::string &src, const std::string &dst, std::string &err) {
    std::unique_ptr<FILE, decltype(&std::fclose)> in(std::fopen(src.c_str(), "rb"), std::fclose);
    if (!in) {
        err = std::string("打开源文件失败：") + std::strerror(errno);
        return false;
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> out(std::fopen(dst.c_str(), "wb"), std::fclose);
    if (!out) {
        err = std::string("创建目标文件失败：") + std::strerror(errno);
        return false;
    }
    std::vector<unsigned char> buf(65536);
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), in.get());
        if (n > 0 && std::fwrite(buf.data(), 1, n, out.get()) != n) {
            err = std::string("写入目标文件失败：") + std::strerror(errno);
            out.reset();
            std::remove(dst.c_str());
            return false;
        }
        if (n < buf.size()) {
            if (std::ferror(in.get())) {
                err = "读取源文件失败";
                out.reset();
                std::remove(dst.c_str());
                return false;
            }
            break;
        }
    }
    try {
        storage::sync_file(out.get());
        FILE *raw = out.release();
        if (std::fclose(raw) != 0) {
            std::remove(dst.c_str());
            err = "关闭目标文件失败";
            return false;
        }
    } catch (const std::exception &e) {
        out.reset();
        std::remove(dst.c_str());
        err = e.what();
        return false;
    }
    return true;
}

// On Switch, libnx's romfsInit() holds an open FsFile handle on the running
// CloudTune.nro, causing Horizon OS sdmc to reject rename()/remove() with
// ResultFsTargetLocked (EACCES/EBUSY). Release romfs briefly while replacing
// or restoring .nro binaries, then remount immediately afterwards.
struct ScopedRomfsRelease {
    std::string log_dir;
    bool active = false;
    explicit ScopedRomfsRelease(std::string state_dir, bool enable)
        : log_dir(std::move(state_dir)), active(enable) {
#ifdef __SWITCH__
        if (active) {
            const Result rc = romfsExit();
            char msg[96];
            std::snprintf(msg, sizeof(msg), "romfsExit rc=0x%08X", rc);
            ota_log(log_dir, msg);
        }
#endif
    }
    ~ScopedRomfsRelease() {
#ifdef __SWITCH__
        if (active) {
            const Result rc = romfsInit();
            char msg[96];
            std::snprintf(msg, sizeof(msg), "romfsInit rc=0x%08X", rc);
            ota_log(log_dir, msg);
        }
#endif
    }
};

// Horizon-safe replacement that intentionally retains destination.bak for
// both forwarder boot fallback and OTA crash rollback.
void replace_keeping_backup(const std::string &staged, const std::string &destination,
                            bool &had_existing, const std::string &state_dir = {}) {
    if (!is_regular_file_stat(staged))
        throw std::runtime_error("暂存文件不存在：" + staged);
    if (!ensure_parent_dirs(destination))
        throw std::runtime_error("无法创建目标目录：" + destination + " (" + std::strerror(errno) + ")");

    const std::string backup = destination + ".bak";
    had_existing = file_exists_stat(destination);
    if (had_existing) {
        if (file_exists_stat(backup) && std::remove(backup.c_str()) != 0) {
            const int e = errno;
            ota_log(state_dir, "remove_bak failed: " + backup + " errno=" + std::to_string(e));
            throw std::runtime_error("删除旧备份失败 " + backup + " (" + std::strerror(e) + ")");
        }
        if (std::rename(destination.c_str(), backup.c_str()) != 0) {
            const int e = errno;
            ota_log(state_dir, "rename_to_bak failed: " + destination + " errno=" + std::to_string(e));
            throw std::runtime_error("备份原文件失败 " + destination + " (" + std::strerror(e) + ")");
        }
    }
    try {
        if (file_exists_stat(destination))
            throw std::runtime_error("目标文件仍然存在：" + destination);
        if (std::rename(staged.c_str(), destination.c_str()) != 0) {
            const int re = errno;
            ota_log(state_dir, "rename_staged fallback to copy: " + destination + " errno=" + std::to_string(re));
            std::string copy_err;
            if (!copy_file_synced(staged, destination, copy_err))
                throw std::runtime_error("写入新文件失败 " + destination + " (" + copy_err + ")");
            std::remove(staged.c_str());
        }
    } catch (...) {
        if (had_existing && !file_exists_stat(destination) && file_exists_stat(backup)) {
            if (std::rename(backup.c_str(), destination.c_str()) != 0) {
                std::string dummy;
                if (copy_file_synced(backup, destination, dummy))
                    std::remove(backup.c_str());
            }
        }
        throw;
    }
}

} // namespace

bool Version::parse(const std::string &text, int build_num, Version &out) {
    if (build_num < 0) return false;
    std::string_view sv(text);
    if (!sv.empty() && (sv.front() == 'v' || sv.front() == 'V'))
        sv.remove_prefix(1);
    const auto d1 = sv.find('.');
    if (d1 == std::string_view::npos) return false;
    const auto d2 = sv.find('.', d1 + 1);
    if (d2 == std::string_view::npos) return false;
    if (sv.find('.', d2 + 1) != std::string_view::npos) return false;
    Version v;
    if (!parse_int_part(sv.substr(0, d1), v.major) ||
        !parse_int_part(sv.substr(d1 + 1, d2 - d1 - 1), v.minor) ||
        !parse_int_part(sv.substr(d2 + 1), v.patch))
        return false;
    v.build = build_num;
    out = v;
    return true;
}

std::string Version::text() const {
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

bool Version::operator==(const Version &o) const {
    return major == o.major && minor == o.minor && patch == o.patch && build == o.build;
}

bool Version::operator<(const Version &o) const {
    if (major != o.major) return major < o.major;
    if (minor != o.minor) return minor < o.minor;
    if (patch != o.patch) return patch < o.patch;
    return build < o.build;
}

std::string normalize_manifest_url(const std::string &url) {
    if (url.empty() || url == kFallbackManifestUrl)
        return std::string(kDefaultManifestUrl);
    return url;
}

bool is_allowed_artifact_path(const std::string &rel_path) {
    if (rel_path.empty() || rel_path.find('\0') != std::string::npos) return false;
    if (rel_path.front() == '/' || rel_path.find('\\') != std::string::npos ||
        rel_path.find("..") != std::string::npos || rel_path.find(':') != std::string::npos)
        return false;
    return std::any_of(kAllowedPaths.begin(), kAllowedPaths.end(),
                       [&](const char *allowed) { return rel_path == allowed; });
}

bool is_allowed_url(const std::string &url, bool allow_insecure_http_for_tests) {
    if (url.empty() || url.size() > 1024) return false;
    if (url.find_first_of("\r\n \t") != std::string::npos) return false;
    if (url.rfind("https://", 0) == 0) return url.size() > 8;
    if (allow_insecure_http_for_tests &&
        (url.rfind("http://127.0.0.1:", 0) == 0 || url.rfind("http://localhost:", 0) == 0))
        return true;
    return false;
}

bool is_valid_sha256_hex(const std::string &hex) {
    if (hex.size() != 64) return false;
    return std::all_of(hex.begin(), hex.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string sha256_bytes(const void *data, size_t len) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    if (len > 0)
        mbedtls_sha256_update_ret(&ctx, static_cast<const unsigned char *>(data), len);
    unsigned char digest[32] = {};
    mbedtls_sha256_finish_ret(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    return to_hex(digest);
}

std::string sha256_file(const std::string &path, uint64_t *size_out) {
    std::unique_ptr<FILE, decltype(&std::fclose)> f(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!f) return {};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    std::vector<unsigned char> buf(32768);
    uint64_t total = 0;
    while (true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), f.get());
        if (n > 0) {
            mbedtls_sha256_update_ret(&ctx, buf.data(), n);
            total += n;
        }
        if (n < buf.size()) {
            if (std::ferror(f.get())) {
                mbedtls_sha256_free(&ctx);
                return {};
            }
            break;
        }
    }
    unsigned char digest[32] = {};
    mbedtls_sha256_finish_ret(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    if (size_out) *size_out = total;
    return to_hex(digest);
}

bool parse_manifest(const std::string &json_text, bool allow_insecure_http_for_tests,
                    Manifest &out, std::string &error) {
    Json j;
    try {
        j = Json::parse(json_text);
    } catch (const Json::exception &) {
        error = "更新清单 JSON 格式无效";
        return false;
    }
    if (!j.is_object()) {
        error = "更新清单根节点必须为对象";
        return false;
    }
    if (!j.contains("schema_version") || !j["schema_version"].is_number_integer() ||
        j["schema_version"].get<int>() != 1) {
        error = "不支持的更新清单版本";
        return false;
    }
    Manifest m;
    m.schema_version = 1;
    m.channel = j.value("channel", std::string("stable"));
    if (!j.contains("version") || !j["version"].is_string()) {
        error = "更新清单缺少 version 字段";
        return false;
    }
    m.version = j["version"].get<std::string>();
    m.build = j.value("build", 0);
    Version parsed_ver;
    if (!Version::parse(m.version, m.build, parsed_ver) || m.build < 1) {
        error = "更新清单版本号或 build 号无效";
        return false;
    }
    m.published_utc = j.value("published_utc", std::string());
    m.min_version = j.value("min_version", std::string());
    if (!m.min_version.empty()) {
        Version min_v;
        if (!Version::parse(m.min_version, 0, min_v)) {
            error = "更新清单 min_version 无效";
            return false;
        }
    }
    m.notes = j.value("notes", std::string());
    if (!j.contains("artifacts") || !j["artifacts"].is_array() || j["artifacts"].empty() ||
        j["artifacts"].size() > 16) {
        error = "更新清单 artifacts 列表无效";
        return false;
    }

    std::set<std::string> seen_ids, seen_paths;
    for (const auto &item : j["artifacts"]) {
        if (!item.is_object()) {
            error = "更新清单包含无效的产物项";
            return false;
        }
        Artifact a;
        a.id = item.value("id", std::string());
        a.path = item.value("path", std::string());
        a.url = item.value("url", std::string());
        a.sha256 = item.value("sha256", std::string());
        if (!item.contains("bytes") || !item["bytes"].is_number_unsigned()) {
            error = "产物缺少合法的 bytes 字段";
            return false;
        }
        a.bytes = item["bytes"].get<uint64_t>();
        a.relaunch = item.value("relaunch", false);
        a.reboot_required = item.value("reboot_required", false);

        if (a.id.empty() || !seen_ids.insert(a.id).second) {
            error = "更新清单存在空或重复的产物 id";
            return false;
        }
        if (!is_allowed_artifact_path(a.path) || !seen_paths.insert(a.path).second) {
            error = "更新清单包含不被允许或重复的目标路径：" + a.path;
            return false;
        }
        if (!is_allowed_url(a.url, allow_insecure_http_for_tests)) {
            error = "更新清单包含不被允许的下载地址";
            return false;
        }
        if (!is_valid_sha256_hex(a.sha256)) {
            error = "更新清单包含无效的 SHA-256 校验值";
            return false;
        }
        if (a.bytes == 0 || a.bytes > kMaxArtifactBytes) {
            error = "更新清单产物大小超出允许范围";
            return false;
        }
        m.artifacts.push_back(std::move(a));
    }

    out = std::move(m);
    return true;
}

bool validate_staged_artifact(const Artifact &artifact, const std::string &staged_path,
                              std::string &error) {
    uint64_t actual_size = 0;
    const std::string actual_hash = sha256_file(staged_path, &actual_size);
    if (actual_hash.empty()) {
        error = "无法读取暂存文件进行校验";
        return false;
    }
    if (actual_size != artifact.bytes) {
        error = "文件大小校验失败：" + artifact.id;
        return false;
    }
    if (actual_hash != artifact.sha256) {
        error = "SHA-256 校验失败：" + artifact.id;
        return false;
    }

    std::ifstream f(staged_path, std::ios::binary);
    if (!f) {
        error = "无法打开暂存文件检查格式";
        return false;
    }

    if (ends_with(artifact.path, ".nro") || ends_with(artifact.path, ".ovl")) {
        std::array<unsigned char, 0x80> hdr{};
        if (!f.read(reinterpret_cast<char *>(hdr.data()), static_cast<std::streamsize>(hdr.size()))) {
            error = "NRO/OVL 文件头不完整：" + artifact.id;
            return false;
        }
        if (std::memcmp(hdr.data() + 0x10, "NRO0", 4) != 0) {
            error = "NRO/OVL 魔数校验失败：" + artifact.id;
            return false;
        }
        const uint32_t declared_size = read_le32(hdr.data() + 0x18);
        if (declared_size < 0x80 || declared_size > actual_size) {
            error = "NRO/OVL 头部长度非法：" + artifact.id;
            return false;
        }
    } else if (ends_with(artifact.path, ".nsp")) {
        std::array<unsigned char, 16> hdr{};
        if (!f.read(reinterpret_cast<char *>(hdr.data()), static_cast<std::streamsize>(hdr.size())) ||
            std::memcmp(hdr.data(), "PFS0", 4) != 0) {
            error = "ExeFS NSP 魔数校验失败：" + artifact.id;
            return false;
        }
    } else if (ends_with(artifact.path, "toolbox.json")) {
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        try {
            const auto parsed = Json::parse(content);
            if (!parsed.is_object() || !parsed.contains("tid")) {
                error = "toolbox.json 格式无效";
                return false;
            }
        } catch (const Json::exception &) {
            error = "toolbox.json 解析失败";
            return false;
        }
    } else if (ends_with(artifact.path, "cacert.pem")) {
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (content.find("-----BEGIN CERTIFICATE-----") == std::string::npos) {
            error = "CA 证书包格式无效";
            return false;
        }
    }
    return true;
}

bool arm_switch_relaunch(const std::string &nro_path) {
#ifdef __SWITCH__
    if (!envHasNextLoad()) return false;
    const std::string argv = "\"" + nro_path + "\"";
    return R_SUCCEEDED(envSetNextLoad(nro_path.c_str(), argv.c_str()));
#else
    (void)nro_path;
    return false;
#endif
}

Updater::Updater(Config config) : config_(std::move(config)) {
    status_.current_version = config_.current_version;
    status_.current_build = config_.current_build;
    status_.has_rollback_backup = has_rollback_backup();
}

std::string Updater::state_path() const {
    return config_.state_dir + "/ota_state.json";
}

std::string Updater::resolve_sd_path(const std::string &rel_path) const {
    if (config_.sd_root.empty()) return rel_path;
    if (config_.sd_root.back() == '/') return config_.sd_root + rel_path;
    return config_.sd_root + "/" + rel_path;
}

std::string Updater::resolve_ca_bundle() const {
    std::error_code ec;
    if (!config_.ca_bundle.empty() && std::filesystem::is_regular_file(config_.ca_bundle, ec))
        return config_.ca_bundle;
#ifdef __SWITCH__
    const std::array<std::string, 2> candidates = {
        "romfs:/certs/cacert.pem",
        config_.state_dir + "/cacert.pem",
    };
#else
    const std::array<std::string, 3> candidates = {
        config_.state_dir + "/cacert.pem",
        "romfs:/certs/cacert.pem",
        "resources/certs/cacert.pem",
    };
#endif
    for (const auto &c : candidates) {
        ec.clear();
        if (std::filesystem::is_regular_file(c, ec)) return c;
    }
    return {};
}

Updater::State Updater::load_state() const {
    State st;
    try {
        const auto text = storage::read_file(state_path());
        if (text.empty()) return st;
        const auto j = Json::parse(text);
        if (!j.is_object()) return st;
        st.last_good_version = j.value("last_good_version", std::string());
        st.last_good_build = j.value("last_good_build", 0);
        st.pending_version = j.value("pending_version", std::string());
        st.pending_build = j.value("pending_build", 0);
        st.previous_version = j.value("previous_version", std::string());
        st.previous_build = j.value("previous_build", 0);
        st.boot_attempts = j.value("boot_attempts", 0);
        st.failed_version = j.value("failed_version", std::string());
        st.failed_build = j.value("failed_build", 0);
        if (j.contains("applied_files") && j["applied_files"].is_array()) {
            for (const auto &p : j["applied_files"])
                if (p.is_string() && is_allowed_artifact_path(p.get<std::string>()))
                    st.applied_files.push_back(p.get<std::string>());
        }
        if (j.contains("created_files") && j["created_files"].is_array()) {
            for (const auto &p : j["created_files"])
                if (p.is_string() && is_allowed_artifact_path(p.get<std::string>()))
                    st.created_files.push_back(p.get<std::string>());
        }
    } catch (...) {
    }
    return st;
}

void Updater::save_state(const State &st) const {
    const Json j = {
        {"last_good_version", st.last_good_version},
        {"last_good_build", st.last_good_build},
        {"pending_version", st.pending_version},
        {"pending_build", st.pending_build},
        {"previous_version", st.previous_version},
        {"previous_build", st.previous_build},
        {"boot_attempts", st.boot_attempts},
        {"failed_version", st.failed_version},
        {"failed_build", st.failed_build},
        {"applied_files", st.applied_files},
        {"created_files", st.created_files},
    };
    storage::write_file(state_path(), j.dump(2) + "\n");
}

bool Updater::restore_files_from_backup(const State &st, std::string &error) const {
    bool touches_nro = false;
    for (const auto &rel : st.applied_files)
        if (ends_with(rel, ".nro")) touches_nro = true;
    ScopedRomfsRelease romfs_guard(config_.state_dir, touches_nro);

    bool restored_any = false;
    for (const auto &rel : st.applied_files) {
        const std::string target = resolve_sd_path(rel);
        const std::string backup = target + ".bak";
        if (!is_regular_file_stat(backup)) continue;
        if (file_exists_stat(target) && std::remove(target.c_str()) != 0) {
            const int e = errno;
            ota_log(config_.state_dir, "rollback remove failed: " + target + " errno=" + std::to_string(e));
            error = "回滚删除文件失败：" + rel + " (" + std::strerror(e) + ")";
            return false;
        }
        if (std::rename(backup.c_str(), target.c_str()) != 0) {
            std::string copy_err;
            if (!copy_file_synced(backup, target, copy_err)) {
                error = "回滚恢复文件失败：" + rel + " (" + copy_err + ")";
                return false;
            }
            std::remove(backup.c_str());
        }
        restored_any = true;
    }
    for (const auto &rel : st.created_files) {
        const std::string target = resolve_sd_path(rel);
        if (file_exists_stat(target))
            std::remove(target.c_str());
    }
    if (!restored_any) {
        error = "未找到可回滚的备份文件";
        return false;
    }
    return true;
}

void Updater::emit(Status &st, const ProgressCallback &cb) {
    st.current_version = config_.current_version;
    st.current_build = config_.current_build;
    st.has_rollback_backup = has_rollback_backup();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        status_ = st;
    }
    if (cb) cb(st);
}

bool Updater::has_rollback_backup() const {
    const State st = load_state();
    for (const auto &rel : st.applied_files) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(resolve_sd_path(rel) + ".bak", ec))
            return true;
    }
    return false;
}

void Updater::set_manifest_url(const std::string &url) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.manifest_url = url.empty() ? std::string(kDefaultManifestUrl) : url;
}

void Updater::set_proxy(const std::string &proxy) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.proxy = proxy;
}

Status Updater::status() const {
    std::lock_guard<std::mutex> lk(mutex_);
    Status s = status_;
    s.has_rollback_backup = has_rollback_backup();
    return s;
}

BootAction Updater::begin_boot_check(std::string *notice_out) {
    State st = load_state();
    if (st.pending_version.empty())
        return BootAction::Normal;

    const bool running_pending =
        st.pending_version == config_.current_version && st.pending_build == config_.current_build;

    if (!running_pending) {
        // Either the forwarder booted .bak because the new NRO failed to load,
        // or the user manually replaced CloudTune.nro. If we had already tried
        // to boot the pending version (or the primary NRO differs from pending),
        // avoid an infinite re-download loop.
        if (st.boot_attempts > 0 || has_rollback_backup()) {
            const std::string bad_ver = st.pending_version;
            const int bad_build = st.pending_build;
            std::string rb_err;
            restore_files_from_backup(st, rb_err);
            st.failed_version = bad_ver;
            st.failed_build = bad_build;
            st.pending_version.clear();
            st.pending_build = 0;
            st.boot_attempts = 0;
            save_state(st);
            if (notice_out) *notice_out = "检测到更新 v" + bad_ver + " 启动异常，已自动回退到上一版本";
            Status s = status();
            s.phase = Phase::RolledBack;
            s.message = notice_out ? *notice_out : std::string();
            emit(s, nullptr);
            return BootAction::RolledBack;
        }
        return BootAction::Normal;
    }

    st.boot_attempts += 1;
    if (st.boot_attempts > config_.max_boot_attempts) {
        const std::string bad_ver = st.pending_version;
        const int bad_build = st.pending_build;
        std::string rb_err;
        if (restore_files_from_backup(st, rb_err)) {
            st.failed_version = bad_ver;
            st.failed_build = bad_build;
            st.pending_version.clear();
            st.pending_build = 0;
            st.boot_attempts = 0;
            save_state(st);
            const std::string msg = "更新 v" + bad_ver + " 多次启动失败，已自动回滚至 v" +
                                    (st.previous_version.empty() ? "上一版本" : st.previous_version);
            if (notice_out) *notice_out = msg;
            Status s = status();
            s.phase = Phase::RolledBack;
            s.relaunch_needed = true;
            s.message = msg;
            emit(s, nullptr);
            return BootAction::RolledBack;
        }
    }

    save_state(st);
    return BootAction::PendingFirstBoot;
}

void Updater::confirm_boot_health() {
    State st = load_state();
    bool changed = false;
    if (!st.pending_version.empty() &&
        st.pending_version == config_.current_version &&
        st.pending_build == config_.current_build) {
        st.last_good_version = config_.current_version;
        st.last_good_build = config_.current_build;
        st.pending_version.clear();
        st.pending_build = 0;
        st.boot_attempts = 0;
        changed = true;
    } else if (st.last_good_version.empty()) {
        st.last_good_version = config_.current_version;
        st.last_good_build = config_.current_build;
        changed = true;
    }
    if (changed) {
        try {
            save_state(st);
        } catch (...) {
        }
    }
}

Status Updater::rollback_last_update() {
    State st = load_state();
    Status out;
    out.current_version = config_.current_version;
    out.current_build = config_.current_build;
    std::string err;
    if (!restore_files_from_backup(st, err)) {
        out.phase = Phase::Error;
        out.error = err;
        out.message = err;
        emit(out, nullptr);
        return out;
    }
    st.failed_version = config_.current_version;
    st.failed_build = config_.current_build;
    st.pending_version.clear();
    st.pending_build = 0;
    st.boot_attempts = 0;
    try {
        save_state(st);
    } catch (...) {
    }
    out.phase = Phase::RolledBack;
    out.relaunch_needed = true;
    out.message = "已回滚到上一版本，正在重启生效";
    emit(out, nullptr);
    return out;
}

Status Updater::check_and_apply(bool manual, ProgressCallback cb, const std::atomic<bool> *cancel) {
    Config cfg;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        cfg = config_;
    }

    Status st;
    st.phase = Phase::Checking;
    st.message = "正在检查更新…";
    emit(st, cb);

    Version cur_ver;
    if (!Version::parse(cfg.current_version, cfg.current_build, cur_ver)) {
        st.phase = Phase::Error;
        st.error = "当前应用版本号格式无效";
        st.message = st.error;
        emit(st, cb);
        return st;
    }

    const std::string ca_bundle = resolve_ca_bundle();
    std::string body, err;
    const std::string fallback_url = cfg.fallback_manifest_url;
    if (!http_get_text(cfg, ca_bundle, cfg.manifest_url, body, err, cancel)) {
        ota_log(cfg.state_dir, "manifest primary failed (" + cfg.manifest_url + "): " + err);
        const bool cancelled = cancel && cancel->load();
        if (!cancelled && !fallback_url.empty() && fallback_url != cfg.manifest_url) {
            body.clear();
            std::string fallback_err;
            ota_log(cfg.state_dir, "manifest fallback -> " + fallback_url);
            if (!http_get_text(cfg, ca_bundle, fallback_url, body, fallback_err, cancel)) {
                ota_log(cfg.state_dir, "manifest fallback failed: " + fallback_err);
                st.phase = Phase::Error;
                st.error = err;
                st.message = err;
                emit(st, cb);
                return st;
            }
            err.clear();
        } else {
            st.phase = Phase::Error;
            st.error = err;
            st.message = err;
            emit(st, cb);
            return st;
        }
    }

    Manifest manifest;
    if (!parse_manifest(body, cfg.allow_insecure_http_for_tests, manifest, err)) {
        st.phase = Phase::Error;
        st.error = err;
        st.message = err;
        emit(st, cb);
        return st;
    }

    Version remote_ver;
    Version::parse(manifest.version, manifest.build, remote_ver);
    st.target_version = manifest.version;
    st.target_build = manifest.build;

    if (!manifest.min_version.empty()) {
        Version min_v;
        if (Version::parse(manifest.min_version, 0, min_v) &&
            Version{cur_ver.major, cur_ver.minor, cur_ver.patch, 0} < min_v) {
            st.phase = Phase::Error;
            st.error = "当前版本过旧，需要手动升级至 v" + manifest.min_version + " 以上";
            st.message = st.error;
            emit(st, cb);
            return st;
        }
    }

    if (remote_ver <= cur_ver) {
        st.phase = Phase::UpToDate;
        st.message = "已是最新版本 v" + cfg.current_version + " (b" + std::to_string(cfg.current_build) + ")";
        emit(st, cb);
        return st;
    }

    State state = load_state();
    if (!manual && state.failed_version == manifest.version && state.failed_build == manifest.build) {
        st.phase = Phase::UpToDate;
        st.message = "已跳过上次启动异常的版本 v" + manifest.version + "（可在设置中手动重试）";
        emit(st, cb);
        return st;
    }

    // Determine which artifacts actually changed compared to local SD files.
    struct PendingArtifact {
        Artifact artifact;
        std::string staged_path;
        std::string target_path;
    };
    std::vector<PendingArtifact> to_install;
    uint64_t total_download_bytes = 0;
    const std::string stage_dir = cfg.state_dir + "/ota/staging/" +
                                  manifest.version + "-b" + std::to_string(manifest.build);

    for (const auto &a : manifest.artifacts) {
        const std::string target = resolve_sd_path(a.path);
        uint64_t existing_size = 0;
        const std::string existing_hash = sha256_file(target, &existing_size);
        if (!existing_hash.empty() && existing_size == a.bytes && existing_hash == a.sha256)
            continue;
        to_install.push_back({a, stage_dir + "/" + a.id + ".part", target});
        total_download_bytes += a.bytes;
    }

    if (to_install.empty()) {
        st.phase = Phase::UpToDate;
        st.message = "本地文件已与 v" + manifest.version + " 一致";
        emit(st, cb);
        return st;
    }

    // Clean any stale staging directory before downloading.
    {
        std::error_code ec;
        std::filesystem::remove_all(stage_dir, ec);
        ensure_directory_path(stage_dir);
    }
    ota_log(cfg.state_dir,
            "start update v" + cfg.current_version + "-b" + std::to_string(cfg.current_build) +
                " -> v" + manifest.version + "-b" + std::to_string(manifest.build) +
                " files=" + std::to_string(to_install.size()),
            true);

    // Phase 1: Download & streaming-hash every changed artifact into staging.
    uint64_t completed_before = 0;
    st.bytes_total = total_download_bytes;
    for (const auto &item : to_install) {
        if (cancel && cancel->load()) {
            std::error_code ec;
            std::filesystem::remove_all(stage_dir, ec);
            st.phase = Phase::Error;
            st.error = "更新已取消";
            st.message = st.error;
            emit(st, cb);
            return st;
        }
        st.phase = Phase::Downloading;
        st.current_file = item.artifact.id;
        st.message = "正在下载 v" + manifest.version + " (" + item.artifact.id + ")…";
        emit(st, cb);

        int last_pct = -1;
        auto dl = http_download_and_hash(
            cfg, ca_bundle, item.artifact.url, item.staged_path, item.artifact.bytes,
            [&](uint64_t file_done) {
                const uint64_t done = completed_before + file_done;
                const int pct = total_download_bytes > 0
                                    ? static_cast<int>((done * 100ULL) / total_download_bytes)
                                    : 100;
                if (pct != last_pct) {
                    last_pct = pct;
                    st.bytes_done = done;
                    st.percent = std::clamp(pct, 0, 100);
                    st.message = "正在自动更新 v" + manifest.version + " (" +
                                 std::to_string(st.percent) + "%)";
                    emit(st, cb);
                }
            },
            cancel);

        if (!dl.ok) {
            std::error_code ec;
            std::filesystem::remove_all(stage_dir, ec);
            st.phase = Phase::Error;
            st.error = dl.error;
            st.message = dl.error;
            emit(st, cb);
            return st;
        }
        if (dl.bytes != item.artifact.bytes || dl.sha256 != item.artifact.sha256) {
            std::error_code ec;
            std::filesystem::remove_all(stage_dir, ec);
            st.phase = Phase::Error;
            st.error = "下载校验失败（SHA-256 或长度不匹配）：" + item.artifact.id;
            st.message = st.error;
            emit(st, cb);
            return st;
        }
        completed_before += item.artifact.bytes;
    }

    // Phase 2: Full post-download verification (size + SHA-256 + binary magic).
    st.phase = Phase::Verifying;
    st.percent = 100;
    st.message = "正在校验更新包完整性…";
    emit(st, cb);
    for (const auto &item : to_install) {
        std::string verr;
        if (!validate_staged_artifact(item.artifact, item.staged_path, verr)) {
            std::error_code ec;
            std::filesystem::remove_all(stage_dir, ec);
            st.phase = Phase::Error;
            st.error = verr;
            st.message = verr;
            emit(st, cb);
            return st;
        }
    }

    // Phase 3: Transactional install with .bak preservation and mid-commit rollback.
    st.phase = Phase::Installing;
    st.message = "正在原子安装 v" + manifest.version + "…";
    emit(st, cb);

    struct Committed {
        std::string rel_path;
        std::string target_path;
        bool had_existing = false;
    };
    std::vector<Committed> committed;
    bool relaunch_needed = false;
    bool reboot_needed = false;

    bool touches_nro = false;
    for (const auto &item : to_install)
        if (ends_with(item.artifact.path, ".nro")) touches_nro = true;

    std::string install_error;
    {
        ScopedRomfsRelease romfs_guard(cfg.state_dir, touches_nro);
        try {
            for (const auto &item : to_install) {
                bool had_existing = false;
                ota_log(cfg.state_dir, "install " + item.artifact.id + " -> " + item.target_path);
                replace_keeping_backup(item.staged_path, item.target_path, had_existing, cfg.state_dir);
                committed.push_back({item.artifact.path, item.target_path, had_existing});
                relaunch_needed = relaunch_needed || item.artifact.relaunch;
                reboot_needed = reboot_needed || item.artifact.reboot_required;
            }
            ota_log(cfg.state_dir, "install_all_ok");
        } catch (const std::exception &e) {
            install_error = e.what();
            ota_log(cfg.state_dir, "install_failed: " + install_error);
            // Roll back every file already replaced in reverse order while romfs is still released.
            for (auto it = committed.rbegin(); it != committed.rend(); ++it) {
                if (file_exists_stat(it->target_path))
                    std::remove(it->target_path.c_str());
                if (it->had_existing) {
                    const std::string bak = it->target_path + ".bak";
                    if (file_exists_stat(bak)) {
                        if (std::rename(bak.c_str(), it->target_path.c_str()) != 0) {
                            std::string dummy;
                            if (copy_file_synced(bak, it->target_path, dummy))
                                std::remove(bak.c_str());
                        }
                    }
                }
            }
        }
    }
    if (!install_error.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(stage_dir, ec);
        st.phase = Phase::Error;
        st.error = std::string("安装更新失败，已自动回滚：") + install_error;
        st.message = st.error;
        emit(st, cb);
        return st;
    }

    // Clean staging directory and record pending boot verification state.
    {
        std::error_code ec;
        std::filesystem::remove_all(stage_dir, ec);
    }

    State next_state = state;
    next_state.previous_version = cfg.current_version;
    next_state.previous_build = cfg.current_build;
    next_state.pending_version = manifest.version;
    next_state.pending_build = manifest.build;
    next_state.boot_attempts = 0;
    next_state.failed_version.clear();
    next_state.failed_build = 0;
    next_state.applied_files.clear();
    next_state.created_files.clear();
    for (const auto &c : committed) {
        if (c.had_existing)
            next_state.applied_files.push_back(c.rel_path);
        else
            next_state.created_files.push_back(c.rel_path);
    }
    try {
        save_state(next_state);
    } catch (...) {
    }

    st.relaunch_needed = relaunch_needed;
    st.reboot_needed = reboot_needed;
    if (relaunch_needed) {
        st.phase = Phase::ReadyToRelaunch;
        st.message = reboot_needed
                         ? "更新 v" + manifest.version + " 已安装（后台服务需重启主机生效），正在重启应用…"
                         : "更新 v" + manifest.version + " 已安装，正在自动重启…";
    } else if (reboot_needed) {
        st.phase = Phase::InstalledNeedsReboot;
        st.message = "后台服务更新 v" + manifest.version + " 已安装，重启 Switch 后生效";
    } else {
        st.phase = Phase::UpToDate;
        st.message = "更新 v" + manifest.version + " 已安装完成";
    }
    emit(st, cb);
    return st;
}

} // namespace netease::ota
