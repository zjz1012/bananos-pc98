# kairo98-port 构建说明

本目录是 Kairo98（MrJackSpade/Kairo98）的 PC-98 核心移植到 BananaOS 的独立工程：
`third_party/np21w`（NP21/W rev104 + Kairo98 本地补丁）、`third_party/ymfm`、`third_party/libchdr`、
`src/kairo` + `src/core`（Kairo98 `MachineCore` 与 android_host 适配层）、`host/`（两个宿主）。

## 宿主机冒烟（Windows / MinGW）

工具链：winlibs MinGW-w64 GCC 16.2（`H:/github/BananOS/.workbuddy/toolchains/mingw64`），CMake + ninja。

```sh
cmake -S . -B build-win -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=.../mingw64/bin/gcc.exe \
  -DCMAKE_CXX_COMPILER=.../mingw64/bin/g++.exe
ninja -C build-win kairo98-cli
```

`kairo98-cli`（`host/main.cpp`）无显示/输入/音频，起机若干帧后写 PPM 截图和原始音频：

```sh
./build-win/kairo98-cli work-test --frames 3000 --shot work-test/last.ppm
```

它会在 work-test 里 `create_blank_disk("sasi-20", ...)` 造一张空 SASI 硬盘，由内置 HLE BIOS 起机。

## 掌机目标（aarch64-linux-gnu，Zig 交叉）

工具链：Zig 0.15.2（`../.workbuddy/toolchains/zig-x86_64-windows-0.15.2/zig.exe`）。
`libchdr` 自带 LZMA 汇编 Zig 不能汇编，必须 `WITH_LZMA_ASM=OFF`；并行度过高时 Zig 会出 internal error，用 `-j 2`。

```sh
ZIG=.../zig.exe
cmake -S . -B build-arm -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=$ZIG -DCMAKE_C_COMPILER_ARG1=cc \
  -DCMAKE_CXX_COMPILER=$ZIG -DCMAKE_CXX_COMPILER_ARG1=c++ \
  -DCMAKE_C_FLAGS="-target aarch64-linux-gnu.2.28" \
  -DCMAKE_CXX_FLAGS="-target aarch64-linux-gnu.2.28" \
  -DWITH_LZMA_ASM=OFF
ninja -C build-arm kairo98 -j 2
```

产物 `build-arm/kairo98`：aarch64 ELF，`NEEDED` 只有 `libasound.so.2 libm.so.6 libpthread.so.0 libc.so.6 libdl.so.2`，
符号版本最高 `GLIBC_2.27`，无 RPATH，解释器 `/lib/ld-linux-aarch64.so.1`。
`third_party/alsa-min/alsa_stub.c` 只编成链接桩 `libasound.so.2`，**不随包发布**；设备上用系统自带的 libasound。

## 宿主 `host/kairo98_linux.cpp`

契约见 BananaOS `docs/EMULATORS.md`：
- 显示：`/dev/dri/card0` 取 master，找两块 connected DSI（顶屏 `BANANA_TOP`，默认 `DSI-2`，底屏另一块），
  每块三个 dumb buffer（三缓冲），legacy `PAGE_FLIP`（失败退回 `SETCRTC`），退出恢复原 fb 并 `DROP_MASTER`。
- 顶屏：640×400 RGB565 帧按比例最近邻居中；底屏：640×480 逻辑画布三页虚拟键盘 + 触摸板 + 鼠标键 + 页签。
- **游戏选择器**：不带镜像参数启动（应用图标）时，先列出 `/data/roms/pc98`（及 `/roms/pc98`，可用 `KAIRO98_ROMS`
  覆盖，冒号分隔）里的 PC-98 镜像；上屏列表 + 下屏 UP/DOWN/PLAY/EXIT 触摸按钮，十字键 + A/Start/B 同样可用。
  从主菜单 `[pc98]` 机种启动时 banana-ui 直接传 `%ROM%`，不经过选择器。
- 手柄：`rocknix-singleadc-joypad` evdev 只读不 grab；触摸：sysfs 路径含 `BANANA_TOUCH` 的设备，MT 协议 B。
- 声音：ALSA `default` 44.1 kHz S16 LE 立体声，失败时每秒重试；`snd_pcm_recover` 处理 underrun。
- 信号：`SIGINT/SIGTERM/SIGHUP/SIGUSR1` → 退出循环 → `core->close()` 写回硬盘 → 释放显示；退码 0。
- 选项：`--firmware --home --font --states --screenshots --log --floppy-b --cd --headless --frames --no-audio --skip-memory-check --own-bios`。
  `kairo98.conf` 可写 `baseClock/gdcClock/cpuMultiple/autoClock/skipMemoryCheck/ownBios`（默认 25/50/20/on/on/off）。
- 运行时 CPU 调速：宿主通过 `kairo98_machine_set_multiple`（`src/core/android_host/machine.c`）改 `pccore.multiple` 并按 np2 的方式
  重挂各时钟；`autoClock = on` 时帧工作耗时 > 16.3 ms 降 2 档、有余量升 2 档，保持 56.4 Hz 帧率。
- 日志（10 秒一行）：`kairo98: t=..s fps=.. avg=..: core=.. audio=.. draw=.. submit=.. [cpu=.. event=.. fm=.. inst=..k] freq=..MHz mul=.. details=..`，
  启动行含 `panels ... flips via ...`、`audio on`、`cpu governor ...`、选择器 `picker: N images in ...`。调试细节见本地 `MEMORY.md`。

## 应用（Store）模式打包

`app/` 是设备上 `/data/store/apps/bananos-pc98/` 的模板，打包后即发布 zip（一个 `bananos-pc98/` 根目录）：

- `launch.sh` 入口（`KAIRO98_DATA=$APP`、`--states $APP/states`，日志 `/data/banana/logs/kairo98/kairo98.log`）
- `install.sh`（Store `post_install`）用 `merge-systems.py` 在 `/data/banana/systems.conf` 注册 `[pc98]`，`run = sh <APP>/launch.sh %ROM%`
- `store-remove.sh`（Store `pre_remove`）移除 `[pc98]`
- `VERSION`、`kairo98.conf`、`merge-systems.py`、`assets/icon-256.png`、`assets/icon.png`；
  Store 保留 `kairo98.conf`、`firmware/`、`home/`、`states/`（更新与卸载都保留用户数据）。

```sh
sh tools/pack-app.sh        # -> dist/bananos-pc98-<version>-aarch64.zip (+ .sha256)
python tools/make-icon.py   # 重新生成 app/assets/icon-256.png 与 icon.png
```

发布：在 GitHub 建 `v<version>` release，上传 `dist/bananos-pc98-<version>-aarch64.zip`；
商店（国内版 `zjz1012/BananaLinux` 的 `china-edition` 分支 `store/catalog.json`）按
`release.github = zjz1012/bananos-pc98`、`asset = bananos-pc98-{version}-aarch64.zip` 取版本与文件。

假根目录校验（可选）：用带 BananaOS 9 个补丁的 `rocknixds-store`，设
`RNDS_STORE_PLATFORM=banana`、`RNDS_STORE_ROOT=<假根>`、`RNDS_STORE_DEVICE=rgds-plus`，
`RNDS_STORE_CATALOG/API/DOWNLOAD` 指向本地 `file://` 镜像（API 返回 `digest: sha256:...`），
依次跑 `refresh / install bananos-pc98 / status / install(更新) / remove`，确认 `systems.conf` 的 `[pc98]`、
`/data/store/tiles` 的瓦片与 `keep` 数据都在预期状态。
