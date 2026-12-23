# Third-party notices

BananOS-DOS 的宿主代码（`host/`）、构建与打包脚本（`tools/`、`app/`）以 GPL-2.0-or-later 发布，
完整文本见 `LICENSE`。模拟器核心与第三方源码保留各自许可：

| 组件 | 位置 | 许可 | 许可文件 |
|---|---|---|---|
| DOSBox Pure（libretro 核心，含 DOSBox 与内嵌的 OPL 等组件） | `third_party/dosbox-pure` | GPL-2.0（libretro/dosbox-pure 一方）；DOSBox 及其组件另见 `src/` 内各文件与 `DOSBOX-AUTHORS` | `third_party/dosbox-pure/LICENSE` |
| Spleen 8×16 字体（界面与图标字形） | `third_party/spleen` | BSD 2-Clause（Frederic Cambus） | `third_party/spleen/LICENSE` |
| DRM/KMS 头文件（`drm/*.h`） | `third_party/drm` | MIT（Linux kernel uapi 衍生） | 头文件内 |
| ALSA 最小声明与链接桩（仅构建时用） | `third_party/alsa-min` | ALSA LGPL-2.1 头文件的声明摘录；链接桩仅用于 CI/交叉编译链接 | — |

设备上链接的是系统自带的 `libasound.so.2`、`libc.so.6` 等，不随包分发；`third_party/alsa-min` 只编成链接桩
`libasound.so.2`，不进安装包。`app/` 生成的安装包只包含本项目的宿主二进制、DOSBox Pure 核心、脚本、字体与图标，
不含任何游戏本体或 DOS 系统文件（DOSBox Pure 自带 DOS 的 HLE 环境，无需 BIOS）。
