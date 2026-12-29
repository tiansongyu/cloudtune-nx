// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace netease::ui {
// Every painted control and touch target uses this same logical canvas.
constexpr float Width = 1280, Height = 720, MainLeft = 248, MainRight = 1240;
constexpr float MiniTop = 580, HintsTop = 664;
constexpr float RowPitch = 58, RowHeight = 50;
struct Rect {
    float x, y, w, h;
    bool contains(float px, float py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
};
struct Viewport {
    float x, y, scale;
    static Viewport fit(float w, float h, float safe = 1) {
        const float scale = std::min(w / Width, h / Height) * safe;
        return {(w - Width * scale) / 2, (h - Height * scale) / 2, scale};
    }
    float logical_x(float px) const {
        return (px - x) / scale;
    }
    float logical_y(float py) const {
        return (py - y) / scale;
    }
};
enum class Region { Sidebar, Header, Content, Playback };
enum class Edge { None, Left, Above, Below };
struct Move {
    int index, scroll;
    Edge edge = Edge::None;
};
inline int clamp_scroll(int scroll, int count, int columns, int visible) {
    return std::clamp(scroll, 0, std::max(0, (count + columns - 1) / columns - visible));
}
inline Move move(int index, int scroll, int count, int columns, int visible, int direction) {
    Move result{std::clamp(index, 0, std::max(0, count - 1)),
                clamp_scroll(scroll, count, columns, visible)};
    if (direction == -2) {
        if (result.index % columns == 0)
            result.edge = Edge::Left;
        else
            --result.index;
    } else if (direction == 2) {
        if (result.index % columns < columns - 1 && result.index + 1 < count)
            ++result.index;
    } else if (direction == -1) {
        if (result.index < columns)
            result.edge = Edge::Above;
        else
            result.index -= columns;
    } else if (direction == 1) {
        if (result.index / columns >= (std::max(1, count) - 1) / columns)
            result.edge = Edge::Below;
        else
            result.index = std::min(count - 1, result.index + columns);
    }
    const int row = result.index / columns;
    if (row < result.scroll)
        result.scroll = row;
    if (row >= result.scroll + visible)
        result.scroll = row - visible + 1;
    return result;
}
inline Rect card(int column, float top) {
    return {MainLeft + column * 258.f, top, 218, 273};
}
inline Rect row(int row, float top) {
    return {MainLeft, top + row * RowPitch, 992, RowHeight};
}
inline int list_rows(float top) {
    // Leave room for the focus outline above the persistent player.
    return std::max(1, 1 + static_cast<int>((MiniTop - 8 - top - RowHeight) / RowPitch));
}
struct VisibleRange {
    size_t first, end;
};
// Maps a logical scroll row into a bounded half-open [first, end) item slice.
// Always satisfies 0 <= first <= end <= count without integer overflow.
constexpr VisibleRange visible_slice(size_t count, int scroll, int columns, int visible) {
    if (count == 0 || columns <= 0 || visible <= 0)
        return {0, 0};
    const size_t cols = static_cast<size_t>(columns);
    const size_t vis = static_cast<size_t>(visible);
    const size_t first = scroll <= 0 ? 0u
                       : static_cast<size_t>(scroll) <= count / cols
                           ? static_cast<size_t>(scroll) * cols
                           : count;
    const size_t rem = count - first;
    const size_t span = vis <= rem / cols ? vis * cols : rem;
    return {first, first + span};
}
inline Rect setting(int slot) {
    return {MainLeft, 110.f + slot * 64.f, 992, 54};
}
constexpr int SettingsCount = 10;
constexpr int SettingsVisible = 7;

enum class ThemeMode { Dark = 0, Light = 1 };
constexpr const char *theme_mode_id(ThemeMode mode) {
    return mode == ThemeMode::Light ? "light" : "dark";
}
constexpr ThemeMode parse_theme_mode(std::string_view value) {
    return value == "light" ? ThemeMode::Light : ThemeMode::Dark;
}

struct Rgba {
    uint8_t r, g, b, a = 255;
    constexpr Rgba with_alpha(uint8_t alpha) const { return {r, g, b, alpha}; }
};

// Semantic color system for Obsidian Acoustic (Dark) and Cupertino Daylight (Light).
struct ThemePalette {
    Rgba bg, sidebar, panel, focus_fill, control, dock, footer, modal_backdrop;
    Rgba ink, muted, subtle, on_accent;
    Rgba red, sel_text, sel_bg, sel_rim, playing_bg, playing_rim, mint, amber;
    Rgba vip_bg, vip_rim, vip_text;
    Rgba error_bg, error_rim, error_text;
    Rgba hairline, hairline_strong, row_divider, dock_divider;
    Rgba track_bg, track_tick, chip_bg, chip_rim, pill_glass;
    Rgba focus_ring, focus_halo, press_flash;
    Rgba banner_start, banner_end, banner_glow, banner_ring, banner_vignette, banner_bar_idle;
    Rgba banner_cta_bg, banner_cta_fg;
    Rgba cover_grad_start, cover_grad_end, cover_ring, cover_center;
    Rgba turntable_bezel, turntable_bezel_rim, turntable_gimbal;
    uint8_t turntable_shadow_alpha;
    float shadow_scale;
    float player_wash_alpha;
};

constexpr Rgba composite_over(Rgba fg, Rgba bg) {
    const uint32_t a = fg.a, inv = 255u - a;
    return {
        static_cast<uint8_t>((fg.r * a + bg.r * inv + 127u) / 255u),
        static_cast<uint8_t>((fg.g * a + bg.g * inv + 127u) / 255u),
        static_cast<uint8_t>((fg.b * a + bg.b * inv + 127u) / 255u),
        255,
    };
}

inline constexpr ThemePalette kLightPalette{
    /* bg, sidebar, panel, focus_fill, control, dock, footer, modal_backdrop */
    {244, 244, 248}, {235, 235, 241}, {255, 255, 255}, {255, 255, 255},
    {234, 234, 240}, {250, 250, 252}, {237, 237, 242}, {16, 18, 26, 108},
    /* ink, muted, subtle, on_accent */
    {20, 20, 25}, {86, 86, 98}, {102, 102, 114}, {255, 255, 255},
    /* red, sel_text, sel_bg, sel_rim, playing_bg, playing_rim, mint, amber */
    {226, 28, 58}, {196, 18, 48}, {226, 28, 58, 22}, {226, 28, 58, 64},
    {226, 28, 58, 16}, {226, 28, 58, 56}, {24, 158, 56}, {196, 114, 0},
    /* vip_bg, vip_rim, vip_text */
    {245, 158, 11, 28}, {202, 114, 4, 132}, {146, 84, 0},
    /* error_bg, error_rim, error_text */
    {255, 242, 244}, {226, 28, 58, 112}, {164, 16, 40},
    /* hairline, hairline_strong, row_divider, dock_divider */
    {15, 18, 28, 20}, {15, 18, 28, 46}, {15, 18, 28, 14}, {15, 18, 28, 22},
    /* track_bg, track_tick, chip_bg, chip_rim, pill_glass */
    {15, 18, 28, 26}, {15, 18, 28, 72}, {15, 18, 28, 13}, {15, 18, 28, 42},
    {255, 255, 255, 224},
    /* focus_ring, focus_halo, press_flash */
    {24, 24, 30, 238}, {24, 24, 30, 28}, {15, 18, 28, 18},
    /* banner_start..banner_bar_idle, banner_cta_bg, banner_cta_fg */
    {255, 238, 242}, {248, 247, 253}, {226, 28, 58, 30}, {226, 28, 58, 26},
    {251, 242, 245, 220}, {15, 18, 28, 30}, {226, 28, 58}, {255, 255, 255},
    /* cover_grad_start, cover_grad_end, cover_ring, cover_center */
    {236, 236, 242}, {220, 220, 228}, {15, 18, 28, 22}, {255, 255, 255},
    /* turntable_bezel, turntable_bezel_rim, turntable_gimbal */
    {214, 214, 222}, {15, 18, 28, 42}, {224, 224, 232},
    /* turntable_shadow_alpha, shadow_scale, player_wash_alpha */
    56, 0.24f, 0.11f,
};

inline constexpr ThemePalette kDarkPalette{
    /* bg, sidebar, panel, focus_fill, control, dock, footer, modal_backdrop */
    {10, 10, 12}, {16, 16, 20}, {22, 22, 27}, {33, 33, 40},
    {33, 33, 40}, {19, 19, 24}, {13, 13, 16}, {0, 0, 0, 178},
    /* ink, muted, subtle, on_accent */
    {245, 245, 247}, {152, 152, 162}, {104, 104, 114}, {255, 255, 255},
    /* red, sel_text, sel_bg, sel_rim, playing_bg, playing_rim, mint, amber */
    {228, 28, 56}, {255, 77, 100}, {250, 45, 72, 34}, {250, 45, 72, 62},
    {250, 45, 72, 22}, {250, 45, 72, 54}, {50, 215, 75}, {255, 184, 77},
    /* vip_bg, vip_rim, vip_text */
    {255, 184, 77, 34}, {255, 184, 77, 138}, {255, 184, 77},
    /* error_bg, error_rim, error_text */
    {42, 20, 26}, {250, 45, 72, 100}, {255, 204, 210},
    /* hairline, hairline_strong, row_divider, dock_divider */
    {255, 255, 255, 18}, {255, 255, 255, 42}, {255, 255, 255, 10}, {255, 255, 255, 24},
    /* track_bg, track_tick, chip_bg, chip_rim, pill_glass */
    {255, 255, 255, 24}, {255, 255, 255, 60}, {255, 255, 255, 18}, {255, 255, 255, 50},
    {255, 255, 255, 12},
    /* focus_ring, focus_halo, press_flash */
    {245, 245, 247, 245}, {255, 255, 255, 36}, {255, 255, 255, 24},
    /* banner_start..banner_bar_idle, banner_cta_bg, banner_cta_fg */
    {28, 20, 25}, {18, 18, 24}, {250, 45, 72, 48}, {255, 255, 255, 24},
    {24, 19, 24, 210}, {255, 255, 255, 36}, {245, 245, 247}, {10, 10, 12},
    /* cover_grad_start, cover_grad_end, cover_ring, cover_center */
    {36, 36, 44}, {20, 20, 25}, {255, 255, 255, 22}, {10, 10, 12},
    /* turntable_bezel, turntable_bezel_rim, turntable_gimbal */
    {38, 38, 46}, {255, 255, 255, 58}, {40, 40, 48},
    /* turntable_shadow_alpha, shadow_scale, player_wash_alpha */
    200, 1.0f, 0.07f,
};

constexpr const ThemePalette &theme_palette(ThemeMode mode) {
    return mode == ThemeMode::Light ? kLightPalette : kDarkPalette;
}
enum class VipBadgeMode { Auto, AlwaysOn, AlwaysOff };
constexpr bool resolve_vip_badge(VipBadgeMode mode, bool account_vip) {
    return mode == VipBadgeMode::AlwaysOn || (mode == VipBadgeMode::Auto && !account_vip);
}
struct TitleBadgeLayout {
    float title_max_width;
    bool show_badge;
};
inline TitleBadgeLayout title_badge(float max_width, float badge_w, float gap, bool show) {
    if (!show || max_width <= badge_w + gap)
        return {std::max(0.f, max_width), false};
    return {max_width - badge_w - gap, true};
}
inline float badge_left(float title_x, float drawn_title_width, float title_max_width, float gap) {
    return title_x + std::clamp(drawn_title_width, 0.f, title_max_width) + gap;
}
inline Rect account(int row) {
    return {660, 260.f + row * 56, 540, 44};
}
inline Rect transport(int index, bool full) {
    if (full) {
        const Rect controls[] = {{80, 576, 172, 52}, {264, 576, 52, 52}, {328, 576, 52, 52},
                                 {392, 576, 52, 52}, {458, 576, 52, 52}, {1120, 576, 80, 52}};
        return controls[std::clamp(index, 0, 5)];
    }
    const Rect controls[] = {{24, 594, 368, 56}, {426, 596, 44, 44},  {478, 596, 44, 44},
                             {530, 596, 44, 44}, {982, 596, 50, 44}, {1044, 592, 206, 56}};
    return controls[std::clamp(index, 0, 5)];
}
inline Rect mini_volume_down() {
    return {1048, 618, 30, 26};
}
inline Rect mini_volume_up() {
    return {1214, 618, 30, 26};
}
} // namespace netease::ui
