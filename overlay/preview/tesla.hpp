/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <switch.h>
#include <utility>
#include <vector>

namespace tsl {
struct Color {
    u8 r, g, b, a;
    constexpr Color(u8 r, u8 g, u8 b, u8 a) : r(r * 17), g(g * 17), b(b * 17), a(a * 17) {}
};
namespace gfx {
class Renderer {
  public:
    Renderer(SDL_Renderer *r, const std::string &fontPath);
    ~Renderer();
    Renderer(const Renderer &) = delete;
    Renderer &operator=(const Renderer &) = delete;
    void drawCircle(s32 x, s32 y, s32 radius, bool filled, Color color);
    void fillRect(int x, int y, int width, int height, Color color);
    void drawRect(s32 x, s32 y, s32 w, s32 h, Color color) { fillRect(x, y, w, h, color); }
    void outline(int x, int y, int width, int height, Color color, int thickness = 1);
    float textWidth(const std::string &text, int size);
    void text(const std::string &text, int x, int baseline, int size, Color color, int maxWidth = 0);
    SDL_Renderer *native() const;
  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace gfx
namespace elm {
class Element {
  public:
    virtual ~Element() = default;
    virtual void draw(gfx::Renderer &) = 0;
    virtual bool input(u64) { return false; }
    virtual bool click(int, int) { return false; }
    virtual void wheel(int) {}
    virtual bool focusable() const { return false; }
    void bounds(int x, int y, int w, int h) { rect = {x, y, w, h}; }
    SDL_Rect rect{};
    bool focused = false;
};
class CustomDrawer : public Element {
    std::function<void(gfx::Renderer *, s32, s32, s32, s32)> cb;
  public:
    explicit CustomDrawer(std::function<void(gfx::Renderer *, s32, s32, s32, s32)> cb) : cb(std::move(cb)) {}
    void draw(gfx::Renderer &r) override { cb(&r, rect.x, rect.y, rect.w, rect.h); }
};
class ListItem : public Element {
    std::string label, value;
    std::function<bool(u64)> listener;
  public:
    explicit ListItem(std::string text, std::string val = "") : label(std::move(text)), value(std::move(val)) {}
    void setText(const std::string &t) { label = t; }
    void setValue(const std::string &t) { value = t; }
    void setClickListener(std::function<bool(u64)> fn) { listener = std::move(fn); }
    bool focusable() const override { return true; }
    bool input(u64 b) override { return listener && listener(b); }
    void draw(gfx::Renderer &r) override;
};
class List : public Element {
    struct Row { std::unique_ptr<Element> element; int height; };
    std::vector<Row> rows;
    int selected = -1;
    float scroll = 0, targetScroll = 0;
    int totalHeight() const;
    void revealSelected();
  public:
    void addItem(Element *item, int height = 70);
    void draw(gfx::Renderer &r) override;
    bool input(u64 b) override;
    bool click(int x, int y) override;
    void wheel(int amt) override;
};
class OverlayFrame : public Element {
    std::string title, subtitle;
    std::unique_ptr<Element> content;
  public:
    OverlayFrame(std::string t, std::string s) : title(std::move(t)), subtitle(std::move(s)) {}
    void setContent(Element *e) { content.reset(e); }
    void draw(gfx::Renderer &r) override;
    bool input(u64 b) override { return content && content->input(b); }
    bool click(int x, int y) override { return content && content->click(x, y); }
    void wheel(int a) override { if (content) content->wheel(a); }
};
} // namespace elm
class Gui {
  public:
    virtual ~Gui() = default;
    virtual elm::Element *createUI() = 0;
    virtual void update() {}
    virtual bool handleInput(u64, u64, const HidTouchState &, HidAnalogStickState, HidAnalogStickState) { return false; }
};
class Overlay {
  public:
    virtual ~Overlay() = default;
    virtual void initServices() {}
    virtual void exitServices() {}
    virtual std::unique_ptr<Gui> loadInitialGui() = 0;
    template <typename G, typename... A> std::unique_ptr<Gui> initially(A &&...a) {
        return std::make_unique<G>(std::forward<A>(a)...);
    }
};
int runPreview(Overlay &overlay, int argc, char **argv);
template <typename O> int loop(int argc, char **argv) { O o; return runPreview(o, argc, argv); }
} // namespace tsl
