// SPDX-License-Identifier: GPL-3.0-or-later
#include "netease/ui_layout.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace netease::ui;
static void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
int main() try {
    for (auto dimensions : {Rect{0, 0, 1280, 720}, Rect{0, 0, 1920, 1080}, Rect{0, 0, 1920, 1200},
                            Rect{0, 0, 2560, 1080}}) {
        for (float safe : {1.f, .95f, .9f}) {
            const auto viewport = Viewport::fit(dimensions.w, dimensions.h, safe);
            for (auto target : {card(3, 292), row(0, 292), row(list_rows(292) - 1, 292),
                                setting(SettingsVisible - 1), account(2), transport(5, false)}) {
                const float px = viewport.x + (target.x + target.w / 2) * viewport.scale;
                const float py = viewport.y + (target.y + target.h / 2) * viewport.scale;
                require(target.contains(viewport.logical_x(px), viewport.logical_y(py)),
                        "Scaled touch must hit the rendered control");
            }
            require(viewport.x >= 0 && viewport.y >= 0, "Contain must never crop");
        }
    }
    auto m = move(3, 0, 10, 4, 1, 2);
    require(m.index == 3, "Right edge must not wrap to next row");
    m = move(7, 1, 10, 4, 1, 1);
    require(m.index == 9 && m.scroll == 2, "Partial last row must remain reachable");
    m = move(9, 2, 10, 4, 1, 1);
    require(m.edge == Edge::Below && m.index == 9, "Last row enters playback");
    m = move(4, 1, 10, 4, 1, -2);
    require(m.edge == Edge::Left && m.index == 4, "First column enters sidebar");
    m = move(3, 0, 10, 4, 1, -1);
    require(m.edge == Edge::Above && m.index == 3, "Top row enters header actions");
    m = move(22, 18, 3, 1, 5, 0);
    require(m.index == 2 && m.scroll == 0, "Deleted content must clamp both focus and scroll");
    m = move(0, 0, 0, 4, 1, 1);
    require(m.index == 0 && m.scroll == 0, "Empty content must not create negative focus");
    require(card(0, 292).y + card(0, 292).h + 7 < MiniTop, "Card focus must clear the mini player");
    require(setting(0).y > 96, "First setting row must clear the page subtitle");
    for (int i = 0; i < SettingsVisible - 1; ++i)
        require(setting(i).y + setting(i).h < setting(i + 1).y,
                "Visible settings rows must have a clean gap without overlapping");
    require(setting(SettingsVisible - 1).y + setting(SettingsVisible - 1).h + 7 < MiniTop,
            "Last visible settings focus must clear the mini player");
    auto sm = move(0, 0, SettingsCount, 1, SettingsVisible, 1);
    for (int i = 1; i < SettingsCount - 1; ++i)
        sm = move(sm.index, sm.scroll, SettingsCount, 1, SettingsVisible, 1);
    require(sm.index == SettingsCount - 1 && sm.scroll == SettingsCount - SettingsVisible,
            "Scrollable settings must reach the final row with clamped scroll offset");
    const auto shown = title_badge(640.f, 32.f, 8.f, true);
    require(shown.show_badge && shown.title_max_width == 600.f,
            "VIP badge layout must reserve badge width and gap");
    require(badge_left(358.f, 700.f, shown.title_max_width, 8.f) + 32.f <= 358.f + 640.f,
            "Clamped VIP badge must never overflow the title column");
    const auto hidden = title_badge(640.f, 32.f, 8.f, false);
    require(!hidden.show_badge && hidden.title_max_width == 640.f,
            "Disabled VIP badge must leave full title width");
    static_assert(resolve_vip_badge(VipBadgeMode::Auto, false),
                  "Auto mode must show VIP badge for non-VIP accounts");
    static_assert(!resolve_vip_badge(VipBadgeMode::Auto, true),
                  "Auto mode must hide VIP badge for VIP accounts");
    static_assert(resolve_vip_badge(VipBadgeMode::AlwaysOn, false) &&
                      resolve_vip_badge(VipBadgeMode::AlwaysOn, true),
                  "AlwaysOn mode must show VIP badge regardless of account VIP status");
    static_assert(!resolve_vip_badge(VipBadgeMode::AlwaysOff, false) &&
                      !resolve_vip_badge(VipBadgeMode::AlwaysOff, true),
                  "AlwaysOff mode must hide VIP badge regardless of account VIP status");
    static_assert(visible_slice(0, 1, 1, 7).first == 0 && visible_slice(0, 1, 1, 7).end == 0,
                  "Empty item list with positive scroll must yield an empty slice");
    static_assert(visible_slice(10, 2, 4, 1).first == 8 && visible_slice(10, 2, 4, 1).end == 10,
                  "Grid visible slice must clamp to remaining items");
    static_assert(visible_slice(10, 100, 4, 1).first == 10 &&
                      visible_slice(10, 100, 4, 1).end == 10,
                  "Out-of-range scroll must yield a bounded empty slice");
    static_assert(visible_slice(10, -5, 1, 6).first == 0 && visible_slice(10, -5, 1, 6).end == 6,
                  "Negative scroll must clamp to zero");
    static_assert(parse_theme_mode(theme_mode_id(ThemeMode::Dark)) == ThemeMode::Dark &&
                      parse_theme_mode(theme_mode_id(ThemeMode::Light)) == ThemeMode::Light &&
                      parse_theme_mode("") == ThemeMode::Dark &&
                      parse_theme_mode("unknown") == ThemeMode::Dark,
                  "ThemeMode encoding must round-trip and default cleanly to Dark");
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
    for (auto mode : {ThemeMode::Dark, ThemeMode::Light}) {
        const auto &p = theme_palette(mode);
        for (auto surf : {p.bg, p.sidebar, p.panel, p.focus_fill, p.control, p.dock, p.footer}) {
            require(contrast(p.ink, surf) >= 11.0, "Primary ink must exceed WCAG AAA contrast");
            require(contrast(p.muted, surf) >= 4.5, "Muted text must satisfy WCAG AA contrast");
            require(contrast(p.focus_ring, surf) >= 11.0,
                    "Focus ring must remain high-contrast across every theme surface");
        }
        for (auto surf : {p.bg, p.sidebar, p.panel, p.dock}) {
            require(contrast(p.subtle, surf) >= 3.0, "Subtle caption text must remain legible");
            require(contrast(p.sel_text, surf) >= 4.5, "Selected accent text must meet WCAG AA");
            require(contrast(p.vip_text, composite_over(p.vip_bg, surf)) >= 4.5,
                    "VIP badge text must meet WCAG AA over composited badge fill");
        }
        require(contrast(p.on_accent, p.red) >= 4.5,
                "Primary crimson CTA text must satisfy WCAG AA contrast");
        require(contrast(p.error_text, p.error_bg) >= 7.0,
                "Error toast text must exceed WCAG AAA contrast");
    }
    for (const float top : {210.f, 270.f, 292.f}) {
        const int count = list_rows(top);
        const auto last = row(count - 1, top), next = row(count, top);
        require(last.y + last.h + 7 < MiniTop,
                "All visible song rows and their focus must fit above the player");
        require(next.y + next.h + 7 >= MiniTop,
                "List capacity must fill the available space without a clipped extra row");
    }
    std::cout << "UI layout and navigation boundaries passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
