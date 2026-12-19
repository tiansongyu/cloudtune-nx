// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/accounts.hpp"
#include "netease/api.hpp"
#include "netease/storage.hpp"
#include <algorithm>
#include <filesystem>
#include <set>
#include <stdexcept>

namespace netease {
namespace {
const std::string empty_session = "# Netscape HTTP Cookie File\n# CloudTune NX session. Keep private.\n\n";
uint64_t account_id(const Json &v) {
    if (!v.is_number_unsigned() && (!v.is_number_integer() || v.get<int64_t>() < 0))
        throw std::runtime_error("invalid account id");
    return v.get<uint64_t>();
}
Json read_registry(const std::string &dir) {
    const auto path = dir + "/accounts.json";
    const auto data = storage::read_file(path);
    if (data.empty() && !std::filesystem::exists(path) && !std::filesystem::exists(path + ".bak")) {
        if (std::filesystem::exists(path + ".pending") || std::filesystem::exists(path + ".pending.bak"))
            throw std::runtime_error("Saved account initialization was interrupted; restore the account archive "
                                     "or the previous cookie session before removing accounts.json.pending");
        return Json();
    }
    try {
        auto reg = Json::parse(data);
        if (reg.at("version") != 1 || !reg.at("accounts").is_array() || reg.at("accounts").size() > 32)
            throw std::runtime_error("invalid registry");
        std::set<uint64_t> ids;
        const auto active = account_id(reg.at("active_user_id"));
        for (const auto &it : reg.at("accounts")) {
            const auto id = account_id(it.at("user_id"));
            const auto &nick = it.at("nickname").get_ref<const std::string &>();
            const auto &ck = it.at("cookies").get_ref<const std::string &>();
            if (!id || !ids.insert(id).second || nick.size() > 1024 || ck.empty() || ck.size() > 128 * 1024 ||
                (it.contains("vip") && !it["vip"].is_boolean()))
                throw std::runtime_error("invalid account");
        }
        if (active && !ids.count(active)) throw std::runtime_error("missing active account");
        return reg;
    } catch (...) {
        throw std::runtime_error("Saved account registry is damaged; restore accounts.json from a backup");
    }
}
} // namespace

void AccountStore::validate_registry(const std::string &dir) { (void)read_registry(dir); }
std::string AccountStore::playback_cookies(const std::string &dir) {
    const auto reg = read_registry(dir);
    if (reg.is_null()) return storage::read_file(dir + "/cookies.txt");
    const auto active = account_id(reg.at("active_user_id"));
    if (!active) return empty_session;
    for (const auto &it : reg.at("accounts"))
        if (account_id(it.at("user_id")) == active) return it.at("cookies").get<std::string>();
    throw std::runtime_error("Saved account was not found");
}
AccountStore::AccountStore(std::string directory) : directory_(std::move(directory)) {
    const auto reg = read_registry(directory_);
    if (reg.is_null()) return;
    active_ = account_id(reg.at("active_user_id"));
    for (const auto &it : reg.at("accounts"))
        sessions_.push_back({{account_id(it.at("user_id")), it.at("nickname").get<std::string>(),
                              it.value("vip", false)},
                             it.at("cookies").get<std::string>()});
    registered_ = true;
    const auto committed = active_cookies();
    if (storage::read_file(directory_ + "/cookies.txt") != committed)
        storage::write_file(directory_ + "/cookies.txt", committed);
}
std::vector<SavedAccount> AccountStore::list() const {
    std::vector<SavedAccount> out; out.reserve(sessions_.size());
    for (const auto &s : sessions_) out.push_back(s.account);
    return out;
}
std::string AccountStore::cookies_for(const std::vector<Session> &sessions, uint64_t id) {
    if (!id) return empty_session;
    for (const auto &s : sessions) if (s.account.user_id == id) return s.cookies;
    throw std::runtime_error("Saved account was not found");
}
std::string AccountStore::active_cookies() const { return cookies_for(sessions_, active_); }
void AccountStore::commit(std::vector<Session> sessions, uint64_t active) {
    Json accounts = Json::array();
    for (const auto &s : sessions)
        accounts.push_back({{"user_id", s.account.user_id},
                            {"nickname", s.account.nickname},
                            {"vip", s.account.vip},
                            {"cookies", s.cookies}});
    const auto serialized = Json{{"version", 1}, {"active_user_id", active}, {"accounts", accounts}}.dump(2) + "\n";
    if (serialized.size() > 7 * 1024 * 1024) throw std::runtime_error("Saved account registry is too large");
    const auto mirror = directory_ + "/cookies.txt", pending = directory_ + "/accounts.json.pending";
    const auto before = storage::read_file(mirror), after = cookies_for(sessions, active);
    const bool init = !registered_;
    auto clear_pending = [&] {
        std::error_code ec;
        std::filesystem::remove(pending, ec); std::filesystem::remove(pending + ".bak", ec);
    };
    if (init) { (void)read_registry(directory_); storage::write_file(pending, "CloudTune NX account initialization pending\n"); }
    try {
        if (before != after) storage::write_file(mirror, after);
        storage::write_file(directory_ + "/accounts.json", serialized);
    } catch (...) {
        if (before != after) try { storage::write_file(mirror, before.empty() ? empty_session : before); } catch (...) {}
        if (init) try {
            const auto rec = storage::read_file(mirror);
            if (rec == before || (before.empty() && rec == empty_session)) clear_pending();
        } catch (...) {}
        throw;
    }
    sessions_ = std::move(sessions); active_ = active; registered_ = true;
    if (init) clear_pending();
}
void AccountStore::save(uint64_t id, std::string nick, std::string cookies, bool activate, bool vip) {
    if (!id || nick.size() > 1024 || cookies.empty() || cookies.size() > 128 * 1024)
        throw std::runtime_error("Invalid account session");
    auto sessions = sessions_;
    auto it = std::find_if(sessions.begin(), sessions.end(), [id](const Session &s) { return s.account.user_id == id; });
    Session s{{id, std::move(nick), vip}, std::move(cookies)};
    if (it == sessions.end()) {
        if (sessions.size() >= 32) throw std::runtime_error("At most 32 accounts can be saved; remove an account first");
        sessions.push_back(std::move(s));
    } else *it = std::move(s);
    commit(std::move(sessions), activate ? id : active_);
}
void AccountStore::switch_to(uint64_t id) {
    if (!id) throw std::runtime_error("Saved account was not found");
    (void)cookies_for(sessions_, id);
    commit(sessions_, id);
}
void AccountStore::remove(uint64_t id) {
    auto sessions = sessions_;
    sessions.erase(std::remove_if(sessions.begin(), sessions.end(), [id](const Session &s) { return s.account.user_id == id; }),
                   sessions.end());
    if (sessions.size() == sessions_.size()) throw std::runtime_error("Saved account was not found");
    commit(std::move(sessions), id == active_ ? 0 : active_);
}
void AccountStore::update_active(std::string cookies) {
    if (!active_ || cookies.empty()) return;
    if (cookies.size() > 128 * 1024) throw std::runtime_error("Account session is too large");
    auto sessions = sessions_;
    for (auto &s : sessions)
        if (s.account.user_id == active_) { if (s.cookies == cookies) return; s.cookies = std::move(cookies); break; }
    commit(std::move(sessions), active_);
}
} // namespace netease
