// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace netease::ota {

inline constexpr const char *kDefaultManifestUrl =
    "https://8.138.199.108/cloudtune-ota/latest.json";
inline constexpr const char *kFallbackManifestUrl =
    "https://github.com/tiansongyu/cloudtune-nx/releases/latest/download/latest.json";
inline constexpr const char *kGithubManifestUrl = kFallbackManifestUrl;
inline constexpr const char *kForwarderTargetNro = "sdmc:/switch/CloudTune/CloudTune.nro";
inline constexpr uint64_t kMaxArtifactBytes = 128ULL * 1024 * 1024;
inline constexpr uint64_t kMaxManifestBytes = 512ULL * 1024;

struct Version {
    int major = 0;
    int minor = 0;
    int patch = 0;
    int build = 0;

    static bool parse(const std::string &text, int build_num, Version &out);
    std::string text() const;

    bool operator==(const Version &o) const;
    bool operator!=(const Version &o) const { return !(*this == o); }
    bool operator<(const Version &o) const;
    bool operator<=(const Version &o) const { return !(o < *this); }
    bool operator>(const Version &o) const { return o < *this; }
    bool operator>=(const Version &o) const { return !(*this < o); }
};

struct Artifact {
    std::string id;
    std::string path; // SD-relative path, strictly whitelisted
    std::string url;
    std::string sha256; // 64 lowercase hex characters
    uint64_t bytes = 0;
    bool relaunch = false;
    bool reboot_required = false;
};

struct Manifest {
    int schema_version = 0;
    std::string channel;
    std::string version;
    int build = 0;
    std::string published_utc;
    std::string min_version;
    std::string notes;
    std::vector<Artifact> artifacts;
};

enum class Phase {
    Idle,
    Checking,
    UpToDate,
    Downloading,
    Verifying,
    Installing,
    ReadyToRelaunch,
    InstalledNeedsReboot,
    RolledBack,
    Error,
};

struct Status {
    Phase phase = Phase::Idle;
    std::string current_version;
    int current_build = 0;
    std::string target_version;
    int target_build = 0;
    std::string current_file;
    uint64_t bytes_done = 0;
    uint64_t bytes_total = 0;
    int percent = 0;
    bool relaunch_needed = false;
    bool reboot_needed = false;
    bool has_rollback_backup = false;
    std::string message;
    std::string error;
};

struct Config {
    std::string manifest_url = kDefaultManifestUrl;
    std::string fallback_manifest_url; // empty = auto GitHub Releases fallback when manifest_url == kDefaultManifestUrl
    std::string sd_root;      // e.g. "sdmc:" on Switch or root dir on host
    std::string state_dir;    // e.g. "sdmc:/config/netease-switch"
    std::string ca_bundle;    // optional explicit CA bundle path
    std::string current_version;
    int current_build = 1;
    std::string proxy;
    bool allow_insecure_http_for_tests = false;
    int max_boot_attempts = 2;
    long connect_timeout_s = 15;
    long transfer_timeout_s = 300;
};

enum class BootAction {
    Normal,
    PendingFirstBoot,
    RolledBack,
};

// Pure helpers exposed for deterministic testing.
std::string normalize_manifest_url(const std::string &url);
bool is_allowed_artifact_path(const std::string &rel_path);
bool is_allowed_url(const std::string &url, bool allow_insecure_http_for_tests);
bool is_valid_sha256_hex(const std::string &hex);
std::string sha256_file(const std::string &path, uint64_t *size_out = nullptr);
std::string sha256_bytes(const void *data, size_t len);
bool parse_manifest(const std::string &json_text, bool allow_insecure_http_for_tests,
                    Manifest &out, std::string &error);
bool validate_staged_artifact(const Artifact &artifact, const std::string &staged_path,
                              std::string &error);

// Schedule Switch NRO hot-relaunch via nx-hbloader / Forwarder NSP.
// Returns true if envSetNextLoad was armed (caller should quit cleanly).
bool arm_switch_relaunch(const std::string &nro_path = kForwarderTargetNro);

class Updater {
  public:
    using ProgressCallback = std::function<void(const Status &)>;

    explicit Updater(Config config);

    // Call early during startup before entering the main loop.
    // Tracks pending update boot attempts and auto-rolls back on repeated crash.
    BootAction begin_boot_check(std::string *notice_out = nullptr);

    // Call once the application UI has rendered cleanly.
    // Clears pending boot-loop counters and marks running version as last-good.
    void confirm_boot_health();

    // Runs a complete check -> incremental download -> SHA-256 + magic verify
    // -> transactional atomic install with .bak preservation.
    Status check_and_apply(bool manual, ProgressCallback cb = nullptr,
                           const std::atomic<bool> *cancel = nullptr);

    // Restores all backed-up artifacts from the last OTA install.
    Status rollback_last_update();

    bool has_rollback_backup() const;
    void set_manifest_url(const std::string &url);
    void set_proxy(const std::string &proxy);
    Status status() const;

  private:
    struct State {
        std::string last_good_version;
        int last_good_build = 0;
        std::string pending_version;
        int pending_build = 0;
        std::string previous_version;
        int previous_build = 0;
        int boot_attempts = 0;
        std::string failed_version;
        int failed_build = 0;
        std::vector<std::string> applied_files;
        std::vector<std::string> created_files;
    };

    std::string state_path() const;
    std::string resolve_sd_path(const std::string &rel_path) const;
    std::string resolve_ca_bundle() const;
    State load_state() const;
    void save_state(const State &st) const;
    bool restore_files_from_backup(const State &st, std::string &error) const;
    void emit(Status &st, const ProgressCallback &cb);

    mutable std::mutex mutex_;
    Config config_;
    Status status_;
};

} // namespace netease::ota
