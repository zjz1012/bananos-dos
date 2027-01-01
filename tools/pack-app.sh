#!/bin/sh
# Assemble the Store package / GitHub release asset:
#   dist/bananos-dos-<version>-aarch64.zip   (one folder bananos-dos/ at its root)
# Run after `sh tools/build-arm.sh` (or tools/build-core.py for the core);
# BIN=<path> and CORE=<path> override the binaries.
set -eu
cd "$(dirname "$0")/.."
VER=$(tr -d ' \r\n' < app/VERSION)
BIN=${BIN:-build-arm/bananos-dos}
CORE=${CORE:-build-arm/dosbox_pure_libretro.so}
[ -f "$BIN" ] || { echo "missing $BIN (build: sh tools/build-arm.sh)" >&2; exit 1; }
[ -f "$CORE" ] || { echo "missing $CORE (build: sh tools/build-arm.sh)" >&2; exit 1; }
OUT=dist/bananos-dos-$VER-aarch64.zip
STAGE=dist/stage/bananos-dos
rm -rf dist/stage "$OUT"
mkdir -p "$STAGE/bin" "$STAGE/lib" "$STAGE/assets"
cp -f app/launch.sh app/install.sh app/store-remove.sh app/merge-systems.py app/bananos-dos.conf "$STAGE/"
python3 tools/make-test-bank.py "$STAGE/Pocket.sf2"
cp -f app/VERSION "$STAGE/VERSION"
cp -f app/assets/icon-256.png app/assets/icon.png "$STAGE/assets/"
cp -f "$BIN" "$STAGE/bin/bananos-dos"
cp -f "$CORE" "$STAGE/lib/dosbox_pure_libretro.so"
cp -f LICENSE THIRD_PARTY.md "$STAGE/"
chmod 755 "$STAGE/launch.sh" "$STAGE/install.sh" "$STAGE/store-remove.sh" "$STAGE/bin/bananos-dos" "$STAGE/lib/dosbox_pure_libretro.so" "$STAGE/merge-systems.py"
chmod 644 "$STAGE/VERSION" "$STAGE/bananos-dos.conf" "$STAGE/assets/icon-256.png" "$STAGE/assets/icon.png" "$STAGE/LICENSE" "$STAGE/THIRD_PARTY.md"
python - "$STAGE" "$OUT" <<'EOF'
import os, sys, zipfile
stage, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for d, _, fs in os.walk(stage):
        for f in sorted(fs):
            p = os.path.join(d, f)
            arc = os.path.join("bananos-dos", os.path.relpath(p, stage)).replace("\\", "/")
            zi = zipfile.ZipInfo(arc, date_time=(2026, 12, 23, 0, 0, 0))
            exe = f.endswith(".sh") or f in ("bananos-dos", "merge-systems.py", "dosbox_pure_libretro.so")
            zi.external_attr = (0o100000 | (0o755 if exe else 0o644)) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            with open(p, "rb") as fh:
                z.writestr(zi, fh.read())
print("wrote", out)
EOF
rm -rf dist/stage
python - "$OUT" <<'EOF'
import hashlib, sys
p = sys.argv[1]
h = hashlib.sha256(open(p, "rb").read()).hexdigest()
open(p + ".sha256", "w", encoding="ascii").write(h + "  " + p.rsplit("/", 1)[-1] + "\n")
print(h, p)
EOF
