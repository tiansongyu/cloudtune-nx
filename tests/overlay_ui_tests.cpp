/* SPDX-License-Identifier: GPL-2.0-only */
#include <cassert>
#include <cstring>
#include <iostream>
#include <thread>
#define main cloudtune_overlay_entry
#include "../overlay/source/main.cpp"
#undef main

namespace {
NcmPlaybackStatus response{};
bool serviceAvailable = true;
bool failStatus = false;
bool active = true;
Result commandResult = 0;
uint32_t seekArgument = 0;
uint32_t volumeArgument = 0;
unsigned commands = 0, launches = 0;
}
extern "C" {
Result ncmPlaybackInitialize() { active = serviceAvailable; return active ? 0 : 1; }
bool ncmPlaybackIsActive() { return active; }
void ncmPlaybackConnectionMessage(char* out, size_t size) { std::snprintf(out, size, "Synthetic connection diagnostic"); }
void ncmPlaybackExit() {}
void ncmPlaybackShutdown() {}
Result ncmPlaybackGetStatus(NcmPlaybackStatus* out) {
    *out = failStatus ? NcmPlaybackStatus{} : response;
    if (failStatus) active = false;
    return failStatus ? 1 : 0;
}
Result ncmPlaybackPlayPause() { ++commands; return commandResult; }
Result ncmPlaybackPrevious() { ++commands; return 0; }
Result ncmPlaybackNext() { ++commands; return 0; }
Result ncmPlaybackStop() { ++commands; return 0; }
Result ncmPlaybackSetVolume(uint32_t v) { ++commands; volumeArgument = v; response.volume_permille = v; return 0; }
Result ncmPlaybackSetRepeat(NcmRepeatMode) { ++commands; return 0; }
Result ncmPlaybackSetShuffle(bool) { ++commands; return 0; }
Result ncmPlaybackSeek(uint32_t value) { ++commands; seekArgument = value; return 0; }
Result ncmPlaybackLaunchBackground() { ++launches; serviceAvailable = true; return 0; }
}

int main() {
    PlayerGui gui;
    std::unique_ptr<tsl::elm::Element> element(gui.createUI());
    auto* frame = dynamic_cast<tsl::elm::OverlayFrame*>(element.get());
    auto* list = dynamic_cast<tsl::elm::List*>(frame->content.get());
    auto item = [&](size_t index) {
        auto* row = dynamic_cast<tsl::elm::ListItem*>(list->rows.at(index).get());
        assert(row);
        return row;
    };
    assert(list->rows.size() == 15);
    connected = true;
    status.position_ms = 12000;
    status.duration_ms = 0;
    assert(item(8)->callback(HidNpadButton_A) && seekArgument == 27000);
    status.duration_ms = 20000;
    item(8)->callback(HidNpadButton_A);
    assert(seekArgument == 20000);
    status.position_ms = UINT32_MAX - 3;
    status.duration_ms = 0;
    item(8)->callback(HidNpadButton_A);
    assert(seekArgument == UINT32_MAX);
    status.position_ms = 1000;
    item(7)->callback(HidNpadButton_A);
    assert(seekArgument == 0);

    std::strcpy(response.title, "Synthetic song");
    std::strcpy(response.artist, "Synthetic artist");
    response.state = NcmPlayback_Playing;
    response.position_ms = 12345;
    response.duration_ms = 60000;
    response.volume_permille = NCM_VOLUME_DEFAULT;
    gui.update();
    assert(item(1)->text == "Synthetic song" && item(4)->text == "暂停");
    assert(item(9)->value == "100%");
    // Volume decrease must work for D-pad Left, Left Stick Left, Right Stick Left, and global ZL.
    assert(item(9)->callback(HidNpadButton_Left) && volumeArgument == 950 && item(9)->value == "95%");
    assert(item(9)->callback(HidNpadButton_StickLLeft) && volumeArgument == 900 && item(9)->value == "90%");
    assert(item(9)->callback(HidNpadButton_StickRLeft) && volumeArgument == 850 && item(9)->value == "85%");
    assert(gui.handleInput(HidNpadButton_ZL, 0, {}, {}, {}) && volumeArgument == 800 && item(9)->value == "80%");
    // Volume increase must work up to 150% (1500) and clamp cleanly without wrapping.
    assert(item(9)->callback(HidNpadButton_Right) && volumeArgument == 850);
    assert(item(9)->callback(HidNpadButton_StickLRight) && volumeArgument == 900);
    assert(gui.handleInput(HidNpadButton_ZR, 0, {}, {}, {}) && volumeArgument == 950);
    status.volume_permille = 1480;
    assert(gui.handleInput(HidNpadButton_ZR, 0, {}, {}, {}) && volumeArgument == NCM_VOLUME_MAX && item(9)->value == "150%");
    assert(item(9)->callback(HidNpadButton_Right) && volumeArgument == NCM_VOLUME_MAX);
    // Pressing A / tapping cycles cleanly from 150% back to 0% instead of getting stuck increasing.
    assert(item(9)->callback(HidNpadButton_A) && volumeArgument == 0 && item(9)->value == "0%");
    assert(gui.handleInput(HidNpadButton_ZL, 0, {}, {}, {}) && volumeArgument == 0);
    assert(item(9)->callback(HidNpadButton_A) && volumeArgument == 250 && item(9)->value == "25%");
    status.volume_permille = response.volume_permille = NCM_VOLUME_DEFAULT;
    commandResult = 1;
    gui.handleInput(HidNpadButton_X, 0, {}, {}, {});
    assert(connected); // A valid rejected command keeps the live session.
    commandResult = 0;
    failStatus = true;
    // A control action requests the next immediate status refresh.
    gui.handleInput(HidNpadButton_X, 0, {}, {}, {});
    gui.update();
    assert(!connected);
    assert(item(1)->text == "后台服务未连接");
    assert(item(2)->text.empty() && item(3)->text == "--:-- / --:--");
    assert(item(4)->text == "播放 / 暂停");
    assert(item(9)->value == "--" && item(10)->value == "--");
    const unsigned previousCommands = commands;
    for (size_t index = 4; index <= 12; ++index)
        item(index)->callback(HidNpadButton_A);
    gui.handleInput(HidNpadButton_X, 0, {}, {}, {});
    assert(commands == previousCommands);
    failStatus = false;
    serviceAvailable = false;
    item(13)->callback(HidNpadButton_A);
    assert(launches == 1);
    gui.update();
    assert(connected && item(1)->text == "Synthetic song" && item(9)->value == "100%");
    std::cout << "PASS overlay callbacks: unknown duration, saturated seek, volume 0..150% (stick/dpad/ZL/ZR/A), disconnect and reconnect\n";
}
