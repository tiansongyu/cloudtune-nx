/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "engine.hpp"
#include "../airplay/diagnostics.hpp"
#include "audio_decoder.hpp"
#include "netease/accounts.hpp"
#include "netease/api.hpp"
#include "netease/crypto.hpp"
#include "netease/storage.hpp"
#include "pcm_stream.hpp"
#include <curl/curl.h>
#ifdef __SWITCH__
#include <malloc.h>
#include <switch.h>
#else
#include <SDL2/SDL.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <random>
#include <string_view>
#include <thread>
#include <vector>

namespace netease::playback {
namespace {
constexpr size_t FramesPerBuffer = 2048, CommandCapacity = 32;
constexpr uint32_t SampleRate = 48000, ExternalBegin = 100, ExternalEnd = 101, ExternalFlush = 102;
constexpr uint64_t MaxDownloadBytes = 512u * 1024u * 1024u, RetainedCacheBytes = MaxDownloadBytes;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct QueueTrack { uint64_t id; uint32_t duration_ms; std::string title, artist, url; };

template <size_t N> void copyText(char (&dst)[N], const char *src) {
    std::snprintf(dst, N, "%s", src ? src : "");
    size_t len = std::strlen(dst);
    if (len == N - 1) {
        size_t s = len;
        while (s && (static_cast<unsigned char>(dst[s - 1]) & 0xC0) == 0x80) --s;
        if (s) {
            unsigned char lead = dst[s - 1];
            size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
            if (len - (s - 1) < need) dst[s - 1] = 0;
        }
    }
}

void appendCappedLog(const std::string &path, size_t cap, const char *line) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (FILE *f = std::fopen(path.c_str(), !ec && sz > cap ? "wb" : "ab")) {
        std::fputs(line, f);
        std::fclose(f);
    }
}

class AudioSink {
  public:
    bool (*can_start_work)() = nullptr;
    ~AudioSink() { close(); }
    bool open() {
        if (active_) return true;
        error_ = 0;
        if (can_start_work && !can_start_work()) { error_ = UINT32_MAX; return false; }
#ifdef __SWITCH__
        if (R_FAILED(error_ = audoutInitialize())) return false;
        active_ = true;
        storage_ = memalign(0x1000, buffers_.size() * 0x2000);
        if (!storage_) { error_ = UINT32_MAX; close(); return false; }
        for (size_t i = 0; i < buffers_.size(); ++i) {
            buffers_[i] = {};
            buffers_[i].buffer = static_cast<uint8_t *>(storage_) + i * 0x2000;
            buffers_[i].buffer_size = 0x2000;
        }
        if (R_FAILED(error_ = audoutStartAudioOut())) { close(); return false; }
#else
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) return false;
        SDL_AudioSpec wanted{SampleRate, AUDIO_S16SYS, 2, 0, FramesPerBuffer, 0, 0, nullptr, nullptr};
        device_ = SDL_OpenAudioDevice(nullptr, 0, &wanted, nullptr, 0);
        if (!device_) { SDL_QuitSubSystem(SDL_INIT_AUDIO); return false; }
        active_ = true;
        SDL_PauseAudioDevice(device_, 0);
#endif
        return true;
    }
    void close() {
#ifdef __SWITCH__
        if (active_) { audoutStopAudioOut(); audoutExit(); }
        std::free(storage_); storage_ = nullptr;
        buffers_.fill({}); busy_.fill(false);
#else
        if (device_) { SDL_CloseAudioDevice(device_); SDL_QuitSubSystem(SDL_INIT_AUDIO); }
        device_ = 0;
#endif
        active_ = false;
    }
    bool canWrite() {
        if (!active_) return false;
#ifdef __SWITCH__
        AudioOutBuffer *rel = nullptr; u32 count = 0;
        const bool full = std::all_of(busy_.begin(), busy_.end(), [](bool v) { return v; });
        error_ = full ? audoutWaitPlayFinish(&rel, &count, 10000000)
                      : audoutGetReleasedAudioOutBuffer(&rel, &count);
        if (error_ == KERNELRESULT(TimedOut)) { error_ = 0; return false; }
        if (R_FAILED(error_)) return false;
        for (; rel; rel = rel->next)
            for (size_t i = 0; i < buffers_.size(); ++i)
                if (&buffers_[i] == rel) busy_[i] = false;
        return std::find(busy_.begin(), busy_.end(), false) != busy_.end();
#else
        if (SDL_GetAudioDeviceStatus(device_) != SDL_AUDIO_PLAYING) { error_ = 1; return false; }
        return SDL_GetQueuedAudioSize(device_) < FramesPerBuffer * 4 * 3;
#endif
    }
    bool write(const int16_t *data, size_t frames) {
#ifdef __SWITCH__
        for (size_t i = 0; i < buffers_.size(); ++i)
            if (!busy_[i]) {
                auto &b = buffers_[i];
                b.next = nullptr; b.data_offset = 0; b.data_size = frames * 4;
                std::memcpy(b.buffer, data, b.data_size);
                armDCacheFlush(b.buffer, b.data_size);
                if (R_FAILED(error_ = audoutAppendAudioOutBuffer(&b))) return false;
                busy_[i] = true;
                return true;
            }
        return false;
#else
        error_ = SDL_QueueAudio(device_, data, static_cast<uint32_t>(frames * 4)) == 0 ? 0 : 1;
        return !error_;
#endif
    }
    uint32_t queuedMs() const {
#ifdef __SWITCH__
        uint64_t frames = 0;
        for (size_t i = 0; i < buffers_.size(); ++i) if (busy_[i]) frames += buffers_[i].data_size / 4;
        return static_cast<uint32_t>(frames * 1000 / SampleRate);
#else
        return device_ ? SDL_GetQueuedAudioSize(device_) * 1000 / (SampleRate * 4) : 0;
#endif
    }
    bool isOpen() const { return active_; }
    uint32_t error() const { return error_; }

  private:
    bool active_ = false;
    uint32_t error_ = 0;
#ifdef __SWITCH__
    std::array<AudioOutBuffer, 12> buffers_{};
    std::array<bool, 12> busy_{};
    void *storage_ = nullptr;
#else
    SDL_AudioDeviceID device_ = 0;
#endif
};
} // namespace

struct Engine::Impl {
    explicit Impl(EngineConfig c) : config(std::move(c)), rng(std::random_device{}()) {
        sink.can_start_work = config.can_start_work;
        commands.reserve(CommandCapacity + 1);
        snapshot.version = NCM_PROTOCOL_VERSION;
        snapshot.volume_permille = NCM_VOLUME_DEFAULT;
        snapshot.queue_index = UINT32_MAX;
        copyText(snapshot.message, "Ready");
    }
    EngineConfig config;
    std::string airplayOutputLog = config.directory + "/airplay-output.log";
    mutable std::mutex mutex, cacheMutex, dataMutex;
    std::condition_variable cv, dataCv;
    NcmPlaybackStatus snapshot{}, suspendedMusic{};
    struct PendingCommand { uint32_t first = 0, second = 0; uint64_t ticket = 0; };
    std::vector<PendingCommand> commands;
    uint64_t clearRequested = 0, clearCompleted = 0;
    std::vector<QueueTrack> queue;
    std::thread worker, downloader;
    std::atomic<bool> running{false}, interrupt{false}, downloadCancel{false}, downloadDone{true};
    std::atomic<uint64_t> downloaded{0};
    std::atomic<long> downloadError{0};
    std::atomic<int> cacheError{0};
    std::atomic<uint32_t> externalGain{1000};
    AudioSink sink;
    std::mt19937 rng;
    AudioDecoder decoder;
    FILE *input = nullptr;
    const char *cacheOperation = "open";
    uint32_t cacheResult = 0, seekBase = 0, failures = 0, recoveryPosition = 0;
    uint64_t cursor = 0, producedFrames = 0, externalFrames = 0;
    unsigned outputAttempts = 0;
    bool decoderOpen = false, paused = false, preview = false, managedCache = false, diagnostics = false;
    bool havePair = false, reachedEnd = false, externalMode = false, externalPaused = false;
    bool resumeMusic = false, recoveringOutput = false, cacheWritePending = false, cacheLastWrite = false;
    std::string currentPath, activeQuality = "standard", activeSession;
    Clock::time_point nextDiagnostic{}, nextOutputRetry{}, healthyOutputSince{};
    std::array<int16_t, 8192> decoded{};
    size_t decodedCount = 0, decodedPosition = 0;
    int16_t leftA = 0, rightA = 0, leftB = 0, rightB = 0;
    double phase = 0;
    PcmStream external;

    const char *playingMessage() const { return paused ? "Paused" : preview ? "Playing preview / 试听" : "Playing"; }
    Json settings() const {
        try {
            auto v = Json::parse(storage::read_file(config.directory + "/settings.json"), nullptr, false);
            return v.is_object() ? v : Json::object();
        } catch (...) { return Json::object(); }
    }
    std::string settingStr(const Json &j, const char *k, const char *def = "") const {
        return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string(def);
    }
    std::string cacheIdentity() const {
        auto tok = session_auth_cookie(activeSession, "MUSIC_U");
        return crypto::md5((tok.empty() ? "anonymous" : tok) + "\n" + activeQuality);
    }
    void diagnostic(const char *ev, const int16_t *pcm = nullptr, size_t frames = 0) {
        if (!diagnostics) return;
        const auto now = Clock::now();
        if (!pcm && now < nextDiagnostic) return;
        nextDiagnostic = now + 3s;
        int lo = 0, hi = 0;
        if (frames) { auto [a, b] = std::minmax_element(pcm, pcm + frames * 2); lo = *a; hi = *b; }
        const auto s = getStatus();
        char line[256];
        std::snprintf(line, sizeof(line),
            "%s id=%llu state=%u codec=%s rate=%u produced=%llu queued_ms=%u pos=%u input=%llu done=%d curl=%ld audout=%08x pcm=%d..%d\n",
            ev, (unsigned long long)s.track_id, s.state, decoder.format(), decoder.sample_rate(),
            (unsigned long long)producedFrames, sink.queuedMs(), s.position_ms,
            (unsigned long long)downloaded.load(), downloadDone.load(), downloadError.load(), sink.error(), lo, hi);
        appendCappedLog(config.directory + "/audio.log", 256 * 1024, line);
    }
    void pruneCache() {
        struct Entry { std::filesystem::path path; std::filesystem::file_time_type time; uint64_t bytes; };
        constexpr size_t Batch = 256;
        std::vector<Entry> files;
        files.reserve(Batch);
        auto older = [](const Entry &a, const Entry &b) { return a.time < b.time; };
        while (running && !interrupt) {
            files.clear();
            uint64_t total = 0;
            std::error_code ec;
            auto dir = std::filesystem::directory_iterator(config.directory + "/cache", ec);
            if (ec) return;
            for (const auto &it : dir) {
                const auto ext = it.path().extension();
                if ((ext != ".mp3" && ext != ".audio") || it.path() == currentPath) continue;
                uint64_t sz = it.file_size(ec);
                if (ec) { ec.clear(); continue; }
                auto tm = it.last_write_time(ec);
                if (ec) { ec.clear(); continue; }
                total += sz;
                if (!running || interrupt) return;
                if (files.size() < Batch) {
                    files.push_back({it.path(), tm, sz});
                    std::push_heap(files.begin(), files.end(), older);
                } else if (tm < files.front().time) {
                    std::pop_heap(files.begin(), files.end(), older);
                    files.back() = {it.path(), tm, sz};
                    std::push_heap(files.begin(), files.end(), older);
                }
            }
            if (total <= RetainedCacheBytes) return;
            std::sort_heap(files.begin(), files.end(), older);
            bool removed = false;
            for (const auto &it : files) {
                if (total <= RetainedCacheBytes) break;
                if (std::filesystem::remove(it.path, ec)) {
                    removed = true; total -= it.bytes;
                    std::filesystem::remove(it.path.string() + ".complete", ec);
                }
            }
            if (!removed) return;
        }
    }
    void state(uint32_t value, const char *msg, uint32_t err = 0) {
        std::lock_guard<std::mutex> lock(mutex);
        snapshot.state = value; snapshot.error_code = err; copyText(snapshot.message, msg);
    }
    void cacheFailure(const char *op) {
        if (cacheError) return;
        const int err = errno ? errno : EIO;
        cacheOperation = op;
#ifdef __SWITCH__
        cacheResult = err == EIO ? fsdevGetLastResult() : 0;
#else
        cacheResult = 0;
#endif
        cacheError = err;
        dataCv.notify_all();
    }
    void invalidateCache() {
        if (managedCache) std::remove((currentPath + ".complete").c_str());
    }
    void reportCacheFailure() {
        closeTrack(); invalidateCache();
        char msg[96], line[104];
        std::snprintf(msg, sizeof(msg), "SD cache %s: errno=%d fs=%08X", cacheOperation, cacheError.load(), cacheResult);
        std::snprintf(line, sizeof(line), "%s\n", msg);
        appendCappedLog(config.directory + "/cache-errors.log", 64 * 1024, line);
        state(NcmPlayback_Error, msg, 3);
    }
    void closeTrack(bool keepOutput = false) {
        recoveringOutput = false; outputAttempts = 0; healthyOutputSince = {};
        downloadCancel = true; dataCv.notify_all();
        if (downloader.joinable()) downloader.join();
        decoder.close(); decoderOpen = false;
        if (input) std::fclose(input);
        input = nullptr;
        if (!keepOutput) sink.close();
        havePair = reachedEnd = false;
        cacheWritePending = cacheLastWrite = false;
        decodedCount = decodedPosition = 0; producedFrames = cursor = 0; phase = 0; seekBase = 0;
        if (config.release_unused_memory) config.release_unused_memory();
    }
    void waitData(uint64_t target) {
        std::unique_lock<std::mutex> lk(dataMutex);
        dataCv.wait_for(lk, 10ms, [&] {
            return !running || interrupt || cacheError || downloadDone || downloaded.load() >= target;
        });
    }
    static size_t writeDownload(char *data, size_t size, size_t count, void *ctx) {
        auto *self = static_cast<Impl *>(ctx);
        if (size && count > MaxDownloadBytes / size) return 0;
        const size_t bytes = size * count;
        if (self->downloadCancel || self->interrupt || !self->running || self->cacheError ||
            self->downloaded + bytes > MaxDownloadBytes)
            return 0;
        std::lock_guard<std::mutex> lock(self->cacheMutex);
        if (self->cacheError) return 0;
        errno = 0;
        if (!self->cacheLastWrite &&
            std::fseek(self->input, static_cast<long>(self->downloaded.load()), SEEK_SET) != 0) {
            self->cacheFailure("seek"); return 0;
        }
        const size_t written = std::fwrite(data, 1, bytes, self->input);
        if (written != bytes) { self->cacheFailure("write"); return 0; }
        self->cacheLastWrite = true;
        self->cacheWritePending = true;
        self->downloaded.fetch_add(written);
        self->dataCv.notify_all();
        return written;
    }
    static int progress(void *ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        auto *s = static_cast<Impl *>(ctx);
        return s->downloadCancel || s->interrupt || !s->running || s->cacheError;
    }
    void fetch(std::string url, std::string path) {
        CURL *curl = curl_easy_init();
        if (!curl) { downloadError = CURLE_OUT_OF_MEMORY; downloadDone = true; dataCv.notify_all(); return; }
        std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> owner(curl, curl_easy_cleanup);
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "CloudTuneNX/0.1");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeDownload);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
        if (!config.ca_bundle.empty()) curl_easy_setopt(curl, CURLOPT_CAINFO, config.ca_bundle.c_str());
        if (auto px = settingStr(settings(), "proxy"); !px.empty()) curl_easy_setopt(curl, CURLOPT_PROXY, px.c_str());
        CURLcode rc = curl_easy_perform(curl);
        if (rc == CURLE_OK) {
            std::lock_guard<std::mutex> lock(cacheMutex);
            errno = 0;
            if (std::fflush(input) != 0) cacheFailure("flush");
            else if (::fsync(::fileno(input)) != 0 && errno != EINVAL && errno != ENOSYS) cacheFailure("sync");
            if (cacheError) rc = CURLE_WRITE_ERROR;
        }
        if (rc == CURLE_OK && !cacheError && !downloadCancel && !interrupt && running)
            if (FILE *m = std::fopen((path + ".complete").c_str(), "wb")) std::fclose(m);
        downloadError = rc;
        downloadDone = true;
        dataCv.notify_all();
    }
    void startFetch(const std::string &url) {
        if (config.can_start_work && !config.can_start_work())
            throw std::runtime_error("System resources low; retry playback later");
        downloader = std::thread([this, url, path = currentPath] {
#ifdef __SWITCH__
            svcSetThreadPriority(CUR_THREAD_HANDLE, 55);
#endif
            try { fetch(url, path); }
            catch (...) { downloadError = CURLE_OUT_OF_MEMORY; downloadDone = true; dataCv.notify_all(); }
        });
    }
    static size_t readStream(void *ctx, void *dst, size_t bytes) {
        auto *s = static_cast<Impl *>(ctx);
        bool buffering = false;
        while (s->running && !s->interrupt && !s->downloadDone && !s->cacheError &&
               s->downloaded < s->cursor + bytes) {
            if (s->decoderOpen && !s->paused && !buffering) {
                s->state(NcmPlayback_Buffering, "Buffering audio"); buffering = true;
            }
            s->waitData(s->cursor + bytes);
        }
        if (!s->running || s->interrupt || s->cacheError) return 0;
        if (buffering) s->state(s->paused ? NcmPlayback_Paused : NcmPlayback_Playing, s->playingMessage());
        const uint64_t avail = s->downloaded > s->cursor ? s->downloaded - s->cursor : 0;
        const size_t count = static_cast<size_t>(std::min<uint64_t>(bytes, avail));
        if (!count) return 0;
        std::lock_guard<std::mutex> lock(s->cacheMutex);
        if (s->cacheError) return 0;
        errno = 0; clearerr(s->input);
        if (s->cacheWritePending) {
            if (std::fflush(s->input) != 0) { s->cacheFailure("flush"); return 0; }
            s->cacheWritePending = false;
        }
        if (std::fseek(s->input, static_cast<long>(s->cursor), SEEK_SET) != 0) { s->cacheFailure("seek"); return 0; }
        s->cacheLastWrite = false;
        const size_t got = std::fread(dst, 1, count, s->input);
        if (got != count) { s->cacheFailure("read"); return 0; }
        s->cursor += got;
        return got;
    }
    static bool seekStream(void *ctx, int64_t offset, AudioDecoder::Origin origin) {
        auto *s = static_cast<Impl *>(ctx);
        if (origin == AudioDecoder::Origin::End && !s->downloadDone) return false;
        const int64_t base = origin == AudioDecoder::Origin::Start ? 0
                           : origin == AudioDecoder::Origin::Current ? static_cast<int64_t>(s->cursor)
                           : static_cast<int64_t>(s->downloaded.load());
        if (base < 0 || static_cast<uint64_t>(base) > MaxDownloadBytes || offset < -base ||
            offset > static_cast<int64_t>(MaxDownloadBytes) - base)
            return false;
        const uint64_t target = static_cast<uint64_t>(base + offset);
        while (s->running && !s->interrupt && !s->downloadDone && !s->cacheError && s->downloaded < target)
            s->waitData(target);
        if (!s->running || s->interrupt || s->cacheError || target > s->downloaded) return false;
        s->cursor = target;
        return true;
    }
    static bool tellStream(void *ctx, int64_t *pos) { *pos = static_cast<Impl *>(ctx)->cursor; return true; }
    std::string resolveUrl(const QueueTrack &entry, bool force) {
        std::string url = entry.url;
        if (force || url.empty()) {
            ApiConfig c;
            c.ca_bundle = config.ca_bundle; c.timeout_seconds = 20; c.persist_cookies = false;
            c.proxy = settingStr(settings(), "proxy");
            ApiClient client(c);
            client.adopt_session(activeSession);
            auto resp = client.song_urls({entry.id}, activeQuality);
            if (resp.contains("data") && resp["data"].is_array())
                for (const auto &row : resp["data"])
                    if (row.contains("url") && row["url"].is_string()) {
                        preview = row.contains("freeTrialInfo") && row["freeTrialInfo"].is_object();
                        if (row.contains("time") && row["time"].is_number_unsigned()) {
                            const uint64_t dur = row["time"].get<uint64_t>();
                            if (dur && dur < UINT32_MAX) {
                                std::lock_guard<std::mutex> lock(mutex);
                                snapshot.duration_ms = static_cast<uint32_t>(dur);
                            }
                        }
                        url = row["url"].get<std::string>(); break;
                    }
        }
        if (url.rfind("http://", 0) == 0) url.replace(0, 7, "https://");
        return url;
    }
    void waitInitialDownload() {
        constexpr uint64_t kPrebufferBytes = 65536; // 64 KiB: 2x runway while preserving fast progressive start
        while (running && !interrupt && !cacheError && !downloadDone && downloaded < kPrebufferBytes)
            waitData(kPrebufferBytes);
    }
    bool beginTrack(uint32_t index, bool retryInvalidCache = true, bool keepOutput = false) {
        closeTrack(keepOutput);
        if (index >= queue.size()) return false;
        auto &entry = queue[index];
        paused = preview = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            snapshot.queue_index = index; snapshot.track_id = entry.id;
            snapshot.duration_ms = entry.duration_ms; snapshot.position_ms = 0;
            copyText(snapshot.title, entry.title.c_str()); copyText(snapshot.artist, entry.artist.c_str());
        }
        state(NcmPlayback_Buffering, "Connecting");
        std::string url = entry.url;
        activeQuality = settingStr(settings(), "quality", "standard");
        if (activeQuality == "extreme") activeQuality = "exhigh";
        static constexpr const char *kQualities[] = {
            "standard", "higher", "exhigh", "lossless", "hires", "jyeffect", "sky", "jymaster"};
        if (std::find(std::begin(kQualities), std::end(kQualities), activeQuality) == std::end(kQualities))
            activeQuality = "standard";
        const bool explicitLocal = url.rfind("sdmc:/", 0) == 0 || url.rfind("/", 0) == 0;
        const std::string base = config.directory + "/cache/" + std::to_string(entry.id) + "-" + cacheIdentity();
        std::string cachePath = base + ".audio";
        if (!std::filesystem::exists(cachePath + ".complete") &&
            std::filesystem::is_regular_file(base + ".mp3") &&
            std::filesystem::exists(base + ".mp3.complete"))
            cachePath = base + ".mp3";
        const bool cacheHit = !explicitLocal && std::filesystem::exists(cachePath + ".complete") &&
                              std::filesystem::is_regular_file(cachePath);
        try { url = cacheHit ? cachePath : resolveUrl(entry, false); }
        catch (const std::exception &e) { state(NcmPlayback_Error, e.what(), 1); return false; }
        const bool local = cacheHit || url.rfind("sdmc:/", 0) == 0 || url.rfind("/", 0) == 0;
        if (!local && url.rfind("https://", 0) != 0) {
            state(NcmPlayback_Error, "Track unavailable or requires membership", 2); return false;
        }
        currentPath = local ? url : cachePath;
        managedCache = !explicitLocal;
        cacheError = 0; cacheResult = 0;
        downloadCancel = false; downloadError = 0; downloaded = 0; downloadDone = local;
        if (local) {
            std::error_code ec;
            downloaded = std::filesystem::file_size(currentPath, ec);
            if (ec || downloaded > MaxDownloadBytes) {
                state(NcmPlayback_Error, ec ? "Cached audio is missing" : "Audio exceeds 512 MiB limit", 3);
                return false;
            }
        } else {
            pruneCache();
            if (std::remove((currentPath + ".complete").c_str()) != 0 && errno != ENOENT) {
                state(NcmPlayback_Error, "Cannot replace SD audio cache marker", 3); return false;
            }
        }
        input = std::fopen(currentPath.c_str(), local ? "rb" : "w+b");
        if (!input) { cacheFailure("open"); reportCacheFailure(); return false; }
        if (!local) startFetch(url);
        waitInitialDownload();
        if (!running || interrupt) return false;
        if (cacheError) { reportCacheFailure(); return false; }
        if (downloadDone && downloadError && !local && downloadError != CURLE_WRITE_ERROR &&
            downloadError != CURLE_OUT_OF_MEMORY) {
            if (downloader.joinable()) downloader.join();
            try {
                url = resolveUrl(entry, true);
                if (url.rfind("https://", 0) != 0) throw std::runtime_error("No playable URL");
                entry.url.assign(url, 0, sizeof(NcmQueueEntry::url) - 1);
                std::fclose(input); input = nullptr;
                downloadDone = false; downloaded = 0; downloadError = 0;
                input = std::fopen(currentPath.c_str(), "w+b");
                if (!input) { cacheFailure("open"); reportCacheFailure(); return false; }
                startFetch(url);
                waitInitialDownload();
            } catch (const std::exception &e) { state(NcmPlayback_Error, e.what(), 4); return false; }
        }
        if (!running || interrupt) return false;
        if (cacheError) { reportCacheFailure(); return false; }
        if (downloadDone && downloader.joinable()) downloader.join();
        bool opened = decoder.open(readStream, seekStream, tellStream, this);
        if (!opened && decoder.resource_limited() && downloader.joinable() && !cacheError) {
            state(NcmPlayback_Buffering, "Memory low; finishing audio download");
            while (running && !interrupt && !cacheError && !downloadDone) waitData(UINT64_MAX);
            if (!running || interrupt) return false;
            if (!cacheError && !downloadError) {
                downloader.join(); cursor = 0;
                opened = decoder.open(readStream, seekStream, tellStream, this);
            }
        }
        if (!opened && decoder.resource_limited() && keepOutput && sink.isOpen() && !cacheError &&
            !downloadError && running && !interrupt) {
            const auto deadline = Clock::now() + 5s;
            while (running && !interrupt && sink.queuedMs() && !sink.error() && Clock::now() < deadline) {
                sink.canWrite(); std::this_thread::sleep_for(4ms);
            }
            sink.close();
            if (!running || interrupt) return false;
            cursor = 0;
            opened = decoder.open(readStream, seekStream, tellStream, this);
        }
        if (cacheError) { reportCacheFailure(); return false; }
        if (!opened) {
            const bool lim = decoder.resource_limited();
            closeTrack();
            if (!lim) invalidateCache();
            if (cacheHit && !lim && retryInvalidCache && running && !interrupt)
                return beginTrack(index, false);
            state(NcmPlayback_Error, lim ? "Audio exceeds decoder memory budget"
                                         : downloadError ? "Audio download failed"
                                                         : "Unsupported or damaged MP3/FLAC/AAC",
                  lim ? 10 : 5);
            return false;
        }
        decoderOpen = true;
        if (downloadDone && downloader.joinable()) downloader.join();
        const bool outputReady = sink.open();
        if (decoder.frames()) {
            const uint64_t dur = decoder.frames() * 1000 / decoder.sample_rate();
            if (dur && dur < UINT32_MAX) {
                std::lock_guard<std::mutex> lock(mutex);
                if (snapshot.duration_ms > dur + 2000) preview = true;
                snapshot.duration_ms = static_cast<uint32_t>(dur);
            }
        }
        if (!outputReady) { recoverOutput(); return true; }
        state(NcmPlayback_Playing, playingMessage());
        nextDiagnostic = {};
        diagnostic("start");
        return true;
    }
    bool readSample(int16_t &left, int16_t &right) {
        if (decodedPosition >= decodedCount) {
            decodedCount = decoder.read(decoded.data(), 4096);
            decodedPosition = 0;
            if (!decodedCount) return false;
        }
        const unsigned ch = decoder.channels();
        left = decoded[decodedPosition * ch];
        right = ch == 2 ? decoded[decodedPosition * 2 + 1] : left;
        ++decodedPosition;
        return true;
    }
    static int16_t scaleSample(int16_t sample, uint32_t volume) {
        const int32_t scaled = (int32_t(sample) * int32_t(volume)) / 1000;
        return static_cast<int16_t>(std::clamp<int32_t>(scaled, -32768, 32767));
    }
    size_t render(int16_t *out, size_t requested, uint32_t volume) {
        const uint32_t rate = decoder.sample_rate();
        if (rate == SampleRate && !havePair && phase == 0.0) {
            const unsigned ch = decoder.channels();
            size_t produced = 0;
            while (produced < requested) {
                if (decodedPosition >= decodedCount) {
                    decodedCount = decoder.read(decoded.data(), 4096);
                    decodedPosition = 0;
                    if (!decodedCount) break;
                }
                const size_t n = std::min(requested - produced, decodedCount - decodedPosition);
                const int16_t *src = decoded.data() + decodedPosition * ch;
                int16_t *dst = out + produced * 2;
                if (ch == 2) {
                    if (volume == 1000) std::memcpy(dst, src, n * 4);
                    else for (size_t i = 0; i < n * 2; ++i)
                        dst[i] = scaleSample(src[i], volume);
                } else {
                    for (size_t i = 0; i < n; ++i) {
                        const int16_t s = scaleSample(src[i], volume);
                        dst[i * 2] = dst[i * 2 + 1] = s;
                    }
                }
                decodedPosition += n;
                produced += n;
            }
            return produced;
        }
        if (!havePair) {
            if (!readSample(leftA, rightA)) return 0;
            if (!readSample(leftB, rightB)) { leftB = leftA; rightB = rightA; reachedEnd = true; }
            havePair = true;
        }
        size_t produced = 0;
        const double ratio = static_cast<double>(rate) / SampleRate;
        const double scale = static_cast<double>(volume) / 1000.0;
        while (produced < requested) {
            const double l = (leftA + (leftB - leftA) * phase) * scale;
            const double r = (rightA + (rightB - rightA) * phase) * scale;
            out[produced * 2] = static_cast<int16_t>(std::clamp<double>(l, -32768.0, 32767.0));
            out[produced * 2 + 1] = static_cast<int16_t>(std::clamp<double>(r, -32768.0, 32767.0));
            ++produced; phase += ratio;
            while (phase >= 1.0) {
                phase -= 1.0;
                if (reachedEnd) { havePair = false; return produced; }
                leftA = leftB; rightA = rightB;
                if (!readSample(leftB, rightB)) reachedEnd = true;
            }
        }
        return produced;
    }
    bool failQueueLoad(const char *msg) {
        closeTrack(); queue.clear();
        { std::lock_guard<std::mutex> lock(mutex); snapshot.queue_count = 0; }
        state(NcmPlayback_Error, msg, 7);
        return false;
    }
    bool loadQueue(uint32_t index) {
        std::string session;
        try {
            ApiConfig sc; sc.persist_cookies = false;
            ApiClient canonical(sc);
            canonical.adopt_session(AccountStore::playback_cookies(config.directory));
            session = canonical.session_cookies();
        } catch (...) { return failQueueLoad("Saved accounts unavailable; open app to recover"); }
        FILE *file = std::fopen((config.directory + "/queue.nsq").c_str(), "rb");
        if (!file && errno == ENOENT) file = std::fopen((config.directory + "/queue.nsq.bak").c_str(), "rb");
        if (!file) return failQueueLoad("No queue; select a song in the app");
        std::unique_ptr<FILE, decltype(&std::fclose)> owner(file, std::fclose);
        NcmQueueHeader hdr{};
        bool valid = std::fread(&hdr, sizeof(hdr), 1, file) == 1 &&
                     std::memcmp(hdr.magic, "NCMQUEUE", 8) == 0 && hdr.version == NCM_PROTOCOL_VERSION &&
                     hdr.count <= NCM_MAX_QUEUE && (!hdr.count || index < hdr.count);
        std::vector<QueueTrack> loaded;
        if (valid) {
            loaded.reserve(hdr.count);
            for (uint32_t i = 0; i < hdr.count; ++i) {
                NcmQueueEntry row{};
                if (std::fread(&row, sizeof(row), 1, file) != 1) { valid = false; break; }
                row.title[sizeof(row.title) - 1] = row.artist[sizeof(row.artist) - 1] = row.url[sizeof(row.url) - 1] = 0;
                loaded.push_back({row.id, row.duration_ms, row.title, row.artist, row.url});
            }
        }
        owner.reset();
        if (!valid) return failQueueLoad("Invalid playback queue");
        queue = std::move(loaded); activeSession = std::move(session); failures = 0;
        { std::lock_guard<std::mutex> lock(mutex); snapshot.queue_count = static_cast<uint32_t>(queue.size()); }
        if (queue.empty()) {
            closeTrack();
            std::lock_guard<std::mutex> lock(mutex);
            snapshot.queue_index = UINT32_MAX; snapshot.track_id = snapshot.position_ms = snapshot.duration_ms = snapshot.error_code = 0;
            snapshot.title[0] = snapshot.artist[0] = 0;
            snapshot.state = NcmPlayback_Stopped;
            copyText(snapshot.message, "Select a song in the app");
            return true;
        }
        return beginTrack(index, true, true);
    }
    bool advance(bool manual, bool previous = false, bool keepOutput = false) {
        auto s = getStatus();
        if (queue.empty()) return false;
        uint32_t idx = s.queue_index < queue.size() ? s.queue_index : 0;
        if (!manual && s.repeat == NcmRepeat_One) return beginTrack(idx, true, keepOutput);
        if (s.shuffle && queue.size() > 1)
            idx = (idx + std::uniform_int_distribution<uint32_t>(1, uint32_t(queue.size() - 1))(rng)) % queue.size();
        else if (previous) idx = idx ? idx - 1 : uint32_t(queue.size() - 1);
        else if (++idx >= queue.size()) {
            if (manual || s.repeat == NcmRepeat_All) idx = 0;
            else { closeTrack(); sink.close(); state(NcmPlayback_Stopped, "Queue finished"); return true; }
        }
        return beginTrack(idx, true, keepOutput);
    }
    NcmPlaybackStatus getStatus() const { std::lock_guard<std::mutex> lock(mutex); return snapshot; }
    bool seekDecoder(uint32_t target) {
        if (!decoder.seek(uint64_t(target) * decoder.sample_rate() / 1000)) return false;
        decodedCount = decodedPosition = 0; havePair = reachedEnd = false; phase = 0;
        seekBase = target; producedFrames = 0;
        if (recoveringOutput) recoveryPosition = target;
        std::lock_guard<std::mutex> lock(mutex); snapshot.position_ms = target;
        return true;
    }
    void pauseFailedOutput() {
        recoveringOutput = false; sink.close();
        if (externalMode) { externalPaused = true; external.pause(true); } else paused = true;
        state(NcmPlayback_Paused, "音频设备不可用，按播放重试", 6);
    }
    void recoverOutput() {
        if (externalMode) cloudtune::airplay::diagnostic(airplayOutputLog, "output-recovery", sink.error(), outputAttempts);
        recoveryPosition = getStatus().position_ms;
        sink.close(); healthyOutputSince = {};
        if (externalMode) external.pause(true);
        if (outputAttempts >= 3) { pauseFailedOutput(); return; }
        recoveringOutput = true; nextOutputRetry = Clock::now() + 250ms;
        state(NcmPlayback_Buffering, "正在恢复音频输出");
    }
    void retryOutput() {
        if (Clock::now() < nextOutputRetry) return;
        if (!sink.open()) {
            if (++outputAttempts >= 3) pauseFailedOutput();
            else nextOutputRetry = Clock::now() + 500ms;
            return;
        }
        ++outputAttempts;
        if (externalMode) {
            external.pause(false);
            externalFrames = uint64_t(recoveryPosition) * SampleRate / 1000;
        } else if (!seekDecoder(recoveryPosition)) {
            closeTrack(); resumeMusic = !queue.empty();
            state(NcmPlayback_Paused, "无法恢复播放位置，按播放重试", 6); return;
        }
        recoveringOutput = false; healthyOutputSince = Clock::now();
        state(NcmPlayback_Playing, externalMode ? "AirPlay receiving" : playingMessage());
    }
    void outputProgress() {
        if (healthyOutputSince != Clock::time_point{} && Clock::now() - healthyOutputSince >= 2s)
            outputAttempts = 0;
    }
    void endExternal() {
        if (!externalMode) return;
        recoveringOutput = false; outputAttempts = 0;
        sink.close(); externalMode = externalPaused = false;
        if (config.release_unused_memory) config.release_unused_memory();
        std::lock_guard<std::mutex> lock(mutex);
        const uint32_t vol = snapshot.volume_permille, rep = snapshot.repeat, shuf = snapshot.shuffle;
        snapshot = suspendedMusic;
        snapshot.volume_permille = vol; snapshot.repeat = rep; snapshot.shuffle = shuf;
        snapshot.state = queue.empty() ? NcmPlayback_Stopped : NcmPlayback_Paused;
        snapshot.error_code = 0;
        copyText(snapshot.message, "AirPlay ended; music paused");
        resumeMusic = !queue.empty();
    }
    void applyExternalOutputState() {
        external.pause(externalPaused);
        if (externalPaused) state(NcmPlayback_Paused, "AirPlay locally paused");
        else if (sink.open()) state(NcmPlayback_Playing, "AirPlay receiving");
        else recoverOutput();
    }
    bool processExternal(uint32_t cmd) {
        if (cmd == ExternalBegin) {
            if (!externalMode) suspendedMusic = getStatus();
            closeTrack(); externalMode = true; externalPaused = resumeMusic = false; externalFrames = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                snapshot.track_id = snapshot.position_ms = snapshot.duration_ms = 0;
                copyText(snapshot.title, "AirPlay 1"); copyText(snapshot.artist, "CloudTune NX");
            }
            const bool opened = sink.open();
            cloudtune::airplay::diagnostic(airplayOutputLog, "output-open", opened, sink.error());
            if (opened) state(NcmPlayback_Playing, "AirPlay receiving");
            else recoverOutput();
            return true;
        }
        if (cmd == ExternalEnd) { endExternal(); return true; }
        if (cmd == ExternalFlush) {
            if (externalMode) {
                recoveringOutput = false; outputAttempts = 0; sink.close(); externalFrames = 0;
                { std::lock_guard<std::mutex> lock(mutex); snapshot.position_ms = 0; }
                applyExternalOutputState();
            }
            return true;
        }
        if (!externalMode) return false;
        if (cmd == NcmCommand_PlayPause || cmd == NcmCommand_Play || cmd == NcmCommand_Pause) {
            if (recoveringOutput && cmd == NcmCommand_Play) return true;
            recoveringOutput = false; outputAttempts = 0;
            externalPaused = cmd == NcmCommand_Pause || (cmd == NcmCommand_PlayPause && !externalPaused);
            cloudtune::airplay::diagnostic(airplayOutputLog, "local-pause", externalPaused);
            sink.close();
            applyExternalOutputState();
            return true;
        }
        if (cmd == NcmCommand_Seek) return true;
        if (cmd == NcmCommand_LoadQueue || cmd == NcmCommand_Next ||
            cmd == NcmCommand_Previous || cmd == NcmCommand_Stop) {
            external.close(); endExternal();
        }
        return false;
    }
    void process(uint32_t cmd, uint32_t arg) {
        if (processExternal(cmd)) return;
        switch (cmd) {
        case NcmCommand_ClearQueue: {
            if (!externalMode) closeTrack();
            queue.clear(); activeSession.clear(); resumeMusic = false; failures = 0;
            std::lock_guard<std::mutex> lock(mutex);
            suspendedMusic = {}; suspendedMusic.version = NCM_PROTOCOL_VERSION; suspendedMusic.queue_index = UINT32_MAX;
            snapshot.queue_count = 0; snapshot.queue_index = UINT32_MAX;
            if (!externalMode) {
                snapshot.track_id = snapshot.position_ms = snapshot.duration_ms = snapshot.error_code = 0;
                snapshot.state = NcmPlayback_Stopped; snapshot.title[0] = snapshot.artist[0] = 0;
                copyText(snapshot.message, "Account playback cleared");
            }
            break;
        }
        case NcmCommand_LoadQueue: resumeMusic = false; loadQueue(arg); break;
        case NcmCommand_Next: failures = 0; advance(true, false, true); break;
        case NcmCommand_Previous:
            if (getStatus().position_ms > 3000) beginTrack(getStatus().queue_index, true, true);
            else { failures = 0; advance(true, true, true); }
            break;
        case NcmCommand_Stop: closeTrack(); sink.close(); state(NcmPlayback_Stopped, "Stopped"); break;
        case NcmCommand_PlayPause: case NcmCommand_Play: case NcmCommand_Pause:
            if (recoveringOutput && cmd == NcmCommand_Play) break;
            if (!decoderOpen) {
                if (cmd != NcmCommand_Pause) {
                    failures = 0;
                    if (queue.empty()) loadQueue(0);
                    else {
                        const auto prev = getStatus(); const bool restore = resumeMusic; resumeMusic = false;
                        if (beginTrack(std::min<uint32_t>(prev.queue_index, uint32_t(queue.size() - 1))) &&
                            restore && prev.position_ms && !seekDecoder(prev.position_ms)) {
                            closeTrack(); state(NcmPlayback_Error, "Cannot restore music position", 6);
                        }
                    }
                }
                break;
            }
            recoveringOutput = false; outputAttempts = 0;
            if (const bool want = cmd == NcmCommand_Pause || (cmd == NcmCommand_PlayPause && !paused); want && !paused) {
                paused = true; sink.close();
            } else if (!want && paused) {
                if (!seekDecoder(getStatus().position_ms)) {
                    closeTrack(); resumeMusic = !queue.empty();
                    state(NcmPlayback_Paused, "无法恢复播放位置，按播放重试", 6); break;
                }
                paused = false;
                if (!sink.open()) { recoverOutput(); break; }
            }
            state(paused ? NcmPlayback_Paused : NcmPlayback_Playing, playingMessage());
            break;
        case NcmCommand_Volume: { std::lock_guard<std::mutex> l(mutex); snapshot.volume_permille = arg; } break;
        case NcmCommand_Repeat: { std::lock_guard<std::mutex> l(mutex); snapshot.repeat = arg; } break;
        case NcmCommand_Shuffle: { std::lock_guard<std::mutex> l(mutex); snapshot.shuffle = arg; } break;
        case NcmCommand_Seek:
            if (decoderOpen) {
                recoveringOutput = false; outputAttempts = 0; sink.close();
                const uint32_t dur = getStatus().duration_ms;
                if (!seekDecoder(dur ? std::min(arg, dur) : arg)) {
                    closeTrack(); resumeMusic = !queue.empty();
                    state(NcmPlayback_Paused, "无法跳转，按播放重试", 6);
                } else if (!paused && !sink.open()) recoverOutput();
                else state(paused ? NcmPlayback_Paused : NcmPlayback_Playing, playingMessage());
            }
            break;
        default: break;
        }
    }
    void pruneMusicCommandsLocked() {
        commands.erase(std::remove_if(commands.begin(), commands.end(), [](const PendingCommand &c) {
            return c.first >= NcmCommand_LoadQueue && c.first <= NcmCommand_Stop &&
                   c.first != NcmCommand_Volume && c.first != NcmCommand_Repeat && c.first != NcmCommand_Shuffle;
        }), commands.end());
    }
    void runLoop() {
        std::array<int16_t, FramesPerBuffer * 2> pcm{};
        Clock::time_point stalledSince{}, drainingSince{}, lastIteration = Clock::now();
        while (running) {
            if (downloadDone && downloader.joinable()) downloader.join();
            const auto iter = Clock::now();
            const bool longGap = iter - lastIteration > 2s;
            lastIteration = iter;
            PendingCommand next{}; bool hasCommand = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!commands.empty()) { next = commands.front(); commands.erase(commands.begin()); hasCommand = true; interrupt = false; }
            }
            if (hasCommand) {
                process(next.first, next.second);
                lastIteration = Clock::now();
                if (next.ticket) { std::lock_guard<std::mutex> l(mutex); clearCompleted = next.ticket; cv.notify_all(); }
                if (next.first != NcmCommand_Volume && next.first != NcmCommand_Repeat && next.first != NcmCommand_Shuffle)
                    stalledSince = drainingSince = {};
            }
            if (interrupt) { std::this_thread::sleep_for(2ms); continue; }
            if (recoveringOutput) {
                stalledSince = drainingSince = {}; retryOutput(); lastIteration = Clock::now();
                std::this_thread::sleep_for(4ms); continue;
            }
            if (!hasCommand && longGap && getStatus().state == NcmPlayback_Playing && (decoderOpen || externalMode)) {
                recoverOutput(); stalledSince = {}; continue;
            }
            if (externalMode) {
                if (!externalPaused && external.active()) {
                    if (!sink.canWrite()) {
                        const auto now = Clock::now();
                        if (stalledSince == Clock::time_point{}) stalledSince = now;
                        if (sink.error() || now - stalledSince > 5s) { recoverOutput(); stalledSince = {}; }
                        std::this_thread::sleep_for(4ms); continue;
                    }
                    stalledSince = {};
                    auto updatePos = [&] {
                        const uint64_t el = externalFrames * 1000 / SampleRate;
                        const auto q = sink.queuedMs();
                        std::lock_guard<std::mutex> l(mutex);
                        snapshot.position_ms = static_cast<uint32_t>(el > q ? el - q : 0);
                    };
                    updatePos();
                    const float gain = static_cast<float>(getStatus().volume_permille) * externalGain.load() / 1000000.f;
                    if (const size_t frames = external.render(pcm.data(), FramesPerBuffer, gain, true)) {
                        if (!sink.write(pcm.data(), frames)) recoverOutput();
                        else {
                            outputProgress();
                            if (!externalFrames) {
                                diagnostic("airplay-first-pcm", pcm.data(), frames);
                                uint32_t peak = 0;
                                for (size_t i = 0; i < frames * 2; ++i)
                                    peak = std::max(peak, static_cast<uint32_t>(std::abs(int(pcm[i]))));
                                cloudtune::airplay::diagnostic(airplayOutputLog, "first-device-pcm", frames, peak);
                            }
                            externalFrames += frames;
                            updatePos();
                        }
                        continue;
                    }
                }
                std::this_thread::sleep_for(4ms); continue;
            }
            if (decoderOpen && !paused) {
                if (!sink.canWrite()) {
                    diagnostic("waiting-output");
                    if (sink.error()) { recoverOutput(); stalledSince = {}; }
                    else {
                        const auto now = Clock::now();
                        if (stalledSince == Clock::time_point{}) stalledSince = now;
                        if (now - stalledSince > 5s) { recoverOutput(); stalledSince = {}; }
                        else std::this_thread::sleep_for(4ms);
                    }
                    continue;
                }
                stalledSince = {};
                const size_t frames = render(pcm.data(), FramesPerBuffer, getStatus().volume_permille);
                lastIteration = Clock::now();
                if (interrupt || !running) continue;
                if (!frames) {
                    const auto cur = getStatus();
                    const bool nextAvail = !queue.empty() &&
                        (cur.repeat != NcmRepeat_Off || (cur.shuffle && queue.size() > 1) || cur.queue_index + 1 < queue.size());
                    if (!cacheError && !downloadError && !decoder.damaged() && nextAvail) {
                        failures = 0; advance(false, false, true); continue;
                    }
                    if (sink.queuedMs()) {
                        const auto now = Clock::now();
                        if (drainingSince == Clock::time_point{}) drainingSince = now;
                        if (now - drainingSince > 5s) recoverOutput();
                        else std::this_thread::sleep_for(5ms);
                        continue;
                    }
                    drainingSince = {};
                    if (cacheError) reportCacheFailure();
                    else if (downloadError) {
                        const auto err = static_cast<uint32_t>(downloadError.load());
                        closeTrack(); state(NcmPlayback_Error, "Network interrupted; track skipped", err);
                    } else if (decoder.damaged()) {
                        closeTrack(); invalidateCache();
                        state(NcmPlayback_Error, "Damaged or truncated audio; track skipped", 5);
                    } else { failures = 0; advance(false); }
                } else if (!sink.write(pcm.data(), frames)) {
                    recoverOutput();
                } else {
                    drainingSince = {}; outputProgress();
                    if (!producedFrames) diagnostic("first-pcm", pcm.data(), frames);
                    producedFrames += frames;
                    const uint64_t ms = producedFrames * 1000 / SampleRate;
                    const auto q = sink.queuedMs();
                    std::lock_guard<std::mutex> l(mutex);
                    snapshot.position_ms = seekBase + static_cast<uint32_t>(ms > q ? ms - q : 0);
                }
            } else if (getStatus().state == NcmPlayback_Error && getStatus().error_code != 10 &&
                       !queue.empty() && ++failures < queue.size()) {
                closeTrack(); std::this_thread::sleep_for(250ms); advance(true);
            } else {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait_for(lock, 50ms, [this] { return !commands.empty() || !running; });
            }
        }
        closeTrack(); sink.close();
    }
    void run() {
#ifdef __SWITCH__
        svcSetThreadPriority(CUR_THREAD_HANDLE, 49);
#endif
        while (running) {
            try { runLoop(); }
            catch (const std::bad_alloc &) {
                external.close(); endExternal(); closeTrack();
                state(NcmPlayback_Error, "内存不足，请选择其他音源后重试", 10);
            }
        }
    }
};

Engine::Engine(EngineConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Engine::~Engine() { stop(); }
bool Engine::start() {
    if (impl_->config.can_start_work && !impl_->config.can_start_work()) return false;
    if (impl_->running.exchange(true)) return true;
    if (impl_->worker.joinable()) impl_->worker.join();
    std::error_code ec;
    std::filesystem::create_directories(impl_->config.directory + "/cache", ec);
    if (ec) { impl_->running = false; return false; }
    try {
        const auto prefs = impl_->settings();
        impl_->diagnostics = prefs.contains("diagnostics") && prefs["diagnostics"].is_boolean() && prefs["diagnostics"].get<bool>();
        if (impl_->diagnostics)
            if (FILE *f = std::fopen((impl_->config.directory + "/audio.log").c_str(), "wb")) std::fclose(f);
        impl_->worker = std::thread([this] {
            try { impl_->run(); }
            catch (const std::exception &e) {
                impl_->closeTrack(); impl_->state(NcmPlayback_Error, e.what(), 8); impl_->running = false;
            }
#ifndef __SWITCH__
            SDL_TLSCleanup();
#endif
        });
    } catch (...) { impl_->running = false; return false; }
    return true;
}
void Engine::stop() {
    impl_->running = false; impl_->interrupt = true; impl_->downloadCancel = true;
    impl_->cv.notify_all(); impl_->dataCv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->external.close(); impl_->externalMode = false;
}
bool Engine::command(NcmCommand cmd, uint32_t arg) {
    if (!impl_->running || cmd < NcmCommand_LoadQueue || cmd > NcmCommand_ClearQueue ||
        (cmd == NcmCommand_Volume && arg > NCM_VOLUME_MAX) || (cmd == NcmCommand_Repeat && arg > NcmRepeat_All) ||
        (cmd == NcmCommand_Shuffle && arg > 1) || (cmd == NcmCommand_LoadQueue && arg >= NCM_MAX_QUEUE))
        return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    if ((cmd == NcmCommand_Volume || cmd == NcmCommand_Repeat || cmd == NcmCommand_Shuffle) &&
        !impl_->commands.empty() && impl_->commands.back().first == cmd) {
        impl_->commands.back().second = arg;
        impl_->cv.notify_all();
        return true;
    }
    if (cmd == NcmCommand_ClearQueue) impl_->pruneMusicCommandsLocked();
    if (impl_->commands.size() >= CommandCapacity) return false;
    const uint64_t ticket = cmd == NcmCommand_ClearQueue ? ++impl_->clearRequested : 0;
    impl_->commands.push_back({cmd, arg, ticket});
    if (cmd == NcmCommand_LoadQueue || cmd == NcmCommand_Next || cmd == NcmCommand_Previous ||
        cmd == NcmCommand_Stop || cmd == NcmCommand_ClearQueue) {
        impl_->interrupt = true; impl_->dataCv.notify_all();
    }
    impl_->cv.notify_all();
    if (!ticket) return true;
    return impl_->cv.wait_for(lock, 5s, [this, ticket] {
               return impl_->clearCompleted >= ticket || !impl_->running;
           }) && impl_->clearCompleted >= ticket;
}
NcmPlaybackStatus Engine::status() const { return impl_->getStatus(); }
bool Engine::begin_external(uint32_t rate) {
    if (!impl_->running || (rate != 44100 && rate != 48000)) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->commands.size() >= CommandCapacity || !impl_->external.open(rate)) return false;
    impl_->externalGain = 1000;
    impl_->pruneMusicCommandsLocked();
    impl_->commands.push_back({ExternalBegin, rate, 0});
    impl_->interrupt = true; impl_->dataCv.notify_all(); impl_->cv.notify_one();
    return true;
}
bool Engine::write_external(const int16_t *stereo, size_t frames) {
    return impl_->running && impl_->external.push(stereo, frames);
}
void Engine::end_external() {
    impl_->external.close();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->commands.empty() || impl_->commands.back().first != ExternalEnd)
        impl_->commands.push_back({ExternalEnd, 0, 0});
    impl_->interrupt = true; impl_->dataCv.notify_all(); impl_->cv.notify_one();
}
void Engine::flush_external() {
    impl_->external.flush();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->commands.size() < CommandCapacity) impl_->commands.push_back({ExternalFlush, 0, 0});
    impl_->cv.notify_one();
}
void Engine::external_volume(uint32_t permille) { impl_->externalGain = std::min(permille, 1000u); }
bool Engine::external_active() const { return impl_->external.active(); }
} // namespace netease::playback
