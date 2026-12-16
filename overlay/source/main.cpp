/* SPDX-License-Identifier: GPL-2.0-only
 * Standalone Tesla UI. The playback service remains independent of this UI. */
#define TESLA_INIT_IMPL
#include "netease/playback_client.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <tesla.hpp>

namespace {
NcmPlaybackStatus status{};
bool connected = false;
std::string clockText(uint32_t ms) {
    char t[24]; std::snprintf(t, sizeof(t), "%u:%02u", ms / 60000, (ms / 1000) % 60); return t;
}
class PlayerGui : public tsl::Gui {
    tsl::elm::ListItem *title = nullptr, *artist = nullptr, *play = nullptr, *time = nullptr,
                       *volume = nullptr, *mode = nullptr, *information = nullptr;
    std::chrono::steady_clock::time_point refresh{}, anim_time = std::chrono::steady_clock::now();
    double angle = 0;
    unsigned volRepeatTick = 0;
    void control(Result rc) { if (R_FAILED(rc)) connected = ncmPlaybackIsActive(); refresh = {}; }
    void setVolume(uint32_t next) {
        if (!connected) return;
        next = std::min<uint32_t>(next, NCM_VOLUME_MAX);
        status.volume_permille = next;
        if (volume) volume->setValue(std::to_string(next / 10) + "%");
        control(ncmPlaybackSetVolume(next));
    }
    void adjustVolume(int delta) {
        if (!connected) return;
        const int clamped = std::clamp<int>(static_cast<int>(status.volume_permille) + delta, 0,
                                            static_cast<int>(NCM_VOLUME_MAX));
        setVolume(static_cast<uint32_t>(clamped));
    }
    void cycleVolume() {
        if (!connected) return;
        static constexpr uint32_t kSteps[] = {0, 250, 500, 750, 1000, 1250, 1500};
        uint32_t next = kSteps[0];
        for (uint32_t step : kSteps) {
            if (step > status.volume_permille) { next = step; break; }
        }
        setVolume(next);
    }
    void button(tsl::elm::List *list, const char *lbl, std::function<Result()> act, bool needConn = true) {
        auto *item = new tsl::elm::ListItem(lbl);
        item->setClickListener([this, act, needConn](u64 keys) {
            if (!(keys & HidNpadButton_A)) return false;
            if (connected || !needConn) control(act());
            return true;
        });
        list->addItem(item);
    }

  public:
    tsl::elm::Element *createUI() override {
        auto *frame = new tsl::elm::OverlayFrame("CloudTune NX", "v" CLOUDTUNE_VERSION " · 后台音频");
        auto *list = new tsl::elm::List();
        list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
            // Obsidian Acoustic OLED Header Card
            r->drawRect(x, y + 2, w, h - 4, tsl::Color(1, 1, 2, 15));
            r->drawRect(x, y + 2, w, 1, tsl::Color(4, 4, 5, 15));
            r->drawRect(x, y + h - 3, w, 1, tsl::Color(4, 4, 5, 15));
            // Live service status indicator dot (top-right)
            const tsl::Color dotColor = !connected ? tsl::Color(5, 5, 6, 15)
                                      : status.state == NcmPlayback_Playing ? tsl::Color(3, 13, 5, 15)
                                      : status.state == NcmPlayback_Error ? tsl::Color(15, 3, 4, 15)
                                      : tsl::Color(15, 11, 4, 15);
            r->drawCircle(x + w - 18, y + 18, 4, true, dotColor);
            // Precision Hi-Fi Vinyl Platter
            const int cx = x + w / 2, cy = y + 60;
            r->drawCircle(cx, cy, 50, false, tsl::Color(5, 5, 6, 15));
            r->drawCircle(cx, cy, 49, true, tsl::Color(0, 0, 1, 15));
            for (int rad = 24; rad < 47; rad += 4)
                r->drawCircle(cx, cy, rad, false, tsl::Color(rad % 8 == 0 ? 3 : 2, rad % 8 == 0 ? 3 : 2, rad % 8 == 0 ? 4 : 2, 15));
            // Iconic Music Crimson center label & rotating specular point
            r->drawCircle(cx, cy, 18, true, tsl::Color(15, 2, 4, 15));
            r->drawCircle(cx + int(std::cos(angle) * 11.5), cy + int(std::sin(angle) * 11.5), 2, true, tsl::Color(15, 15, 15, 15));
            r->drawCircle(cx, cy, 5, true, tsl::Color(12, 12, 13, 15));
            r->drawCircle(cx, cy, 2, true, tsl::Color(1, 1, 1, 15));
            // Precision Progress Bar
            const s32 barX = x + 18, barY = y + h - 18, barW = std::max<s32>(40, w - 36);
            r->drawRect(barX, barY, barW, 4, tsl::Color(3, 3, 4, 15));
            if (connected && status.duration_ms > 0) {
                const double ratio = std::clamp(double(status.position_ms) / double(status.duration_ms), 0.0, 1.0);
                const s32 fillW = std::max<s32>(2, s32(barW * ratio));
                r->drawRect(barX, barY, fillW, 4, tsl::Color(15, 2, 4, 15));
                r->drawCircle(barX + fillW, barY + 2, 3, true, tsl::Color(15, 15, 15, 15));
            }
        }), 144);
        list->addItem(title = new tsl::elm::ListItem("请在主应用中选择歌曲"));
        list->addItem(artist = new tsl::elm::ListItem(""));
        list->addItem(time = new tsl::elm::ListItem("0:00 / 0:00"));
        play = new tsl::elm::ListItem("播放 / 暂停");
        play->setClickListener([this](u64 k) { if (!(k & HidNpadButton_A)) return false; if (connected) control(ncmPlaybackPlayPause()); return true; });
        list->addItem(play);
        button(list, "上一首  ·  L", [] { return ncmPlaybackPrevious(); });
        button(list, "下一首  ·  R", [] { return ncmPlaybackNext(); });
        button(list, "后退 15 秒", [] { return ncmPlaybackSeek(status.position_ms > 15000 ? status.position_ms - 15000 : 0); });
        button(list, "前进 15 秒", [] {
            uint64_t t = std::min<uint64_t>(uint64_t(status.position_ms) + 15000, UINT32_MAX);
            if (status.duration_ms) t = std::min<uint64_t>(t, status.duration_ms);
            return ncmPlaybackSeek(uint32_t(t));
        });
        volume = new tsl::elm::ListItem("音量 · ◀减 / ▶加 · ZL/ZR", "100%");
        volume->setClickListener([this](u64 k) {
            if (!connected) return (k & (HidNpadButton_A | HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) != 0;
            if (k & HidNpadButton_AnyLeft) { adjustVolume(-50); return true; }
            if (k & HidNpadButton_AnyRight) { adjustVolume(+50); return true; }
            if (k & HidNpadButton_A) { cycleVolume(); return true; }
            return false;
        });
        list->addItem(volume);
        mode = new tsl::elm::ListItem("循环模式", "顺序");
        mode->setClickListener([this](u64 k) {
            if (!(k & HidNpadButton_A)) return false;
            if (connected) control(ncmPlaybackSetRepeat(static_cast<NcmRepeatMode>((status.repeat + 1) % 3)));
            return true;
        });
        list->addItem(mode);
        button(list, "切换随机播放", [] { return ncmPlaybackSetShuffle(!status.shuffle); });
        button(list, "停止播放", [] { return ncmPlaybackStop(); });
        button(list, "启动 / 重连后台服务", [] {
            if (R_SUCCEEDED(ncmPlaybackInitialize())) return Result{0};
            ncmPlaybackLaunchBackground(); return ncmPlaybackInitialize();
        }, false);
        list->addItem(information = new tsl::elm::ListItem("正在连接…"));
        frame->setContent(list);
        return frame;
    }
    void update() override {
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - anim_time).count();
        anim_time = now;
        if (connected && status.state == NcmPlayback_Playing)
            angle = std::fmod(angle + std::min(dt, 0.1) * 3.4906585, 6.2831853);
        if (now < refresh) return;
        refresh = now + std::chrono::milliseconds(500);
        if (!connected) connected = R_SUCCEEDED(ncmPlaybackInitialize());
        if (connected) {
            if (const Result rc = ncmPlaybackGetStatus(&status); R_FAILED(rc)) {
                connected = ncmPlaybackIsActive(); status.state = NcmPlayback_Error; status.error_code = rc;
                std::snprintf(status.message, sizeof(status.message), "后台状态暂不可用：0x%08X", rc);
            }
        }
        if (!connected) {
            refresh = now + std::chrono::seconds(2); status = {};
            title->setText("后台服务未连接"); artist->setText(""); time->setText("--:-- / --:--");
            play->setText("播放 / 暂停"); volume->setValue("--"); mode->setValue("--");
            char diag[256]; ncmPlaybackConnectionMessage(diag, sizeof(diag)); information->setText(diag);
            return;
        }
        title->setText(status.title[0] ? status.title : "请在主应用中选择歌曲");
        artist->setText(status.artist);
        time->setText(clockText(status.position_ms) + " / " + clockText(status.duration_ms));
        play->setText(status.state == NcmPlayback_Playing ? "暂停" : "播放");
        volume->setValue(std::to_string(status.volume_permille / 10) + "%");
        mode->setValue(status.repeat == NcmRepeat_One ? "单曲" : status.repeat == NcmRepeat_All ? "列表" : "顺序");
        information->setText(status.message);
    }
    bool handleInput(u64 k, u64 held, const HidTouchState &, HidAnalogStickState, HidAnalogStickState) override {
        if (!connected) return false;
        if (k & HidNpadButton_L) { control(ncmPlaybackPrevious()); return true; }
        if (k & HidNpadButton_R) { control(ncmPlaybackNext()); return true; }
        if (k & HidNpadButton_ZL) { volRepeatTick = 0; adjustVolume(-50); return true; }
        if (k & HidNpadButton_ZR) { volRepeatTick = 0; adjustVolume(+50); return true; }
        if (k & HidNpadButton_X) { control(ncmPlaybackPlayPause()); return true; }
        if ((held & (HidNpadButton_ZL | HidNpadButton_ZR)) &&
            ((held & HidNpadButton_ZL) == 0 || (held & HidNpadButton_ZR) == 0)) {
            if (++volRepeatTick > 18 && (volRepeatTick % 4) == 0) {
                adjustVolume((held & HidNpadButton_ZL) ? -50 : +50);
                return true;
            }
        } else {
            volRepeatTick = 0;
        }
        return false;
    }
};
class MusicOverlay : public tsl::Overlay {
  public:
    void initServices() override { smInitialize(); connected = R_SUCCEEDED(ncmPlaybackInitialize()); }
    void exitServices() override { ncmPlaybackShutdown(); smExit(); }
    std::unique_ptr<tsl::Gui> loadInitialGui() override { return initially<PlayerGui>(); }
};
} // namespace
int main(int argc, char **argv) { return tsl::loop<MusicOverlay>(argc, argv); }
