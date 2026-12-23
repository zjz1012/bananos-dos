#!/bin/sh
# Bananos-DOS — the Store runs this as its post_install: point the [dos] row of BananaOS's
# main menu at this app (instead of RetroArch + DOSBox Pure), so games in /data/roms/dos
# open from the DOS row as well as from the app's own picker.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DATA="${RNDS_STORE_ROOT:-}/data"
SYSCONF="$DATA/banana/systems.conf"
PY=python3
command -v python3 >/dev/null 2>&1 || PY=python
command -v "$PY" >/dev/null 2>&1 || exit 1
mkdir -p "$DATA/banana" "$DATA/roms/dos" "$DATA/banana/logs/bananos-dos" 2>/dev/null
"$PY" "$HERE/merge-systems.py" "$SYSCONF" --install --run "$HERE/launch.sh"
