# Changelog

All notable changes to **CloudTune NX** are documented in this file.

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
