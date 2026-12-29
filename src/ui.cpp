// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/ui.hpp"
#include "netease/storage.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace netease {
namespace {
// Obsidian Acoustic (Dark) & Cupertino Daylight (Light) — Hi-Fi Craft for Switch OLED & TV
NVGcolor nvg(ui::Rgba c) { return nvgRGBA(c.r, c.g, c.b, c.a); }
NVGcolor nvg_alpha(ui::Rgba c, float scale) {
    return nvgRGBA(c.r, c.g, c.b,
                   static_cast<unsigned char>(std::clamp(float(c.a) * scale, 0.f, 255.f)));
}

constexpr const char *kLabels[] = {"发现", "排行榜", "搜索", "资料库", "正在播放", "队列", "账号", "设置"};
enum SettingRow {
    AccountSetting,
    QualitySetting,
    ProxySetting,
    AirplaySetting,
    PerformanceSetting,
    KeepAwakeSetting,
    ThemeSetting,
    VipBadgeSetting,
    StopSetting,
    ExitSetting,
    SettingsCount
};
static_assert(SettingsCount == ui::SettingsCount, "Settings row count must match ui::SettingsCount");
constexpr int kNavOrder[] = {0, 1, 2, 3, 4, 5, 7, 6};
constexpr float kNavTop[] = {131, 179, 227, 299, 347, 395, 473, 525};
constexpr float kFullTurn = 6.2831853f, kVinylPeriodSeconds = 20.f;
struct QualityOption { const char *id, *label; };
constexpr QualityOption kQualities[] = {
    {"standard", "标准 · 128 kbps"}, {"higher", "较高 · 192 kbps"}, {"exhigh", "极高 · 320 kbps"},
    {"lossless", "无损 · FLAC"},     {"hires", "Hi-Res · FLAC"},    {"jyeffect", "高清环绕"},
    {"sky", "沉浸环绕"},              {"jymaster", "超清母带"}};

ui::Rect nav_rect(int i) { return {20, kNavTop[i], 168, 40}; }
std::string media_key(const Media &m) { return std::to_string(int(m.kind)) + ":" + std::to_string(m.id); }
std::string view_key(const Snapshot &s) {
    return std::to_string(int(s.page)) + ":" + (s.collection ? std::to_string(s.collection_id) : "root") + ":" +
           std::to_string(int(s.collection_kind)) + ":" + std::to_string(s.search_type) + ":" + s.search_query + ":" + s.title;
}
float ease(float t, float dur) { const float u = 1.f - std::clamp(t / dur, 0.f, 1.f); return 1.f - u * u * u; }
int account_rows(const Snapshot &s) { return s.user_id ? 3 : 2; }
bool grid(const Snapshot &s) { return !s.items.empty() && s.items.front().kind != MediaKind::Song; }
std::string quality_name(const std::string &q) {
    const std::string norm = q == "extreme" ? "exhigh" : q;
    for (const auto &o : kQualities) if (norm == o.id) return o.label;
    return kQualities[0].label;
}
const char *airplay_state(const NcmAirplayStatus &s) {
    if (s.version != NCM_AIRPLAY_VERSION) return "请更新后台服务";
    static constexpr const char *kNames[] = {"已关闭", "正在启动", "等待连接", "设备已连接", "正在接收音频", "服务异常"};
    return s.state <= NcmAirplay_Error ? kNames[s.state] : "状态未知";
}
template <size_t N> std::string status_text(const char (&v)[N]) {
    const auto *end = static_cast<const char *>(std::memchr(v, '\0', N));
    return std::string(v, end ? size_t(end - v) : N);
}
bool airplay_source(const NcmPlaybackStatus &s) {
    return !s.track_id && s.state != NcmPlayback_Stopped && status_text(s.message).rfind("AirPlay ", 0) == 0;
}
const char *vip_mode_id(ui::VipBadgeMode mode) {
    return mode == ui::VipBadgeMode::AlwaysOn  ? "on"
         : mode == ui::VipBadgeMode::AlwaysOff ? "off"
                                               : "auto";
}
ui::VipBadgeMode parse_vip_mode(const std::string &id) {
    if (id == "on") return ui::VipBadgeMode::AlwaysOn;
    if (id == "off") return ui::VipBadgeMode::AlwaysOff;
    return ui::VipBadgeMode::Auto;
}
const Media *current_track(const Snapshot &s, const NcmPlaybackStatus &p) {
    if (!airplay_source(p))
        for (const auto &m : s.queue) if (m.id == p.track_id) return &m;
    return nullptr;
}
std::string track_artwork(const Snapshot &s, const NcmPlaybackStatus &p) {
    const auto *track = current_track(s, p);
    return track ? track->cover : std::string{};
}
void rect(NVGcontext *v, float x, float y, float w, float h, NVGcolor c, float r = 0) {
    nvgBeginPath(v); if (r) nvgRoundedRect(v, x, y, w, h, r); else nvgRect(v, x, y, w, h);
    nvgFillColor(v, c); nvgFill(v);
}
void stroke_rect(NVGcontext *v, float x, float y, float w, float h, float r, NVGcolor c, float sw = 1.f) {
    nvgBeginPath(v);
    if (r > 0) nvgRoundedRect(v, x + .5f, y + .5f, w - 1.f, h - 1.f, std::max(0.f, r - .5f));
    else nvgRect(v, x + .5f, y + .5f, w - 1.f, h - 1.f);
    nvgStrokeColor(v, c); nvgStrokeWidth(v, sw); nvgStroke(v);
}
void glass_panel(NVGcontext *v, float x, float y, float w, float h, float r, NVGcolor fill, NVGcolor rim) {
    rect(v, x, y, w, h, fill, r);
    stroke_rect(v, x, y, w, h, r, rim, 1.f);
}
void vip_badge(NVGcontext *v, const ui::ThemePalette &p, float x, float y, float w = 32.f,
               float h = 16.f, float sz = 10.f) {
    const float r = std::max(3.f, h * .25f);
    glass_panel(v, x, y, w, h, r, nvg(p.vip_bg), nvg(p.vip_rim));
    nvgSave(v);
    nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
    nvgFontSize(v, sz);
    nvgTextAlign(v, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    nvgFillColor(v, nvg(p.vip_text));
    nvgText(v, x + w * .5f, y + h * .5f + .5f, "VIP", nullptr);
    nvgRestore(v);
}
void soft_shadow(NVGcontext *v, const ui::ThemePalette &p, float x, float y, float w, float h,
                 float r, float blur = 22.f, unsigned char alpha = 120) {
    const auto a = static_cast<unsigned char>(std::clamp(float(alpha) * p.shadow_scale, 0.f, 255.f));
    nvgBeginPath(v);
    nvgRect(v, x - blur, y - blur, w + blur * 2, h + blur * 2 + 8);
    nvgFillPaint(v, nvgBoxGradient(v, x, y + 6, w, h, r, blur, nvgRGBA(0, 0, 0, a), nvgRGBA(0, 0, 0, 0)));
    nvgFill(v);
}
void fill_paint(NVGcontext *v, float x, float y, float w, float h, float r, NVGpaint p) {
    nvgBeginPath(v); if (r) nvgRoundedRect(v, x, y, w, h, r); else nvgRect(v, x, y, w, h);
    nvgFillPaint(v, p); nvgFill(v);
}
void circle(NVGcontext *v, float x, float y, float r, NVGcolor c) {
    nvgBeginPath(v); nvgCircle(v, x, y, r); nvgFillColor(v, c); nvgFill(v);
}
void line(NVGcontext *v, float x, float y, float x2, float y2, NVGcolor c, float w = 1) {
    nvgBeginPath(v); nvgMoveTo(v, x, y); nvgLineTo(v, x2, y2);
    nvgStrokeColor(v, c); nvgStrokeWidth(v, w); nvgStroke(v);
}
void play_icon(NVGcontext *v, float x, float y, bool paused, float sz, NVGcolor c) {
    if (!paused) {
        const float bw = std::max(3.5f, sz * .26f);
        rect(v, x - sz * .36f, y - sz * .5f, bw, sz, c, 1.5f);
        rect(v, x + sz * .36f - bw, y - sz * .5f, bw, sz, c, 1.5f);
    } else {
        nvgBeginPath(v);
        nvgMoveTo(v, x - sz * .32f, y - sz * .5f);
        nvgLineTo(v, x + sz * .52f, y);
        nvgLineTo(v, x - sz * .32f, y + sz * .5f);
        nvgClosePath(v); nvgFillColor(v, c); nvgFill(v);
    }
}
void skip_icon(NVGcontext *v, float x, float y, bool next, NVGcolor c) {
    nvgSave(v); nvgTranslate(v, x, y); if (!next) nvgScale(v, -1, 1);
    play_icon(v, -2.5f, 0, true, 14, c);
    rect(v, 7, -7, 2.2f, 14, c, 1.1f);
    nvgRestore(v);
}
void nav_icon(NVGcontext *v, int page, float x, float y, NVGcolor c) {
    nvgSave(v); nvgTranslate(v, x, y); nvgStrokeColor(v, c); nvgStrokeWidth(v, 1.55f); nvgBeginPath(v);
    switch (page) {
    case 0: nvgCircle(v, 0, 0, 7.5f); nvgStroke(v); line(v, -2.5f, 2.5f, 2.8f, -2.8f, c, 1.8f); break;
    case 1: for (int i = 0; i < 3; ++i) rect(v, -7.5f + i * 6.f, 6.f - (i + 1) * 4.5f, 3.f, (i + 1) * 4.5f, c, 1.2f); break;
    case 2: nvgCircle(v, -1.8f, -1.8f, 5.8f); nvgStroke(v); line(v, 2.8f, 2.8f, 8.2f, 8.2f, c, 1.8f); break;
    case 3: nvgRoundedRect(v, -7.5f, -7.5f, 10.5f, 15.f, 2.5f); nvgStroke(v); line(v, 6.5f, -6.5f, 9.2f, 6.5f, c, 1.8f); break;
    case 4: nvgCircle(v, 0, 0, 8.f); nvgStroke(v); circle(v, 0, 0, 2.6f, c); break;
    case 5: for (int i = 0; i < 3; ++i) line(v, -7.5f, -5.5f + i * 5.5f, 6.5f, -5.5f + i * 5.5f, c, 1.55f); break;
    case 6: nvgCircle(v, 0, -3.8f, 3.6f); nvgStroke(v); nvgBeginPath(v); nvgArc(v, 0, 8.5f, 6.5f, 3.14159f, 6.28318f, NVG_CW); nvgStroke(v); break;
    default: nvgCircle(v, 0, 0, 7.2f); nvgStroke(v); nvgBeginPath(v); nvgCircle(v, 0, 0, 2.6f); nvgStroke(v); break;
    }
    nvgRestore(v);
}

void configure_borealis_theme(brls::Theme &theme, const ui::ThemePalette &p) {
    theme.addColor("brls/clear", nvg(p.bg));
    theme.addColor("brls/background", nvg(p.panel));
    theme.addColor("brls/text", nvg(p.ink));
    theme.addColor("brls/text_disabled", nvg(p.subtle));
    theme.addColor("brls/backdrop", nvg(p.modal_backdrop));
    theme.addColor("brls/click_pulse", nvg(p.press_flash));
    theme.addColor("brls/accent", nvg(p.sel_text));
    theme.addColor("brls/highlight/background", nvg(p.focus_fill));
    theme.addColor("brls/highlight/color1", nvg(p.focus_ring.with_alpha(255)));
    theme.addColor("brls/highlight/color2", nvg(p.red));
    theme.addColor("brls/applet_frame/separator", nvg(p.hairline));
    theme.addColor("brls/sidebar/background", nvg(p.sidebar));
    theme.addColor("brls/sidebar/active_item", nvg(p.sel_text));
    theme.addColor("brls/sidebar/separator", nvg(p.hairline));
    theme.addColor("brls/header/border", nvg(p.hairline));
    theme.addColor("brls/header/rectangle", nvg(p.muted));
    theme.addColor("brls/header/subtitle", nvg(p.muted));
    theme.addColor("brls/list/listItem_value_color", nvg(p.sel_text));
    theme.addColor("brls/button/primary_enabled_background", nvg(p.red));
    theme.addColor("brls/button/primary_disabled_background", nvg(p.control));
    theme.addColor("brls/button/primary_enabled_text", nvg(p.on_accent));
    theme.addColor("brls/button/primary_disabled_text", nvg(p.subtle));
    theme.addColor("brls/button/default_enabled_background", nvg(p.control));
    theme.addColor("brls/button/default_disabled_background", nvg(p.control));
    theme.addColor("brls/button/default_enabled_text", nvg(p.ink));
    theme.addColor("brls/button/default_disabled_text", nvg(p.subtle));
    theme.addColor("brls/button/highlight_enabled_text", nvg(p.sel_text));
    theme.addColor("brls/button/highlight_disabled_text", nvg(p.subtle));
    theme.addColor("brls/button/enabled_border_color", nvg(p.hairline_strong));
    theme.addColor("brls/button/disabled_border_color", nvg(p.hairline));
}

class MusicDropdown : public brls::Dropdown {
    bool reduced_;
  public:
    MusicDropdown(const std::string &title, const std::vector<std::string> &values, int selected,
                  std::function<void(int)> dismiss, bool reduced, const ui::ThemePalette &p)
        : Dropdown(title, values, [](int) {}, selected, std::move(dismiss)), reduced_(reduced) {
        auto *content = dynamic_cast<brls::Box *>(getView("brls/dropdown/content"));
        auto *header = dynamic_cast<brls::Box *>(getView("brls/dropdown/header"));
        auto *recycler = dynamic_cast<brls::RecyclerFrame *>(getView("brls/dropdown/recycler"));
        content->getParent()->setJustifyContent(brls::JustifyContent::CENTER);
        content->getParent()->setAlignItems(brls::AlignItems::CENTER);
        content->setWidth(680); content->setHeight(std::min(568.f, 180.f + values.size() * 60.f)); content->setCornerRadius(18);
        content->setBackgroundColor(nvg(p.panel));
        header->setHeight(68); header->setMargins(0, 0, 0, 0); header->setPadding(16, 28, 16, 28); header->setLineColor(nvg(p.hairline));
        recycler->setPadding(10, 24, 10, 24);
        for (auto *child : getChildren()) if (dynamic_cast<brls::BottomBar *>(child)) child->setVisibility(brls::Visibility::GONE);
        auto *hint = new brls::Label();
        hint->setText("B 返回    A 确认"); hint->setFontSize(13); hint->setTextColor(nvg(p.subtle));
        hint->setHeight(42); hint->setMarginLeft(28);
        content->addView(hint);
    }
    void show(std::function<void()> cb, bool anim, float) override { Dropdown::show(std::move(cb), anim && !reduced_, 200); }
    void hide(std::function<void()> cb, bool anim, float) override { Dropdown::hide(std::move(cb), anim && !reduced_, 150); }
};
class MusicDialog : public brls::Dialog {
    bool reduced_;
  public:
    MusicDialog(const std::string &msg, bool reduced) : Dialog(msg), reduced_(reduced) {}
    void show(std::function<void()> cb, bool anim, float) override { Dialog::show(std::move(cb), anim && !reduced_, 200); }
    void hide(std::function<void()> cb, bool anim, float) override { Dialog::hide(std::move(cb), anim && !reduced_, 150); }
};
} // namespace

MusicView::MusicView(Model &m, Player &p, ota::Updater *updater, SwitchPerformance *performance)
    : model_(m), player_(p), ota_(updater), performance_(performance) {
    setFocusable(true); setHideHighlight(true); setHideClickAnimation(true);
    try {
        if (const auto raw = storage::read_file(model_.directory() + "/ui.json"); !raw.empty()) {
            const auto prefs = Json::parse(raw);
            if (prefs.is_object()) {
                if (auto it = prefs.find("reduced_motion"); it != prefs.end() && it->is_boolean())
                    reduced_motion_ = it->get<bool>();
                if (auto it = prefs.find("safe_scale"); it != prefs.end() && it->is_number())
                    safe_scale_ = std::clamp(it->get<float>(), .9f, 1.f);
                if (auto it = prefs.find("performance_mode"); it != prefs.end() && it->is_boolean())
                    performance_mode_ = it->get<bool>();
                if (auto it = prefs.find("keep_awake_mode"); it != prefs.end() && it->is_string())
                    keep_awake_mode_ = parse_keep_awake_mode(it->get<std::string>());
                if (auto it = prefs.find("theme_mode"); it != prefs.end() && it->is_string())
                    theme_mode_ = ui::parse_theme_mode(it->get<std::string>());
                if (auto it = prefs.find("vip_badge_mode"); it != prefs.end() && it->is_string())
                    vip_badge_mode_ = parse_vip_mode(it->get<std::string>());
            }
        }
    } catch (...) {}
    if (performance_) {
        performance_mode_ = performance_->enabled();
        keep_awake_mode_ = performance_->keep_awake_mode();
    }
    if (ota_) {
        try {
            if (const auto raw = storage::read_file(model_.directory() + "/ota_config.json"); !raw.empty()) {
                const auto ota_prefs = Json::parse(raw);
                auto_ota_ = ota_prefs.value("auto_ota", true);
                const auto saved_url = ota_prefs.value("manifest_url", std::string());
                ota_url_ = ota::normalize_manifest_url(saved_url);
                if (saved_url == ota::kFallbackManifestUrl)
                    save_ota_preferences();
            }
        } catch (...) {}
        ota_->set_manifest_url(ota_url_);
        ota_->set_proxy(model_.snapshot().proxy);
        ota_status_ = ota_->status();
        ota_auto_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
    configure_borealis_theme(brls::Theme::getDarkTheme(), ui::theme_palette(ui::ThemeMode::Dark));
    configure_borealis_theme(brls::Theme::getLightTheme(), ui::theme_palette(ui::ThemeMode::Light));
    apply_borealis_theme();
    playback_.volume_permille = NCM_VOLUME_DEFAULT;
    last_frame_ = last_poll_ = last_qr_ = std::chrono::steady_clock::now();
    last_poll_ -= std::chrono::seconds(1); last_airplay_poll_ = last_poll_;
    auto bind = [this](brls::ControllerButton b, std::function<void()> f, bool rep = false) {
        registerAction("", b, [f](brls::View *) { f(); return true; }, true, rep);
    };
    auto bindKey = [this](brls::BrlsKeyboardScancode k, std::function<void()> f) {
        registerAction(brls::BrlsKeyCombination(k), [f](brls::View *) { f(); return true; });
    };
    bind(brls::BUTTON_A, [this] { activate(); });
    bind(brls::BUTTON_B, [this] { back(); });
    bind(brls::BUTTON_X, [this] { action_x(); });
    bind(brls::BUTTON_Y, [this] { play_pause(); });
    bind(brls::BUTTON_NAV_UP, [this] { navigate(-1); }, true);
    bind(brls::BUTTON_NAV_DOWN, [this] { navigate(1); }, true);
    bind(brls::BUTTON_NAV_LEFT, [this] { navigate(-2); }, true);
    bind(brls::BUTTON_NAV_RIGHT, [this] { navigate(2); }, true);
    bind(brls::BUTTON_LB, [this] { player_.command(NcmCommand_Previous); });
    bind(brls::BUTTON_RB, [this] { player_.command(NcmCommand_Next); });
    bind(brls::BUTTON_LT, [this] { adjust_volume(-50); }, true);
    bind(brls::BUTTON_RT, [this] { adjust_volume(+50); }, true);
    bind(brls::BUTTON_START, [this] { switch_page(Page::Player); });
    bind(brls::BUTTON_BACK, [this] { confirm_exit(); });
    bindKey(brls::BRLS_KBD_KEY_SPACE, [this] { play_pause(); });
    bindKey(brls::BRLS_KBD_KEY_X, [this] { action_x(); });
    bindKey(brls::BRLS_KBD_KEY_P, [this] { switch_page(Page::Player); });
    bindKey(brls::BRLS_KBD_KEY_F, [this] { input_search(); });
    bindKey(brls::BRLS_KBD_KEY_MINUS, [this] { adjust_volume(-50); });
    bindKey(brls::BRLS_KBD_KEY_LEFT_BRACKET, [this] { adjust_volume(-50); });
    bindKey(brls::BRLS_KBD_KEY_EQUAL, [this] { adjust_volume(+50); });
    bindKey(brls::BRLS_KBD_KEY_RIGHT_BRACKET, [this] { adjust_volume(+50); });
    bindKey(brls::BRLS_KBD_KEY_M, [this] { toggle_mute(); });
    bindKey(brls::BRLS_KBD_KEY_TAB, [this] {
        if (player_open_) back();
        else region_ = region_ == ui::Region::Sidebar ? ui::Region::Content : ui::Region::Sidebar;
    });
    addGestureRecognizer(new brls::TapGestureRecognizer([this](brls::TapGestureStatus st, brls::Sound *) {
        if (st.state != brls::GestureState::END) return;
        const auto r = getFrame(); const auto vp = ui::Viewport::fit(r.getWidth(), r.getHeight(), safe_scale_);
        tap(vp.logical_x(st.position.x - r.getMinX()), vp.logical_y(st.position.y - r.getMinY()));
    }));
    addGestureRecognizer(new brls::ScrollGestureRecognizer([this](brls::PanGestureStatus st, brls::Sound *) {
        if (st.state == brls::GestureState::START) pan_distance_ = 0;
        const auto f = getFrame(); const auto vp = ui::Viewport::fit(f.getWidth(), f.getHeight(), safe_scale_);
        const float x = vp.logical_x(st.startPosition.x - f.getMinX()), y = vp.logical_y(st.startPosition.y - f.getMinY());
        if (player_open_ || (!st.deltaOnly && (x < ui::MainLeft || y < content_top(display_) || y > 567))) return;
        pan_distance_ += (st.deltaOnly ? -st.delta.y : st.delta.y) / vp.scale;
        const float th = grid(display_) ? 110.f : 45.f;
        while (std::abs(pan_distance_) >= th) {
            const int dir = pan_distance_ > 0 ? 1 : -1;
            scroll_rows(dir); pan_distance_ -= dir * th;
        }
    }, brls::PanAxis::VERTICAL));
}
MusicView::~MusicView() {
    stop_ota();
    auto vg = brls::Application::getNVGContext();
    if (!vg) return;
    if (app_icon_ > 0) nvgDeleteImage(vg, app_icon_);
    for (auto &[path, tex] : textures_) if (tex.id > 0) nvgDeleteImage(vg, tex.id);
}
void MusicView::stop_ota() {
    ota_cancel_.store(true);
    if (ota_thread_.joinable()) ota_thread_.join();
    ota_running_.store(false);
}
void MusicView::save_ota_preferences() {
    try {
        const std::string stored_url = (ota_url_ == ota::kDefaultManifestUrl) ? std::string() : ota_url_;
        storage::write_file(model_.directory() + "/ota_config.json",
            Json{{"auto_ota", auto_ota_}, {"manifest_url", stored_url}}.dump(2) + "\n");
    } catch (...) {
        model_.report("OTA 设置保存失败，本次仍然生效");
    }
}
void MusicView::start_ota_check(bool manual) {
    if (!ota_ || ota_running_.exchange(true)) {
        if (manual && ota_running_.load()) model_.report("正在后台检查更新…");
        return;
    }
    if (ota_thread_.joinable()) ota_thread_.join();
    ota_cancel_.store(false);
    ota_->set_manifest_url(ota_url_);
    ota_->set_proxy(model_.snapshot().proxy);
    ota_thread_ = std::thread([this, manual] {
        try {
            int last_reported_pct = -10;
            ota::Phase last_phase = ota::Phase::Idle;
            auto res = ota_->check_and_apply(
                manual,
                [&](const ota::Status &st) {
                    {
                        std::lock_guard<std::mutex> lk(ota_mutex_);
                        ota_status_ = st;
                    }
                    const bool phase_changed = st.phase != last_phase;
                    const bool pct_step = st.phase == ota::Phase::Downloading && st.percent >= last_reported_pct + 10;
                    if (phase_changed || pct_step) {
                        last_phase = st.phase;
                        if (st.phase == ota::Phase::Downloading) last_reported_pct = st.percent;
                        if (manual || st.phase == ota::Phase::Downloading || st.phase == ota::Phase::Verifying ||
                            st.phase == ota::Phase::Installing || st.phase == ota::Phase::ReadyToRelaunch ||
                            st.phase == ota::Phase::InstalledNeedsReboot || st.phase == ota::Phase::RolledBack) {
                            if (!st.message.empty()) model_.report(st.message);
                        }
                    }
                },
                &ota_cancel_);
            {
                std::lock_guard<std::mutex> lk(ota_mutex_);
                ota_status_ = res;
            }
            if (res.phase == ota::Phase::ReadyToRelaunch) {
                {
                    std::lock_guard<std::mutex> lk(ota_mutex_);
                    ota_relaunch_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
                }
                ota_relaunch_pending_.store(true);
            } else if (manual && !res.message.empty()) {
                model_.report(res.message);
            }
        } catch (const std::exception &e) {
            ota::Status err_st;
            err_st.phase = ota::Phase::Error;
            err_st.error = e.what();
            err_st.message = std::string("OTA 更新异常：") + e.what();
            {
                std::lock_guard<std::mutex> lk(ota_mutex_);
                ota_status_ = err_st;
            }
            if (manual) model_.report(err_st.message);
        } catch (...) {
            if (manual) model_.report("OTA 更新发生未知异常");
        }
        ota_running_.store(false);
    });
}
void MusicView::poll_ota_relaunch() {
    if (!ota_relaunch_pending_.load()) return;
    std::chrono::steady_clock::time_point due;
    {
        std::lock_guard<std::mutex> lk(ota_mutex_);
        due = ota_relaunch_at_;
    }
    if (std::chrono::steady_clock::now() < due) return;
    if (!ota_relaunch_pending_.exchange(false)) return;
    if (ota::arm_switch_relaunch()) {
        brls::Application::quit();
    } else {
        model_.report("更新已就绪，请重新启动应用以生效");
    }
}
void MusicView::ota_tools() {
    if (!ota_) {
        model_.report("当前环境未启用 OTA 更新模块");
        return;
    }
    ota::Status st;
    {
        std::lock_guard<std::mutex> lk(ota_mutex_);
        st = ota_status_;
    }
    st.has_rollback_backup = ota_->has_rollback_backup();
    const std::string source_label =
        (ota_url_ == ota::kDefaultManifestUrl)
            ? std::string("阿里云 HTTPS（官方 OTA）")
            : ota_url_;
    std::string desc = "CloudTune NX 软件更新\n当前版本：v" CLOUDTUNE_VERSION " (b" +
                       std::to_string(st.current_build > 0 ? st.current_build : 1) + ")\n自动更新：" +
                       (auto_ota_ ? "已开启（启动时自动静默更新）" : "已关闭") +
                       "\n更新源：" + source_label;
    if (!st.message.empty()) desc += "\n状态：" + st.message;
    auto *d = new MusicDialog(desc, reduced_motion_);
    d->addButton("立即检查并更新", [this] { start_ota_check(true); });
    d->addButton(auto_ota_ ? "关闭自动更新" : "开启自动更新", [this] {
        auto_ota_ = !auto_ota_;
        save_ota_preferences();
        model_.report(auto_ota_ ? "已开启自动 OTA 更新" : "已关闭自动 OTA 更新");
    });
    d->addButton("更改更新源", [this] {
        brls::Application::getImeManager()->openForText(
            [this](std::string url) {
                ota_url_ = url.empty() ? std::string(ota::kDefaultManifestUrl) : url;
                if (ota_) ota_->set_manifest_url(ota_url_);
                save_ota_preferences();
                model_.report("OTA 更新地址已更新");
            },
            "OTA 清单地址 (HTTPS)", "留空恢复默认地址", 256, ota_url_);
    });
    if (st.has_rollback_backup) {
        d->addButton("回滚上一版本", [this] {
            if (!ota_ || ota_running_.load()) return;
            const auto res = ota_->rollback_last_update();
            {
                std::lock_guard<std::mutex> lk(ota_mutex_);
                ota_status_ = res;
                if (res.relaunch_needed)
                    ota_relaunch_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
            }
            if (!res.message.empty()) model_.report(res.message);
            if (res.relaunch_needed) ota_relaunch_pending_.store(true);
        });
    }
    d->addButton("返回", [] {});
    d->open();
}
float MusicView::text(NVGcontext *v, float x, float y, float sz, NVGcolor c, const std::string &s, float w) {
    nvgSave(v); nvgIntersectScissor(v, x, y - sz, w, sz * 1.7f);
    nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
    nvgFontSize(v, sz); nvgTextAlign(v, NVG_ALIGN_LEFT | NVG_ALIGN_BASELINE); nvgFillColor(v, c);
    float drawn_w = nvgTextBounds(v, 0, 0, s.c_str(), nullptr, nullptr);
    if (drawn_w <= w) {
        nvgText(v, x, y, s.c_str(), nullptr);
    } else {
        std::vector<size_t> b{0}; b.reserve(s.size() + 1);
        for (size_t i = 1; i < s.size(); ++i)
            if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) b.push_back(i);
        b.push_back(s.size());
        size_t lo = 0, hi = b.size() - 1;
        std::string trial; trial.reserve(s.size() + 4);
        float best_w = 0.f;
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            trial.assign(s, 0, b[mid]); trial += "…";
            const float tw = nvgTextBounds(v, 0, 0, trial.c_str(), nullptr, nullptr);
            if (tw <= w) { lo = mid; best_w = tw; } else hi = mid - 1;
        }
        trial.assign(s, 0, b[lo]); trial += "…";
        drawn_w = lo ? best_w : nvgTextBounds(v, 0, 0, trial.c_str(), nullptr, nullptr);
        nvgText(v, x, y, trial.c_str(), nullptr);
    }
    nvgRestore(v);
    return std::clamp(drawn_w, 0.f, std::max(0.f, w));
}
void MusicView::button(NVGcontext *v, float x, float y, float w, const std::string &title, bool selected) {
    const auto &p = palette();
    const float h = 44.f, r = 11.f;
    if (selected) {
        glass_panel(v, x, y, w, h, r, nvg(p.red), nvgRGBA(255, 255, 255, 48));
        text(v, x + 16, y + 28, 15, nvg(p.on_accent), title, w - 32);
    } else {
        glass_panel(v, x, y, w, h, r, nvg(p.control), nvg(p.hairline));
        text(v, x + 16, y + 28, 15, nvg(p.ink), title, w - 32);
    }
}
void MusicView::options(const std::string &title, const std::vector<std::string> &values,
                        std::function<void(int)> f, int selected) {
    apply_borealis_theme();
    brls::Application::pushActivity(new brls::Activity(new MusicDropdown(
        title, values, selected, [f](int i) { if (i >= 0) f(i); }, reduced_motion_, palette())));
}
void MusicView::switch_page(Page p) {
    const auto s = model_.snapshot();
    if (p == Page::Player) {
        player_open_ = !player_open_; page_time_ = 0;
        if (player_open_ && s.page == Page::Account) model_.cancel_qr();
        return;
    }
    const bool leaving_account = s.page == Page::Account && p != Page::Account;
    if (leaving_account) model_.cancel_qr();
    if (s.busy && !leaving_account) return;
    play_first_.reset(); remember(s); player_open_ = false;
    nav_ = int(std::find(std::begin(kNavOrder), std::end(kNavOrder), int(p)) - std::begin(kNavOrder));
    region_ = ui::Region::Content;
    if (s.page == p && !s.collection) return;
    reset_content(); model_.browse(p); reconcile(model_.snapshot()); page_time_ = 0;
}
void MusicView::back() {
    play_first_.reset();
    if (player_open_) { player_open_ = false; page_time_ = 0; return; }
    auto s = model_.snapshot();
    if (s.page == Page::Account && (!s.qr_key.empty() || !s.qr_url.empty() || !s.qr_message.empty())) model_.cancel_qr();
    else if (s.collection) { remember(s); model_.back(); reconcile(model_.snapshot()); page_time_ = 0; }
    else region_ = region_ == ui::Region::Sidebar ? ui::Region::Content : ui::Region::Sidebar;
}
void MusicView::confirm_exit() {
    options("退出 CloudTune NX",
            {"继续听歌", player_.background() ? "退出应用（后台服务保持运行）" : "退出应用（停止前台播放）"},
            [](int i) { if (i == 1) brls::Application::quit(); });
}
bool MusicView::save_preferences() {
    try {
        storage::write_file(model_.directory() + "/ui.json",
            Json{{"reduced_motion", reduced_motion_},
                 {"safe_scale", safe_scale_},
                 {"performance_mode", performance_mode_},
                 {"keep_awake_mode", keep_awake_mode_id(keep_awake_mode_)},
                 {"theme_mode", ui::theme_mode_id(theme_mode_)},
                 {"vip_badge_mode", vip_mode_id(vip_badge_mode_)}}.dump(2));
        model_.report("界面偏好已保存");
        return true;
    } catch (...) {
        model_.report("界面偏好保存失败，本次仍然生效");
        return false;
    }
}
void MusicView::apply_borealis_theme() {
    if (auto *platform = brls::Application::getPlatform()) {
        platform->setThemeVariant(theme_mode_ == ui::ThemeMode::Light
                                      ? brls::ThemeVariant::LIGHT
                                      : brls::ThemeVariant::DARK);
    }
}
void MusicView::set_theme_mode(ui::ThemeMode mode) {
    theme_mode_ = mode;
    apply_borealis_theme();
    if (!save_preferences()) return;
    model_.report(mode == ui::ThemeMode::Light ? "主题风格已切换为明亮"
                                               : "主题风格已切换为暗黑");
}
void MusicView::set_vip_badge_mode(ui::VipBadgeMode mode) {
    vip_badge_mode_ = mode;
    if (!save_preferences()) return;
    const bool acct_vip = model_.snapshot().account_vip;
    model_.report(mode == ui::VipBadgeMode::AlwaysOn  ? "VIP 曲目标识已设为始终开启"
                : mode == ui::VipBadgeMode::AlwaysOff ? "VIP 曲目标识已设为始终关闭"
                : acct_vip                            ? "VIP 曲目标识：自动（当前会员账号已关闭）"
                                                      : "VIP 曲目标识：自动（当前非会员已开启）");
}
void MusicView::set_keep_awake_mode(KeepAwakeMode mode) {
    keep_awake_mode_ = mode;
    if (performance_)
        performance_->set_keep_awake_mode(mode);
    if (!save_preferences()) return;
    if (performance_)
        model_.report(performance_->keep_awake_feedback());
    else
        model_.report(mode == KeepAwakeMode::Always ? "屏幕常亮：始终常亮（将在 Switch 前台生效）"
                    : mode == KeepAwakeMode::Off    ? "屏幕常亮已关闭，恢复系统自动休屏"
                                                    : "屏幕常亮：播放时常亮（暂停后允许休屏）");
}
void MusicView::sync_keep_awake() {
    if (performance_)
        performance_->set_playing(is_media_playback_active(playback_, airplay_));
}
void MusicView::display_options() {
    std::vector<std::string> vals{reduced_motion_ ? "减少动态效果：已开启" : "减少动态效果：已关闭",
                                  "画面范围：100%", "画面范围：95%", "画面范围：90%", "关于 CloudTune NX",
                                  auto_ota_ ? "软件更新 · 自动 OTA 已开启" : "软件更新 · 自动 OTA 已关闭"};
    options("显示与更新", vals, [this](int i) {
        if (i == 5) { ota_tools(); return; }
        if (i == 4) {
            auto *d = new MusicDialog("CloudTune NX " CLOUDTUNE_VERSION "\nBorealis / libnx · GPL-3.0-or-later\nMP3 / AAC / FLAC 无损播放"
                                      "\n后台服务与 Tesla 覆盖层支持游戏内无缝聆听。", reduced_motion_);
            d->addButton("返回", [] {}); d->open(); return;
        }
        if (i == 0) reduced_motion_ = !reduced_motion_; else safe_scale_ = 1.f - (i - 1) * .05f;
        save_preferences();
    });
}
int MusicView::item_count(const Snapshot &s) const {
    return s.page == Page::Settings ? SettingsCount : s.page == Page::Account ? account_rows(s)
         : std::max(1, int(s.items.size()) + (s.more ? 1 : 0));
}
int MusicView::visible_rows(const Snapshot &s) const {
    return s.page == Page::Settings ? ui::SettingsVisible : s.page == Page::Account ? account_rows(s)
         : grid(s) ? 1 : ui::list_rows(content_top(s));
}
float MusicView::content_top(const Snapshot &s) const {
    return s.page == Page::Settings ? ui::setting(0).y
         : s.collection ? 270.f : s.page == Page::Discover ? 292.f : grid(s) ? 224.f : 210.f;
}
void MusicView::reset_content() { selection_ = scroll_ = header_ = 0; anchor_.clear(); view_key_.clear(); region_ = ui::Region::Content; }
void MusicView::remember(const Snapshot &s) {
    if (s.busy) return;
    Bookmark b{selection_, scroll_, header_, region_ == ui::Region::Sidebar ? ui::Region::Content : region_, ""};
    if (selection_ >= 0 && selection_ < int(s.items.size())) b.item = media_key(s.items[selection_]);
    const auto key = view_key(s);
    if (bookmarks_.size() >= 64 && !bookmarks_.count(key)) bookmarks_.erase(bookmarks_.begin());
    bookmarks_[key] = std::move(b);
}
void MusicView::reconcile(const Snapshot &s) {
    display_ = s;
    if (account_id_ != s.user_id) {
        account_id_ = s.user_id; bookmarks_.clear(); view_key_.clear(); anchor_.clear(); selection_ = scroll_ = 0;
    }
    if (s.busy) return;
    const auto key = view_key(s);
    if (view_key_ != key) {
        selection_ = scroll_ = header_ = 0; anchor_.clear();
        if (const auto it = bookmarks_.find(key); it != bookmarks_.end()) {
            selection_ = it->second.selection; scroll_ = it->second.scroll;
            header_ = it->second.header; anchor_ = it->second.item;
            if (region_ != ui::Region::Sidebar) region_ = it->second.region;
        } else if (s.page == Page::Queue) {
            for (size_t i = 0; i < s.items.size(); ++i) if (s.items[i].id == playback_.track_id) selection_ = int(i);
        }
        page_time_ = 0; view_key_ = key;
    }
    if (!anchor_.empty())
        if (auto it = std::find_if(s.items.begin(), s.items.end(), [this](const Media &m) { return media_key(m) == anchor_; });
            it != s.items.end())
            selection_ = int(it - s.items.begin());
    selection_ = std::clamp(selection_, 0, item_count(s) - 1);
    scroll_ = ui::move(selection_, scroll_, item_count(s), grid(s) ? 4 : 1, visible_rows(s), 0).scroll;
    header_ = std::clamp(header_, 0, std::max(0, int(headers(s).size()) - 1));
    anchor_ = selection_ < int(s.items.size()) ? media_key(s.items[selection_]) : "";
}
void MusicView::navigate(int d) {
    auto s = display_;
    if (player_open_) {
        if (d == -2 || d == 2) {
            if (!airplay_source(playback_) && playback_.duration_ms)
                player_.command(NcmCommand_Seek, uint32_t(std::clamp<int64_t>(int64_t(playback_.position_ms) + (d > 0 ? 10000 : -10000), 0, playback_.duration_ms)));
        } else adjust_volume(-d * 50);
        return;
    }
    if (region_ == ui::Region::Sidebar) {
        if (d == -1 || d == 1) nav_ = std::clamp(nav_ + d, 0, 7);
        else if (d == 2) region_ = ui::Region::Content;
        return;
    }
    if (region_ == ui::Region::Playback) {
        if (d == -1) region_ = ui::Region::Content;
        else if (d == -2) transport_ = std::max(0, transport_ - 1);
        else if (d == 2) transport_ = std::min(5, transport_ + 1);
        return;
    }
    const auto ctrls = headers(s);
    if (region_ == ui::Region::Header) {
        if (d == 1) region_ = ui::Region::Content;
        else if (d == -2 && header_ == 0) region_ = ui::Region::Sidebar;
        else if (d == -2) --header_;
        else if (d == 2) header_ = std::min(header_ + 1, std::max(0, int(ctrls.size()) - 1));
        return;
    }
    auto res = ui::move(selection_, scroll_, item_count(s), grid(s) ? 4 : 1, visible_rows(s), d);
    selection_ = res.index; scroll_ = res.scroll;
    if (res.edge == ui::Edge::Left) region_ = ui::Region::Sidebar;
    if (res.edge == ui::Edge::Above && !ctrls.empty()) region_ = ui::Region::Header;
    if (res.edge == ui::Edge::Below) { region_ = ui::Region::Playback; transport_ = 2; }
    anchor_ = selection_ < int(s.items.size()) ? media_key(s.items[selection_]) : "";
}
void MusicView::scroll_rows(int rows) {
    const auto s = display_;
    if (s.page == Page::Account || player_open_) return;
    const int cols = grid(s) ? 4 : 1, vis = visible_rows(s), count = item_count(s);
    scroll_ = std::clamp(scroll_ + rows, 0, std::max(0, (count + cols - 1) / cols - vis));
    selection_ = std::clamp(selection_, scroll_ * cols, std::max(scroll_ * cols, std::min(count - 1, (scroll_ + vis) * cols - 1)));
    region_ = ui::Region::Content;
    anchor_ = s.page != Page::Settings && selection_ < int(s.items.size()) ? media_key(s.items[selection_]) : "";
}
void MusicView::input_search() {
    if (model_.snapshot().busy) return;
    brls::Application::getImeManager()->openForText([this](std::string s) {
        if (!s.empty()) { remember(model_.snapshot()); reset_content(); player_open_ = false; nav_ = 2; model_.search(s); }
    }, "搜索网易云音乐", "歌曲、歌单、专辑、歌手", 80, model_.snapshot().search_query);
}
void MusicView::account_tools() {
    const auto s = model_.snapshot();
    std::vector<std::string> names; int sel = 0;
    for (const auto &a : s.accounts) {
        if (a.user_id == s.user_id) sel = int(names.size());
        names.push_back((a.user_id == s.user_id ? "当前 · " : "") + a.nickname + "  (ID " + std::to_string(a.user_id) + ")");
    }
    names.push_back("＋ 扫码添加账号");
    options("账号管理 · 已保存 " + std::to_string(s.accounts.size()) + " 个账号", names,
            [this, accounts = s.accounts](int i) {
                if (i < int(accounts.size())) account_actions(accounts[i].user_id);
                else { switch_page(Page::Account); model_.login_qr(); }
            }, sel);
}
void MusicView::account_actions(uint64_t uid) {
    const auto s = model_.snapshot();
    const auto it = std::find_if(s.accounts.begin(), s.accounts.end(), [uid](const auto &a) { return a.user_id == uid; });
    if (it == s.accounts.end()) return;
    const auto nick = it->nickname;
    auto *d = new MusicDialog(nick + "\nID " + std::to_string(uid) +
        (s.user_id == uid ? "\n当前正在使用此账号" : "\n切换后使用该账号的音乐资料库"), reduced_motion_);
    if (s.user_id != uid)
        d->addButton("切换账号", [this, uid] { model_.switch_account(uid); model_.refresh_account(); selection_ = scroll_ = 0; });
    d->addButton("移除此账号", [this, uid, nick] {
        auto *c = new MusicDialog("从此设备移除「" + nick + "」的登录信息？\n再次使用时需要重新扫码登录。", reduced_motion_);
        c->addButton("取消", [] {});
        c->addButton("确认移除", [this, uid] { model_.remove_account(uid); selection_ = scroll_ = 0; });
        c->open();
    });
    d->addButton("返回", [] {}); d->open();
}
void MusicView::activate() {
    press_time_ = 0;
    if (player_open_) { play_pause(); return; }
    if (region_ == ui::Region::Sidebar) { switch_page(static_cast<Page>(kNavOrder[nav_])); return; }
    if (region_ == ui::Region::Playback) { activate_transport(transport_); return; }
    auto s = display_;
    if (!model_.can_activate(s)) { reconcile(model_.snapshot()); return; }
    if (region_ == ui::Region::Header) { activate_header(s); return; }
    if (s.page == Page::Account) {
        if (selection_ == 0) model_.login_qr();
        else if (selection_ == 1) account_tools();
        else if (selection_ == 2 && s.user_id) model_.check_in();
        return;
    }
    if (s.page == Page::Settings) {
        if (selection_ == AccountSetting) account_tools();
        else if (selection_ == QualitySetting) {
            std::vector<std::string> labels; int cur = 0;
            const std::string q = s.quality == "extreme" ? "exhigh" : s.quality;
            for (int i = 0; i < int(std::size(kQualities)); ++i) {
                labels.push_back(kQualities[i].label);
                if (q == kQualities[i].id) cur = i;
            }
            options("播放音质 · 取决于账号与曲目权益", labels, [this](int i) { model_.set_quality(kQualities[i].id); }, cur);
        } else if (selection_ == ProxySetting)
            brls::Application::getImeManager()->openForText([this](std::string px) { model_.set_proxy(px); },
                                                            "HTTP / SOCKS5 代理", "留空使用直连", 200, s.proxy);
        else if (selection_ == AirplaySetting) airplay_tools();
        else if (selection_ == PerformanceSetting) performance_tools();
        else if (selection_ == KeepAwakeSetting) {
            options("屏幕常亮 · 切回 HOME 或按电源键仍可正常休屏",
                    {"播放时常亮（推荐 · 暂停后允许休屏）", "始终常亮（软件前台不自动休屏）", "关闭（跟随系统自动休屏）"},
                    [this](int i) {
                        set_keep_awake_mode(i == 1 ? KeepAwakeMode::Always
                                          : i == 2 ? KeepAwakeMode::Off
                                                   : KeepAwakeMode::WhilePlaying);
                    },
                    static_cast<int>(keep_awake_mode_));
        }
        else if (selection_ == ThemeSetting) {
            options("主题风格",
                    {"暗黑（默认 · 适合夜间与 OLED 屏幕）", "明亮（清爽浅色 · 适合白天与强光环境）"},
                    [this](int i) {
                        set_theme_mode(i == 1 ? ui::ThemeMode::Light : ui::ThemeMode::Dark);
                    },
                    static_cast<int>(theme_mode_));
        }
        else if (selection_ == VipBadgeSetting) {
            options("VIP 曲目标识 · 会员默认关闭，非会员默认开启",
                    {"自动（会员关闭 · 非会员开启）", "始终开启", "始终关闭"},
                    [this](int i) {
                        set_vip_badge_mode(i == 1 ? ui::VipBadgeMode::AlwaysOn
                                         : i == 2 ? ui::VipBadgeMode::AlwaysOff
                                                  : ui::VipBadgeMode::Auto);
                    },
                    static_cast<int>(vip_badge_mode_));
        }
        else if (selection_ == StopSetting)
            options("播放控制", {"取消", "停止播放并清空当前音频"}, [this](int i) { if (i == 1) player_.command(NcmCommand_Stop); });
        else if (selection_ == ExitSetting) confirm_exit();
        return;
    }
    if (s.items.empty()) {
        if (s.page == Page::Search) input_search();
        else if (s.page == Page::Library && !s.user_id) switch_page(Page::Account);
        else model_.refresh();
        return;
    }
    if (selection_ == int(s.items.size()) && s.more) { model_.load_more(); return; }
    if (selection_ < 0 || selection_ >= int(s.items.size())) return;
    if (s.items[selection_].kind == MediaKind::Song) {
        if (s.page == Page::Queue) model_.play_queue(s, selection_); else model_.play(s, selection_);
    } else { remember(s); collection_cover_ = s.items[selection_].cover; model_.open(s.items[selection_]); }
}
void MusicView::airplay_tools() {
    airplay_ = player_.airplay_status();
    std::string desc = "AirPlay 1 接收\n状态：" + std::string(airplay_state(airplay_));
    if (airplay_.version == NCM_AIRPLAY_VERSION) {
        const auto name = status_text(airplay_.name), addr = status_text(airplay_.address);
        desc += "\n设备：" + (name.empty() ? std::string("尚未就绪") : name) +
                "\n地址：" + (addr.empty() ? std::string("尚未获取局域网 IP") : addr + (airplay_.port ? ":" + std::to_string(airplay_.port) : ""));
        if (airplay_.state == NcmAirplay_Error && airplay_.message[0]) desc += "\n" + status_text(airplay_.message);
        desc += player_.background() ? "\n退出应用后，后台接收保持运行" : "\n退出应用后，本地接收会停止";
    } else desc += "\n音乐播放仍可使用；更新后台服务后再开启接收。";
    auto *d = new MusicDialog(desc, reduced_motion_);
    if (airplay_.version == NCM_AIRPLAY_VERSION) {
        const bool en = !airplay_.enabled;
        d->addButton(en ? "开启接收" : "关闭接收", [this, en] {
            model_.report(!player_.set_airplay_enabled(en) ? player_.error()
                          : en ? "AirPlay 开启偏好已保存，请查看实际接收状态" : "AirPlay 已关闭，下次启动保持关闭");
            airplay_ = player_.airplay_status();
        });
        d->addButton("断开当前会话", [this] {
            model_.report(!player_.disconnect_airplay() ? player_.error() : "当前 AirPlay 会话已断开");
            airplay_ = player_.airplay_status();
        });
    }
    d->addButton("返回", [] {}); d->open();
}
void MusicView::performance_tools() {
    const std::string desc = performance_
        ? performance_->detail_text()
        : (std::string("Switch 启动性能提升模式\n偏好设置：") +
           (performance_mode_ ? "已开启（默认）" : "已关闭") +
           "\n在 Nintendo Switch 完整应用模式下启动时，将自动开启 CPU 加速与 WLAN 优先。");
    auto *d = new MusicDialog(desc, reduced_motion_);
    const bool next = !performance_mode_;
    d->addButton(next ? "开启性能模式" : "关闭性能模式", [this, next] {
        performance_mode_ = next;
        if (performance_)
            performance_->set_enabled(next);
        save_preferences();
        if (performance_)
            model_.report(performance_->toggle_feedback());
        else
            model_.report(next ? "性能提升模式已开启（将在 Switch 完整应用模式生效）"
                               : "性能提升模式已关闭，已恢复标准功耗");
    });
    d->addButton("返回", [] {});
    d->open();
}
void MusicView::action_x() {
    auto s = model_.snapshot();
    if (player_open_) { s.page = Page::Player; s.collection = false; }
    if ((s.page == Page::Player || s.page == Page::Queue) && airplay_source(playback_)) { airplay_tools(); return; }
    if (s.busy && !player_open_) return;
    if (s.page == Page::Account) { account_tools(); return; }
    if (s.page == Page::Settings) { display_options(); return; }
    if (s.collection) {
        options("收藏与播放", {"收藏 / 取消收藏此歌单或专辑", "喜欢 / 取消喜欢选中歌曲", "心动模式", "刷新"}, [this, s](int i) {
            if (i == 0) model_.subscribe_collection();
            else if (i == 1 && selection_ < int(s.items.size())) model_.like(s.items[selection_].id);
            else if (i == 2) model_.intelligence(playback_.track_id);
            else if (i == 3) model_.refresh();
        });
        return;
    }
    if (s.page == Page::Discover) {
        options("探索分类", {"热门歌单", "精品歌单", "每日推荐歌曲", "私人 FM", "新碟上架", "华语", "电子", "轻音乐", "ACG", "游戏"},
                [this](int i) {
                    static constexpr const char *kCats[] = {"华语", "电子", "轻音乐", "ACG", "游戏"};
                    reset_content();
                    if (i == 0) model_.category("全部");
                    else if (i == 1) model_.category("全部", true);
                    else if (i == 2) model_.daily();
                    else if (i == 3) model_.fm();
                    else if (i == 4) model_.new_albums();
                    else model_.category(kCats[i - 5]);
                });
        return;
    }
    if (s.page == Page::Library) {
        options("资料库", {"我的歌单", "我喜欢的音乐", "收藏专辑", "订阅电台", "音乐云盘"},
                [this](int i) { reset_content(); model_.library_section(i); });
        return;
    }
    if (s.page == Page::Search) {
        options("搜索与筛选", {"输入关键词", "单曲", "歌单", "专辑", "歌手", "歌词", "喜欢选中歌曲", "刷新"}, [this, s](int i) {
            static constexpr int kTypes[] = {1, 1000, 10, 100, 1006};
            if (i == 0) input_search();
            else if (i <= 5) { reset_content(); model_.search(s.search_query, kTypes[i - 1]); }
            else if (i == 6 && selection_ < int(s.items.size()) && s.items[selection_].kind == MediaKind::Song) model_.like(s.items[selection_].id);
            else if (i == 7) model_.refresh();
        });
        return;
    }
    if (s.page == Page::Player || s.page == Page::Queue) {
        options("播放选项", {"喜欢 / 取消喜欢当前歌曲", "随机播放 开/关", "顺序播放", "列表循环", "单曲循环", "私人 FM 不喜欢", "停止播放", "查看播放队列"},
                [this](int i) {
                    if (airplay_source(playback_)) { model_.report("AirPlay 曲目由发送端控制；X 打开接收设置"); return; }
                    if (i == 0) model_.like(playback_.track_id);
                    else if (i == 1) player_.command(NcmCommand_Shuffle, !playback_.shuffle);
                    else if (i == 2) player_.command(NcmCommand_Repeat, NcmRepeat_Off);
                    else if (i == 3) player_.command(NcmCommand_Repeat, NcmRepeat_All);
                    else if (i == 4) player_.command(NcmCommand_Repeat, NcmRepeat_One);
                    else if (i == 5) { model_.fm_dislike(playback_.track_id); player_.command(NcmCommand_Next); }
                    else if (i == 6) player_.command(NcmCommand_Stop);
                    else if (i == 7) switch_page(Page::Queue);
                });
        return;
    }
    model_.refresh();
}
std::vector<std::pair<ui::Rect, std::string>> MusicView::headers(const Snapshot &s) const {
    if (s.collection)
        return {{{420, 178, 156, 44}, "播放全部"}, {{588, 178, 156, 44}, s.subscribed ? "已收藏" : "收藏"}, {{756, 178, 140, 44}, "更多选项"}};
    if (s.page == Page::Discover) {
        return {{{248, 112, 992, 112}, "立即播放"},
                {{878, 240, 108, 36}, "私人 FM"},
                {{998, 240, 114, 36}, "新碟上架"},
                {{1124, 240, 116, 36}, "探索分类"}};
    }
    if (s.page == Page::Library)
        return {{{248, 112, 166, 44}, "我的歌单"}, {{428, 112, 192, 44}, "我喜欢的音乐"}, {{634, 112, 166, 44}, "收藏专辑"},
                {{814, 112, 166, 44}, "订阅电台"}, {{994, 112, 166, 44}, "音乐云盘"}};
    if (s.page == Page::Search)
        return {{{248, 112, 650, 48}, s.search_query.empty() ? "搜索歌曲、专辑、艺人…" : s.search_query},
                {{914, 112, 154, 44}, "筛选分类"}, {{1084, 112, 156, 44}, "刷新"}};
    if (s.page == Page::Charts || s.page == Page::Queue)
        return {{{1084, 112, 156, 44}, s.page == Page::Queue ? "播放选项" : "刷新"}};
    if (s.page == Page::Settings && ota_)
        return {{{1036, 44, 204, 44}, ota_running_.load() ? "正在检查更新…" : "软件更新 · OTA"}};
    return {};
}
void MusicView::activate_header(const Snapshot &s) {
    if (s.busy) return;
    if (s.collection) {
        if (header_ == 0 && !s.items.empty()) model_.play(s, 0);
        else if (header_ == 1) model_.subscribe_collection();
        else if (header_ == 2) action_x();
    } else if (s.page == Page::Discover) {
        const int act = header_;
        if (act == 3) { action_x(); return; }
        reset_content();
        if (act == 0) model_.daily(); else if (act == 1) model_.fm(); else model_.new_albums();
        reconcile(model_.snapshot());
    } else if (s.page == Page::Library) {
        const int sec = header_; reset_content(); model_.library_section(sec); reconcile(model_.snapshot());
    } else if (s.page == Page::Search) {
        if (header_ == 0) input_search(); else if (header_ == 1) action_x(); else model_.refresh();
    } else if (s.page == Page::Queue) action_x();
    else if (s.page == Page::Settings) ota_tools();
    else model_.refresh();
}
void MusicView::play_pause() {
    playback_ = player_.status();
    if (playback_.track_id || airplay_source(playback_)) { play_first_.reset(); player_.command(NcmCommand_PlayPause); return; }
    if (play_first_) return;
    const auto s = display_;
    if (!model_.can_activate(s)) { reconcile(model_.snapshot()); return; }
    if (s.items.empty()) { model_.report("当前列表暂无可播放的歌曲"); return; }
    if (s.items.front().kind == MediaKind::Song) {
        if (s.page == Page::Queue) model_.play_queue(s, 0); else model_.play(s, 0);
        return;
    }
    remember(s);
    const auto &first = s.items.front();
    play_first_ = PlayFirstRequest{s.page, s.user_id, first.id, first.kind};
    collection_cover_ = first.cover;
    model_.open(first);
}
void MusicView::finish_play_first(const Snapshot &s) {
    if (!play_first_) return;
    if (playback_.track_id || airplay_source(playback_) || s.user_id != play_first_->user_id) { play_first_.reset(); return; }
    if (s.busy) return;
    const auto req = *play_first_; play_first_.reset();
    if (!s.error.empty() || !s.collection || s.page != req.page || s.collection_id != req.collection_id || s.collection_kind != req.kind) return;
    if (!s.items.empty() && s.items.front().kind == MediaKind::Song) model_.play(s, 0);
    else model_.report("当前歌单暂无可播放的歌曲");
}
void MusicView::set_volume(uint32_t permille) {
    permille = std::min<uint32_t>(permille, NCM_VOLUME_MAX);
    if (permille > 0) last_nonzero_volume_ = permille;
    playback_.volume_permille = permille;
    volume_override_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(450);
    volume_hud_time_ = 0;
    player_.command(NcmCommand_Volume, permille);
}
void MusicView::adjust_volume(int delta_permille) {
    const int next = std::clamp<int>(static_cast<int>(playback_.volume_permille) + delta_permille, 0,
                                     static_cast<int>(NCM_VOLUME_MAX));
    set_volume(static_cast<uint32_t>(next));
}
void MusicView::toggle_mute() {
    if (playback_.volume_permille > 0) {
        last_nonzero_volume_ = playback_.volume_permille;
        set_volume(0);
    } else {
        set_volume(last_nonzero_volume_ > 0 ? last_nonzero_volume_ : NCM_VOLUME_DEFAULT);
    }
}
void MusicView::activate_transport(int i) {
    press_time_ = 0;
    if (i == 0 && !player_open_) { switch_page(Page::Player); return; }
    if (i == 1) player_.command(NcmCommand_Previous);
    else if (i == 2) play_pause();
    else if (i == 3) player_.command(NcmCommand_Next);
    else if (i == 4) { if (!player_open_) switch_page(Page::Queue); else if (!airplay_source(playback_) && playback_.track_id) model_.like(playback_.track_id); }
    else if (i == 5 && player_open_) switch_page(Page::Queue);
    else if ((i == 5 && !player_open_) || (i == 0 && player_open_))
        options("音量调节（ZL − / ZR + · 最高 150%）",
                {"静音 (0%)", "25%", "50%", "75%", "100% (默认)", "125% (增益)", "150% (最大增益)"},
                [this](int k) { set_volume(static_cast<uint32_t>(k * 250)); },
                std::clamp(int((playback_.volume_permille + 125) / 250), 0, 6));
}
void MusicView::tap(float x, float y) {
    if (x < 0 || x >= ui::Width || y < 0 || y >= ui::Height) return;
    if ((player_open_ && y >= 566 && y < 641) || (!player_open_ && y >= ui::MiniTop && y < ui::HintsTop)) {
        if (!player_open_) {
            if (ui::mini_volume_down().contains(x, y)) {
                transport_ = 5; region_ = ui::Region::Playback; adjust_volume(-50); return;
            }
            if (ui::mini_volume_up().contains(x, y)) {
                transport_ = 5; region_ = ui::Region::Playback; adjust_volume(+50); return;
            }
        }
        for (int i = 0; i < 6; ++i)
            if (ui::transport(i, player_open_).contains(x, y)) {
                transport_ = i; if (!player_open_) region_ = ui::Region::Playback; activate_transport(i); return;
            }
        const ui::Rect prog = player_open_ ? ui::Rect{540, 580, 550, 44} : ui::Rect{620, 612, 344, 44};
        if (prog.contains(x, y) && !airplay_source(playback_) && playback_.duration_ms)
            player_.command(NcmCommand_Seek, uint32_t(playback_.duration_ms * std::clamp((x - prog.x) / prog.w, 0.f, 1.f)));
        return;
    }
    if (player_open_) {
        if (ui::Rect{48, 28, 140, 44}.contains(x, y)) back();
        else if (ui::Rect{641, 484, 310, 44}.contains(x, y)) action_x();
        else if (ui::Rect{82, 129, 414, 414}.contains(x, y)) activate();
        return;
    }
    for (int i = 0; i < 8; ++i)
        if (nav_rect(i).contains(x, y)) { nav_ = i; switch_page(static_cast<Page>(kNavOrder[i])); return; }
    auto s = display_;
    const auto ctrls = headers(s);
    for (size_t i = 0; i < ctrls.size(); ++i)
        if (ctrls[i].first.contains(x, y)) { region_ = ui::Region::Header; header_ = int(i); activate(); return; }
    if (s.page == Page::Account) {
        for (int i = 0; i < item_count(s); ++i)
            if (ui::account(i).contains(x, y)) {
                selection_ = i; region_ = ui::Region::Content; activate(); return;
            }
    } else if (s.page == Page::Settings) {
        for (int slot = 0; slot < ui::SettingsVisible; ++slot) {
            const int idx = scroll_ + slot;
            if (idx >= 0 && idx < SettingsCount && ui::setting(slot).contains(x, y)) {
                selection_ = idx; region_ = ui::Region::Content; activate(); return;
            }
        }
    } else if (s.items.empty()) {
        if (ui::Rect{632, 440, 224, 44}.contains(x, y)) { region_ = ui::Region::Content; activate(); }
    } else {
        const int cols = grid(s) ? 4 : 1;
        for (int k = 0; k < cols * visible_rows(s); ++k) {
            const auto b = grid(s) ? ui::card(k, content_top(s)) : ui::row(k, content_top(s));
            const int idx = scroll_ * cols + k;
            if (idx < item_count(s) && b.contains(x, y)) {
                selection_ = idx; anchor_ = idx < int(s.items.size()) ? media_key(s.items[idx]) : "";
                region_ = ui::Region::Content; activate(); return;
            }
        }
    }
}
void MusicView::begin_artwork_frame(NVGcontext *v) {
    ++artwork_frame_;
    while (textures_.size() > 48) {
        const auto oldest = std::min_element(textures_.begin(), textures_.end(),
                                             [](const auto &a, const auto &b) { return a.second.last_frame < b.second.last_frame; });
        if (oldest->second.id > 0) nvgDeleteImage(v, oldest->second.id);
        textures_.erase(oldest);
    }
}
int MusicView::cover_texture(NVGcontext *v, const Snapshot &s, const std::string &url) {
    const auto it = s.images.find(url);
    if (it == s.images.end()) return 0;
    auto &tex = textures_[it->second]; tex.last_frame = artwork_frame_;
    const auto now = std::chrono::steady_clock::now();
    if (tex.id <= 0 && now >= tex.retry_after) {
        tex.id = nvgCreateImage(v, it->second.c_str(), 0);
        tex.retry_after = now + std::chrono::seconds(1);
    }
    return tex.id;
}
void MusicView::cover(NVGcontext *v, const Snapshot &s, const std::string &url, float x, float y, float sz, float r) {
    const auto &p = palette();
    if (const int tex = cover_texture(v, s, url); tex > 0) {
        fill_paint(v, x, y, sz, sz, r, nvgImagePattern(v, x, y, sz, sz, 0, tex, 1));
    } else {
        fill_paint(v, x, y, sz, sz, r,
                   nvgLinearGradient(v, x, y, x + sz, y + sz, nvg(p.cover_grad_start), nvg(p.cover_grad_end)));
        nvgBeginPath(v); nvgCircle(v, x + sz * .5f, y + sz * .5f, sz * .30f);
        nvgStrokeColor(v, nvg(p.cover_ring)); nvgStrokeWidth(v, 1.f); nvgStroke(v);
        circle(v, x + sz * .5f, y + sz * .5f, sz * .13f, nvg(p.red));
        circle(v, x + sz * .5f, y + sz * .5f, sz * .035f, nvg(p.cover_center));
    }
    stroke_rect(v, x, y, sz, sz, r, nvg(p.hairline_strong), 1.f);
}
void MusicView::vinyl(NVGcontext *v, const Snapshot &s, float x, float y, float r) {
    const auto &p = palette();
    // Deep acoustic platter shadow
    nvgBeginPath(v); nvgCircle(v, x, y + 16, r + 24);
    nvgFillPaint(v, nvgRadialGradient(v, x, y + 16, r * .62f, r + 28,
                                      nvgRGBA(0, 0, 0, p.turntable_shadow_alpha), nvgRGBA(0, 0, 0, 0)));
    nvgFill(v);
    // Machined anodized platter ring
    circle(v, x, y, r + 3.5f, nvg(p.turntable_bezel));
    nvgBeginPath(v); nvgCircle(v, x, y, r + 3.f);
    nvgStrokePaint(v, nvgLinearGradient(v, x - r, y - r, x + r, y + r,
                                        nvg(p.turntable_bezel_rim), nvg_alpha(p.turntable_bezel_rim, .2f)));
    nvgStrokeWidth(v, 1.2f); nvgStroke(v);
    // Matte obsidian vinyl disc
    circle(v, x, y, r, nvgRGB(10, 10, 13));
    nvgStrokeWidth(v, .65f);
    for (float gr = r * .43f; gr < r - 5; gr += 3.5f) {
        nvgBeginPath(v); nvgCircle(v, x, y, gr);
        nvgStrokeColor(v, nvgRGBA(255, 255, 255, int(gr) % 14 == 0 ? 22 : 11));
        nvgStroke(v);
    }
    // Rotating anisotropic specular sheen & center album label
    nvgSave(v); nvgTranslate(v, x, y); nvgRotate(v, angle_);
    for (int i = 0; i < 2; ++i) {
        nvgBeginPath(v); nvgMoveTo(v, 0, 0);
        nvgArc(v, 0, 0, r - 2, i * 3.14159f + .08f, i * 3.14159f + .72f, NVG_CW);
        nvgClosePath(v);
        nvgFillPaint(v, nvgLinearGradient(v, -r, 0, r, 0, nvgRGBA(255, 255, 255, 2), nvgRGBA(255, 255, 255, 24)));
        nvgFill(v);
    }
    const auto art = track_artwork(s, playback_);
    const float fade = reduced_motion_ ? 1.f : ease(cover_time_, .22f);
    const float lbl = r * .39f;
    circle(v, 0, 0, lbl + 2.f, nvgRGB(14, 14, 18));
    if (fade < 1) cover(v, s, previous_artwork_, -lbl, -lbl, lbl * 2, lbl);
    nvgSave(v); nvgGlobalAlpha(v, fade); cover(v, s, art, -lbl, -lbl, lbl * 2, lbl); nvgRestore(v);
    // Machined aluminum spindle hub
    circle(v, 0, 0, 10.5f, nvgRGB(218, 218, 224));
    circle(v, 0, 0, 4.2f, nvg(p.bg));
    nvgRestore(v);
    // Articulated brushed-titanium tonearm
    nvgSave(v); nvgTranslate(v, x + r * .92f, y - r * .92f); nvgRotate(v, tonearm_);
    const auto arm_sh = static_cast<unsigned char>(std::clamp(90.f * p.shadow_scale + 18.f, 24.f, 90.f));
    line(v, 2, 4, -28, 79, nvgRGBA(0, 0, 0, arm_sh), 8);
    line(v, -28, 79, -44, 158, nvgRGBA(0, 0, 0, arm_sh), 5);
    // Counterweight behind pivot
    rect(v, -6, -34, 14, 22, nvgRGB(88, 88, 98), 4);
    stroke_rect(v, -6, -34, 14, 22, 4, nvg(p.hairline_strong), .8f);
    // Main wand
    line(v, 0, 0, -28, 75, nvgRGB(152, 152, 162), 6.5f);
    line(v, -28, 75, -45, 152, nvgRGB(196, 196, 206), 4.5f);
    // Headshell & crimson stylus indicator
    rect(v, -55, 144, 18, 34, nvgRGB(218, 218, 226), 4);
    stroke_rect(v, -55, 144, 18, 34, 4, nvg(p.hairline_strong), .8f);
    rect(v, -52, 170, 12, 4, nvg(p.red), 2);
    // Gimbal bearing housing
    circle(v, 0, 0, 18, nvg(p.turntable_gimbal));
    nvgBeginPath(v); nvgCircle(v, 0, 0, 18); nvgStrokeColor(v, nvg(p.hairline_strong)); nvgStrokeWidth(v, 1.f); nvgStroke(v);
    circle(v, 0, 0, 9, nvgRGB(182, 182, 192));
    circle(v, 0, 0, 3.5f, nvg(p.bg));
    nvgRestore(v);
}
void MusicView::focus_ring(NVGcontext *v, ui::Rect r, float rad) {
    const auto &p = palette();
    focus_target_ = r;
    const float a = reduced_motion_ ? 1.f : .65f + .35f * ease(focus_time_, .14f);
    // Soft luminous outer halo
    nvgBeginPath(v); nvgRoundedRect(v, r.x - 5.5f, r.y - 5.5f, r.w + 11.f, r.h + 11.f, rad + 5.5f);
    nvgStrokeColor(v, nvg_alpha(p.focus_halo, a));
    nvgStrokeWidth(v, 5.f); nvgStroke(v);
    // Precision contrast ring (titanium-white in Dark, anodized-graphite in Light)
    nvgBeginPath(v); nvgRoundedRect(v, r.x - 3.f, r.y - 3.f, r.w + 6.f, r.h + 6.f, rad + 3.f);
    nvgStrokeColor(v, nvg_alpha(p.focus_ring, a));
    nvgStrokeWidth(v, 2.2f); nvgStroke(v);
    if (press_time_ < .09f) rect(v, r.x, r.y, r.w, r.h, nvg(p.press_flash), rad);
}
void MusicView::paint_sidebar(NVGcontext *v, const Snapshot &s) {
    const auto &p = palette();
    rect(v, 0, 0, 208, ui::MiniTop, nvg(p.sidebar));
    line(v, 208, 0, 208, ui::MiniTop, nvg(p.hairline), 1.f);
    if (app_icon_ < 0) app_icon_ = nvgCreateImage(v, BRLS_ASSET("icon/icon.png"), NVG_IMAGE_GENERATE_MIPMAPS);
    if (app_icon_ > 0) {
        soft_shadow(v, p, 24, 38, 34, 34, 9, 12.f, 95);
        fill_paint(v, 24, 38, 34, 34, 9, nvgImagePattern(v, 24, 38, 34, 34, 0, app_icon_, 1));
        stroke_rect(v, 24, 38, 34, 34, 9, nvg(p.hairline_strong), 1.f);
    }
    text(v, 68, 56, 19, nvg(p.ink), "CloudTune", 132);
    rect(v, 68, 63, 28, 15, nvg(p.sel_bg), 4);
    text(v, 74, 74, 10, nvg(p.sel_text), "NX", 22);
    text(v, 28, 118, 11, nvg(p.subtle), "探索", 145);
    text(v, 28, 285, 11, nvg(p.subtle), "资料库", 145);
    line(v, 24, 456, 184, 456, nvg(p.hairline), 1.f);
    for (int i = 0; i < 8; ++i) {
        const auto r = nav_rect(i);
        const bool act = kNavOrder[i] == int(s.page), foc = region_ == ui::Region::Sidebar && i == nav_;
        if (act) {
            glass_panel(v, r.x, r.y, r.w, r.h, 10, nvg(p.sel_bg), nvg(p.sel_rim));
            rect(v, r.x + 2, r.y + 12, 3, 16, nvg(p.red), 1.5f);
        } else if (foc) {
            glass_panel(v, r.x, r.y, r.w, r.h, 10, nvg(p.focus_fill), nvg(p.hairline_strong));
        }
        const auto col = nvg(act ? p.sel_text : foc ? p.ink : p.muted);
        nav_icon(v, kNavOrder[i], 44, r.y + 20, col);
        text(v, 66, r.y + 26, 15, col, kNavOrder[i] == int(Page::Account) && s.user_id ? s.nickname : kLabels[kNavOrder[i]], 114);
        if (foc) focus_ring(v, r, 10);
    }
}
void MusicView::paint_list(NVGcontext *v, const Snapshot &s) {
    const auto &p = palette();
    const auto ctrls = headers(s);
    if (s.collection) {
        soft_shadow(v, p, 248, 70, 148, 148, 14, 24.f, 140);
        cover(v, s, collection_cover_.empty() && !s.items.empty() ? s.items.front().cover : collection_cover_, 248, 70, 148, 14);
        text(v, 420, 88, 12, nvg(p.sel_text), s.collection_kind == MediaKind::Album ? "专辑" : "歌单", 700);
        text(v, 420, 128, 30, nvg(p.ink), s.title, 808);
        text(v, 420, 156, 14, nvg(p.muted), s.subtitle, 808);
        line(v, 248, 232, 1240, 232, nvg(p.hairline), 1.f);
        text(v, 248, 255, 13, nvg(p.subtle), "曲目  ·  " + std::to_string(s.items.size()) + (s.more ? "+" : ""), 600);
        text(v, 1164, 255, 12, nvg(p.subtle), "时长", 70);
    } else if (s.page == Page::Discover) {
        // Acoustic Feature Banner — pure music, zero clip-art
        soft_shadow(v, p, 248, 112, 992, 112, 18, 22.f, 120);
        nvgSave(v); nvgIntersectScissor(v, 248, 112, 992, 112);
        fill_paint(v, 248, 112, 992, 112, 18,
                   nvgLinearGradient(v, 248, 112, 1240, 224, nvg(p.banner_start), nvg(p.banner_end)));
        fill_paint(v, 248, 112, 992, 112, 18,
                   nvgRadialGradient(v, 1120, 168, 20, 360, nvg(p.banner_glow), nvg(p.banner_glow.with_alpha(0))));
        // Precision concentric acoustic rings on the right
        for (int ring = 0; ring < 5; ++ring) {
            nvgBeginPath(v); nvgCircle(v, 1135, 168, 42.f + ring * 26.f);
            nvgStrokeColor(v, nvg_alpha(p.banner_ring, 1.f - ring * .16f));
            nvgStrokeWidth(v, 1.f); nvgStroke(v);
        }
        // Subtle ambient album mosaic on the right with soft vignette
        if (grid(s) && s.items.size() >= 3) {
            for (int m = 2; m >= 0; --m) {
                const float mx = 948.f + m * 76.f, my = 126.f + (m == 1 ? -4.f : 4.f);
                soft_shadow(v, p, mx, my, 84, 84, 11, 16.f, 140);
                cover(v, s, s.items[m].cover, mx, my, 84, 11);
            }
            fill_paint(v, 900, 112, 110, 112, 0,
                       nvgLinearGradient(v, 900, 112, 995, 112, nvg(p.banner_vignette),
                                         nvg(p.banner_vignette.with_alpha(0))));
        } else {
            // Calm acoustic pulse bars
            static constexpr float kBars[] = {24, 42, 60, 36, 54, 72, 46, 28, 48, 32};
            for (int b = 0; b < 10; ++b) {
                const float bh = kBars[b];
                rect(v, 976.f + b * 22.f, 168.f - bh * .5f, 6.f, bh,
                     nvg(b == 5 ? p.red : p.banner_bar_idle), 3.f);
            }
        }
        nvgRestore(v);
        stroke_rect(v, 248, 112, 992, 112, 18, nvg(p.hairline_strong), 1.f);
        text(v, 280, 152, 24, nvg(p.ink), "每日推荐", 360);
        text(v, 280, 178, 13, nvg(p.muted), "依据你的聆听品味，每天清晨更新", 420);
        rect(v, 520, 146, 136, 44, nvg(p.banner_cta_bg), 22);
        play_icon(v, 546, 168, true, 11, nvg(p.banner_cta_fg));
        text(v, 564, 174, 15, nvg(p.banner_cta_fg), "立即播放", 84);
        text(v, 248, 266, 20, nvg(p.ink), s.title.empty() ? "精选歌单" : s.title, 600);
    } else {
        const char *hd = s.page == Page::Queue ? "接下来播放" : s.page == Page::Search ? "搜索结果"
                       : s.page == Page::Charts ? "实时榜单" : "我的收藏";
        text(v, 248, 198, 20, nvg(p.ink), hd, 740);
        if (!s.items.empty()) text(v, 1104, 198, 12, nvg(p.subtle), std::to_string(s.items.size()) + (s.more ? "+ 项" : " 项"), 136);
    }
    for (size_t i = 0; i < ctrls.size(); ++i) {
        const auto &[r, lbl] = ctrls[i];
        const bool is_foc = region_ == ui::Region::Header && header_ == int(i);
        if (s.page == Page::Discover && !s.collection) {
            if (i > 0) {
                glass_panel(v, r.x, r.y, r.w, r.h, 18, nvg(is_foc ? p.focus_fill : p.panel),
                            nvg(is_foc ? p.hairline_strong : p.hairline));
                nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
                nvgFontSize(v, 13);
                const float tw = nvgTextBounds(v, 0, 0, lbl.c_str(), nullptr, nullptr);
                text(v, r.x + std::max(10.f, (r.w - tw) * .5f), r.y + 23, 13, nvg(is_foc ? p.ink : p.muted), lbl, r.w - 16);
            }
            if (is_foc) focus_ring(v, r, 18.f);
        } else {
            button(v, r.x, r.y, r.w, lbl, s.collection && i == 0);
            if (is_foc) focus_ring(v, r, 11);
        }
    }
    if (s.items.empty()) {
        if (s.busy) {
            for (int i = 0; i < 4; ++i) {
                const float lx = 248 + i * 258.f;
                glass_panel(v, lx, 296, 218, 218, 12, nvg(p.panel), nvg(p.hairline));
                rect(v, lx, 526, 156, 12, nvg(p.control), 6);
                rect(v, lx, 548, 98, 10, nvg(p.panel), 5);
            }
            if (region_ == ui::Region::Content) focus_ring(v, {248, 296, 218, 218}, 12);
            text(v, 668, 412, 16, nvg(p.muted), "正在加载音乐…", 300);
        } else {
            circle(v, 744, 316, 42, nvg(p.panel));
            nvgBeginPath(v); nvgCircle(v, 744, 316, 42); nvgStrokeColor(v, nvg(p.hairline)); nvgStrokeWidth(v, 1.f); nvgStroke(v);
            circle(v, 744, 316, 16, nvg(p.sel_bg));
            circle(v, 744, 316, 5, nvg(p.red));
            text(v, 480, 392, 22, nvg(p.ink), !s.error.empty() ? "暂时无法加载音乐"
                 : s.page == Page::Search ? (s.search_query.empty() ? "搜索你想听的音乐" : "没有找到匹配的结果")
                 : s.page == Page::Queue ? "播放队列为空" : "资料库暂无内容", 680);
            text(v, 480, 420, 14, nvg(p.muted), !s.error.empty() ? s.error
                 : s.page == Page::Search ? "输入歌名、艺人或专辑，按 X 切换搜索分类"
                 : s.page == Page::Library && !s.user_id ? "登录网易云音乐账号以同步你的歌单与收藏"
                 : "前往「发现」选择一张歌单开始聆听", 700);
            button(v, 632, 440, 224, s.page == Page::Search ? "输入关键词" : s.page == Page::Library && !s.user_id ? "前往登录" : "重新加载", true);
            if (region_ == ui::Region::Content) focus_ring(v, {632, 440, 224, 44}, 11);
        }
        return;
    }
    const float top = content_top(s);
    const int cols = grid(s) ? 4 : 1, vis = visible_rows(s) * cols, total = int(s.items.size()) + (s.more ? 1 : 0);
    for (int k = 0; k < vis; ++k) {
        const int i = scroll_ * cols + k;
        if (i >= total) break;
        const bool foc = region_ == ui::Region::Content && i == selection_, more = i == int(s.items.size());
        if (grid(s)) {
            const auto r = ui::card(k, top);
            if (more) {
                glass_panel(v, r.x, r.y, 218, 218, 12, nvg(p.panel), nvg(foc ? p.hairline_strong : p.hairline));
                text(v, r.x + 92, r.y + 124, 40, nvg(p.muted), "+", 40);
                text(v, r.x, r.y + 244, 16, nvg(p.ink), "加载更多", 218);
                text(v, r.x, r.y + 266, 13, nvg(p.muted), "按 A 继续浏览", 218);
            } else {
                const auto &m = s.items[i];
                const float g = foc && !reduced_motion_ ? 3.f * ease(focus_time_, .16f) : 0;
                soft_shadow(v, p, r.x - g, r.y - g, 218 + 2 * g, 218 + 2 * g, 12, foc ? 24.f : 14.f, foc ? 155 : 95);
                cover(v, s, m.cover, r.x - g, r.y - g, 218 + 2 * g, 12);
                if (foc) {
                    soft_shadow(v, p, r.x + 168, r.y + 168, 38, 38, 19, 12.f, 140);
                    circle(v, r.x + 187, r.y + 187, 19, nvg(p.red));
                    play_icon(v, r.x + 188, r.y + 187, true, 12, nvg(p.on_accent));
                }
                text(v, r.x, r.y + 244, 16, nvg(p.ink), m.title, 218);
                text(v, r.x, r.y + 266, 13, nvg(p.muted), m.artist.empty() ? std::to_string(m.count) + " 首曲目" : m.artist, 218);
            }
            if (foc) focus_ring(v, r, 12);
        } else {
            const auto r = ui::row(k, top);
            const bool playing = !more && !airplay_source(playback_) && s.items[i].id == playback_.track_id;
            if (foc) glass_panel(v, r.x, r.y, r.w, r.h, 10, nvg(p.focus_fill), nvg(p.hairline_strong));
            else if (playing) glass_panel(v, r.x, r.y, r.w, r.h, 10, nvg(p.playing_bg), nvg(p.playing_rim));
            else if (k < vis - 1) line(v, r.x + 52, r.y + r.h + 4, r.x + r.w - 8, r.y + r.h + 4, nvg(p.row_divider), 1.f);
            if (more) {
                text(v, r.x + 26, r.y + 31, 16, nvg(p.ink), "加载更多结果…", 930);
            } else {
                const auto &m = s.items[i];
                if (playing) {
                    const bool live = playback_.state == NcmPlayback_Playing && !reduced_motion_;
                    for (int j = 0; j < 3; ++j) {
                        const float h = live ? 6.f + 10.f * (.5f + .5f * std::sin(angle_ * 14.f + j * 1.9f))
                                             : (j == 1 ? 15.f : 9.f);
                        rect(v, 263 + j * 5.5f, r.y + 33 - h, 3.f, h, nvg(p.red), 1.5f);
                    }
                } else {
                    text(v, 262, r.y + 30, 12, nvg(p.subtle), std::to_string(i + 1), 34);
                }
                cover(v, s, m.cover, 300, r.y + 4, 42, 7);
                const auto badge = ui::title_badge(640.f, 32.f, 8.f, vip_badge_visible(s) && m.is_vip());
                const float title_w = text(v, 358, r.y + 23, 16, nvg(playing ? p.sel_text : p.ink), m.title, badge.title_max_width);
                if (badge.show_badge)
                    vip_badge(v, p, ui::badge_left(358.f, title_w, badge.title_max_width, 8.f), r.y + 9.f);
                text(v, 358, r.y + 43, 12, nvg(p.muted), m.artist + (m.album.empty() ? "" : " · " + m.album), 640);
                if (s.likes.count(m.id)) text(v, 1078, r.y + 32, 17, nvg(p.red), "♥", 36);
                text(v, 1154, r.y + 30, 13, nvg(p.subtle), duration_text(m.duration_ms), 72);
            }
            if (foc) focus_ring(v, r, 10);
        }
    }
    if (total > vis) {
        const float h = grid(s) ? 266.f : ui::RowPitch * (visible_rows(s) - 1) + ui::RowHeight;
        const float th = std::max(24.f, h * vis / total);
        rect(v, 1256, top, 3, h, nvg(p.track_bg), 1.5f);
        rect(v, 1256, top + (h - th) * std::min(1.f, float(scroll_ * cols) / std::max(1, total - vis)), 3, th, nvg(p.muted), 1.5f);
    }
}
void MusicView::paint_player(NVGcontext *v, const Snapshot &s, bool full) {
    const auto &p = palette();
    const bool inc = airplay_source(playback_), paused = playback_.state != NcmPlayback_Playing;
    const bool has = playback_.track_id || inc;
    std::string title = has ? status_text(playback_.title) : "未在播放";
    std::string artist = has ? status_text(playback_.artist) : "选择一首喜欢的曲目开始聆听";
    if (inc && title.empty()) title = "AirPlay";
    if (inc && artist.empty()) artist = "局域网无损音频接收";
    const auto *cur = current_track(s, playback_);
    const std::string art = cur ? cur->cover : std::string{};
    const bool cur_vip = vip_badge_visible(s) && cur && cur->is_vip();
    if (full) {
        // Subtle Acoustic Room Glow — whisper-soft album wash + dual studio lighting
        if (const int tex = cover_texture(v, s, art); tex > 0) {
            nvgSave(v); nvgIntersectScissor(v, 0, 0, 1280, ui::HintsTop);
            fill_paint(v, -120, -240, 1520, 1520, 0,
                       nvgImagePattern(v, -120, -240, 1520, 1520, 0, tex, p.player_wash_alpha));
            fill_paint(v, 0, 0, 1280, ui::HintsTop, 0,
                       nvgLinearGradient(v, 160, 0, 960, 0, nvg(p.bg.with_alpha(160)), nvg(p.bg.with_alpha(242))));
            fill_paint(v, 0, 0, 1280, ui::HintsTop, 0,
                       nvgLinearGradient(v, 0, 340, 0, ui::HintsTop, nvg(p.bg.with_alpha(0)), nvg(p.bg.with_alpha(252))));
            nvgRestore(v);
        }
        fill_paint(v, 0, 0, 1280, ui::HintsTop, 0,
                   nvgRadialGradient(v, 289, 336, 40, 520, nvg(p.sel_bg), nvg(p.bg.with_alpha(0))));
        // Clean floating top controls
        glass_panel(v, 48, 30, 112, 38, 19, nvg(p.pill_glass), nvg(p.hairline));
        text(v, 76, 54, 15, nvg(p.ink), "‹  返回", 72);
        const std::string mode_lbl = inc ? "AirPlay · 实时" : playback_.repeat == NcmRepeat_One ? "单曲循环"
                                   : playback_.shuffle ? "随机播放" : playback_.repeat == NcmRepeat_All ? "列表循环" : "顺序播放";
        glass_panel(v, 1068, 30, 160, 38, 19, nvg(p.pill_glass), nvg(p.hairline));
        circle(v, 1088, 49, 4, nvg(inc ? p.mint : paused ? p.subtle : p.red));
        text(v, 1100, 54, 13, nvg(p.muted), mode_lbl, 116);
        // Precision Hi-Fi Turntable
        vinyl(v, s, 289, 332, 204);
        // Track Metadata
        text(v, 641, 118, 12, nvg(p.sel_text), inc ? "AIRPLAY" : "正在播放", 540);
        const auto full_badge = ui::title_badge(560.f, 38.f, 10.f, cur_vip);
        const float full_title_w = text(v, 641, 166, 36, nvg(p.ink), title, full_badge.title_max_width);
        if (full_badge.show_badge)
            vip_badge(v, p, ui::badge_left(641.f, full_title_w, full_badge.title_max_width, 10.f), 144.f, 38.f, 20.f, 11.f);
        text(v, 643, 200, 16, nvg(p.muted), artist, 553);
        // Apple Music-Style Spatial Lyrics
        if (inc) {
            text(v, 643, 308, 25, nvg(p.ink), "正在接收 AirPlay 音频", 553);
            text(v, 643, 348, 16, nvg(p.muted), playback_.state == NcmPlayback_Error ? "音频输出异常，请按 X 检查接收设置"
                 : paused ? "本地音频已暂停" : "音量与进度由发送端设备控制", 553);
            text(v, 643, 386, 14, nvg(p.subtle), "按 L / R 结束投送并切回网易云音乐", 553);
        } else if (s.lyrics.empty()) {
            text(v, 643, 326, 22, nvg(p.ink), playback_.track_id ? "纯音乐 / 暂无歌词" : "准备就绪", 553);
            text(v, 643, 362, 15, nvg(p.muted), playback_.track_id ? "静心聆听旋律本身" : "返回浏览并选择任意曲目", 553);
        } else {
            const int act = lyric_index(s.lyrics, playback_.position_ms), first = std::max(0, act - 1);
            nvgSave(v); nvgIntersectScissor(v, 636, 234, 574, 236);
            for (int i = std::max(0, first - 1); i < std::min<int>(s.lyrics.size(), first + 5); ++i) {
                const auto &ly = s.lyrics[i].text; const auto sep = ly.find('\n');
                const float y = 268 + (i - first) * 66 + lyric_offset_;
                const int dist = std::abs(i - act);
                const float alpha = dist == 0 ? 1.f : dist == 1 ? .46f : .22f;
                nvgSave(v); nvgGlobalAlpha(v, alpha);
                if (i == act) circle(v, 645, y - 8, 3.5f, nvg(p.red));
                text(v, i == act ? 660.f : 643.f, y, i == act ? 26.f : 20.f, nvg(p.ink), ly.substr(0, sep), 544);
                if (sep != std::string::npos)
                    text(v, i == act ? 660.f : 644.f, y + 23, 13, nvg(i == act ? p.muted : p.subtle), ly.substr(sep + 1), 542);
                nvgRestore(v);
            }
            // Subtle top & bottom lyric viewport fade
            fill_paint(v, 636, 234, 574, 26, 0,
                       nvgLinearGradient(v, 0, 234, 0, 260, nvg(p.bg.with_alpha(180)), nvg(p.bg.with_alpha(0))));
            fill_paint(v, 636, 444, 574, 26, 0,
                       nvgLinearGradient(v, 0, 444, 0, 470, nvg(p.bg.with_alpha(0)), nvg(p.bg.with_alpha(210))));
            nvgRestore(v);
        }
        button(v, 641, 484, 310, inc ? "X  AirPlay 接收设置" : s.likes.count(playback_.track_id) ? "X  已喜欢 · 播放选项" : "X  喜欢与播放选项");
        text(v, 974, 512, 13, nvg(p.subtle), "↑ ↓ 调节音量", 226);
        line(v, 80, 558, 1200, 558, nvg(p.hairline), 1.f);
    } else {
        // Frosted Mini-Player Dock
        rect(v, 0, ui::MiniTop, 1280, 84, nvg(p.dock));
        line(v, 0, ui::MiniTop, 1280, ui::MiniTop, nvg(p.dock_divider), 1.f);
        const float fade = reduced_motion_ ? 1.f : ease(cover_time_, .22f);
        soft_shadow(v, p, 32, 595, 52, 52, 8, 12.f, 110);
        if (fade < 1) cover(v, s, previous_artwork_, 32, 595, 52, 8);
        nvgSave(v); nvgGlobalAlpha(v, fade); cover(v, s, art, 32, 595, 52, 8); nvgRestore(v);
        const auto mini_badge = ui::title_badge(295.f, 32.f, 7.f, cur_vip);
        const float mini_title_w = text(v, 101, 617, 16, nvg(p.ink), title, mini_badge.title_max_width);
        if (mini_badge.show_badge)
            vip_badge(v, p, ui::badge_left(101.f, mini_title_w, mini_badge.title_max_width, 7.f), 603.f);
        text(v, 101, 639, 13, nvg(p.muted), artist, 295);
    }
    const auto prev = ui::transport(1, full), play = ui::transport(2, full), next = ui::transport(3, full);
    skip_icon(v, prev.x + prev.w / 2, prev.y + prev.h / 2, false, nvg(p.ink));
    const float pr = full ? 26.f : 22.f;
    soft_shadow(v, p, play.x + play.w / 2 - pr, play.y + play.h / 2 - pr, pr * 2, pr * 2, pr, 14.f, 130);
    circle(v, play.x + play.w / 2, play.y + play.h / 2, pr, nvg(full ? p.red : p.ink));
    play_icon(v, play.x + play.w / 2 + (paused ? 1.f : 0.f), play.y + play.h / 2, paused, 16,
              nvg(full ? p.on_accent : p.cover_center));
    skip_icon(v, next.x + next.w / 2, next.y + next.h / 2, true, nvg(p.ink));
    if (full) {
        const uint32_t vol = std::min<uint32_t>(playback_.volume_permille, NCM_VOLUME_MAX);
        const bool boosted = vol > 1000;
        const float base_ratio = std::clamp(float(std::min<uint32_t>(vol, 1000)) / float(NCM_VOLUME_MAX), 0.f, 1.f);
        const float full_ratio = std::clamp(float(vol) / float(NCM_VOLUME_MAX), 0.f, 1.f);
        const float unity_x = 88.f + 150.f * (1000.f / float(NCM_VOLUME_MAX));
        const std::string vlabel = vol == 0 ? "音量 静音"
                                 : boosted ? ("音量 " + std::to_string(vol / 10) + "% · 增益")
                                           : ("音量 " + std::to_string(vol / 10) + "%");
        text(v, 88, 598, 12, nvg(boosted ? p.sel_text : p.subtle), vlabel, 160);
        rect(v, 88, 609, 150, 4, nvg(p.track_bg), 2);
        rect(v, unity_x, 606, 1.5f, 10, nvg(p.track_tick), 0.75f);
        if (base_ratio > 0) rect(v, 88, 609, 150 * base_ratio, 4, nvg(p.ink), 2);
        if (boosted) rect(v, unity_x, 609, 150 * (full_ratio - base_ratio), 4, nvg(p.red), 2);
        circle(v, 88 + 150 * full_ratio, 611, 4.f, nvg(boosted ? p.red : p.ink));
        const auto lk = ui::transport(4, true);
        text(v, lk.x + 15, lk.y + 35, 23, nvg(inc ? p.subtle : s.likes.count(playback_.track_id) ? p.red : p.muted), inc ? "—" : "♥", 40);
        glass_panel(v, 1120, 582, 80, 40, 10, nvg(p.panel), nvg(p.hairline));
        text(v, 1146, 608, 14, nvg(p.ink), "队列", 48);
    } else {
        nav_icon(v, 5, 1007, 618, nvg(p.muted));
        const auto vc = ui::transport(5, false);
        const bool vc_foc = region_ == ui::Region::Playback && transport_ == 5;
        glass_panel(v, vc.x, vc.y, vc.w, vc.h, 11, nvg(vc_foc ? p.focus_fill : p.panel),
                    nvg(vc_foc ? p.hairline_strong : p.hairline));
        const bool bg_ok = player_.background(), bg_wait = player_.waiting_for_background();
        circle(v, 1056, 606, 3.f, nvg(bg_ok ? p.mint : bg_wait ? p.amber : p.subtle));
        text(v, 1064, 610, 11, nvg(bg_ok ? p.muted : p.subtle),
             bg_ok ? "后台运行中" : bg_wait ? "后台连接中" : "前台播放", 104);
        const uint32_t vol = std::min<uint32_t>(playback_.volume_permille, NCM_VOLUME_MAX);
        const bool boosted = vol > 1000;
        const std::string vtxt = vol == 0 ? "静音" : (std::to_string(vol / 10) + "%");
        nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
        nvgFontSize(v, 12);
        const float vtw = nvgTextBounds(v, 0, 0, vtxt.c_str(), nullptr, nullptr);
        text(v, vc.x + vc.w - 10 - vtw, 611, 12, nvg(boosted ? p.sel_text : vol == 0 ? p.subtle : p.ink), vtxt, 56);
        const auto vdn = ui::mini_volume_down(), vup = ui::mini_volume_up();
        rect(v, vdn.x + 2, vdn.y + 3, vdn.w - 4, vdn.h - 6, nvg(p.chip_bg), 6);
        text(v, vdn.x + 10, vdn.y + 18, 14, nvg(p.ink), "−", 16);
        rect(v, vup.x + 2, vup.y + 3, vup.w - 4, vup.h - 6, nvg(p.chip_bg), 6);
        text(v, vup.x + 10, vup.y + 18, 14, nvg(p.ink), "+", 16);
        const float bx = 1084.f, bw = 124.f, by = 629.f;
        const float base_ratio = std::clamp(float(std::min<uint32_t>(vol, 1000)) / float(NCM_VOLUME_MAX), 0.f, 1.f);
        const float full_ratio = std::clamp(float(vol) / float(NCM_VOLUME_MAX), 0.f, 1.f);
        const float unity_x = bx + bw * (1000.f / float(NCM_VOLUME_MAX));
        rect(v, bx, by, bw, 4, nvg(p.track_bg), 2);
        rect(v, unity_x, by - 2.f, 1.5f, 8.f, nvg(p.track_tick), 0.75f);
        if (base_ratio > 0) rect(v, bx, by, bw * base_ratio, 4, nvg(p.ink), 2);
        if (boosted) rect(v, unity_x, by, bw * (full_ratio - base_ratio), 4, nvg(p.red), 2);
        circle(v, bx + bw * full_ratio, by + 2.f, 3.5f, nvg(boosted ? p.red : p.ink));
    }
    const float px = full ? 540.f : 620.f, pw = full ? 550.f : 344.f, py = full ? 611.f : 636.f;
    text(v, px, py - 14, 12, nvg(p.subtle), duration_text(playback_.position_ms), 80);
    const std::string right_time = inc ? "实时音频" : duration_text(playback_.duration_ms);
    nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
    nvgFontSize(v, 12);
    const float rtw = nvgTextBounds(v, 0, 0, right_time.c_str(), nullptr, nullptr);
    text(v, px + pw - rtw, py - 14, 12, nvg(p.subtle), right_time, rtw + 4);
    rect(v, px, py, pw, 4, nvg(p.track_bg), 2);
    if (inc) {
        rect(v, px, py, pw, 4, nvg(p.sel_bg), 2);
    } else if (playback_.duration_ms) {
        const float ratio = std::clamp(float(playback_.position_ms) / playback_.duration_ms, 0.f, 1.f);
        const float fw = pw * ratio;
        rect(v, px, py, fw, 4, nvg(p.red), 2);
        circle(v, px + fw, py + 2.f, full ? 5.5f : 4.f, nvg(p.ink));
    }
    if (full) focus_ring(v, play, 26);
    else if (region_ == ui::Region::Playback) focus_ring(v, ui::transport(transport_, false), 10);
    const auto msg = status_text(playback_.message);
    const std::string st = playback_.state == NcmPlayback_Buffering ? "正在缓冲…"
                         : playback_.state == NcmPlayback_Error ? msg
                         : playback_.state == NcmPlayback_Playing && msg.find("preview") != std::string::npos
                               ? "试听片段 · 完整播放取决于账号权益" : "";
    if (!st.empty()) {
        rect(v, px, full ? 628.f : 644.f, pw, 18, nvg(full ? p.bg : p.dock), 2);
        text(v, px, full ? 642.f : 657.f, 12, nvg(playback_.state == NcmPlayback_Error ? p.sel_text : p.muted), st, pw);
    }
}
void MusicView::paint_account(NVGcontext *v, const Snapshot &s) {
    const auto &p = palette();
    soft_shadow(v, p, 248, 112, 992, 372, 18, 22.f, 110);
    glass_panel(v, 248, 112, 992, 372, 18, nvg(p.panel), nvg(p.hairline));
    if (s.qr_url != qr_source_) {
        qr_source_ = s.qr_url; qr_.reset();
        if (!qr_source_.empty()) try {
            qr_ = std::make_unique<qrcodegen::QrCode>(qrcodegen::QrCode::encodeText(qr_source_.c_str(), qrcodegen::QrCode::Ecc::MEDIUM));
        } catch (...) {}
    }
    if (qr_) {
        const int n = qr_->getSize(); const float sc = 230.f / (n + 8);
        soft_shadow(v, p, 302, 157, 230, 230, 14, 18.f, 120);
        glass_panel(v, 302, 157, 230, 230, 14, nvgRGB(255, 255, 255), nvg(p.hairline));
        for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x)
            if (qr_->getModule(x, y)) rect(v, 302 + (x + 4) * sc, 157 + (y + 4) * sc, sc + .1f, sc + .1f, nvgRGB(10, 10, 12));
    } else {
        glass_panel(v, 302, 157, 230, 230, 14, nvg(p.control), nvg(p.hairline));
        circle(v, 417, 256, 54, nvg(p.sel_bg));
        circle(v, 417, 256, 26, nvg(p.red));
        circle(v, 417, 256, 7, nvg(p.panel));
        text(v, 336, 360, 15, nvg(p.ink), s.user_id ? "已登录网易云音乐" : "按 A 生成二维码", 190);
    }
    text(v, 302, 428, 13, nvg(p.muted), s.qr_message.empty() ? "凭据仅加密保存在本地设备" : s.qr_message, 315);
    text(v, 660, 162, 26, nvg(p.ink), s.user_id ? s.nickname : "登录网易云音乐", 540);
    text(v, 660, 198, 15, nvg(p.muted), "使用手机网易云音乐 App 扫一扫", 540);
    text(v, 660, 224, 15, nvg(p.subtle), "扫码后在手机端确认即可同步资料库", 540);
    const std::string names[] = {s.qr_url.empty() ? (s.user_id ? "扫码添加账号" : "生成登录二维码") : "刷新登录二维码",
                                 "管理已保存账号（" + std::to_string(s.accounts.size()) + "）", "每日签到"};
    for (int i = 0; i < account_rows(s); ++i) {
        const auto r = ui::account(i);
        button(v, r.x, r.y, r.w, names[i], i == 0);
        if (region_ == ui::Region::Content && selection_ == i) focus_ring(v, r, 11);
    }
    text(v, 660, 456, 13, nvg(p.subtle), s.qr_url.empty() ? "支持多账号本地快速切换" : "按 B 取消扫码，当前登录状态不受影响", 540);
    text(v, 248, 532, 14, nvg(p.muted), s.user_id ? "你的歌单、收藏与红心曲目已实时同步。" : "登录后可访问私人 FM、每日推荐与无损音质。", 992);
}
void MusicView::paint_settings(NVGcontext *v, const Snapshot &s) {
    const auto &p = palette();
    if (ota_) {
        const auto ctrls = headers(s);
        for (int i = 0; i < int(ctrls.size()); ++i) {
            const auto &[r, lbl] = ctrls[i];
            button(v, r.x, r.y, r.w, lbl, region_ == ui::Region::Header && header_ == i);
            if (region_ == ui::Region::Header && header_ == i) focus_ring(v, r, 11);
        }
        ota::Status ost;
        {
            std::lock_guard<std::mutex> lk(ota_mutex_);
            ost = ota_status_;
        }
        std::string ota_line = std::string("v" CLOUDTUNE_VERSION) +
                               (auto_ota_ ? " · 自动更新已开启" : " · 自动更新已关闭");
        if (!ost.message.empty()) ota_line += " · " + ost.message;
        text(v, 344, 62, 13, nvg(p.subtle), ota_line, 676);
    }
    static constexpr const char *kNames[SettingsCount] = {
        "账号管理", "播放音质", "网络代理", "AirPlay 1 接收", "性能提升模式", "屏幕常亮", "主题风格", "VIP 曲目标识", "停止播放", "退出应用"};
    std::string tool = airplay_state(airplay_);
    if (const auto nm = status_text(airplay_.name); !nm.empty()) tool += " · " + nm;
    const std::string perf_desc = performance_
        ? performance_->summary_text()
        : (performance_mode_ ? "已开启 · 桌面预览（Switch 完整应用模式自动加速）" : "已关闭 · 标准功耗");
    const bool playing_now = is_media_playback_active(playback_, airplay_);
    const std::string awake_desc = performance_
        ? performance_->keep_awake_summary_text()
        : (keep_awake_mode_ == KeepAwakeMode::Off    ? "已关闭 · 跟随系统自动休屏"
         : keep_awake_mode_ == KeepAwakeMode::Always ? "始终常亮 · 桌面预览（Switch 前台不自动休屏）"
         : playing_now                               ? "播放时常亮 · 桌面预览（播放中）"
                                                     : "播放时常亮 · 桌面预览（暂停后允许休屏）");
    const std::string theme_desc = theme_mode_ == ui::ThemeMode::Light
        ? "明亮 · 清爽浅色背景"
        : "暗黑 · 深色背景（默认）";
    const bool vip_visible = vip_badge_visible(s);
    const std::string vip_desc =
        vip_badge_mode_ == ui::VipBadgeMode::AlwaysOn  ? "已开启 · 始终显示 VIP 标签"
      : vip_badge_mode_ == ui::VipBadgeMode::AlwaysOff ? "已关闭 · 始终隐藏 VIP 标签"
      : s.account_vip                                  ? "自动 · 当前关闭（会员账号默认）"
                                                       : "自动 · 当前开启（非会员默认）";
    const std::string desc[SettingsCount] = {
        s.nickname + " · 已保存 " + std::to_string(s.accounts.size()) + " 个账号",
        quality_name(s.quality), s.proxy.empty() ? "直连" : s.proxy, tool, perf_desc, awake_desc, theme_desc, vip_desc,
        player_.background() ? "独立后台服务运行中" : player_.waiting_for_background() ? "后台连接中" : "前台音频引擎",
        player_.background() ? "退出后后台音乐继续播放" : player_.waiting_for_background() ? "后台尚未就绪" : "退出后前台播放将停止"};
    const auto perf_state = performance_ ? performance_->state() : PerformanceState{};
    for (int slot = 0; slot < ui::SettingsVisible; ++slot) {
        const int i = scroll_ + slot;
        if (i < 0 || i >= SettingsCount) break;
        const auto r = ui::setting(slot);
        const bool foc = region_ == ui::Region::Content && selection_ == i;
        glass_panel(v, r.x, r.y, r.w, r.h, 12, nvg(foc ? p.focus_fill : p.panel),
                    nvg(foc ? p.hairline_strong : p.hairline));
        const bool active_airplay = i == AirplaySetting && airplay_.version == NCM_AIRPLAY_VERSION &&
                                    (airplay_.state == NcmAirplay_Ready || airplay_.state == NcmAirplay_Connected ||
                                     airplay_.state == NcmAirplay_Playing);
        const bool active_perf = i == PerformanceSetting && performance_ && perf_state.any_boost_active();
        const bool restricted_perf = i == PerformanceSetting && performance_ && perf_state.is_switch &&
                                     !perf_state.application_mode;
        const bool active_awake = i == KeepAwakeSetting && performance_ && perf_state.screen_awake_active;
        const bool unsupported_awake = i == KeepAwakeSetting && performance_ && perf_state.is_switch &&
                                       !perf_state.screen_awake_supported &&
                                       resolve_keep_awake(perf_state.keep_awake_mode, perf_state.playing);
        const bool active_vip = i == VipBadgeSetting && vip_visible;
        const bool show_dot = active_airplay || active_perf || restricted_perf ||
                              active_awake || unsupported_awake || active_vip;
        if (show_dot)
            circle(v, 266, r.y + 27, 4.f, nvg((restricted_perf || unsupported_awake || active_vip) ? p.amber : p.mint));
        text(v, show_dot ? 278.f : 270.f, r.y + 33, 17, nvg(p.ink), kNames[i], 250);
        text(v, 548, r.y + 33, 15, nvg(i == ExitSetting && foc ? p.sel_text : p.muted), desc[i], 630);
        text(v, 1204, r.y + 34, 22, nvg(p.subtle), "›", 20);
        if (foc) focus_ring(v, r, 12);
    }
    if (SettingsCount > ui::SettingsVisible) {
        const float top = ui::setting(0).y;
        const auto last_slot = ui::setting(ui::SettingsVisible - 1);
        const float h = last_slot.y + last_slot.h - top;
        const float th = std::max(24.f, h * ui::SettingsVisible / SettingsCount);
        rect(v, 1256, top, 3, h, nvg(p.track_bg), 1.5f);
        rect(v, 1256, top + (h - th) * std::min(1.f, float(scroll_) / std::max(1, SettingsCount - ui::SettingsVisible)),
             3, th, nvg(p.muted), 1.5f);
    }
}
void MusicView::paint_hints(NVGcontext *v, const Snapshot &s) {
    const auto &p = palette();
    rect(v, 0, ui::HintsTop, 1280, 56, nvg(p.footer));
    line(v, 0, ui::HintsTop, 1280, ui::HintsTop, nvg(p.hairline), 1.f);
    auto hint = [&](float x, const std::string &key, const std::string &lbl, float w) {
        const bool single = key.size() == 1 || key == "−";
        const float kw = single ? 20.f : key.size() > 3 ? 48.f : 34.f;
        nvgBeginPath(v);
        if (single) nvgCircle(v, x + 10, 691, 10);
        else nvgRoundedRect(v, x, 681, kw, 20, 6);
        nvgFillColor(v, nvg(p.chip_bg)); nvgFill(v);
        nvgStrokeColor(v, nvg(p.chip_rim)); nvgStrokeWidth(v, 1.f); nvgStroke(v);
        nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
        nvgFontSize(v, 11);
        const float tw = nvgTextBounds(v, 0, 0, key.c_str(), nullptr, nullptr);
        text(v, x + std::max(2.f, (kw - tw) * .5f), 695.5f, 11, nvg(p.ink), key, kw);
        text(v, x + kw + 8, 696, 13, nvg(p.muted), lbl, w);
    };
    const bool playing = playback_.state == NcmPlayback_Playing;
    hint(32, "A", player_open_ ? (playing ? "暂停" : "播放") : "选择", 52);
    hint(110, "B", player_open_ || s.collection ? "返回" : "导航", 52);
    hint(188, "X", s.page == Page::Settings && !player_open_ ? "显示" : "选项", 52);
    hint(266, "Y", playing ? "暂停" : "播放", 52);
    if (player_open_) text(v, 366, 696, 13, nvg(p.subtle), airplay_source(playback_) ? "↑ ↓ 音量" : "← → 快进 10 秒   ↑ ↓ 音量", 282);
    else if (s.page == Page::Settings) text(v, 366, 696, 12, nvg(p.subtle), "X 动效 / 画面范围 / 软件更新", 280);
    hint(696, "L/R", airplay_source(playback_) ? "切回云音乐" : "切歌", 106);
    hint(850, "ZL/ZR", "音量 ±", 88);
    hint(1008, "+", player_open_ ? "收起" : "正在播放", 100);
    hint(1160, "−", "退出", 60);
}
void MusicView::paint_volume_hud(NVGcontext *v) {
    constexpr float kDuration = 1.8f;
    if (volume_hud_time_ >= kDuration) return;
    const auto &p = palette();
    const float alpha = reduced_motion_
                            ? 1.f
                            : std::min(ease(volume_hud_time_, .10f), std::clamp((kDuration - volume_hud_time_) / .20f, 0.f, 1.f));
    const uint32_t vol = std::min<uint32_t>(playback_.volume_permille, NCM_VOLUME_MAX);
    const bool boosted = vol > 1000;
    const float base_ratio = std::clamp(float(std::min<uint32_t>(vol, 1000)) / float(NCM_VOLUME_MAX), 0.f, 1.f);
    const float full_ratio = std::clamp(float(vol) / float(NCM_VOLUME_MAX), 0.f, 1.f);
    const float x = 440.f, y = 24.f, w = 308.f, h = 54.f;
    const float bx = x + 16.f, bw = w - 32.f, by = y + 38.f;
    const float unity_x = bx + bw * (1000.f / float(NCM_VOLUME_MAX));
    nvgSave(v);
    nvgGlobalAlpha(v, alpha);
    soft_shadow(v, p, x, y, w, h, 14, 18.f, 140);
    glass_panel(v, x, y, w, h, 14, nvg(p.focus_fill), nvg(boosted ? p.error_rim : p.hairline_strong));
    const std::string title = vol == 0 ? "静音" : boosted ? "音量增益" : "音量";
    text(v, x + 16, y + 25, 13, nvg(boosted ? p.sel_text : p.muted), title, 88);
    text(v, x + 108, y + 25, 12, nvg(p.subtle), "ZL −  ·  ZR +", 110);
    const std::string pct = std::to_string(vol / 10) + "%";
    nvgFontFaceId(v, brls::Application::getFont(brls::FONT_CHINESE_SIMPLIFIED));
    nvgFontSize(v, 15);
    const float pw = nvgTextBounds(v, 0, 0, pct.c_str(), nullptr, nullptr);
    text(v, x + w - 16 - pw, y + 26, 15, nvg(boosted ? p.sel_text : p.ink), pct, 64);
    rect(v, bx, by, bw, 5, nvg(p.track_bg), 2.5f);
    rect(v, unity_x, by - 2.f, 1.5f, 9.f, nvg(p.track_tick), 0.75f);
    if (base_ratio > 0) rect(v, bx, by, bw * base_ratio, 5, nvg(p.ink), 2.5f);
    if (boosted) rect(v, unity_x, by, bw * (full_ratio - base_ratio), 5, nvg(p.red), 2.5f);
    circle(v, bx + bw * full_ratio, by + 2.5f, 4.5f, nvg(boosted ? p.red : p.ink));
    nvgRestore(v);
}
void MusicView::draw(NVGcontext *v, float x, float y, float w, float h, brls::Style, brls::FrameContext *) {
    begin_artwork_frame(v);
    if (ota_) {
        if (!boot_confirmed_) {
            boot_confirmed_ = true;
            ota_->confirm_boot_health();
        }
        if (auto_ota_ && !auto_ota_started_ && std::chrono::steady_clock::now() >= ota_auto_at_) {
            auto_ota_started_ = true;
            start_ota_check(false);
        }
        poll_ota_relaunch();
    }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - last_frame_).count(), 0.f, .1f);
    last_frame_ = now; focus_time_ += dt; page_time_ += dt; press_time_ += dt; notice_time_ += dt; cover_time_ += dt; volume_hud_time_ += dt;
    if (now - last_poll_ > std::chrono::milliseconds(200)) {
        const uint32_t pending_vol = playback_.volume_permille;
        playback_ = player_.status(); last_poll_ = now;
        if (now < volume_override_until_) playback_.volume_permille = pending_vol;
        if (!airplay_source(playback_)) model_.lyrics_for(playback_.track_id);
        display_ = model_.snapshot(); reconcile(display_); finish_play_first(display_);
        std::vector<Media> visible;
        const auto slice = ui::visible_slice(display_.items.size(), scroll_,
                                             grid(display_) ? 4 : 1, visible_rows(display_));
        if (!player_open_ && slice.first < slice.end)
            visible.insert(visible.end(),
                           display_.items.begin() + static_cast<std::ptrdiff_t>(slice.first),
                           display_.items.begin() + static_cast<std::ptrdiff_t>(slice.end));
        for (const auto &t : display_.queue) if (t.id == playback_.track_id) { visible.push_back(t); break; }
        model_.ensure_artwork(visible);
    }
    const auto ap_interval = (display_.page == Page::Settings || airplay_.state == NcmAirplay_Playing)
                                 ? std::chrono::milliseconds(1000)
                                 : std::chrono::milliseconds(3000);
    if (now - last_airplay_poll_ > ap_interval) { airplay_ = player_.airplay_status(); last_airplay_poll_ = now; }
    sync_keep_awake();
    if (!reduced_motion_ && playback_.state == NcmPlayback_Playing)
        angle_ = std::fmod(angle_ + dt * (kFullTurn / kVinylPeriodSeconds), kFullTurn);
    tonearm_ += ((playback_.state == NcmPlayback_Playing ? .4f : .08f) - tonearm_) * (reduced_motion_ ? 1.f : std::min(1.f, dt * 12));
    const auto &s = display_;
    if (!player_open_ && s.page == Page::Account && now - last_qr_ > std::chrono::seconds(3)) { model_.poll_qr(); last_qr_ = now; }
    if (playback_.track_id != last_track_) { last_track_ = playback_.track_id; last_lyric_ = -1; lyric_offset_ = 0; cover_time_ = 0; }
    const auto art = track_artwork(s, playback_);
    if (art != current_artwork_) { previous_artwork_ = current_artwork_; current_artwork_ = art; current_artwork_texture_ = 0; cover_time_ = 0; }
    if (const int tex = cover_texture(v, s, art); tex > 0 && tex != current_artwork_texture_) { current_artwork_texture_ = tex; cover_time_ = 0; }
    const int ly = airplay_source(playback_) ? -1 : lyric_index(s.lyrics, playback_.position_ms);
    if (ly != last_lyric_) { lyric_offset_ = (last_lyric_ >= 1 && ly == last_lyric_ + 1 && !reduced_motion_) ? 66.f : 0.f; last_lyric_ = ly; }
    lyric_offset_ *= reduced_motion_ ? 0.f : std::max(0.f, 1 - dt * 15);
    const auto focus = std::to_string(int(region_)) + ":" + std::to_string(selection_) + ":" + std::to_string(nav_) + ":" +
                       std::to_string(header_) + ":" + std::to_string(transport_) + ":" + (player_open_ ? "player" : view_key_);
    if (last_focus_ != focus) { last_focus_ = focus; focus_time_ = 0; }
    const auto &p = palette();
    const std::string notice = !s.error.empty() ? s.error : s.notice;
    if (notice != last_notice_) { last_notice_ = notice; notice_time_ = 0; }
    nvgSave(v); rect(v, x, y, w, h, nvg(p.bg));
    const auto vp = ui::Viewport::fit(w, h, safe_scale_);
    nvgTranslate(v, x + vp.x, y + vp.y); nvgScale(v, vp.scale, vp.scale); nvgIntersectScissor(v, 0, 0, 1280, 720);
    rect(v, 0, 0, 1280, 720, nvg(p.bg)); focus_target_ = {0, 0, 0, 0};
    if (!player_open_) paint_sidebar(v, s);
    nvgSave(v);
    const float enter = reduced_motion_ ? 1.f : ease(page_time_, player_open_ ? .24f : .20f);
    nvgGlobalAlpha(v, .68f + .32f * enter); nvgTranslate(v, 0, (1 - enter) * 6);
    if (player_open_) paint_player(v, s, true);
    else {
        if (!s.collection) {
            const std::string sub = s.page == Page::Discover ? "网易云音乐 · Switch"
                                  : s.page == Page::Settings ? "音频、网络与系统偏好"
                                  : s.page == Page::Account ? "网易云音乐多账号同步"
                                  : s.subtitle;
            text(v, 248, 66, 28, nvg(p.ink), kLabels[int(s.page)], 760);
            text(v, 248, 90, 13, nvg(p.muted), sub, 900);
        }
        if (s.page == Page::Account) paint_account(v, s);
        else if (s.page == Page::Settings) paint_settings(v, s);
        else paint_list(v, s);
    }
    nvgRestore(v);
    if (!player_open_) paint_player(v, s, false);
    const float limit = s.error.empty() ? 2.6f : 6.f;
    if (!notice.empty() && notice_time_ < limit && !s.busy) {
        nvgSave(v);
        nvgGlobalAlpha(v, reduced_motion_ ? 1.f : std::min(ease(notice_time_, .14f), std::clamp((limit - notice_time_) / .16f, 0.f, 1.f)));
        soft_shadow(v, p, 762, 26, 478, 52, 14, 18.f, 140);
        glass_panel(v, 762, 26, 478, 52, 14, nvg(s.error.empty() ? p.focus_fill : p.error_bg),
                    nvg(s.error.empty() ? p.hairline_strong : p.error_rim));
        rect(v, 770, 39, 3, 26, nvg(s.error.empty() ? p.mint : p.red), 1.5f);
        text(v, 784, 57, 14, nvg(s.error.empty() ? p.ink : p.error_text), notice, 444);
        nvgRestore(v);
    } else if (s.busy && !player_open_) {
        glass_panel(v, 1118, 36, 122, 34, 17, nvg(p.panel), nvg(p.hairline));
        circle(v, 1138, 53, 4, nvg(p.red));
        text(v, 1152, 58, 13, nvg(p.muted), "加载中", 76);
    }
    paint_volume_hud(v);
    paint_hints(v, s);
    nvgRestore(v);
}
} // namespace netease
