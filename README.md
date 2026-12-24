# Bananos-PC98

[English guide](README.en.md)

BananaOS（Anbernic RG DS / RG DS Plus 双屏掌机）上的 **PC-98（NEC PC-9801）模拟器**，做成商店应用：
上屏玩 PC-98 游戏，下屏是触摸键盘、触摸板与鼠标键。

<img src="assets/screenshots/dual-screen.png" alt="RG DS Plus 实机：上屏游戏画面，下屏触摸键盘与触摸板" width="420">

*RG DS Plus 实机：上屏显示游戏画面，下屏是三页触摸键盘、触摸板和鼠标左右键。*

## 功能

- **双屏**：上屏按比例显示 640×400 游戏画面；下屏为三页触摸键盘（字母 / 符号 / PC-98 功能键与小键盘）、触摸板、L-Click / R-Click。
- **游戏库**：从应用图标进入游戏选择列表（上屏为列表，下屏为 UP / DOWN / PLAY / EXIT 大按钮，也可用十字键 + A/Start）；未设置自定义入口时，安装后会在 BananaOS 主菜单注册 **PC-98** 机种，货架里直接选游戏以性能档启动。
- **镜像格式**：硬盘 `hdi nhd thd slh`，软盘 `fdi fdd d88 88d d98 98d dcp dcu nfd hdm xdf`，光盘 `cue ccd cdm mds nrg iso chd`；支持子目录。
- **不必自带 BIOS**：内置 HLE BIOS 直接开机（可在 `kairo98.conf` 设 `ownBios = on` 改用 `firmware/bios.rom`）。
- **即时存档 9 槽**、BMP 截图、帧率显示、快进。
- **自动 CPU 调速**：游戏空等按键时自动降低模拟 CPU 倍率，画面保持 56.4 Hz 不卡顿，有余量再升回（可在 `kairo98.conf` 关闭或固定倍率）。
- **设置**：`baseClock` / `gdcClock` / `cpuMultiple` / `autoClock` / `skipMemoryCheck` / `ownBios`，写在应用目录的 `kairo98.conf`。

## 按键

手柄：

| 手柄 | PC-98 键 |
|---|---|
| A / B / X | Z / X / C |
| Y | Space |
| Start / Select | Enter / Esc |
| 十字键 | 方向键 |
| L / R（不按 F） | 鼠标左键 / 右键 |
| L2 / R2（不按 F） | Shift / Ctrl |
| 左摇杆 | 移动鼠标 |

按住 **F（Mode）**：

| F + | 作用 |
|---|---|
| Start | 退出（存档写回镜像） |
| R / L | 存 / 读即时档 |
| 十字键上 / 下 | 切换即时档槽位 1..9（有提示） |
| Select | 截图到 `/data/screenshots/pc98-*.bmp` |
| B | 显示 / 隐藏底屏键盘 |
| Y | 底屏帧率显示 |
| R2（按住） | 快进 |

底屏触摸：

- 上半部分是触摸键盘，右侧页签切换三页：**ABC**（字母、数字）、**?123**（符号）、**PC-98**（功能键、小键盘、方向键）。
- 下半部分左侧是**触摸板**：拖动移动鼠标，轻点 = 左键；右侧 **L-Click / R-Click** 按钮。
- 游戏选择界面下屏的 **UP / DOWN / PLAY / EXIT** 按钮可直接点按。

## 如何游玩

1. **安装**：在掌机商店安装 **BananOS-PC98**（应用货架会出现图标，已有自定义 PC-98 入口时请从应用图标启动）。
   离线或手动安装：把 Releases 里的 `bananos-pc98-版本-aarch64.zip` 解压到 `/data/store/apps/`，然后执行
   `sh /data/store/apps/bananos-pc98/install.sh` 注册机种。

   从 1.0.1 起，安装和升级会保留已有的自定义 `[pc98]` 配置。卸载仅清理仍与应用模板一致的托管入口。手动改过的入口会保留，如仍指向已卸载的程序，请自行调整启动路径。旧版已覆盖的配置需从原有备份恢复。
2. **放游戏**：把 PC-98 镜像（`.hdi` `.nhd` `.fdi` `.d88` `.iso` `.chd` 等）放到 `/data/roms/pc98/`，可以有子文件夹。
3. **启动**：
   - 从应用图标进入：上屏列出找到的游戏，十字键选，**A / Start**（或下屏 **PLAY**）开始，**B / EXIT** 退出选择。
   - 或从主菜单 **PC-98** 机种里直接选游戏。
4. **游戏中**：用底屏虚拟键盘、触摸板与鼠标键操作，或用手柄映射；随时 `F + R/L` 存读档、`F + Start` 退出。

## 存放位置

| 内容 | 路径 |
|---|---|
| 程序与设置 | `/data/store/apps/bananos-pc98/`（`kairo98.conf`、`firmware/`、`home/`、`states/` 更新和卸载都保留） |
| 游戏镜像 | `/data/roms/pc98/` |
| 即时存档 | `/data/store/apps/bananos-pc98/states/<镜像名>/slot1..9/` |
| 截图 | `/data/screenshots/pc98-YYYYmmdd-HHMMSS.bmp` |
| 日志 | `/data/banana/logs/kairo98/kairo98.log`（上一次保留为 `kairo98.1.log`） |

## 小提示

- **没有声音**：启动时声卡若被别的程序占着，日志会写 `audio not open yet, will keep retrying`，程序每秒重试并在空闲后自动出声；关掉占用的程序再进即可。
- **想更省电或固定速度**：编辑 `/data/store/apps/bananos-pc98/kairo98.conf`，例如 `autoClock = off` + `cpuMultiple = 14`；`perf` 档位在安装时写入 `systems.conf` 的 `[pc98]` 一节（想省电可改 `steady`）。
- **自带 BIOS**：把 `bios.rom` 放到 `/data/store/apps/bananos-pc98/firmware/`，并在 `kairo98.conf` 设 `ownBios = on`。
- **游戏内字体**：`FONT.BMP` 放在游戏同目录、`firmware/font.bmp` 或应用自带的 `kairo98-font.bmp` 都会被使用。

## 致谢与许可

- 模拟器核心基于 [MrJackSpade/Kairo98](https://github.com/MrJackSpade/Kairo98)（Neko Project 21/W rev104 + ymfm + libchdr），GPL-2.0-or-later。
- 本项目宿主与打包脚本 GPL-2.0-or-later；第三方组件许可见 [THIRD_PARTY.md](THIRD_PARTY.md)。
- 不包含任何游戏本体与 PC-98 系统 ROM。
