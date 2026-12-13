<p align="center">
  <img src="resources/icon/cloudtune.svg" width="120" height="120" alt="CloudTune NX">
</p>

<h1 align="center">CloudTune NX</h1>

<p align="center">
  <strong>把一台黑胶 Hi-Fi 装进 Nintendo Switch。</strong><br>
  边玩游戏，边听网易云音乐与 AirPlay 1。原生、流畅、全自动 OTA。
</p>

<p align="center">
  <a href="https://github.com/tiansongyu/cloudtune-nx/releases/tag/v0.3.4"><img alt="Release v0.3.4" src="https://img.shields.io/github/v/release/tiansongyu/cloudtune-nx?color=FA2D48&label=release"></a>
  <a href="https://github.com/tiansongyu/cloudtune-nx/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/tiansongyu/cloudtune-nx/actions/workflows/ci.yml/badge.svg?branch=main"></a>
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/license-GPL--3.0-1c1c24"></a>
</p>

<p align="center">
  <a href="https://github.com/tiansongyu/cloudtune-nx/releases/download/v0.3.4/CloudTuneNX-0.3.4-b1-sd.zip"><strong>下载 v0.3.4 SD 卡整合包</strong></a> ·
  <a href="https://github.com/tiansongyu/cloudtune-nx/releases/tag/v0.3.4">全部发布附件</a> ·
  <a href="CHANGELOG.md">更新日志</a> ·
  <a href="docs/INSTALLING.md">安装与排错</a>
</p>

<p align="center">
  <img src="docs/design/cloudtune-nx/native/player-1920.png" alt="CloudTune NX v0.3.4 黑胶播放器界面：黑曜石唱盘、空间歌词与播放控制" width="900">
</p>

<details>
  <summary>查看发现音乐界面</summary>
  <p align="center">
    <img src="docs/design/cloudtune-nx/native/discover-1920.png" alt="CloudTune NX v0.3.4 发现音乐界面：Obsidian Acoustic 侧栏、每日推荐与歌单卡片" width="900">
  </p>
</details>

<p align="center">
  <sub>原生 Borealis 视图实拍（v0.3.4，演示数据，不含任何个人隐私资源）。</sub>
</p>

---

## 为什么是 CloudTune NX

- **Obsidian Acoustic 界面** — 面向 Switch OLED 与 TV 打造的黑曜石视觉系统：拉丝金属黑胶唱机、空间渐隐歌词、双层光学焦点环、动态均衡器，手柄与触屏同样顺手。
- **游戏内独立后台音频** — 后台系统模块（`42000000004E434D`）与前台完全解耦。打开主程序按需自动拉起，退出返回桌面或进入游戏后音乐不中断；内置 12 槽 512 ms 硬件缓冲、高优先级 IPC 调度与 128 KiB 起播预缓冲，切歌不卡顿、长播不断连。
- **Tesla / Ultrahand 游戏内覆盖层** — 随时在游戏里呼出 `CloudTune.ovl`，一眼查看黑胶转盘、服务状态灯与进度条，不切出游戏即可切歌、调音、切换循环模式。
- **GitHub Releases 全自动 OTA** — 装好一次，以后无需插拔 SD 卡。启动自动校验 `latest.json` 与 SHA-256、增量下载、RomFS 自覆盖并热重启；任何异常自动从 `.bak` 事务回滚，启动连续失败自动自愈。
- **AirPlay 1 无线投送** — 手机、Mac 与 Switch 处于同一局域网即可直接投送音频，无需登录网易云账号，支持后台持续接收。
- **完整网易云体验** — 手机 App 扫码登录与本机多账号切换，涵盖发现、每日推荐、私人 FM、排行榜、搜索、歌单、专辑、歌手、电台、收藏与云盘；自动识别 MP3、FLAC、AAC（ADTS / M4A）流式播放与 SD 缓存。

---

## 30 秒安装

前置条件：运行 Atmosphère 的 Nintendo Switch、Homebrew Menu 与网络连接；游戏内快捷控制需另行安装 Tesla / Ultrahand 加载器（`nx-ovlloader`）。

1. 下载 **[CloudTuneNX-0.3.4-b1-sd.zip](https://github.com/tiansongyu/cloudtune-nx/releases/download/v0.3.4/CloudTuneNX-0.3.4-b1-sd.zip)**（以及可选的 [SHA256SUMS](https://github.com/tiansongyu/cloudtune-nx/releases/download/v0.3.4/SHA256SUMS)）。
2. 将压缩包内容**合并解压到 SD 卡根目录**，保持 `switch/`、`atmosphere/`、`config/` 目录结构。
3. **重启 Switch**，使后台音频模块生效。
4. 按住 **R** 打开任意游戏进入 Homebrew Menu（完整内存模式），启动 **CloudTune NX**。
5. 进入「账号」用网易云音乐手机 App 扫码登录，点播歌曲。底部出现绿点 **「后台服务运行中」** 后，直接按 Home 退出主程序进入游戏即可继续听歌。

```bash
# 可选：校验安装包完整性
sha256sum --check --ignore-missing SHA256SUMS
```

> **后台自启（可选）**：公开包默认按需启动以节省系统内存。如需开机即待命（例如随时 AirPlay 投送），在 SD 卡新建空文件 `atmosphere/contents/42000000004E434D/flags/boot2.flag` 后重启即可；如与其他常驻模块冲突无法开机，改名为 `boot2.flag.disabled` 即可恢复。
>
> **保留数据**：手动覆盖升级时不要删除 `sd:/config/netease-switch/`（保存账号、设置与缓存）。

---

## 自动 OTA 与桌面图标

- **自动更新源**：`https://github.com/tiansongyu/cloudtune-nx/releases/latest/download/latest.json`（可在「设置 → 自动更新」手动检查、配置自定义 HTTPS 镜像源或一键回滚至上一版本）。
- **桌面快捷方式 Forwarder（可选）**：[forwarder/](forwarder/) 提供基于 `nx-hbloader` 的轻量启动器，支持 OTA 热重载与 `.bak` 兜底。因 Nintendo Switch 签名密钥限制，需使用你本机导出的 `prod.keys` 本地打包：

```bash
bash scripts/build-frontend-nsp.sh --keys /path/to/prod.keys
```

---

## 操控一览

| 操作 | 按键 |
| --- | --- |
| 导航 / 确认 / 返回 | 方向键或左摇杆 / `A` / `B` |
| 歌曲菜单、收藏与页面选项 | `X` |
| 播放 / 暂停 | `Y` |
| 上一首 / 下一首 | `L` / `R` |
| 音量调节 | `ZL` / `ZR`（播放页支持 `↑` / `↓`） |
| 全屏黑胶播放器 | `+` |
| 快退 / 快进 10 秒（播放页） | `←` / `→` |
| 退出应用 | `−` |

支持全界面触控点击与滑动滚动。

---

## 已知边界

- **输出规格**：所有音源统一重采样输出为立体声 16-bit / 48 kHz（Hi-Res 选项不代表原格式直通）。
- **AirPlay 1**：仅支持单发送端音频投送，不支持 AirPlay 2、多房间同步与画面镜像；投送与网易云共用输出，结束后原曲保持暂停位置。
- **队列窗口**：后台单次队列上限 512 首，大歌单按当前播放位置窗口加载。
- **服务与隐私**：版权、VIP、地区与试听规则由网易云音乐决定；本地 `config/netease-switch/` 中的凭据未做硬件保险库加密，切勿公开分享。
- **验证范围**：主机 Debug / UBSan 全部 38 项测试与 Eden 模拟器端到端 OTA 均已验证；部分实机场景（休眠恢复、蓝牙耳机、底座热切换等）详见 [实机验收表](docs/HARDWARE_TESTING.md)。

---

## 文档与构建

| 主题 | 入口 |
| --- | --- |
| 最新版本日志 | [CHANGELOG.md](CHANGELOG.md) · [v0.3.4 发布说明](docs/releases/v0.3.4.md) |
| 安装、开机自启与恢复 | [安装指南](docs/INSTALLING.md) · [账号管理](docs/ACCOUNTS.md) · [AirPlay 1](docs/AIRPLAY.md) |
| 架构与音频引擎 | [后台服务设计](docs/background/ARCHITECTURE.md) · [音频格式](docs/AUDIO_FORMATS.md) · [API 清单](docs/API_CATALOG.md) |
| 构建、测试与发布 | [构建指南](docs/BUILDING.md) · [发布流程](docs/RELEASING.md) · [验证记录](docs/VALIDATION.md) |
| 贡献与安全 | [贡献指南](CONTRIBUTING.md) · [安全说明](SECURITY.md) |

---

## 许可证与致谢

主应用与后台引擎遵循 [GPL-3.0-or-later](LICENSE)，独立覆盖层遵循 [GPL-2.0-only](overlay/vendor/libtesla/LICENSE)；完整第三方声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

感谢 [Borealis](https://github.com/xfangfang/borealis)、[libnx](https://github.com/switchbrew/libnx)、[devkitPro](https://devkitpro.org)、[libtesla](https://github.com/WerWolv/libtesla)、[Switify](https://github.com/DomazinUS/Switify)、[netease-cloud-music-gtk](https://github.com/gmg137/netease-cloud-music-gtk) 及所有上游开源维护者。

<sub>本项目为独立、非官方的开源工具，与网易公司及 Nintendo 无任何关联。</sub>
