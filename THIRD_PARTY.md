# Third-party notices

BananOS-PC98 的宿主代码（`host/`）、构建与打包脚本（`CMakeLists.txt`、`tools/`、`app/`）以 GPL-2.0-or-later 发布，
完整文本见 `LICENSE`（与 Kairo98 的 `COPYING` 相同）。模拟器核心与第三方源码保留各自许可：

| 组件 | 位置 | 许可 | 许可文件 |
|---|---|---|---|
| Kairo98 共享核心（`kairo::MachineCore`、android_host 适配、`kairo98` 图形/声音桥） | `src/`、`third_party/ymfm` | GPL-2.0-or-later（Kairo98 一方代码） | `LICENSE`（Kairo98 的 COPYING） |
| Neko Project 21/W rev104（np21w 快照与本地补丁） | `third_party/np21w` | 以 NP2 developer team 的 BSD 3-Clause 为主，另有各自许可 | `third_party/np21w/LICENSES/LICENSE.TXT` 及同目录其他 `LICENSE-*.TXT` |
| ymfm（YM2612/OPN 合成） | `third_party/ymfm` | BSD 3-Clause（Aaron Giles） | `third_party/ymfm/LICENSE` |
| libchdr（CHD 读取） | `third_party/libchdr` | BSD 3-Clause（Romain Tisserand） | `third_party/libchdr/LICENSE.txt` |
| Spleen 8×16 字体（界面与图标字形） | `third_party/spleen` | BSD 2-Clause（Frederic Cambus） | `third_party/spleen/LICENSE` |
| DRM/KMS 头文件（`drm/*.h`） | `third_party/drm` | MIT（Linux kernel uapi 衍生） | 头文件内 |
| ALSA 最小声明与链接桩（仅构建时用） | `third_party/alsa-min` | ALSA LGPL-2.1 头文件的声明摘录；链接桩仅用于 CI/交叉编译链接 | — |

设备上链接的是系统自带的 `libasound.so.2`、`libc.so.6` 等，不随包分发。
`app/` 生成的安装包只包含本项目的宿主二进制、字体、脚本与图标，不含任何游戏镜像、PC-98 系统 ROM 或 BIOS。
