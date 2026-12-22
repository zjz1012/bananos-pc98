#!/bin/sh
# Bananos-PC98 — the Store runs this as its post_install: register [pc98] on BananaOS's main
# menu so games in /data/roms/pc98 open from the PC-98 row as well as from the app's picker.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DATA="${RNDS_STORE_ROOT:-}/data"
SYSCONF="$DATA/banana/systems.conf"
PY=python3
command -v python3 >/dev/null 2>&1 || PY=python
command -v "$PY" >/dev/null 2>&1 || exit 1
mkdir -p "$DATA/banana" "$DATA/roms/pc98" "$DATA/banana/logs/kairo98" 2>/dev/null
"$PY" "$HERE/merge-systems.py" "$SYSCONF" --install --run "$HERE/launch.sh"
