/* SPDX-License-Identifier: GPL-2.0-only */
#include "tesla.hpp"
#define STB_TRUETYPE_IMPLEMENTATION
#include "../vendor/libtesla/stb_truetype.h"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#ifndef CLOUDTUNE_PREVIEW_FONT
#define CLOUDTUNE_PREVIEW_FONT "resources/font/chinese_fallback.ttf"
#endif

namespace {
constexpr tsl::Color kWhite(15, 15, 15, 15), kGray(10, 10, 11, 15), kAccent(15, 3, 5, 15);
std::vector<int> codepoints(const std::string &text) {
    std::vector<int> out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char b = static_cast<unsigned char>(text[i++]);
        if (b < 0x80) { out.push_back(b == '\n' || b == '\r' ? ' ' : b); continue; }
        const int cnt = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC2 ? 1 : 0;
        int val = b & (cnt == 3 ? 7 : cnt == 2 ? 15 : 31);
        bool ok = cnt && i + cnt <= text.size();
        for (int n = 0; ok && n < cnt; ++n) {
            const unsigned char nx = static_cast<unsigned char>(text[i + n]);
            ok = (nx & 0xC0) == 0x80; val = (val << 6) | (nx & 63);
        }
        if (ok) { i += cnt; out.push_back(val); } else out.push_back(0xFFFD);
    }
    return out;
}
struct ClipGuard {
    SDL_Renderer *r; SDL_Rect prev{}; bool had;
    ClipGuard(SDL_Renderer *r, SDL_Rect clip) : r(r), had(SDL_RenderIsClipEnabled(r)) {
        SDL_RenderGetClipRect(r, &prev);
        if (had) { SDL_Rect inter{}; SDL_IntersectRect(&clip, &prev, &inter); clip = inter; }
        SDL_RenderSetClipRect(r, &clip);
    }
    ~ClipGuard() { SDL_RenderSetClipRect(r, had ? &prev : nullptr); }
};
u64 keyButton(SDL_Keycode k) {
    switch (k) {
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_a: case SDLK_SPACE: return HidNpadButton_A;
    case SDLK_UP: return HidNpadButton_Up; case SDLK_DOWN: return HidNpadButton_Down;
    case SDLK_LEFT: return HidNpadButton_Left; case SDLK_RIGHT: return HidNpadButton_Right;
    case SDLK_l: return HidNpadButton_L; case SDLK_r: return HidNpadButton_R; case SDLK_x: return HidNpadButton_X;
    default: return 0;
    }
}
void drawExplanation(tsl::gfx::Renderer &r) {
    r.fillRect(448, 0, 832, 720, tsl::Color(0, 0, 1, 15));
    r.fillRect(448, 0, 1, 720, tsl::Color(2, 2, 3, 15));
    r.fillRect(496, 54, 186, 32, tsl::Color(4, 1, 2, 15));
    r.text("OVERLAY PREVIEW", 512, 76, 18, kAccent);
    r.text("CloudTune NX", 496, 148, 40, kWhite); r.text("覆盖层桌面模拟", 496, 200, 32, kWhite);
    r.text("左侧复用覆盖层界面，连接实际本机后台播放器。", 496, 252, 24, kGray);
    r.text("本地合成音频 · 初始静音（音量可调）", 496, 290, 22, kAccent);
    r.fillRect(496, 326, 730, 1, tsl::Color(2, 2, 3, 15));
    r.text("控制", 496, 374, 22, kAccent);
    static constexpr struct { const char *k, *v; int sz, w; } kHelp[] = {
        {"鼠标单击 / A / Enter", "执行所选按钮", 25, 0}, {"滚轮 / ↑ ↓", "滚动列表 / 选择条目", 25, 0},
        {"L / R / X", "上一首 / 下一首 / 播放暂停", 23, 378}, {"← →", "选中音量后调节", 25, 0},
        {"Esc / 关闭窗口", "仅关闭此界面", 25, 0}};
    for (int i = 0; i < 5; ++i) {
        r.text(kHelp[i].k, 496, 420 + i * 41, 25, kWhite);
        r.text(kHelp[i].v, 854, 420 + i * 41, kHelp[i].sz, kGray, kHelp[i].w);
    }
    r.fillRect(496, 628, 730, 1, tsl::Color(3, 4, 5, 15));
    r.text("桌面模拟不代表 Atmosphère / Tesla 实机覆盖层验证。", 496, 667, 22, kGray);
}
} // namespace

namespace tsl::gfx {
struct Renderer::Impl {
    struct Glyph { SDL_Texture *tex = nullptr; int w = 0, h = 0, x = 0, y = 0; float adv = 0; };
    SDL_Renderer *r; std::vector<unsigned char> bytes; stbtt_fontinfo font{};
    std::map<std::pair<int, int>, Glyph> glyphs;
    Impl(SDL_Renderer *r, const std::string &path) : r(r) {
        std::ifstream f(path, std::ios::binary); bytes.assign(std::istreambuf_iterator<char>(f), {});
        if (bytes.empty() || !stbtt_InitFont(&font, bytes.data(), stbtt_GetFontOffsetForIndex(bytes.data(), 0)))
            throw std::runtime_error("Cannot load preview Chinese font: " + path);
    }
    ~Impl() { for (auto &[k, g] : glyphs) SDL_DestroyTexture(g.tex); }
    Glyph &glyph(int cp, int sz) {
        auto key = std::make_pair(cp, sz);
        if (auto it = glyphs.find(key); it != glyphs.end()) return it->second;
        Glyph g; const float sc = stbtt_ScaleForPixelHeight(&font, float(sz));
        int adv = 0, lsb = 0; stbtt_GetCodepointHMetrics(&font, cp, &adv, &lsb); g.adv = adv * sc;
        unsigned char *bm = stbtt_GetCodepointBitmap(&font, sc, sc, cp, &g.w, &g.h, &g.x, &g.y);
        if (bm && g.w > 0 && g.h > 0) {
            SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, g.w, g.h, 32, SDL_PIXELFORMAT_RGBA32);
            if (!surf) { stbtt_FreeBitmap(bm, nullptr); throw std::runtime_error(SDL_GetError()); }
            for (int y = 0; y < g.h; ++y) {
                auto *px = reinterpret_cast<Uint32 *>(static_cast<Uint8 *>(surf->pixels) + y * surf->pitch);
                for (int x = 0; x < g.w; ++x) px[x] = SDL_MapRGBA(surf->format, 255, 255, 255, bm[y * g.w + x]);
            }
            g.tex = SDL_CreateTextureFromSurface(r, surf); SDL_FreeSurface(surf);
            if (!g.tex) { stbtt_FreeBitmap(bm, nullptr); throw std::runtime_error(SDL_GetError()); }
            SDL_SetTextureBlendMode(g.tex, SDL_BLENDMODE_BLEND);
        }
        stbtt_FreeBitmap(bm, nullptr);
        return glyphs.emplace(key, g).first->second;
    }
};
Renderer::Renderer(SDL_Renderer *r, const std::string &path) : impl(std::make_unique<Impl>(r, path)) {}
Renderer::~Renderer() = default;
SDL_Renderer *Renderer::native() const { return impl->r; }
void Renderer::fillRect(int x, int y, int w, int h, Color c) {
    SDL_SetRenderDrawColor(native(), c.r, c.g, c.b, c.a); SDL_Rect rc{x, y, w, h}; SDL_RenderFillRect(native(), &rc);
}
void Renderer::outline(int x, int y, int w, int h, Color c, int th) {
    SDL_SetRenderDrawColor(native(), c.r, c.g, c.b, c.a);
    for (int o = 0; o < th; ++o) { SDL_Rect rc{x + o, y + o, w - 2 * o, h - 2 * o}; SDL_RenderDrawRect(native(), &rc); }
}
void Renderer::drawCircle(s32 x, s32 y, s32 rad, bool filled, Color c) {
    SDL_SetRenderDrawColor(native(), c.r, c.g, c.b, c.a);
    if (filled) {
        for (int dy = -rad; dy <= rad; ++dy) {
            const int dx = int(std::sqrt(rad * rad - dy * dy));
            SDL_RenderDrawLine(native(), x - dx, y + dy, x + dx, y + dy);
        }
    } else {
        for (int dx = rad, dy = 0, err = 1 - rad; dx >= dy;) {
            const SDL_Point pts[] = {{x + dx, y + dy}, {x + dy, y + dx}, {x - dy, y + dx}, {x - dx, y + dy},
                                     {x - dx, y - dy}, {x - dy, y - dx}, {x + dy, y - dx}, {x + dx, y - dy}};
            SDL_RenderDrawPoints(native(), pts, 8);
            ++dy; err += err < 0 ? 2 * dy + 1 : (--dx, 2 * (dy - dx) + 1);
        }
    }
}
float Renderer::textWidth(const std::string &s, int sz) {
    float w = 0; for (int cp : codepoints(s)) w += impl->glyph(cp, sz).adv; return w;
}
void Renderer::text(const std::string &s, int x, int base, int sz, Color c, int maxW) {
    std::unique_ptr<ClipGuard> clip;
    if (maxW > 0) clip = std::make_unique<ClipGuard>(native(), SDL_Rect{x, base - sz * 2, maxW, sz * 3});
    float pen = float(x);
    for (int cp : codepoints(s)) {
        auto &g = impl->glyph(cp, sz);
        if (maxW > 0 && pen >= x + maxW) break;
        if (g.tex) {
            SDL_SetTextureColorMod(g.tex, c.r, c.g, c.b); SDL_SetTextureAlphaMod(g.tex, c.a);
            SDL_Rect dst{int(std::round(pen)) + g.x, base + g.y, g.w, g.h};
            SDL_RenderCopy(native(), g.tex, nullptr, &dst);
        }
        pen += g.adv;
    }
}
} // namespace tsl::gfx

namespace tsl::elm {
void ListItem::draw(gfx::Renderer &r) {
    if (focused) {
        const float p = (std::sin(SDL_GetTicks64() / 350.0) + 1) / 2;
        r.fillRect(rect.x, rect.y, rect.w, rect.h, Color(3, 1, 2, 15));
        r.outline(rect.x - 3, rect.y - 3, rect.w + 6, rect.h + 6, Color(15, u8(4 + p * 5), u8(6 + p * 4), 15), 3);
    }
    r.fillRect(rect.x, rect.y + rect.h - 1, rect.w, 1, Color(2, 2, 3, 15));
    const int vw = int(std::ceil(r.textWidth(value, 20)));
    r.text(label, rect.x + 20, rect.y + 45, 23, kWhite, std::max(20, rect.w - 40 - (value.empty() ? 0 : vw + 20)));
    if (!value.empty()) r.text(value, rect.x + rect.w - vw - 15, rect.y + 45, 20, kAccent, std::max(1, vw));
}
void List::addItem(Element *item, int h) {
    rows.push_back({std::unique_ptr<Element>(item), h});
    if (selected < 0 && item->focusable()) selected = int(rows.size()) - 1;
}
int List::totalHeight() const { int t = 0; for (const auto &r : rows) t += r.height; return t; }
void List::revealSelected() {
    int top = 0; for (int i = 0; i < selected; ++i) top += rows[i].height;
    targetScroll = float(std::clamp(top - 174, 0, std::max(0, totalHeight() - rect.h + 50)));
}
void List::draw(gfx::Renderer &r) {
    scroll += (targetScroll - scroll) * 0.18f;
    if (std::abs(targetScroll - scroll) < 0.2f) scroll = targetScroll;
    {
        ClipGuard clip(r.native(), {rect.x - 6, rect.y, rect.w + 12, rect.h});
        int y = rect.y - int(std::round(scroll));
        for (size_t i = 0; i < rows.size(); ++i) {
            rows[i].element->bounds(rect.x, y, rect.w, rows[i].height);
            rows[i].element->focused = int(i) == selected;
            if (y + rows[i].height >= rect.y && y <= rect.y + rect.h) rows[i].element->draw(r);
            y += rows[i].height;
        }
    }
    if (const int tot = totalHeight() + 50; tot > rect.h) {
        const int h = std::max(24, rect.h * rect.h / tot);
        const int top = rect.y + int((rect.h - h) * scroll / (tot - rect.h));
        r.fillRect(rect.x + rect.w + 11, rect.y, 3, rect.h, Color(2, 2, 2, 15));
        r.fillRect(rect.x + rect.w + 11, top, 3, h, Color(7, 8, 8, 15));
    }
}
bool List::input(u64 b) {
    if (const int dir = b & HidNpadButton_Down ? 1 : b & HidNpadButton_Up ? -1 : 0) {
        for (int n = selected + dir; n >= 0 && n < int(rows.size()); n += dir)
            if (rows[n].element->focusable()) { selected = n; revealSelected(); return true; }
        return true;
    }
    return selected >= 0 && rows[selected].element->input(b);
}
bool List::click(int x, int y) {
    if (x < rect.x || x >= rect.x + rect.w || y < rect.y || y >= rect.y + rect.h) return false;
    int off = y - rect.y + int(std::round(scroll));
    for (size_t i = 0; i < rows.size(); ++i) {
        if (off < rows[i].height) {
            if (rows[i].element->focusable()) { selected = int(i); rows[i].element->input(HidNpadButton_A); }
            return true;
        }
        off -= rows[i].height;
    }
    return false;
}
void List::wheel(int amt) {
    targetScroll = std::clamp(targetScroll - amt * 70.0f, 0.0f, float(std::max(0, totalHeight() - rect.h + 50)));
}
void OverlayFrame::draw(gfx::Renderer &r) {
    r.fillRect(0, 0, 448, 720, Color(0, 0, 0, 13));
    r.text(title, 20, 50, 30, kWhite); r.text(subtitle, 20, 70, 15, kGray);
    r.text("桌面模拟 · 非 Switch 实机", 20, 100, 17, kAccent);
    if (content) { content->bounds(35, 125, 363, 522); content->draw(r); }
    r.fillRect(15, 647, 418, 1, Color(7, 7, 7, 15));
    r.text("Esc  返回      Enter  确定", 30, 693, 23, kWhite);
}
} // namespace tsl::elm

namespace tsl {
int runPreview(Overlay &overlay, int, char **) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) { std::fprintf(stderr, "Preview SDL init failed: %s\n", SDL_GetError()); return 1; }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Window *win = SDL_CreateWindow("CloudTune NX · 覆盖层桌面模拟", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       1280, 720, SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer *nat = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC) : nullptr;
    if (!nat && win) nat = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!win || !nat) { SDL_DestroyRenderer(nat); SDL_DestroyWindow(win); SDL_Quit(); return 1; }
    SDL_RenderSetLogicalSize(nat, 1280, 720); SDL_SetRenderDrawBlendMode(nat, SDL_BLENDMODE_BLEND);
    bool started = false; int rc = 0;
    try {
        gfx::Renderer r(nat, CLOUDTUNE_PREVIEW_FONT);
        overlay.initServices(); started = true;
        auto gui = overlay.loadInitialGui();
        std::unique_ptr<elm::Element> frame(gui->createUI());
        for (bool running = true; running;) {
            const Uint64 t0 = SDL_GetTicks64();
            for (SDL_Event ev; SDL_PollEvent(&ev);) {
                if (ev.type == SDL_QUIT) running = false;
                else if (ev.type == SDL_KEYDOWN) {
                    if (ev.key.keysym.sym == SDLK_ESCAPE) running = false;
                    else if (const u64 b = keyButton(ev.key.keysym.sym)) {
                        const bool nav = b & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right);
                        if ((!ev.key.repeat || nav) && !gui->handleInput(b, b, {}, {}, {})) frame->input(b);
                    }
                } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT)
                    frame->click(ev.button.x, ev.button.y);
                else if (ev.type == SDL_MOUSEWHEEL) {
                    int mx, my; SDL_GetMouseState(&mx, &my); float lx, ly; SDL_RenderWindowToLogical(nat, mx, my, &lx, &ly);
                    if (lx >= 0 && lx < 448 && ly >= 125 && ly < 647)
                        frame->wheel(ev.wheel.y * (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1));
                }
            }
            if (!running) break;
            gui->update();
            SDL_SetRenderDrawColor(nat, 10, 10, 12, 255); SDL_RenderClear(nat);
            frame->draw(r); drawExplanation(r); SDL_RenderPresent(nat);
            if (const Uint64 el = SDL_GetTicks64() - t0; el < 16) SDL_Delay(Uint32(16 - el));
        }
    } catch (const std::exception &e) { std::fprintf(stderr, "Preview failed: %s\n", e.what()); rc = 1; }
    if (started) overlay.exitServices();
    SDL_DestroyRenderer(nat); SDL_DestroyWindow(win); SDL_Quit();
    return rc;
}
} // namespace tsl
