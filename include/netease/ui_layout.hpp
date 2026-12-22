// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>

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
constexpr int SettingsCount = 9;
constexpr int SettingsVisible = 7;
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
