#!/bin/sh
# Bananos-DOS launcher — the Apps shelf tile (no argument: game picker) and the [dos]
# system row on the main menu (`%ROM%` passed by banana-ui).
#   launch.sh            choose a game from /data/roms/dos
#   launch.sh <game>     boot that game (zip / dosz / disc image / .conf)
APP=$(cd "$(dirname "$0")" && pwd)
L=/data/banana/logs/bananos-dos
mkdir -p "$APP/states" "$L" /data/screenshots 2>/dev/null
[ -f "$L/bananos-dos.log" ] && mv -f "$L/bananos-dos.log" "$L/bananos-dos.1.log"
export BANANOS_DOS_DATA="$APP"
export BANANOS_DOS_LOG="$L/bananos-dos.log"
export BANANOS_DOS_CORE="$APP/lib/dosbox_pure_libretro.so"
# banana-ui exports these from the kernel command line (banana.top= / banana.touch=); the
# documented defaults are here for a launch that doesn't.
export BANANA_TOP="${BANANA_TOP:-DSI-2}"
export BANANA_TOUCH="${BANANA_TOUCH:-fe5e0000.i2c}"
exec "$APP/bin/bananos-dos" --states "$APP/states" "$@"
