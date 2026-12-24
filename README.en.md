# BananOS-PC98

[简体中文](README.md) · [Releases](https://github.com/zjz1012/bananos-pc98/releases)

Play NEC PC-9801 games on BananaOS on the Anbernic RG DS and RG DS Plus.
The top screen keeps the game's original aspect ratio. The lower screen
has three keyboard pages, a trackpad and two mouse buttons.

<img src="assets/screenshots/dual-screen.png" width="420" alt="RG DS Plus running a PC-98 game above a touch keyboard and trackpad">

## Getting started

1. Install BananOS-PC98 from a BananaOS Store that lists it. For offline installation,
   extract the aarch64 release ZIP into `/data/store/apps/` and run
   `sh /data/store/apps/bananos-pc98/install.sh` on the device.
2. Copy your own disk images into `/data/roms/pc98/`. Subdirectories work.
   Supported formats include HDI, NHD, FDI, D88, ISO and CHD.
   The built-in HLE BIOS works without a system ROM.
3. Open the app and choose a game with the D-pad and A or Start.
   You can also use the PC-98 shelf if the installer registered it.
   Press F + Start to quit and flush pending disk writes.

## Controls

| Input | Action |
| --- | --- |
| A / B / X / Y | Z / X / C / Space |
| Start / Select | Enter / Escape |
| D-pad / left stick | Arrow keys / move mouse |
| L / R | Left / right mouse button |
| L2 / R2 | Shift / Ctrl |
| F + Up / Down | Choose one of nine state slots |
| F + R / L | Save / load state |
| F + Select | Save a BMP in `/data/screenshots/` |
| F + B / Y | Toggle keyboard / frame rate display |
| Hold F + R2 | Fast-forward |

F is the Mode button. Drag on the trackpad to move the pointer and tap to click.

## Settings and upgrades

Back up your disk images and save states before updating. Under
`/data/store/apps/bananos-pc98/`, the Store entry preserves `kairo98.conf`,
`states/`, `home/` and `firmware/`. Back up your configuration before manually
extracting a ZIP over an existing installation. To use your own BIOS, put it
in `firmware/bios.rom` and set `ownBios = on` in the configuration.
Logs are in `/data/banana/logs/kairo98/`.

Since 1.0.1, the installer preserves custom PC-98 entries. Removal only deletes
an unchanged managed entry. If you edited its launch path, check it after removal.

## Source and licenses

Based on [Kairo98](https://github.com/MrJackSpade/Kairo98). The host and
packaging scripts are GPL-2.0-or-later. See [LICENSE](LICENSE),
[third-party notices](THIRD_PARTY.md) and [build instructions](BUILD.md).
The version tag matching each release contains the source and build scripts.
No games or PC-98 system ROMs are distributed.
