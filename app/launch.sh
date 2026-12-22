#!/bin/sh
# Bananos-PC98 launcher — the Apps shelf tile (no argument: game picker) and the [pc98]
# system entry on the main menu (`%ROM%` passed by banana-ui).
#   launch.sh            choose an image from /data/roms/pc98
#   launch.sh <image>    boot that image
APP=$(cd "$(dirname "$0")" && pwd)
L=/data/banana/logs/kairo98
mkdir -p "$APP/firmware" "$APP/home" "$APP/states" "$L" /data/screenshots 2>/dev/null
[ -f "$L/kairo98.log" ] && mv -f "$L/kairo98.log" "$L/kairo98.1.log"
export KAIRO98_DATA="$APP"
export KAIRO98_LOG="$L/kairo98.log"
# banana-ui exports these from the kernel command line (banana.top= / banana.touch=); the
# documented defaults are here for a launch that doesn't.
export BANANA_TOP="${BANANA_TOP:-DSI-2}"
export BANANA_TOUCH="${BANANA_TOUCH:-fe5e0000.i2c}"
exec "$APP/bin/kairo98" --states "$APP/states" "$@"
