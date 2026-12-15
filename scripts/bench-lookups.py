#!/usr/bin/env python3
"""用同一份宿主测试对比当前工作区和可选的本地基线提交。"""
from pathlib import Path
from statistics import median
import argparse
import os
import re
import subprocess
import tempfile


def build(out, baseline=None):
    """固定编译选项和测试输入，仅切换待测的库源码。"""
    out.mkdir()
    source = Path("libhooker")
    if baseline:
        revision = subprocess.check_output(
            ["git", "rev-parse", "--verify", "--end-of-options", baseline + "^{commit}"], text=True).strip()
        archive = subprocess.check_output(["git", "archive", revision, "libhooker/dyld", "libhooker/include"])
        subprocess.run(["tar", "-x", "-C", out], input=archive, check=True)
        source = out / "libhooker"
    flags = ["xcrun", "clang", "-O2", "-DLH_ROOTHIDE", f"-I{source}/dyld",
             f"-I{source}/include/apple", f"-I{source}/include"]
    symbols = source / "dyld/macho-symbols.c"
    subprocess.run([*flags, "tests/bench-symbols.c", symbols, "-o", out / "symbols"], check=True)
    subprocess.run([*flags, "tests/image-paths.c", "-o", out / "paths"], check=True)
    subprocess.run([*flags, "tests/symbol-cache.c", symbols, "-o", out / "cache"], check=True)
    return out


def measure(out):
    """符号表在进程内预热和取中位数，其余用例分别启动九次，时间均换算为微秒。"""
    values = {}
    table = subprocess.check_output([out / "symbols"], text=True).splitlines()
    for line in table[1:]:
        count, group, value, unit = line.split()
        assert unit == "us"
        values[f"table {count} {group}"] = float(value)
    cases = [("paths", [], ("4096 selected", "100 snapshots"))]
    for width in ("narrow", "wide"):
        for order in ("ordered", "shuffled"):
            cases.append(("cache", [width, order], ("setup", "hits", "misses")))
    for binary, args, labels in cases:
        samples = []
        for _ in range(9):
            result = subprocess.check_output([out / binary, *args, "--bench"], text=True)
            times = re.findall(r"([0-9.]+) ms", result)
            assert len(times) == len(labels), result
            samples.append([float(t) * 1000 for t in times])
        for label, column in zip(labels, zip(*samples)):
            values[" ".join([binary, *args, label])] = median(column)
    return values


def main():
    """只用合成数据，输出本次实测及可选的相对倍数。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", nargs="?", help="用于对比的本地提交")
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parent.parent)
    Path("worker/host-tests").mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="lookup-bench-", dir="worker") as folder:
        base = measure(build(Path(folder) / "baseline", args.baseline)) if args.baseline else None
        current = measure(build(Path(folder) / "current"))
    print(f"{'median (us)':32} {'current':>12}", end="")
    print(f" {'baseline':>12} {'speedup':>10}" if base else "")
    for name, value in current.items():
        print(f"{name:32} {value:12.3f}", end="")
        print(f" {base[name]:12.3f} {base[name] / value:9.2f}x" if base and value else "")


if __name__ == "__main__":
    main()
