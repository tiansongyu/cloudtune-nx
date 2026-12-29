// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "netease/model.hpp"
#include "netease/ota.hpp"
#include "netease/performance.hpp"
#include "netease/player.hpp"
#include "netease/ui_layout.hpp"
#include "qrcodegen.hpp"
#include <atomic>
#include <borealis.hpp>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace netease {
class MusicView : public brls::View {
  public:
    MusicView(Model &model, Player &player, ota::Updater *updater = nullptr,
              SwitchPerformance *performance = nullptr);
    ~MusicView() override;
    void stop_ota();
    void draw(NVGcontext *, float, float, float, float, brls::Style, brls::FrameContext *) override;
    void navigate(int direction);
    void activate();

  private:
    friend struct MusicViewTestAccess;
    void switch_page(Page);
    void back();
    void confirm_exit();
    void display_options();
    bool save_preferences();
    bool vip_badge_visible(const Snapshot &s) const {
        return ui::resolve_vip_badge(vip_badge_mode_, s.account_vip);
    }
    void set_vip_badge_mode(ui::VipBadgeMode mode);
    void set_keep_awake_mode(KeepAwakeMode mode);
    void set_theme_mode(ui::ThemeMode mode);
    void apply_borealis_theme();
    const ui::ThemePalette &palette() const { return ui::theme_palette(theme_mode_); }
    void sync_keep_awake();
    void remember(const Snapshot &);
    void reconcile(const Snapshot &);
    void reset_content();
    void activate_header(const Snapshot &);
    void activate_transport(int);
    void set_volume(uint32_t permille);
    void adjust_volume(int delta_permille);
    void toggle_mute();
    void play_pause();
    void finish_play_first(const Snapshot &);
    std::vector<std::pair<ui::Rect, std::string>> headers(const Snapshot &) const;
    int item_count(const Snapshot &) const;
    int visible_rows(const Snapshot &) const;
    float content_top(const Snapshot &) const;
    void focus_ring(NVGcontext *, ui::Rect, float radius = 10);
    void paint_hints(NVGcontext *, const Snapshot &);
    void paint_volume_hud(NVGcontext *);
    void action_x();
    void tap(float x, float y);
    void scroll_rows(int rows);
    void input_search();
    void account_tools();
    void account_actions(uint64_t user_id);
    void airplay_tools();
    void performance_tools();
    void ota_tools();
    void start_ota_check(bool manual);
    void save_ota_preferences();
    void poll_ota_relaunch();
    void options(const std::string &, const std::vector<std::string> &, std::function<void(int)>,
                 int selected = 0);
    void paint_sidebar(NVGcontext *, const Snapshot &);
    void paint_list(NVGcontext *, const Snapshot &);
    void paint_player(NVGcontext *, const Snapshot &, bool full);
    void paint_account(NVGcontext *, const Snapshot &);
    void paint_settings(NVGcontext *, const Snapshot &);
    void cover(NVGcontext *, const Snapshot &, const std::string &, float, float, float,
               float radius = 12);
    void begin_artwork_frame(NVGcontext *);
    int cover_texture(NVGcontext *, const Snapshot &, const std::string &);
    void vinyl(NVGcontext *, const Snapshot &, float, float, float);
    float text(NVGcontext *, float, float, float, NVGcolor, const std::string &,
               float max_width = 1000);
    void button(NVGcontext *, float, float, float, const std::string &, bool selected = false);
    Model &model_;
    Player &player_;
    ota::Updater *ota_ = nullptr;
    SwitchPerformance *performance_ = nullptr;
    bool performance_mode_ = true;
    KeepAwakeMode keep_awake_mode_ = KeepAwakeMode::WhilePlaying;
    ui::ThemeMode theme_mode_ = ui::ThemeMode::Dark;
    ui::VipBadgeMode vip_badge_mode_ = ui::VipBadgeMode::Auto;
    bool auto_ota_ = true;
    bool boot_confirmed_ = false;
    bool auto_ota_started_ = false;
    std::string ota_url_ = ota::kDefaultManifestUrl;
    std::atomic<bool> ota_cancel_{false}, ota_running_{false}, ota_relaunch_pending_{false};
    std::mutex ota_mutex_;
    ota::Status ota_status_;
    std::chrono::steady_clock::time_point ota_relaunch_at_{}, ota_auto_at_{};
    std::thread ota_thread_;
    NcmPlaybackStatus playback_{};
    NcmAirplayStatus airplay_{};
    Snapshot display_;
    struct ArtworkTexture {
        int id = 0;
        uint64_t last_frame = 0;
        std::chrono::steady_clock::time_point retry_after{};
    };
    std::map<std::string, ArtworkTexture> textures_;
    uint64_t artwork_frame_ = 0;
    int current_artwork_texture_ = 0;
    int app_icon_ = -1;
    std::unique_ptr<qrcodegen::QrCode> qr_;
    std::string qr_source_;
    int selection_ = 0, scroll_ = 0, nav_ = 0;
    ui::Region region_ = ui::Region::Content;
    int header_ = 0, transport_ = 0;
    bool player_open_ = false, reduced_motion_ = false;
    struct PlayFirstRequest {
        Page page;
        uint64_t user_id, collection_id;
        MediaKind kind;
    };
    std::optional<PlayFirstRequest> play_first_;
    float safe_scale_ = 1;
    struct Bookmark {
        int selection = 0, scroll = 0, header = 0;
        ui::Region region = ui::Region::Content;
        std::string item;
    };
    std::map<std::string, Bookmark> bookmarks_;
    std::string view_key_, anchor_, last_focus_, last_notice_, collection_cover_;
    std::string current_artwork_, previous_artwork_;
    uint64_t account_id_ = 0, last_track_ = 0;
    float focus_time_ = 1, page_time_ = 1, press_time_ = 1, notice_time_ = 10, volume_hud_time_ = 10;
    uint32_t last_nonzero_volume_ = NCM_VOLUME_DEFAULT;
    std::chrono::steady_clock::time_point volume_override_until_{};
    float cover_time_ = 1, tonearm_ = .08f, lyric_offset_ = 0;
    int last_lyric_ = -1;
    ui::Rect focus_target_{0, 0, 0, 0};
    float angle_ = 0;
    float pan_distance_ = 0;
    std::chrono::steady_clock::time_point last_frame_, last_poll_, last_qr_, last_airplay_poll_;
};
} // namespace netease
