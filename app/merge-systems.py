#!/usr/bin/env python3
"""Write or drop the [dos] override in the card's /data/banana/systems.conf.

BananaOS's image already has a [dos] system (RetroArch + DOSBox Pure). The card's file is
merged over the image per key (usr/libexec/banana/systems-merge), so a [dos] section that
only sets `run` changes the launcher and keeps the image's name, ext, aliases and so on:

  python3 merge-systems.py /data/banana/systems.conf --install --run /data/store/apps/bananos-dos/launch.sh
  python3 merge-systems.py /data/banana/systems.conf --remove
"""
import os
import re
import sys

SEC = "dos"
SEC_RE = re.compile(r"^\s*\[\s*([^\]]+?)\s*\]\s*$")
DEFAULT_RUN = "/data/store/apps/bananos-dos/launch.sh"


def dos_block(run_path):
    return [
        "[dos]\n",
        "# Bananos-DOS (store app) takes the DOS row: one key, the launcher, over the image's\n"
        "# [dos]. Removing the app takes this section out and the built-in launcher returns.\n",
        "run = sh %s %%ROM%%\n" % run_path,
    ]


def split_sections(lines):
    out = []
    cur = None
    for ln in lines:
        m = SEC_RE.match(ln)
        if m:
            cur = m.group(1).strip().lower()
        out.append((cur, ln))
    return out


def main(argv):
    args = argv[1:]
    if len(args) < 2:
        print("用法: merge-systems.py <systems.conf> --install [--run PATH] | --remove", file=sys.stderr)
        return 2
    path, mode = args[0], args[1]
    run_path = DEFAULT_RUN
    rest = args[2:]
    while rest:
        if rest[0] == "--run" and len(rest) >= 2:
            run_path = rest[1]
            rest = rest[2:]
        else:
            print("用法: merge-systems.py <systems.conf> --install [--run PATH] | --remove", file=sys.stderr)
            return 2
    if mode not in ("--install", "--remove"):
        print("用法: merge-systems.py <systems.conf> --install [--run PATH] | --remove", file=sys.stderr)
        return 2

    try:
        with open(path, encoding="utf-8", newline="") as fh:
            raw = fh.readlines()
    except FileNotFoundError:
        raw = []

    rows = split_sections(raw)
    # Never replace a user-defined DOS section. Remove only our exact launcher
    # and comments, leaving any additional keys (or a changed launcher) intact.
    if mode == "--install" and any(sec == SEC for sec, _ in rows):
        print("existing DOS section preserved")
        return 0
    if mode == "--remove":
        block = "".join(dos_block(run_path)).splitlines()
        owned = {line.strip() for line in block[1:]}
        if not any(sec == SEC and line.strip() == block[1] for sec, line in rows):
            print("no managed DOS section")
            return 0
        kept = []
        managed = False
        for idx, (sec, line) in enumerate(rows):
            if SEC_RE.match(line):
                managed = (sec == SEC and idx+1 < len(rows) and rows[idx+1][1].strip() == block[1])
                if managed:
                    extra = False
                    for _, item in rows[idx+1:]:
                        if SEC_RE.match(item):
                            break
                        if item.strip() and item.strip() not in owned:
                            extra = True
                            break
                    if not extra:
                        continue
            if not managed or line.strip() not in owned:
                kept.append(line)
    else:
        kept = list(raw)
    while kept and not kept[-1].strip():
        kept.pop()

    if mode == "--install":
        if kept and not kept[-1].endswith("\n"):
            kept[-1] += "\n"
        if kept:
            kept.append("\n")
        kept.extend(dos_block(run_path))
        result = "installed"
    else:
        if len(kept) == len(raw):
            print("absent")
            return 0
        if kept and not kept[-1].endswith("\n"):
            kept[-1] += "\n"
        result = "removed"

    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    tmp = path + ".dostmp"
    with open(tmp, "w", encoding="utf-8", newline="") as fh:
        fh.writelines(kept)
    os.replace(tmp, path)
    print(result)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
