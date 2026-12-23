#!/bin/sh
# Bananos-PC98 — the Store runs this as its pre_remove: take [pc98] off BananaOS's main menu.
# The Store then deletes the app but keeps kairo98.conf, firmware/, home/ and states/.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DATA="${RNDS_STORE_ROOT:-}/data"
SYSCONF="$DATA/banana/systems.conf"
PY=python3
command -v python3 >/dev/null 2>&1 || PY=python
if [ -f "$SYSCONF" ] && command -v "$PY" >/dev/null 2>&1; then
    "$PY" "$HERE/merge-systems.py" "$SYSCONF" --remove --run "$HERE/launch.sh" >/dev/null 2>&1 || true
fi
exit 0
