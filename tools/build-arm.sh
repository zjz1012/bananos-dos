#!/bin/sh
# Build the BananaOS (aarch64-linux-gnu) host and the DOSBox Pure core with Zig.
#   ZIG=/path/to/zig sh tools/build-arm.sh
# Outputs: build-arm/bananos-dos, build-arm/dosbox_pure_libretro.so
set -e
cd "$(dirname "$0")/.."
ZIG="${ZIG:-zig}"
PY="${PYTHON:-python3}"
command -v "$PY" >/dev/null 2>&1 || PY=python

mkdir -p build-arm
export ZIG_GLOBAL_CACHE_DIR="$PWD/build-arm/zig-cache"
export ZIG_LOCAL_CACHE_DIR="$PWD/build-arm/zig-local"

# Link-only libasound.so.2 stub (SONAME only; never shipped, the device has its own libasound)
"$ZIG" cc -target aarch64-linux-gnu.2.28 -O2 -shared -fPIC -Wl,-soname,libasound.so.2 \
  -I third_party/alsa-min third_party/alsa-min/alsa_stub.c -o build-arm/libasound.so

# Link against the firmware FreeType ABI. Set FREETYPE_INCLUDE to the freetype2 header directory.
"$ZIG" cc -target aarch64-linux-gnu.2.28 -shared -fPIC -Wl,-soname,libfreetype.so.6 \
  -x c - -o build-arm/libft.so <<'FT'
void FT_Init_FreeType(void){} void FT_New_Face(void){} void FT_Done_Face(void){}
void FT_Done_FreeType(void){} void FT_Set_Pixel_Sizes(void){}
void FT_Get_Char_Index(void){} void FT_Load_Char(void){}
FT

# Host: DRM/KMS + evdev + ALSA + libretro frontend
"$ZIG" c++ -target aarch64-linux-gnu.2.28 -O2 -std=gnu++17 \
  -I third_party/spleen -I third_party/drm/include -I third_party/alsa-min \
  -I third_party/dosbox-pure/libretro-common/include \
  -I "${FREETYPE_INCLUDE:-/usr/include/freetype2}" host/bananos_dos.cpp build-arm/libft.so build-arm/libasound.so -ldl -lpthread \
  -o build-arm/bananos-dos

# libretro core (DOSBox Pure, vendored source)
ZIG="$ZIG" "$PY" tools/build-core.py
