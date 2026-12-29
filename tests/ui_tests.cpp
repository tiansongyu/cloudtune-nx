// SPDX-License-Identifier: GPL-3.0-or-later
// Uses the production Borealis view. Synthetic data lives only in this test binary.
#include "netease/ui.hpp"
#include <curl/curl.h>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace netease {
struct ModelTestAccess {
    static void enqueue(Model &m, std::function<void()> job) {
        m.enqueue("", std::move(job), false);
    }
    static void set(Model &m, const Snapshot &s) {
        std::lock_guard<std::mutex> lock(m.mutex_);
        m.state_ = s;
    }
    static void push_parent(Model &m, const Snapshot &s) {
        std::lock_guard<std::mutex> lock(m.mutex_);
        m.history_.push_back(s);
    }
    static size_t depth(Model &m) {
        return m.history_.size();
    }
};
struct MusicViewTestAccess {
    static const Snapshot &display(const MusicView &v) {
        return v.display_;
    }
    static int texture(const MusicView &v, const std::string &path) {
        const auto found = v.textures_.find(path);
        return found == v.textures_.end() ? 0 : found->second.id;
    }
    static void play(MusicView &v) {
        v.play_pause();
    }
    static void finish_play(MusicView &v, const Snapshot &s) {
        v.finish_play_first(s);
    }
    static void freeze(MusicView &v, const Snapshot &s, bool full = false) {
        v.display_ = s;
        v.reconcile(s);
        v.last_poll_ = v.last_airplay_poll_ = v.last_qr_ =
            std::chrono::steady_clock::now() + std::chrono::hours(1);
        v.player_open_ = full;
        v.playback_.state = NcmPlayback_Playing;
        v.playback_.track_id = 101;
        v.playback_.position_ms = 98000;
        v.playback_.duration_ms = 272000;
        v.playback_.volume_permille = NCM_VOLUME_DEFAULT;
        std::snprintf(v.playback_.title, sizeof(v.playback_.title), "%s", "晚风经过海岸");
        std::snprintf(v.playback_.artist, sizeof(v.playback_.artist), "%s", "CloudTune Sessions");
        v.airplay_.version = NCM_AIRPLAY_VERSION;
        v.airplay_.state = NcmAirplay_Ready;
        v.airplay_.enabled = 1;
    }
    static void airplay(MusicView &v) {
        v.playback_.track_id = 0;
        std::snprintf(v.playback_.message, sizeof(v.playback_.message), "%s", "AirPlay playing");
    }
    static void set_focus(MusicView &v, int index, int scroll = 0) {
        v.selection_ = index;
        v.scroll_ = scroll;
        v.anchor_.clear();
        v.region_ = ui::Region::Content;
    }
    static void sync(MusicView &v, const Snapshot &s) {
        v.reconcile(s);
    }
    static void save(MusicView &v, const Snapshot &s) {
        v.remember(s);
    }
    static void page(MusicView &v, Page p) {
        v.switch_page(p);
    }
    static void back(MusicView &v) {
        v.back();
    }
    static uint32_t volume(const MusicView &v) {
        return v.playback_.volume_permille;
    }
    static void adjust_vol(MusicView &v, int delta) {
        v.adjust_volume(delta);
    }
    static void mute(MusicView &v) {
        v.toggle_mute();
    }
    static void tap(MusicView &v, float x, float y) {
        v.tap(x, y);
    }
    static int selected(const MusicView &v) {
        return v.selection_;
    }
    static int scroll(const MusicView &v) {
        return v.scroll_;
    }
    static float top(const MusicView &v, const Snapshot &s) {
        return v.content_top(s);
    }
    static int rows(const MusicView &v, const Snapshot &s) {
        return v.visible_rows(s);
    }
    static std::vector<ui::Rect> header_bounds(const MusicView &v, const Snapshot &s) {
        std::vector<ui::Rect> bounds;
        for (const auto &control : v.headers(s))
            bounds.push_back(control.first);
        return bounds;
    }
    static ui::Region region(const MusicView &v) {
        return v.region_;
    }
    static bool full(const MusicView &v) {
        return v.player_open_;
    }
    static void reset(MusicView &v) {
        v.reset_content();
        v.bookmarks_.clear();
    }
    static void header(MusicView &v, int index) {
        v.region_ = ui::Region::Header;
        v.header_ = index;
    }
    static void modal(MusicView &v) {
        v.options("播放选项",
                  {"喜欢当前歌曲", "随机播放", "顺序播放", "列表循环", "单曲循环", "停止播放"},
                  [](int) {});
    }
    static void reduced(MusicView &v, bool value) {
        v.reduced_motion_ = value;
    }
    static ui::VipBadgeMode vip_badge_mode(const MusicView &v) {
        return v.vip_badge_mode_;
    }
    static bool vip_badge_visible(const MusicView &v, const Snapshot &s) {
        return v.vip_badge_visible(s);
    }
    static void set_vip_badge_mode(MusicView &v, ui::VipBadgeMode mode) {
        v.set_vip_badge_mode(mode);
    }
    static KeepAwakeMode keep_awake_mode(const MusicView &v) {
        return v.keep_awake_mode_;
    }
    static void set_keep_awake_mode(MusicView &v, KeepAwakeMode mode) {
        v.set_keep_awake_mode(mode);
    }
    static ui::ThemeMode theme_mode(const MusicView &v) {
        return v.theme_mode_;
    }
    static void set_theme_mode(MusicView &v, ui::ThemeMode mode) {
        v.set_theme_mode(mode);
    }
    static void set_playback_state(MusicView &v, uint32_t state) {
        v.playback_.state = state;
        v.sync_keep_awake();
    }
    static void expire_poll(MusicView &v) {
        v.last_poll_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    }
};
} // namespace netease
using namespace netease;
static void require(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
static Snapshot fixture(const std::string &scene, const std::string &assets) {
    Snapshot s;
    s.page = Page::Discover;
    s.title = "值得慢慢听";
    s.nickname = "演示账号";
    s.quality = "lossless";
    const char *titles[] = {"海岸线的慢时光", "微醺爵士，夜色正好", "把心事交给森林",
                            "下一站，另一个世界"};
    const char *artists[] = {"电子 · 氛围 · 放松", "爵士 · 复古 · 夜晚", "自然 · 轻音乐",
                             "游戏 · 原声 · 探索"};
    for (int i = 0; i < 12; ++i) {
        Media m;
        m.id = 1001 + i;
        m.kind = MediaKind::Playlist;
        m.title = titles[i % 4];
        m.artist = artists[i % 4];
        m.cover = "fixture://cover/" + std::to_string(i % 4);
        m.count = 24 + i;
        s.images[m.cover] = assets + "/cover-" + std::to_string(i % 4) + ".png";
        s.items.push_back(m);
    }
    const char *songs[] = {"晚风经过海岸",   "慢一点，也没关系", "月光落在你的肩上",
                           "留一盏灯给夜晚", "当世界安静下来",   "下一次日落",
                           "未经命名的旅程", "山海之间"};
    for (int i = 0; i < 8; ++i) {
        Media m;
        m.id = 101 + i;
        m.kind = MediaKind::Song;
        m.title = songs[i];
        m.artist = "CloudTune Sessions";
        m.album = "Slow Tides";
        m.cover = "fixture://cover/" + std::to_string(i % 4);
        m.duration_ms = 272000 + i * 12000;
        static constexpr uint32_t kFees[] = {1, 0, 8, 1, 4, 0, 1, 8};
        m.fee = kFees[i % 8];
        s.queue.push_back(m);
    }
    s.lyrics = {{0, "放慢脚步，等一阵晚风"},
                {40000, "让漫长的白昼，轻轻靠岸"},
                {90000, "把今天的心事，交给海浪"},
                {130000, "远处的灯火，像未说完的愿望"},
                {170000, "我们还有很长的路要走"}};
    s.likes.insert(101);
    if (scene == "library") {
        s.page = Page::Library;
        s.title = "我的歌单";
    }
    if (scene == "charts") {
        s.page = Page::Charts;
        s.title = "排行榜";
    }
    if (scene == "collection") {
        s.collection = true;
        s.collection_id = 1001;
        s.title = "海岸线的慢时光";
        s.subtitle = "CloudTune Sessions · 8 首音乐 · 36 分钟";
        s.items = s.queue;
    }
    if (scene == "daily" || scene == "fm") {
        s.title = scene == "daily" ? "每日推荐" : "私人 FM";
        s.items = s.queue;
    }
    if (scene == "search") {
        s.page = Page::Search;
        s.search_query = "晚风";
        s.title = "搜索";
        s.items = s.queue;
    }
    if (scene == "queue") {
        s.page = Page::Queue;
        s.title = "播放队列";
        s.items = s.queue;
    }
    if (scene == "settings") {
        s.page = Page::Settings;
        s.items.clear();
    }
    if (scene == "account") {
        s.page = Page::Account;
        s.items.clear();
        s.qr_url = "https://example.invalid/cloudtune-ui-test";
        s.qr_message = "测试二维码 · 不用于登录";
    }
    if (scene == "loading" || scene == "empty" || scene == "error") {
        s.items.clear();
        s.busy = scene == "loading";
        if (scene == "error")
            s.error = "连接暂时中断，请检查网络后重试";
    }
    return s;
}
static void transition_checks(MusicView &v, Model &m, const std::string &assets) {
    // Hold the real worker before open() so the loading frame is deterministic.
    struct Gate {
        Model &model;
        std::promise<void> release;
        ~Gate() {
            model.back(); // Cancel queued network work, including on assertion failure.
            release.set_value();
        }
    } gate{m, {}};
    std::promise<void> entered;
    auto ready = entered.get_future();
    ModelTestAccess::enqueue(m, [&entered, released = gate.release.get_future().share()] {
        entered.set_value();
        released.wait();
    });
    require(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
            "UI transition worker barrier timed out");
    auto charts = fixture("charts", assets);
    MusicViewTestAccess::reset(v);
    ModelTestAccess::set(m, charts);
    MusicViewTestAccess::freeze(v, charts);
    MusicViewTestAccess::set_focus(v, 2);
    v.activate();
    require(m.snapshot().busy && MusicViewTestAccess::selected(v) == 2 &&
                !MusicViewTestAccess::display(v).collection,
            "Opening the third chart must keep its focus on the loading chart page");
    MusicViewTestAccess::freeze(v, m.snapshot());
    require(MusicViewTestAccess::selected(v) == 2,
            "Polling a busy collection must not move focus to the first chart");
    auto detail = fixture("collection", assets);
    detail.page = Page::Charts;
    detail.collection_id = charts.items[2].id;
    detail.title = charts.items[2].title;
    ModelTestAccess::set(m, detail);
    MusicViewTestAccess::freeze(v, detail);
    require(MusicViewTestAccess::selected(v) == 0,
            "The destination song page must initialize focus when it becomes visible");
    MusicViewTestAccess::back(v);
    require(MusicViewTestAccess::selected(v) == 2 && !MusicViewTestAccess::display(v).collection &&
                MusicViewTestAccess::display(v).items[2].id == charts.items[2].id,
            "Back must restore the parent frame and chart focus together, without a poll delay");
}
static void artwork_checks(MusicView &v, Model &m, const std::string &assets) {
    const auto directory = std::filesystem::path(m.directory()) / "ui-artwork";
    const auto source = std::filesystem::path(BRLS_RESOURCES) / "icon/icon.jpg";
    std::filesystem::create_directories(directory);
    auto s = fixture("daily", assets);
    s.items.resize(2);
    s.queue.clear();
    s.items[0].cover = "fixture://first";
    s.items[1].cover = "fixture://second";
    auto *vg = brls::Application::getNVGContext();
    const auto draw = [&] {
        MusicViewTestAccess::freeze(v, s);
        nvgBeginFrame(vg, 1280, 720, 1);
        v.draw(vg, 0, 0, 1280, 720, brls::getStyle(), nullptr);
    };
    for (int i = 0; i < 49; ++i) {
        const auto path = (directory / (std::to_string(100 + i) + ".png")).string();
        std::filesystem::copy_file(source, path);
        if (i < 48) {
            s.images[s.items[0].cover] = path;
            s.images[s.items[1].cover] = path;
            draw();
            nvgEndFrame(vg);
        }
    }
    const auto first = (directory / "100.png").string();
    const auto last = (directory / "148.png").string();
    s.images[s.items[0].cover] = first;
    s.images[s.items[1].cover] = last;
    const auto first_texture = MusicViewTestAccess::texture(v, first);
    draw();
    int width = 0, height = 0;
    nvgImageSize(vg, first_texture, &width, &height);
    nvgEndFrame(vg);
    require(width > 0 && height > 0,
            "Loading a new cover must not delete an image already drawn in the same frame");
    for (int i = 0; i < 8; ++i) {
        draw();
        nvgEndFrame(vg);
        require(MusicViewTestAccess::texture(v, first) == first_texture,
                "Visible artwork must stay resident across cache eviction and redraws");
    }
    const auto late = (directory / "late.png").string();
    s.images[s.items[0].cover] = late;
    draw();
    nvgEndFrame(vg);
    require(MusicViewTestAccess::texture(v, late) == 0, "Missing images must use the placeholder");
    std::filesystem::copy_file(source, late);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    draw();
    nvgEndFrame(vg);
    require(MusicViewTestAccess::texture(v, late) > 0,
            "A failed cover must refresh automatically when its file becomes available");
}
static void first_play_checks(MusicView &v, Model &m, const std::string &assets) {
    struct Gate {
        Model &model;
        std::promise<void> release;
        ~Gate() {
            model.back();
            release.set_value();
        }
    } gate{m, {}};
    std::promise<void> entered;
    auto ready = entered.get_future();
    ModelTestAccess::enqueue(m, [&entered, released = gate.release.get_future().share()] {
        entered.set_value();
        released.wait();
    });
    require(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
            "First-play worker barrier timed out");
    int plays = 0;
    size_t selected = 99;
    std::string title;
    m.set_play_callback([&](const std::vector<Media> &items, size_t index) {
        ++plays;
        selected = index;
        title = items[index].title;
    });
    auto songs = fixture("daily", assets);
    ModelTestAccess::set(m, songs);
    MusicViewTestAccess::sync(v, songs);
    MusicViewTestAccess::set_focus(v, 4);
    MusicViewTestAccess::play(v);
    require(plays == 1 && selected == 0 && title == songs.items[0].title,
            "Play with no active track must start the current recommendation at its first song");
    auto queue = fixture("queue", assets);
    queue.queue[0].title = "Canonical first queue song";
    ModelTestAccess::set(m, queue);
    MusicViewTestAccess::sync(v, queue);
    MusicViewTestAccess::play(v);
    require(plays == 2 && selected == 0 && title == queue.queue[0].title,
            "First play on Queue must use its canonical queue");
    auto empty = fixture("empty", assets);
    ModelTestAccess::set(m, empty);
    MusicViewTestAccess::sync(v, empty);
    MusicViewTestAccess::play(v);
    require(plays == 2, "An empty page must not start unrelated queue music");
    auto cards = fixture("discover", assets);
    const auto start_card = [&] {
        MusicViewTestAccess::reset(v);
        ModelTestAccess::set(m, cards);
        MusicViewTestAccess::sync(v, cards);
        // play_pause() reads the actual idle player, independently of the UI fixture.
        MusicViewTestAccess::play(v);
        MusicViewTestAccess::play(v);
        require(m.snapshot().busy && ModelTestAccess::depth(m) == 1 && plays == 2,
                "Initial card playback must open one collection and wait, even on repeated Play");
    };
    auto detail = fixture("collection", assets);
    start_card();
    MusicViewTestAccess::finish_play(v, m.snapshot());
    require(plays == 2, "Loading recommendations must not play the previous page");
    auto failed = cards;
    failed.error = "Simulated collection failure";
    ModelTestAccess::set(m, failed);
    MusicViewTestAccess::finish_play(v, failed);
    require(plays == 2, "A failed collection must not start another list");
    m.back();
    start_card();
    ModelTestAccess::set(m, detail);
    MusicViewTestAccess::finish_play(v, detail);
    MusicViewTestAccess::finish_play(v, detail);
    require(plays == 3 && selected == 0 && title == detail.items[0].title,
            "The first recommended collection must play its first song exactly once when ready");
    m.back();
    plays = 2;
    start_card();
    MusicViewTestAccess::back(v);
    ModelTestAccess::set(m, detail);
    MusicViewTestAccess::finish_play(v, detail);
    require(plays == 2, "Back must cancel pending first-song playback");
    m.set_play_callback({});
}
// Exercise the real model/view boundary between a rendered frame and a worker update.
static void content_safety_checks(MusicView &v, Model &m, const std::string &assets) {
    m.api().set_proxy("http://127.0.0.1:9"); // Deterministic refusal, isolated from user data.
    const auto fence = [&] {
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future();
        ModelTestAccess::enqueue(m, [done] { done->set_value(); });
        require(ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
                "Content safety worker timed out");
    };
    fence();
    int failures = 0, plays = 0;
    uint64_t played_id = 0;
    size_t played_index = 99;
    const auto expect = [&](bool ok, const char *message) {
        std::cout << (ok ? "PASS " : "FAIL ") << message << std::endl;
        failures += !ok;
    };
    m.set_play_callback([&](const std::vector<Media> &list, size_t index) {
        ++plays;
        played_id = list[index].id;
        played_index = index;
    });
    const auto songs = fixture("daily", assets);
    const auto show = [&](const Snapshot &s) {
        ModelTestAccess::set(m, s);
        MusicViewTestAccess::reset(v);
        MusicViewTestAccess::freeze(v, s);
    };
    show(songs);
    MusicViewTestAccess::page(v, Page::Charts);
    expect(MusicViewTestAccess::display(v).page == Page::Charts &&
               MusicViewTestAccess::display(v).items.empty(),
           "Navigation publishes the destination loading frame immediately");
    fence();
    auto failed = m.snapshot();
    expect(failed.page == Page::Charts && !failed.error.empty() && failed.items.empty() &&
               !failed.more && failed.title == "排行榜",
           "Failed navigation cannot retain the previous recommendation list");
    MusicViewTestAccess::sync(v, failed);
    MusicViewTestAccess::play(v);
    expect(plays == 0 && m.snapshot().queue.size() == songs.queue.size(),
           "Play on a failed page cannot replace the existing playback queue");
    show(songs);
    m.search("failed-search", 1);
    fence();
    failed = m.snapshot();
    expect(failed.page == Page::Search && failed.items.empty() && !failed.error.empty(),
           "A failed search cannot relabel another page's songs");
    MusicViewTestAccess::sync(v, failed);
    MusicViewTestAccess::play(v);
    expect(plays == 0, "Failed search must not start an unrelated list");

    // A new root mode owns an empty loading/error state, whereas failed
    // pagination must preserve the already loaded page and its queue.
    for (int route = 0; route < 6; ++route) {
        auto source = songs;
        source.user_id = 1; // Synthetic identity, no credentials.
        source.more = true;
        show(source);
        if (route == 0)
            m.daily();
        else if (route == 1)
            m.fm();
        else if (route == 2)
            m.new_albums();
        else if (route == 3)
            m.category("全部");
        else if (route == 4)
            m.browse(Page::Library);
        else
            m.library_section(4);
        fence();
        const auto result = m.snapshot();
        expect(result.items.empty() && !result.error.empty() && !result.more &&
                   result.content_generation != source.content_generation &&
                   result.queue.front().id == source.queue.front().id,
               "A failed root request clears old content, never the playback queue");
    }
    auto search = fixture("search", assets);
    search.more = true;
    show(search);
    m.search(search.search_query, search.search_type, true);
    fence();
    const auto paged = m.snapshot();
    expect(!paged.error.empty() && paged.items.size() == search.items.size() &&
               paged.items.front().id == search.items.front().id && paged.more &&
               paged.content_generation == search.content_generation,
           "Failed pagination preserves the same list and allows retry");

    const auto tap_first = [&] {
        const auto &shown = MusicViewTestAccess::display(v);
        const auto row = ui::row(0, MusicViewTestAccess::top(v, shown));
        MusicViewTestAccess::tap(v, row.x + 150, row.y + 20);
    };
    show(songs);
    auto newer = songs;
    std::swap(newer.items[0], newer.items[1]);
    ModelTestAccess::set(m, newer); // Deliberately do not draw/reconcile yet.
    plays = 0;
    tap_first();
    expect(plays == 1 && played_id == songs.items[0].id && played_index == 1,
           "Touch follows the visible song ID across an unpublished reorder");
    show(songs);
    MusicViewTestAccess::set_focus(v, 0);
    ModelTestAccess::set(m, newer);
    v.navigate(1);
    v.activate();
    expect(played_id == songs.items[1].id,
           "D-pad movement and activation use the same displayed list");
    show(songs);
    ModelTestAccess::set(m, newer);
    MusicViewTestAccess::play(v);
    expect(played_id == songs.items.front().id,
           "Initial Play starts the first displayed song across a reorder");
    show(songs);
    newer = songs;
    newer.items.erase(newer.items.begin());
    ModelTestAccess::set(m, newer);
    plays = 0;
    tap_first();
    expect(plays == 0, "Removing the visible song never falls through to its replacement row");
    show(songs);
    newer = songs;
    newer.user_id = 777;
    ModelTestAccess::set(m, newer);
    plays = 0;
    tap_first();
    expect(plays == 0, "A stale frame cannot start playback under another account");
    show(songs);
    newer = fixture("collection", assets);
    ModelTestAccess::set(m, newer);
    plays = 0;
    tap_first();
    expect(plays == 0, "A stale frame cannot play the same ID from a different collection");
    auto queue = fixture("queue", assets);
    show(queue);
    std::swap(queue.queue[0], queue.queue[1]);
    ModelTestAccess::set(m, queue);
    plays = 0;
    tap_first();
    expect(plays == 1 && played_id == songs.items[0].id && played_index == 1,
           "Queue touch resolves the displayed ID within the current canonical queue");
    // A worker can change the model AFTER the UI's activation guard. The
    // playback API must independently validate and resolve within one lock.
    show(songs);
    expect(m.can_activate(songs), "The displayed frame is initially actionable");
    newer = songs;
    std::swap(newer.items[0], newer.items[1]);
    ModelTestAccess::set(m, newer);
    plays = 0;
    m.play(songs, 0);
    expect(plays == 1 && played_id == songs.items[0].id && played_index == 1,
           "Playback resolves song identity again after the UI guard");
    ++newer.content_generation;
    ModelTestAccess::set(m, newer);
    plays = 0;
    m.play(songs, 0);
    m.play_queue(songs, 0);
    expect(plays == 0, "A new content generation rejects delayed playback in the same route");
    show(songs);
    newer = songs;
    newer.busy = true;
    ModelTestAccess::set(m, newer);
    m.play(songs, 0);
    expect(plays == 0, "Loading cannot replace the active playback queue");
    m.set_play_callback({});
    m.api().set_proxy("");
    require(failures == 0, "Content safety regressions failed");
}
static void controller_checks(MusicView &v, Model &m, const std::string &assets) {
    auto root = fixture("discover", assets);
    ModelTestAccess::set(m, root);
    MusicViewTestAccess::freeze(v, root);
    v.navigate(-2);
    v.navigate(1);
    v.navigate(2);
    require(m.snapshot().page == Page::Discover &&
                MusicViewTestAccess::region(v) == ui::Region::Content,
            "Sidebar Right must return to current content without activating the hovered page");
    MusicViewTestAccess::set_focus(v, 3);
    v.navigate(2);
    require(MusicViewTestAccess::selected(v) == 3, "Right must not wrap grid rows");
    v.navigate(1);
    require(MusicViewTestAccess::selected(v) == 7 && MusicViewTestAccess::scroll(v) == 1,
            "D-pad must reveal the next large-cover row");
    v.navigate(-1);
    v.navigate(-1);
    require(MusicViewTestAccess::region(v) == ui::Region::Header,
            "Header actions must be reachable");
    v.navigate(1);
    require(MusicViewTestAccess::region(v) == ui::Region::Content,
            "Header down must return to content");
    MusicViewTestAccess::set_focus(v, 7, 1);
    MusicViewTestAccess::sync(v, root);
    MusicViewTestAccess::save(v, root);
    auto detail = fixture("collection", assets);
    ModelTestAccess::push_parent(m, root);
    ModelTestAccess::set(m, detail);
    MusicViewTestAccess::sync(v, detail);
    MusicViewTestAccess::set_focus(v, 6, 2);
    MusicViewTestAccess::page(v, Page::Player);
    require(MusicViewTestAccess::full(v) && m.snapshot().collection &&
                ModelTestAccess::depth(m) == 1,
            "Opening player must preserve model collection and navigation history");
    MusicViewTestAccess::back(v);
    require(!MusicViewTestAccess::full(v) && MusicViewTestAccess::selected(v) == 6 &&
                MusicViewTestAccess::scroll(v) == 2,
            "Closing player must restore exact focus and scroll");
    MusicViewTestAccess::back(v);
    require(!m.snapshot().collection && MusicViewTestAccess::selected(v) == 7 &&
                MusicViewTestAccess::scroll(v) == 1,
            "B from collection must restore its parent card");
    auto reordered = root;
    std::swap(reordered.items[0], reordered.items[7]);
    MusicViewTestAccess::sync(v, reordered);
    require(MusicViewTestAccess::selected(v) == 0,
            "Metadata refresh must preserve stable media focus");
    auto queue = fixture("queue", assets);
    queue.queue[2].title = "Canonical queue entry";
    ModelTestAccess::set(m, queue);
    MusicViewTestAccess::sync(v, queue);
    size_t played = 99;
    std::string played_title;
    m.set_play_callback([&](const std::vector<Media> &items, size_t index) {
        played = index;
        played_title = items[index].title;
    });
    MusicViewTestAccess::set_focus(v, 2);
    v.activate();
    require(played == 2 && played_title == "Canonical queue entry",
            "Queue activation must use canonical playback queue");
    ModelTestAccess::set(m, detail);
    MusicViewTestAccess::sync(v, detail);
    MusicViewTestAccess::set_focus(v, 4);
    v.activate();
    require(played == 4 && played_title == detail.items[4].title,
            "Collection activation must hand the selected song to the existing model");
    for (const auto *scene : {"daily", "fm"}) {
        auto songs = fixture(scene, assets);
        ModelTestAccess::set(m, songs);
        MusicViewTestAccess::sync(v, songs);
        MusicViewTestAccess::set_focus(v, 0);
        const float top = MusicViewTestAccess::top(v, songs);
        const int rows = MusicViewTestAccess::rows(v, songs);
        const auto first = ui::row(0, top), last = ui::row(rows - 1, top);
        for (const auto &header : MusicViewTestAccess::header_bounds(v, songs))
            require(first.y - 7 > header.y + header.h,
                    "Discovery song rows must clear the banner and header actions");
        require(first.y - 7 > 276 && last.y + last.h + 7 < ui::MiniTop,
                "Song focus must clear the section title and mini player");
        for (int i = 0; i < static_cast<int>(songs.items.size()) - 1; ++i)
            v.navigate(1);
        require(MusicViewTestAccess::selected(v) == 7 &&
                    MusicViewTestAccess::scroll(v) == 8 - rows &&
                    MusicViewTestAccess::region(v) == ui::Region::Content,
                "Every discovery song must remain reachable within the visible rows");
        played = 99;
        MusicViewTestAccess::tap(v, last.x + 140, last.y + last.h / 2);
        require(played == 7 && played_title == songs.items[7].title,
                "Touch must activate the visible song after scrolling");
        MusicViewTestAccess::set_focus(v, 0);
        v.navigate(-1);
        require(MusicViewTestAccess::region(v) == ui::Region::Header,
                "Discovery songs must retain header navigation");
        v.navigate(1);
        played = 99;
        MusicViewTestAccess::tap(v, first.x + 140, first.y + first.h / 2);
        require(played == 0 && played_title == songs.items[0].title,
                "First song touch must not activate the daily banner");
    }
    auto settings = fixture("settings", assets);
    ModelTestAccess::set(m, settings);
    MusicViewTestAccess::sync(v, settings);
    auto vip_settings = settings;
    vip_settings.account_vip = true;
    require(MusicViewTestAccess::vip_badge_mode(v) == ui::VipBadgeMode::Auto &&
                MusicViewTestAccess::vip_badge_visible(v, settings) &&
                !MusicViewTestAccess::vip_badge_visible(v, vip_settings),
            "VIP badge must default to Auto (on for non-VIP, off for VIP accounts)");
    // Keep-awake defaults to WhilePlaying; activating Settings row 5 opens its 3-option dropdown.
    require(MusicViewTestAccess::keep_awake_mode(v) == KeepAwakeMode::WhilePlaying,
            "Screen keep-awake must default to WhilePlaying");
    MusicViewTestAccess::set_focus(v, 5);
    v.activate();
    brls::Application::popActivity(brls::TransitionAnimation::NONE);
    MusicViewTestAccess::set_keep_awake_mode(v, KeepAwakeMode::Always);
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::keep_awake_mode(reloaded) == KeepAwakeMode::Always,
                "Always keep-awake preference must persist across MusicView reload");
    }
    MusicViewTestAccess::set_keep_awake_mode(v, KeepAwakeMode::Off);
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::keep_awake_mode(reloaded) == KeepAwakeMode::Off,
                "Off keep-awake preference must persist across MusicView reload");
    }
    MusicViewTestAccess::set_keep_awake_mode(v, KeepAwakeMode::WhilePlaying);
    {
        // End-to-end MusicView -> SwitchPerformance wake-lock synchronization.
        std::vector<bool> awake_ipc;
        PerformanceBackend sb;
        sb.is_switch = true;
        sb.is_application_mode = [] { return true; };
        sb.is_in_focus = [] { return true; };
        sb.set_cpu_boost = [](bool) -> uint32_t { return 0; };
        sb.set_wlan_priority = [](bool) -> uint32_t { return 0; };
        sb.set_media_playback = [&](bool on) -> uint32_t {
            awake_ipc.push_back(on);
            return 0;
        };
        SwitchPerformance sp(sb);
        const auto rt = load_runtime_preferences(m.directory());
        sp.initialize(rt.performance_mode, rt.keep_awake_mode);
        Player reload_player(m.directory());
        MusicView bound(m, reload_player, nullptr, &sp);
        require(MusicViewTestAccess::keep_awake_mode(bound) == KeepAwakeMode::WhilePlaying &&
                    awake_ipc.empty(),
                "Bound MusicView must start WhilePlaying with wake lock inactive while paused");
        MusicViewTestAccess::set_playback_state(bound, NcmPlayback_Playing);
        require(sp.state().screen_awake_active && awake_ipc == std::vector<bool>({true}),
                "Playing state in MusicView must activate Switch wake lock");
        MusicViewTestAccess::set_playback_state(bound, NcmPlayback_Paused);
        require(!sp.state().screen_awake_active && awake_ipc == std::vector<bool>({true, false}),
                "Paused state in MusicView must release Switch wake lock");
        MusicViewTestAccess::set_keep_awake_mode(bound, KeepAwakeMode::Always);
        require(sp.state().screen_awake_active && awake_ipc == std::vector<bool>({true, false, true}),
                "Always mode in MusicView must acquire wake lock while paused");
        MusicViewTestAccess::set_keep_awake_mode(bound, KeepAwakeMode::WhilePlaying);
        require(!sp.state().screen_awake_active &&
                    awake_ipc == std::vector<bool>({true, false, true, false}),
                "Restoring WhilePlaying while paused must release Switch wake lock");
    }
    // Theme defaults to Dark; activating Settings row 6 opens its 2-option dropdown and syncs Borealis.
    require(MusicViewTestAccess::theme_mode(v) == ui::ThemeMode::Dark &&
                brls::Application::getThemeVariant() == brls::ThemeVariant::DARK,
            "Theme mode must default to Dark and sync Borealis ThemeVariant::DARK");
    MusicViewTestAccess::set_focus(v, 6);
    v.activate();
    brls::Application::popActivity(brls::TransitionAnimation::NONE);
    MusicViewTestAccess::set_theme_mode(v, ui::ThemeMode::Light);
    require(MusicViewTestAccess::theme_mode(v) == ui::ThemeMode::Light &&
                brls::Application::getThemeVariant() == brls::ThemeVariant::LIGHT &&
                m.snapshot().notice == "主题风格已切换为明亮",
            "Switching to Light theme must update Borealis variant and report feedback");
    {
        const auto rt = load_runtime_preferences(m.directory());
        require(rt.theme_mode == ui::ThemeMode::Light,
                "Startup runtime preferences must load persisted Light theme");
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::theme_mode(reloaded) == ui::ThemeMode::Light &&
                    brls::Application::getThemeVariant() == brls::ThemeVariant::LIGHT,
                "Light theme preference must persist across MusicView reload");
        auto *vg_light = brls::Application::getNVGContext();
        for (const auto *sc : {"discover", "collection", "settings", "account"}) {
            const auto light_snap = fixture(sc, assets);
            MusicViewTestAccess::freeze(reloaded, light_snap, false);
            nvgBeginFrame(vg_light, 1280, 720, 1);
            reloaded.draw(vg_light, 0, 0, 1280, 720, brls::getStyle(), nullptr);
            nvgEndFrame(vg_light);
        }
        MusicViewTestAccess::freeze(reloaded, fixture("discover", assets), true);
        nvgBeginFrame(vg_light, 1280, 720, 1);
        reloaded.draw(vg_light, 0, 0, 1280, 720, brls::getStyle(), nullptr);
        nvgEndFrame(vg_light);
    }
    MusicViewTestAccess::set_theme_mode(v, ui::ThemeMode::Dark);
    require(MusicViewTestAccess::theme_mode(v) == ui::ThemeMode::Dark &&
                brls::Application::getThemeVariant() == brls::ThemeVariant::DARK &&
                m.snapshot().notice == "主题风格已切换为暗黑",
            "Restoring Dark theme must sync Borealis variant and report feedback");
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::theme_mode(reloaded) == ui::ThemeMode::Dark,
                "Dark theme preference must persist across MusicView reload");
    }
    // Activating Settings row 7 opens the native 3-option VIP dropdown.
    MusicViewTestAccess::set_focus(v, 7);
    v.activate();
    brls::Application::popActivity(brls::TransitionAnimation::NONE);
    // Explicitly override AlwaysOff -> persists and hides even for non-VIP accounts.
    MusicViewTestAccess::set_vip_badge_mode(v, ui::VipBadgeMode::AlwaysOff);
    require(!MusicViewTestAccess::vip_badge_visible(v, settings) &&
                !MusicViewTestAccess::vip_badge_visible(v, vip_settings) &&
                m.snapshot().notice == "VIP 曲目标识已设为始终关闭",
            "AlwaysOff VIP badge mode must hide badges and report feedback");
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::vip_badge_mode(reloaded) == ui::VipBadgeMode::AlwaysOff,
                "AlwaysOff VIP badge preference must persist across MusicView reload");
    }
    // Explicitly override AlwaysOn -> persists and shows even for VIP accounts.
    MusicViewTestAccess::set_vip_badge_mode(v, ui::VipBadgeMode::AlwaysOn);
    require(MusicViewTestAccess::vip_badge_visible(v, settings) &&
                MusicViewTestAccess::vip_badge_visible(v, vip_settings) &&
                m.snapshot().notice == "VIP 曲目标识已设为始终开启",
            "AlwaysOn VIP badge mode must show badges even for VIP accounts");
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::vip_badge_mode(reloaded) == ui::VipBadgeMode::AlwaysOn,
                "AlwaysOn VIP badge preference must persist across MusicView reload");
    }
    // Restore Auto -> follows account VIP status again and persists.
    MusicViewTestAccess::set_vip_badge_mode(v, ui::VipBadgeMode::Auto);
    require(MusicViewTestAccess::vip_badge_visible(v, settings) &&
                !MusicViewTestAccess::vip_badge_visible(v, vip_settings),
            "Auto VIP badge mode must follow account VIP status");
    {
        Player reload_player(m.directory());
        MusicView reloaded(m, reload_player);
        require(MusicViewTestAccess::vip_badge_mode(reloaded) == ui::VipBadgeMode::Auto,
                "Auto VIP badge preference must persist across MusicView reload");
    }
    auto *vg = brls::Application::getNVGContext();
    auto render_poll = [&] {
        MusicViewTestAccess::expire_poll(v);
        nvgBeginFrame(vg, 1280, 720, 1);
        v.draw(vg, 0, 0, 1280, 720, brls::getStyle(), nullptr);
        nvgEndFrame(vg);
    };
    MusicViewTestAccess::set_focus(v, 0, 0);
    for (int i = 0; i < ui::SettingsCount - 1; ++i) {
        v.navigate(1);
        // Regression test: scrolling to StopSetting (row 7, scroll_=1) and ExitSetting (row 8, scroll_=2)
        // must never invert the empty display_.items iterator range during draw()'s 200ms poll block.
        if (MusicViewTestAccess::scroll(v) > 0)
            render_poll();
    }
    require(MusicViewTestAccess::selected(v) == ui::SettingsCount - 1 &&
                MusicViewTestAccess::scroll(v) == ui::SettingsCount - ui::SettingsVisible,
            "Navigating down through settings must scroll cleanly to the last row");
    // Also exercise transient busy snapshot with empty items while scroll_ > 0.
    auto busy_empty = root;
    busy_empty.busy = true;
    busy_empty.items.clear();
    ModelTestAccess::set(m, busy_empty);
    MusicViewTestAccess::set_focus(v, 5, 5);
    render_poll();
    ModelTestAccess::set(m, settings);
    MusicViewTestAccess::sync(v, settings);
    MusicViewTestAccess::set_focus(v, ui::SettingsCount - 1,
                                   ui::SettingsCount - ui::SettingsVisible);
    v.navigate(1);
    require(MusicViewTestAccess::region(v) == ui::Region::Playback,
            "Bottom settings must reach transport");
    v.navigate(-1);
    require(MusicViewTestAccess::selected(v) == ui::SettingsCount - 1,
            "Transport up must restore selected setting");
    MusicViewTestAccess::tap(v, 1100, 622); // Volume is a native modal.
    brls::Application::popActivity(brls::TransitionAnimation::NONE);
    // Main-screen mini-player volume controls (- / + tap, 0..150% clamp, mute toggle).
    MusicViewTestAccess::adjust_vol(v, +500);
    require(MusicViewTestAccess::volume(v) == NCM_VOLUME_MAX,
            "Volume boost must reach and clamp at 150%");
    const auto vdn = ui::mini_volume_down(), vup = ui::mini_volume_up();
    MusicViewTestAccess::tap(v, vdn.x + vdn.w / 2, vdn.y + vdn.h / 2);
    require(MusicViewTestAccess::volume(v) == NCM_VOLUME_MAX - 50,
            "Main-screen minus button must decrease volume by 5%");
    MusicViewTestAccess::tap(v, vup.x + vup.w / 2, vup.y + vup.h / 2);
    require(MusicViewTestAccess::volume(v) == NCM_VOLUME_MAX,
            "Main-screen plus button must increase volume up to 150%");
    MusicViewTestAccess::mute(v);
    require(MusicViewTestAccess::volume(v) == 0, "Mute toggle must set volume to 0%");
    MusicViewTestAccess::mute(v);
    require(MusicViewTestAccess::volume(v) == NCM_VOLUME_MAX,
            "Unmute toggle must restore previous non-zero volume");
    MusicViewTestAccess::adjust_vol(v, -500);
    require(MusicViewTestAccess::volume(v) == NCM_VOLUME_DEFAULT,
            "Volume must step back cleanly to 100%");
    ModelTestAccess::set(m, root);
    MusicViewTestAccess::sync(v, root);
    MusicViewTestAccess::header(v, 1);
    v.activate();
    require(
        m.snapshot().notice == "正在调频",
        "Resetting content must not change the selected header action to daily recommendations");
    MusicViewTestAccess::reset(v);
    m.set_play_callback({});
}
int main(int argc, char **argv) try {
    bool check = false, check_content = false;
    int frame_limit = 0;
    std::string scene = "discover", assets = "build/validation/ui-redesign/assets", theme_arg = "dark";
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--check")
            check = true;
        else if (std::string(argv[i]) == "--check-content")
            check_content = true;
        else if (std::string(argv[i]) == "--frames" && i + 1 < argc)
            frame_limit = std::stoi(argv[++i]);
        else if (std::string(argv[i]) == "--scene" && i + 1 < argc)
            scene = argv[++i];
        else if (std::string(argv[i]) == "--theme" && i + 1 < argc)
            theme_arg = argv[++i];
        else if (std::string(argv[i]) == "--assets" && i + 1 < argc)
            assets = argv[++i];
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    brls::Platform::APP_LOCALE_DEFAULT = brls::LOCALE_ZH_HANS;
    if (!brls::Application::init())
        return 1;
    brls::Application::createWindow("CloudTune NX · UI review fixture");
    brls::Application::getPlatform()->setThemeVariant(brls::ThemeVariant::DARK);
    brls::Application::setGlobalQuit(false);
    brls::Application::setLimitedFPS(60);
    char temp[] = "/tmp/cloudtune-ui-test-XXXXXX";
    const auto directory = mkdtemp(temp);
    if (!directory)
        throw std::runtime_error("Cannot create isolated test directory");
    {
        Player player(directory);
        Model model(directory);
        auto *view = new MusicView(model, player);
        brls::Application::pushActivity(new brls::Activity(view));
        if (check_content)
            content_safety_checks(*view, model, assets);
        if (check) {
            transition_checks(*view, model, assets);
            artwork_checks(*view, model, assets);
            first_play_checks(*view, model, assets);
            controller_checks(*view, model, assets);
        }
        const auto s = fixture(scene, assets);
        ModelTestAccess::set(model, s);
        if (!check && !check_content && ui::parse_theme_mode(theme_arg) == ui::ThemeMode::Light)
            MusicViewTestAccess::set_theme_mode(*view, ui::ThemeMode::Light);
        MusicViewTestAccess::freeze(*view, s,
                                    scene == "player" || scene == "airplay" || scene == "modal");
        if (scene == "airplay")
            MusicViewTestAccess::airplay(*view);
        int frames = 0;
        while (brls::Application::mainLoop()) {
            if (scene == "modal" && frames == 30)
                MusicViewTestAccess::modal(*view);
            if ((check || check_content) && frames > 12)
                brls::Application::quit();
            if (frame_limit > 0 && frames >= frame_limit)
                brls::Application::quit();
            ++frames;
        }
        if (check)
            require(frames > 12, "Navigation or modal checks must not exit the application");
        model.stop();
        player.shutdown();
    }
    std::filesystem::remove_all(directory);
    curl_global_cleanup();
    if (check)
        std::cout << "Native UI focus, player return, queue and modal checks passed\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
