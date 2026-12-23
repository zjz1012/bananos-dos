#!/usr/bin/env python3
"""Cross-build the vendored DOSBox Pure libretro core for aarch64-linux-gnu with Zig.

The upstream Makefile guesses the target from `uname`, uses the host `strip` and passes CPU
flags meant for the build machine, so this script compiles the same source list and flags
the BananaOS buildroot package uses (platform=unix, -DPAGESIZE=4096 -mcpu=cortex-a55) with
Zig as the cross compiler and links a stripped shared object.

Set ZIG to the zig executable if it is not on PATH. Output:
    build-arm/dosbox_pure_libretro.so
"""
import concurrent.futures
import glob
import hashlib
import os
import subprocess
import sys
import time

PROJ = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(PROJ, "third_party", "dosbox-pure")
OUTDIR = os.path.join(PROJ, "build-arm")
OBJDIR = os.path.join(OUTDIR, "core-obj")
OUT = os.path.join(OUTDIR, "dosbox_pure_libretro.so")
TARGET = "aarch64-linux-gnu.2.28"
ZIG = os.environ.get("ZIG") or "zig"

# Keep Zig's caches inside the project (never on C: when the project lives elsewhere).
os.environ.setdefault("ZIG_GLOBAL_CACHE_DIR", os.path.join(PROJ, "build-arm", "zig-cache"))
os.environ.setdefault("ZIG_LOCAL_CACHE_DIR", os.path.join(PROJ, "build-arm", "zig-local"))

# Same flags as BananaLinux's buildroot/package/libretro-dosbox-pure/libretro-dosbox-pure.mk
# (platform=unix, MAKE_CPUFLAGS="-DPAGESIZE=4096 -mcpu=cortex-a55") plus the release flags
# from the upstream Makefile.
CFLAGS = [
    "-target", TARGET, "-O2", "-DNDEBUG", "-fno-ident",
    "-DPAGESIZE=4096", "-mcpu=cortex_a55",
    "-std=gnu++11", "-fomit-frame-pointer", "-fexceptions",
    "-Wno-address-of-packed-member", "-Wno-format", "-Wno-switch", "-Wno-psabi",
    "-fpic", "-fvisibility=hidden", "-ffunction-sections",
    "-D__LIBRETRO__", "-Iinclude", "-D_FILE_OFFSET_BITS=64", "-pthread",
]


def sources():
    rel = []
    for pat in ("*.cpp", "src/*.cpp", "src/*/*.cpp", "src/*/*/*.cpp"):
        rel += [os.path.relpath(p, SRC) for p in sorted(glob.glob(os.path.join(SRC, pat)))]
    return rel


def obj_for(rel):
    return os.path.join(OBJDIR, rel.replace("/", "~").replace("\\", "~") + ".o")


def build_one(rel):
    src = os.path.join(SRC, rel)
    obj = obj_for(rel)
    if os.path.exists(obj) and os.path.getmtime(obj) >= os.path.getmtime(src):
        return rel, 0, ""
    # Zig 0.15 occasionally fails under parallel load ("failed to create path ... in local
    # cache directory"); retry the same file a few times before giving up.
    for attempt in range(4):
        p = subprocess.run([ZIG, "c++"] + CFLAGS + ["-c", src, "-o", obj],
                           capture_output=True, text=True, cwd=SRC)
        if p.returncode == 0:
            return rel, 0, ""
        err = p.stderr
        if "failed to create path" not in err:
            break
        time.sleep(0.3 * (attempt + 1))
    return rel, 1, err[-1500:]


def main():
    os.makedirs(OBJDIR, exist_ok=True)
    rel = sources()
    if not rel:
        print("no sources under", SRC)
        return 1
    jobs = int(os.environ.get("JOBS", "4"))
    t0 = time.time()
    failed = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        for r, rc, err in ex.map(build_one, rel):
            if rc:
                failed.append((r, err))
                print("FAIL", r, err)
    print("compiled %d sources in %.0fs, failed %d" % (len(rel), time.time() - t0, len(failed)))
    if failed:
        return 1
    objs = [obj_for(r) for r in rel]
    cmd = [ZIG, "c++", "-target", TARGET, "-O2", "-fno-ident", "-mcpu=cortex_a55",
           "-shared", "-Wl,--gc-sections", "-Wl,--strip-all", "-o", OUT] + objs + ["-lpthread"]
    p = subprocess.run(cmd, capture_output=True, text=True, cwd=SRC)
    if p.returncode != 0:
        print("LINK FAILED\n", p.stderr[-3000:])
        return 1
    data = open(OUT, "rb").read()
    print("linked %s (%d bytes, sha256 %s)" % (OUT, len(data), hashlib.sha256(data).hexdigest()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
