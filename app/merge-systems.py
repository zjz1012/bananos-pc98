#!/usr/bin/env python3
"""安全合并或移除 /data/banana/systems.conf 中的 [pc98] 节，其余内容原样保留。

BananOS-PC98 的 post_install / pre_remove 以及手动安装都用它：
  python3 merge-systems.py /data/banana/systems.conf --install --run /data/store/apps/bananos-pc98/launch.sh
  python3 merge-systems.py /data/banana/systems.conf --remove
"""
import os
import re
import sys

SEC = "pc98"
SEC_RE = re.compile(r"^\s*\[\s*([^\]]+?)\s*\]\s*$")
DEFAULT_RUN = "/data/store/apps/bananos-pc98/launch.sh"


def pc98_block(run_path):
    return [
        "[pc98]\n",
        "name = PC-98\n",
        "maker = NEC\n",
        "folder = pc98\n",
        # Hard disks: hdi nhd thd slh (the core mounts them on the SASI interface).
        # Floppies: fdi fdd d88 88d d98 98d dcp dcu nfd hdm xdf.
        # CDs: cue ccd cdm mds nrg iso chd.
        "ext = hdi nhd thd slh fdi fdd d88 88d d98 98d dcp dcu nfd hdm xdf cue ccd cdm mds nrg iso chd\n",
        "run = sh %s %%ROM%%\n" % run_path,
        # perf = BananaOS 的 CPU 频率档（banana-perf）：PC-98 是纯 CPU 软件模拟 + 软件渲染，
        # 帧间空闲会掉频，给 performance；想省电、确认够用后改成 steady。
        "perf = performance\n",
        "always = yes\n",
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
    kept = [ln for sec, ln in rows if sec != SEC]
    while kept and not kept[-1].strip():
        kept.pop()

    if mode == "--install":
        if kept and not kept[-1].endswith("\n"):
            kept[-1] += "\n"
        if kept:
            kept.append("\n")
        kept.extend(pc98_block(run_path))
        result = "installed"
    else:
        if len(kept) == len(raw):
            print("absent")
            return 0
        if kept and not kept[-1].endswith("\n"):
            kept[-1] += "\n"
        result = "removed"

    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    tmp = path + ".pc98tmp"
    with open(tmp, "w", encoding="utf-8", newline="") as fh:
        fh.writelines(kept)
    os.replace(tmp, path)
    print(result)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
