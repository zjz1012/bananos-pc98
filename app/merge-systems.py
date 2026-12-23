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


def merge(raw, mode, run_path):
    """Register only an unused slot. Never take over a custom PC-98 entry."""
    headers = []
    for i, line in enumerate(raw):
        match = SEC_RE.match(line.lstrip("\ufeff"))
        if match:
            headers.append((i, match.group(1).strip().lower()))
    slots = [i for i, (_, name) in enumerate(headers) if name == SEC]
    block = pc98_block(run_path)
    marker = "# Managed by BananOS-PC98"
    if not slots:
        if mode == "--remove":
            return raw
        # Remember a missing final newline so uninstall can restore it.
        join = bool(raw and not raw[-1].endswith(("\n", "\r")))
        note = marker + (" (joined)" if join else "") + "\n"
        return raw + (["\n"] if join else []) + [block[0], note] + block[1:]
    if len(slots) != 1:
        return raw

    slot = slots[0]
    start = headers[slot][0]
    end = headers[slot + 1][0] if slot + 1 < len(headers) else len(raw)
    section = raw[start:end]
    if mode == "--install":
        # The original 1.0.0 template had no marker. Only adopt a verbatim match.
        if section == block:
            return raw[:start + 1] + [marker + "\n"] + raw[start + 1:]
        return raw
    for joined in (False, True):
        note = marker + (" (joined)" if joined else "") + "\n"
        expected = [block[0], note] + block[1:]
        if section[:len(expected)] != expected:
            continue
        tail = section[len(expected):]
        if any(line.strip() and not line.lstrip().startswith("#") for line in tail):
            return raw
        before = raw[:start]
        if joined and end == len(raw) and not tail and before and before[-1].endswith("\n"):
            before[-1] = before[-1][:-1]
        return before + tail + raw[end:]
    return raw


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

    kept = merge(raw, mode, run_path)
    if kept == raw:
        print("unchanged")
        return 0
    result = "installed" if mode == "--install" else "removed"

    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    tmp = path + ".pc98tmp"
    with open(tmp, "w", encoding="utf-8", newline="") as fh:
        fh.writelines(kept)
    os.replace(tmp, path)
    print(result)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
