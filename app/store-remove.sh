#!/bin/sh
# Bananos-DOS — the Store runs this as its pre_remove: drop the [dos] override from the
# card's systems.conf, so the shelf's DOS row goes back to BananaOS's built-in launcher.
# The Store then deletes the app but keeps bananos-dos.conf and states/.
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
