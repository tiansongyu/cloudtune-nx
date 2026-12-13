# Changelog

All notable changes to **CloudTune NX** are documented in this file.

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
