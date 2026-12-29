# Changelog

All notable changes to **CloudTune NX** are documented in this file.

## [0.3.14] - 2026-12-29

### Added
- **明亮主题风格与「主题风格」设置选项（暗黑 / 明亮实时切换）**：
  - 新增 Cupertino Daylight 明亮浅色主题（雪花白画布、纯白悬浮卡片、高对比度石墨文字与焦点框、银色拉丝黑胶唱盘外圈、暖金 VIP 标签，以及 Borealis 原生下拉菜单与对话框浅色主题同步），明暗双色板全部通过 WCAG 2.1 AA/AAA 对比度性质测试校验。
  - 在「设置」页新增 **「主题风格」** 选项（默认保持 **暗黑**，可实时切换为 **明亮**），偏好持久化保存至 `ui.json`（`"theme_mode"`），并在启动创建窗口时直接套用已保存主题，消除首帧闪烁。

### Fixed
- **HTTPS 证书校验错误中文诊断提示**：将 libcurl 易造成误解的 `"SSL peer certificate or SSH remote key"` 原始提示替换为带设备当前 UTC 日期（`YYYY-MM-DD`）的中文排错说明（提示核对 Switch 系统日期时间、网络认证或代理设置），保持严格 TLS 证书与主机名校验。

## [0.3.13] - 2026-12-22

### Fixed
- **设置页光标移至「停止播放」/「退出应用」崩溃修复**：[src/ui.cpp](src/ui.cpp) 中 `MusicView::draw()` 的 200 ms 封面预取轮询此前按 `scroll_` 直接对 `display_.items` 构造迭代器区间，未对起点进行上界裁剪；当可滚动设置页（`display_.items` 为空）向下滚动到第 8 项「停止播放」（`scroll_ = 1`）或第 9 项「退出应用」（`scroll_ = 2`）时产生反转迭代器区间 `[begin + 1, begin + 0)` 引发崩溃。现已统一收敛为边界受证的无溢出 `ui::visible_slice()`，同时消除列表/宫格页在加载态清空数据时的同类越界隐患。

## [0.3.12] - 2026-12-20

### Added
- **Switch 屏幕常亮防休屏（默认播放时自动常亮）**：
  - 接入 Switch 系统 `appletSetMediaPlaybackState` 接口，在前台保持屏幕常亮并禁用自动变暗与自动休眠，兼容完整应用模式与相册模式，切回 HOME 后台或退出应用时自动释放常亮锁，手动短按电源键仍可随时休屏。
  - 在设置页新增 **「屏幕常亮」** 选项（持久化至 `ui.json` 的 `"keep_awake_mode"`），支持三档切换：
    - **播放时常亮（默认）**：网易云音乐（播放或切歌缓冲）与 AirPlay 1 正在播放时自动保持常亮，暂停或停止后恢复系统自动休屏，兼顾看歌词与省电防烧屏。
    - **始终常亮**：软件在前台运行时始终防止自动变暗与休屏。
    - **关闭**：完全跟随系统自动休屏设置。
  - 设置页升级为可滚动列表（7 行宽敞可见槽位 + 右侧滚动条，支持手柄导航与触屏滑动），同时合并启动偏好读取为单次 `ui.json` 解析。

## [0.3.11] - 2026-12-19

### Added
- **VIP 专属曲目标识（按账号会员状态自动开关，支持设置覆盖）**：
  - 解析网易云曲目 `fee` 字段，仅对 **黑胶 VIP 专属曲目（`fee == 1`）** 展示琥珀金色 `VIP` 胶囊标签，覆盖歌单、专辑、歌手、搜索（单曲/歌词）、每日推荐、私人 FM、喜欢列表、云盘、心动模式、播放队列、底部迷你播放栏及全屏播放页；免费曲目（`fee == 0`）、普通音质免费曲目（`fee == 8`）及数字专辑（`fee == 4`）不误标。
  - 在登录状态与多账号管理中解析并同步账号会员状态（`vipType > 0`），并在设置页新增 **「VIP 曲目标识」** 选项，支持三种模式并持久化至 `ui.json`（`"vip_badge_mode"`）：
    - **自动（默认）**：已登录会员账号自动关闭 VIP 标识；未登录或非会员账号自动开启 VIP 标识，切换账号后自动随当前账号更新。
    - **始终开启 / 始终关闭**：可按个人习惯手动覆盖。
  - 调整设置页 8 行布局间距（行高 `50px` / 行距 `57px`），所有设置项与焦点框保持完整可见并避让底部迷你播放栏，超长歌名预留徽章空间后再省略截断，避免与红心或时长重叠。

## [0.3.10] - 2026-12-16

### Added
- **主界面交互式音量调节与 150% 软件增益**：
  - 将默认音量从 `70%` 提升至 **`100%`**（`NCM_VOLUME_DEFAULT = 1000`），最大支持 **`150%`**（`NCM_VOLUME_MAX = 1500`）音频增益，并在 48 kHz 直通与重采样 PCM 路径全部加入饱和限幅（`[-32768, 32767]`），防止增益溢出爆音。
  - 在主界面底部播放栏右侧升级独立音量控制卡片：支持触屏直接点击 **`−` / `+`**、实时显示 `0–150%` 刻度与 `100%` 基准标记（超过 `100%` 以音乐红高亮提示增益区），点击音量卡片或聚焦按 `A` 可打开 `0% / 25% / 50% / 75% / 100% / 125% / 150%` 快捷档位弹窗。
  - 完善全局音量快捷键与即时浮动音量 HUD：`ZL` / `ZR`（支持长按连发，全界面可用）、全屏播放页 `↑` / `↓`、桌面键盘 `-` / `[`（减）、`=` / `]`（加）与 `M`（静音/恢复），并修复 200 ms 轮询回弹问题。

### Fixed
- **Tesla 覆盖层音量只能增大不能减小修复**：[overlay/source/main.cpp](overlay/source/main.cpp) 此前仅响应十字键 `HidNpadButton_Left` 而忽略左/右摇杆左推（`HidNpadButton_AnyLeft`），且按 `A` / 触屏点击只执行递增；现全面支持十字键与摇杆左右（`AnyLeft` / `AnyRight`）、全局 **`ZL` / `ZR`** 快捷键（含长按连发）实时调节 `0–150%`，按 `A` 或触屏点击则在预设档位循环切换（`150% → 0%`），不再卡死在上限。

## [0.3.9] - 2026-12-13

### Changed
- **AirPlay 1 接收改为默认关闭（含旧版一次性自动迁移）**：[background/runtime.cpp](background/runtime.cpp) 不再在后台服务启动时默认创建 AirPlay 接收器与常驻监听线程，并对 `v0.3.8` 及更早版本自动生成的 `airplay.json` 执行一次性默认关闭迁移（保留 `device_id` 与其他配置，用户后续在「设置 → AirPlay 1 接收」手动开启后会持久化生效）。关闭后可节省约 176 KiB 堆内占用、1 条常驻后台线程，并消除每 50 ms `poll()` / 每 3 秒 `nifm` IPC 唤醒及 UDP 5353 mDNS 组播开销。

## [0.3.8] - 2026-12-13

### Changed
- **精简 GitHub Releases 附件**：[scripts/publish-ota.sh](scripts/publish-ota.sh) 与 [.github/workflows/release.yml](.github/workflows/release.yml) 发布 GitHub Release 时仅上传单个 SD 卡合集包 `CloudTuneNX-<version>-sd.zip`，不再暴露零散组件文件、符号包、文档包或清单文件；阿里云 HTTPS 服务器继续托管完整增量 OTA 文件与校验清单。
- **OTA 源配置精简**：默认直连阿里云高速 HTTPS OTA，保留旧版 GitHub URL 自动迁移逻辑与显式自定义备用源支持。

## [0.3.7] - 2026-12-13

### Fixed
- **渐进式流媒体起播预缓冲优化 & CI 冒烟修复**：将新曲初始预缓冲从 `128 KiB` 调整为 `64 KiB`（仍为原版 2 倍并配合 512 ms 硬件缓冲），兼顾抗卡顿余量与慢速网络下的快速切歌响应，修复 `scripts/test-host.sh` 慢速 HTTPS 渐进播放冒烟测试的 `next failed` 超时。

### Changed
- **精简中文 README**：参考 `robot_lab` 工程文档结构重构 [README.md](README.md)，精简为中文模块总览、目录树、按键表与构建发布速查。

## [0.3.6] - 2026-12-13

### Changed
- **OTA 默认主源切回阿里云高速 HTTPS，并内置 GitHub Releases 自动回退**：将默认更新源设为 `https://8.138.199.108/cloudtune-ota/latest.json` 以解决国内直连 GitHub 超时或缓慢的问题；若主源不可达则自动回退至 GitHub Releases（`https://github.com/tiansongyu/cloudtune-nx/releases/latest/download/latest.json`）。曾写入 GitHub 默认地址的配置会自动迁移回主源，用户自定义镜像源保持不变。
- **双源同步发布成为默认策略**：[scripts/publish-ota.sh](scripts/publish-ota.sh) 默认 `--target both`，每次发布自动同时原子发布阿里云 OTA 加速源与 GitHub Releases 公开归档。
- **OTA 错误诊断增强**：在清单拉取阶段接入 `CURLOPT_ERRORBUFFER` 并将主源失败与自动回退轨迹写入 `sdmc:/config/netease-switch/ota.log`。

## [0.3.5] - 2026-12-13

### Added
- **Switch 启动性能提升模式（默认开启）**：新增 `SwitchPerformance` 子系统（[include/netease/performance.hpp](include/netease/performance.hpp)、[src/performance.cpp](src/performance.cpp)），在冷启动最早期即读取 `ui.json` 偏好并自动激活：
  - **完整应用模式检测**：通过 `appletGetAppletType()` 区分完整应用模式（Forwarder / 长按 `R` 启动，完整内存 + 12 路 BSD 网络会话）与相册受限模式；受限模式下安全跳过特权调用并给出明确提示。
  - **CPU Boost 加速 (`1785 MHz`)**：在完整应用模式下调用官方 `appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad)` 加速字体解析、TLS 握手、API 解密、封面解码与 OTA 校验。
  - **WLAN 优先调度**：调用 `appletSetWirelessPriorityMode(AppletWirelessPriorityMode_OptimizedForWlan)` 降低 Wi-Fi / 蓝牙天线竞争抖动，优化在线流媒体、AirPlay 1 与 OTA 传输稳定性。
  - **全生命周期自动功耗保护**：订阅 Borealis 焦点事件与退出/RAII 析构钩子，按 HOME 切出、休眠或退出应用时立即回落 `ApmCpuBoostMode_Normal` 与 `AppletWirelessPriorityMode_Default`，返回前台自动恢复加速；单接口受固件或环境限制时自动独立降级而不阻塞其余能力。
- **设置页「性能提升模式」入口与实时状态**：在设置页新增独立卡片与状态指示灯（激活为翡翠绿、相册受限为琥珀黄），支持实时开关并持久化至 `ui.json`（`"performance_mode"`，默认 `true`），并写入 `app-startup.log` 诊断轨迹。
- **性能子系统单元测试 (`switch-performance`)**：新增 [tests/performance_tests.cpp](tests/performance_tests.cpp)，覆盖偏好默认开启/容错、完整应用模式生命周期、焦点切换保护、相册受限模式拦截、部分接口降级与 RAII 清理，并同步扩展 7 项设置布局边界测试。

## [0.3.4] - 2026-12-13

### Added
- **Obsidian Acoustic 标志性黑胶应用图标重设计**：重构 [resources/icon/cloudtune.svg](resources/icon/cloudtune.svg) 并生成 512px PNG 与 256px Switch Baseline JPEG——全出血黑曜石阳极铝底盘、羽化光学黑胶高光盘面、精密同心微纹、音乐红蓝宝石中心盘与拉丝钛金属唱臂。

### Changed
- **OTA 更新源迁移至 GitHub Releases**：默认更新清单地址切换为 `https://github.com/tiansongyu/cloudtune-nx/releases/latest/download/latest.json`，无需自建中转服务器即可获得全球 CDN 分发与标准 CA 证书链校验。
- **多跳重定向与网络超时加固**：将 OTA 客户端 `CURLOPT_MAXREDIRS` 提升至 `8`，延长连接与低速超时阈值，适配 GitHub Releases → `release-assets.githubusercontent.com` 重定向链路。
- **平滑无感配置迁移**：已安装旧版（`v0.3.1`–`v0.3.3`）且曾写入旧 Aliyun 默认地址的 `ota_config.json` 会在启动时自动迁移到 GitHub Releases；用户手动填写的自定义镜像源保持不变。
- **统一原子发布脚本 (`scripts/publish-ota.sh`)**：支持 `--target github`（默认，草稿上传全部产物后最后上传 `latest.json` 再原子发布）、`--target aliyun` 与 `--target both`，并内置 `cacert.pem` 实网重定向校验。

### Fixed
- **Switch 后台服务偶尔断连修复**：将后台 IPC 主线程优先级提升至 `44`（严格高于音频解码 `49` 与网络下载 `55`），避免在 Switch 单核 Core 3 负载突发时被饿死；放宽常规 IPC 超时（`150ms -> 500ms`）与切歌命令超时（`1500ms`），缩短重连间隔（`2s -> 500ms`），避免 AirPlay 轮询超时误拆主播放连接并降低非设置页轮询频次。
- **换歌卡顿与播放缓冲抖动修复**：将 Switch `audout` 硬件缓冲槽位翻倍（`6 -> 12` 槽 / `512ms` DMA 缓冲）、切歌时保持音频输出设备常开免反复重建、新歌起播预缓冲提升至 `128 KiB`，并取消下载回调中每 4 KiB 一次的冗余 `fflush()` 刷盘风暴（改为按需读取前刷盘），大幅消除换歌与 SD 缓存竞争导致的音频卡顿。

## [0.3.3] - 2026-12-13

### Fixed
- **Switch 实机 OTA 自覆盖锁定修复**：在 OTA 替换或回滚 `CloudTune.nro` 前自动调用 `romfsExit()` 释放 `libnx` 占用的 NRO RomFS 文件句柄，完成后立即 `romfsInit()` 恢复挂载，彻底解决 Horizon OS 拒绝重命名自身 NRO 导致“升级包安装失败、自动回滚”的问题。
- **`sdmc:/` 目录创建兼容修复**：改用跳过 `device:` 前缀的原生逐级 `mkdir`，避免 `libstdc++` `std::filesystem::create_directories` 在目标目录不存在时误建 `sdmc:` 抛错。
- **安全复制兜底与 OTA 诊断日志**：`rename()` 失败时自动回退至同步刷盘复制，并将每步操作与系统错误码记录到 `sdmc:/config/netease-switch/ota.log`。

## [0.3.2] - 2026-12-13

### Added
- **Obsidian Acoustic 全界面重设计**：以极简 Hi-Fi 工业设计理念重塑主应用、Tesla 覆盖层与 OTA 下载中心页面（黑曜石 OLED 画布、玻璃描边面板、双层光学焦点环、拉丝钛金属黑胶唱机、空间歌词渐隐、带游标进度条、后台状态指示灯）。
- **自动静默 OTA 更新系统**：HTTPS 校验、增量 SHA-256 跳过、流式校验、原子写入、`.bak` 事务回滚与启动自愈保护。
- **Switch 桌面快捷方式（NRO Forwarder）工程**：基于 `nx-hbloader` 构建 `forwarder/` 与 `scripts/build-frontend-nsp.sh`，支持 OTA 热重载与 `.bak` 兜底启动。
- **启动轨迹日志**：写入 `sdmc:/config/netease-switch/app-startup.log` 便于排查实机启动问题。

### Changed
- **发现页与导航精简**：移除装饰性插画横幅与冗余文案，改为实时封面叠层的「每日推荐」特征卡与居中胶囊操作栏。
- **Tesla 覆盖层 (`CloudTune.ovl`)**：顶部新增 OLED 播放卡片（黑胶转盘、服务状态灯与实时进度条）。
- **OTA 下载中心 (`index.html`)**：升级为暗黑极简产品发布页，包含一键 SD 卡整合包下载、三步安装流程与校验清单。
- **启动稳定性加固**：替换 `airplay/crypto.cpp` 中的 `thread_local` 消除 `__cxa_thread_atexit`，延迟自动 OTA 避开首帧并发 SSL 竞争，加固所有文件系统与线程异常边界。

### Removed
- **彻底删除「我们的时光」图片墙及全部个人图片**：完全移除 `resources/personal/`、`include/netease/memories.hpp`、`src/memories.cpp` 与全部配置/UI/测试/历史发布包记录，不保留任何个人照片。

## [0.3.1] - 2026-10-22
- AirPlay 1 UDP 缓冲分配优化与连接恢复（详见 [docs/releases/v0.3.1.md](docs/releases/v0.3.1.md)）。
