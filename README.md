# <img src="resources/icon/cloudtune.svg" width="32" height="32" align="absmiddle" alt="CloudTune NX"> CloudTune NX

[![Release](https://img.shields.io/github/v/release/tiansongyu/cloudtune-nx?color=FA2D48&label=Release)](https://github.com/tiansongyu/cloudtune-nx/releases/latest)
[![CI](https://img.shields.io/github/actions/workflow/status/tiansongyu/cloudtune-nx/ci.yml?branch=main&label=CI)](https://github.com/tiansongyu/cloudtune-nx/actions/workflows/ci.yml)
[![Platform](https://img.shields.io/badge/Platform-Nintendo%20Switch-E60012.svg)](https://github.com/tiansongyu/cloudtune-nx)
[![Atmosphere](https://img.shields.io/badge/Atmosph%C3%A8re-Sysmodule%20%2B%20Tesla-blue.svg)](docs/INSTALLING.md)
[![License](https://img.shields.io/badge/License-GPL--3.0-yellow.svg)](LICENSE)

## 简介

**CloudTune NX** 是面向 Nintendo Switch（Atmosphère）的原生网易云音乐与 AirPlay 1 客户端。主界面与后台音频服务完全解耦，可在游玩其他游戏时持续播放背景音乐，并通过 Tesla / Ultrahand 覆盖层随时切歌和调节音量。

| 模块 | 安装路径 | 说明 |
| --- | --- | --- |
| **主应用** | `switch/CloudTune/CloudTune.nro` | Obsidian Acoustic 界面、扫码登录/多账号、歌单/FM/搜索/云盘、VIP 曲目标识（按会员状态自动开关）、屏幕常亮（默认播放时常亮）、MP3/AAC/FLAC 播放 |
| **后台服务** | `atmosphere/contents/42000000004E434D/exefs.nsp` | 独立音频引擎与 AirPlay 1 接收，退出主应用或进入游戏后不中断播放 |
| **游戏覆盖层** | `switch/.overlays/CloudTune.ovl` | Tesla / Ultrahand 快捷面板，游戏内查看播放状态、切歌、调音、切换循环 |
| **性能提升模式** | 默认开启（设置页可开关） | 完整应用模式自动启用 CPU 1785 MHz 加速 + WLAN 优先；切回 HOME 或退出自动回落标准功耗 |
| **自动 OTA** | `config/netease-switch/cacert.pem` | 阿里云 HTTPS 自动静默更新，SHA-256 校验与 `.bak` 事务回滚 |

| 播放器界面 | 发现界面 |
| :---: | :---: |
| <img src="docs/design/cloudtune-nx/native/player-1280.png" alt="播放器界面" width="420"> | <img src="docs/design/cloudtune-nx/native/discover-1280.png" alt="发现界面" width="420"> |

## 安装

前置环境：运行 Atmosphère 的 Nintendo Switch；游戏内覆盖层需安装 Tesla / Ultrahand（`nx-ovlloader`）。

1. 从 [GitHub Releases](https://github.com/tiansongyu/cloudtune-nx/releases/latest) 或 [阿里云下载页](https://8.138.199.108/cloudtune-ota/) 下载最新版 `CloudTuneNX-*-sd.zip`。
2. 将压缩包合并解压至 SD 卡根目录，目录结构如下：

```text
sdmc:/
├── switch/
│   ├── CloudTune/CloudTune.nro
│   └── .overlays/CloudTune.ovl
├── atmosphere/contents/42000000004E434D/
│   ├── exefs.nsp
│   ├── toolbox.json
│   └── flags/boot2.flag          # 可选：开机自启后台服务（默认按需启动）
└── config/netease-switch/
    └── cacert.pem                # 升级时请勿删除此目录（保存账号与配置）
```

3. **重启 Switch** 使后台系统模块生效。
4. 按住 **R** 打开任意游戏进入 Homebrew Menu（完整应用模式），启动 **CloudTune NX**。

### 桌面快捷方式 Forwarder（可选）

[forwarder/](forwarder/) 提供基于 `nx-hbloader` 的轻量启动器，支持 OTA 热重载与 `.bak` 兜底启动。使用本机导出的 `prod.keys` 本地打包：

```bash
bash scripts/build-frontend-nsp.sh --keys /path/to/prod.keys
```

## 使用

- **后台听歌**：打开主程序后底部显示绿点「后台服务运行中」，点播歌曲后可直接按 Home 切回桌面或启动游戏；游戏内通过 Tesla / Ultrahand 呼出 `CloudTune.ovl` 控制播放。
- **AirPlay 1**：默认关闭以节省后台 Core 3、线程与 Wi-Fi 开销；在「设置 → AirPlay 1 接收」开启后，同局域网 iPhone / Mac 可直接无线投送音频，无需登录网易云账号。
- **自动 OTA**：启动后自动从阿里云 HTTPS 静默检查并增量更新，并可在「设置 → 软件更新 · OTA」手动检查、更换源或一键回滚。
- **HTTPS 证书校验失败排查**：本软件严格校验 HTTPS 证书（与 `prod.keys` 无关）。若提示证书校验失败，请先核对 Switch「系统设置 → 主机 → 日期与时间」是否为当前准确日期（屏蔽任天堂服务器后可用 DBI / SwitchTime / quickntp 同步时间），并确认未开启拦截 HTTPS 的代理或需认证 Wi-Fi；模拟器运行需安装完整系统固件。

| 按键 | 功能 | 按键 | 功能 |
| --- | --- | --- | --- |
| 方向键 / 左摇杆 | 导航 | `L` / `R` | 上一首 / 下一首 |
| `A` / `B` | 确认 / 返回 | `ZL` / `ZR` | 音量减 / 音量加（0–150%，默认 100%，全局可用） |
| `X` | 歌曲与页面选项 | `+` | 全屏播放器 / 收起 |
| `Y` | 播放 / 暂停 | `−` | 退出应用 |
| `←` / `→`（播放页） | 快退 / 快进 10 秒 | `↑` / `↓`（播放页） | 音量增减（0–150%） |

## 开发与构建

```bash
# 主机依赖与全量测试（Debug + 协议 + 音频流集成测试）
./scripts/test-host.sh

# Switch 交叉编译（Docker 工具链：CloudTune.nro / exefs.nsp / CloudTune.ovl）
./scripts/docker-build.sh

# 打包并校验公开归档
./scripts/package.sh --release
python3 scripts/verify-package.py dist/release

# 双源原子发布（阿里云 OTA + GitHub Releases SD 合集包）
bash scripts/publish-ota.sh
```

## 已知限制与文档

- 所有音源统一重采样输出为立体声 16-bit / 48 kHz；后台单次队列上限 512 首；AirPlay 1 仅支持单发送端音频（不支持 AirPlay 2 / 视频镜像）。
- 详细文档：[更新日志](CHANGELOG.md) · [安装与排错](docs/INSTALLING.md) · [账号管理](docs/ACCOUNTS.md) · [AirPlay 1](docs/AIRPLAY.md) · [架构设计](docs/background/ARCHITECTURE.md) · [构建指南](docs/BUILDING.md) · [发布流程](docs/RELEASING.md) · [安全说明](SECURITY.md)

## 致谢与许可

主应用与后台引擎采用 [GPL-3.0-or-later](LICENSE)，Tesla 覆盖层采用 [GPL-2.0-only](overlay/vendor/libtesla/LICENSE)，第三方声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

感谢 [Borealis](https://github.com/xfangfang/borealis)、[libnx](https://github.com/switchbrew/libnx)、[devkitPro](https://devkitpro.org)、[libtesla](https://github.com/WerWolv/libtesla)、[Switify](https://github.com/DomazinUS/Switify) 与 [netease-cloud-music-gtk](https://github.com/gmg137/netease-cloud-music-gtk)。本项目为独立开源工具，与网易公司及 Nintendo 无关。
