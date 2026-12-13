// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/ota.hpp"
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace netease::ota;

static void require(bool cond, const std::string &msg) {
    if (!cond) throw std::runtime_error(msg);
}

static void run_unit_tests() {
    // 1. Version parsing and ordering
    Version a, b, c;
    require(Version::parse("0.3.1", 1, a), "valid semver");
    require(Version::parse("v0.3.1", 2, b), "v-prefixed semver");
    require(Version::parse("0.3.2", 1, c), "higher patch");
    require(a < b && b < c && a != b && c > a, "version ordering");
    Version bad;
    require(!Version::parse("0.3", 1, bad), "reject 2-part version");
    require(!Version::parse("0.3.1.2", 1, bad), "reject 4-part version");
    require(!Version::parse("0.3.-1", 1, bad), "reject negative part");
    require(!Version::parse("0.3.1", -1, bad), "reject negative build");
    require(!Version::parse("abc.1.2", 1, bad), "reject non-numeric");

    // 2. Path whitelist & traversal protection
    require(is_allowed_artifact_path("switch/CloudTune/CloudTune.nro"), "allow nro");
    require(is_allowed_artifact_path("switch/.overlays/CloudTune.ovl"), "allow ovl");
    require(is_allowed_artifact_path("atmosphere/contents/42000000004E434D/exefs.nsp"), "allow bg nsp");
    require(is_allowed_artifact_path("atmosphere/contents/42000000004E434D/toolbox.json"), "allow toolbox");
    require(is_allowed_artifact_path("config/netease-switch/cacert.pem"), "allow cacert");
    require(!is_allowed_artifact_path("../switch/CloudTune/CloudTune.nro"), "reject traversal");
    require(!is_allowed_artifact_path("/switch/CloudTune/CloudTune.nro"), "reject leading slash");
    require(!is_allowed_artifact_path("switch\\CloudTune\\CloudTune.nro"), "reject backslash");
    require(!is_allowed_artifact_path("atmosphere/contents/0100000000001000/exefs.nsp"), "reject foreign tid");
    require(!is_allowed_artifact_path("config/netease-switch/accounts.json"), "reject user credentials path");

    // 3. URL enforcement & default migration
    require(is_allowed_url(kDefaultManifestUrl, false), "allow default Aliyun OTA url");
    require(is_allowed_url(kFallbackManifestUrl, false), "allow fallback GitHub Releases url");
    require(is_allowed_url("https://github.com/tiansongyu/cloudtune-nx/releases/download/v0.3.6/CloudTune.nro", false),
            "allow GitHub release asset url");
    require(is_allowed_url("https://8.138.199.108/cloudtune-ota/latest.json", false), "allow https");
    require(!is_allowed_url("http://8.138.199.108/cloudtune-ota/latest.json", false), "reject http in prod");
    require(!is_allowed_url("file:///etc/passwd", true), "reject file scheme even in test");
    require(!is_allowed_url("https://example.com/a\r\nb", false), "reject CRLF in url");
    require(is_allowed_url("http://127.0.0.1:8080/latest.json", true), "allow loopback in tests");
    require(!is_allowed_url("http://8.138.199.108/latest.json", true), "reject non-loopback http even in test");
    require(normalize_manifest_url("") == kDefaultManifestUrl, "empty normalizes to default");
    require(normalize_manifest_url(kFallbackManifestUrl) == kDefaultManifestUrl,
            "GitHub default url migrates back to fast Aliyun primary");
    require(normalize_manifest_url("https://mirror.example.com/latest.json") == "https://mirror.example.com/latest.json",
            "custom https url preserved");

    // 4. SHA-256 consistency
    const std::string hello_hash = sha256_bytes("hello", 5);
    require(hello_hash == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824",
            "known sha256 vector mismatch: " + hello_hash);
    require(is_valid_sha256_hex(hello_hash), "valid sha256 hex");
    require(!is_valid_sha256_hex("2CF24DBA5FB0A30E26E83B2AC5B9E29E1B161E5C1FA7425E73043362938B9824"),
            "require lowercase sha256");

    // 5. Manifest validation edge cases
    Manifest m;
    std::string err;
    require(!parse_manifest("{not json", false, m, err), "reject bad json");
    require(!parse_manifest(R"({"schema_version":2,"version":"0.3.2","build":1,"artifacts":[]})", false, m, err),
            "reject unsupported schema");
    require(!parse_manifest(
                R"({"schema_version":1,"version":"0.3.2","build":1,"artifacts":[
                    {"id":"a","path":"switch/CloudTune/CloudTune.nro","url":"http://evil.example/a","sha256":")" +
                    hello_hash + R"(","bytes":128}]})",
                false, m, err),
            "reject non-https artifact url");
    require(!parse_manifest(
                R"({"schema_version":1,"version":"0.3.2","build":1,"artifacts":[
                    {"id":"a","path":"switch/CloudTune/CloudTune.nro","url":"https://8.138.199.108/a","sha256":")" +
                    hello_hash + R"(","bytes":128},
                    {"id":"b","path":"switch/CloudTune/CloudTune.nro","url":"https://8.138.199.108/b","sha256":")" +
                    hello_hash + R"(","bytes":128}]})",
                false, m, err),
            "reject duplicate target path");
    std::cout << "OTA unit tests passed\n";
}

static const char *phase_name(Phase p) {
    switch (p) {
    case Phase::Idle: return "idle";
    case Phase::Checking: return "checking";
    case Phase::UpToDate: return "up_to_date";
    case Phase::Downloading: return "downloading";
    case Phase::Verifying: return "verifying";
    case Phase::Installing: return "installing";
    case Phase::ReadyToRelaunch: return "ready_to_relaunch";
    case Phase::InstalledNeedsReboot: return "installed_needs_reboot";
    case Phase::RolledBack: return "rolled_back";
    case Phase::Error: return "error";
    }
    return "unknown";
}

int main(int argc, char **argv) try {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        throw std::runtime_error("curl_global_init failed");
    struct CurlCleanup {
        ~CurlCleanup() { curl_global_cleanup(); }
    } cleanup;

    if (argc < 2 || std::string(argv[1]) == "--unit") {
        run_unit_tests();
        return 0;
    }

    const std::string cmd = argv[1];
    auto arg = [&](int i) -> std::string {
        if (i >= argc) throw std::runtime_error("missing cli argument " + std::to_string(i));
        return argv[i];
    };

    if (cmd == "--apply") {
        // --apply <sd_root> <state_dir> <manifest_url> <cur_ver> <cur_build> <manual:0|1> [fallback_url]
        Config cfg;
        cfg.sd_root = arg(2);
        cfg.state_dir = arg(3);
        cfg.manifest_url = arg(4);
        cfg.current_version = arg(5);
        cfg.current_build = std::stoi(arg(6));
        cfg.allow_insecure_http_for_tests = cfg.manifest_url.rfind("http://127.0.0.1", 0) == 0;
        const bool manual = arg(7) == "1";
        if (argc > 8)
            cfg.fallback_manifest_url = argv[8];
        Updater up(cfg);
        auto st = up.check_and_apply(manual);
        std::cout << "phase=" << phase_name(st.phase)
                  << " relaunch=" << (st.relaunch_needed ? 1 : 0)
                  << " reboot=" << (st.reboot_needed ? 1 : 0)
                  << " backup=" << (st.has_rollback_backup ? 1 : 0)
                  << " msg=" << st.message
                  << " err=" << st.error << "\n";
        return st.phase == Phase::Error ? 2 : 0;
    }

    if (cmd == "--boot-check") {
        // --boot-check <sd_root> <state_dir> <cur_ver> <cur_build> <confirm:0|1>
        Config cfg;
        cfg.sd_root = arg(2);
        cfg.state_dir = arg(3);
        cfg.current_version = arg(4);
        cfg.current_build = std::stoi(arg(5));
        const bool confirm = arg(6) == "1";
        Updater up(cfg);
        std::string notice;
        const auto action = up.begin_boot_check(&notice);
        if (confirm && action != BootAction::RolledBack)
            up.confirm_boot_health();
        const char *name = action == BootAction::Normal ? "normal"
                         : action == BootAction::PendingFirstBoot ? "pending"
                         : "rolled_back";
        std::cout << "boot=" << name << " notice=" << notice << "\n";
        return 0;
    }

    if (cmd == "--rollback") {
        // --rollback <sd_root> <state_dir> <cur_ver> <cur_build>
        Config cfg;
        cfg.sd_root = arg(2);
        cfg.state_dir = arg(3);
        cfg.current_version = arg(4);
        cfg.current_build = std::stoi(arg(5));
        Updater up(cfg);
        auto st = up.rollback_last_update();
        std::cout << "phase=" << phase_name(st.phase) << " msg=" << st.message << "\n";
        return st.phase == Phase::RolledBack ? 0 : 2;
    }

    throw std::runtime_error("unknown command: " + cmd);
} catch (const std::exception &e) {
    std::cerr << "OTA TEST FAILURE: " << e.what() << "\n";
    return 1;
}
