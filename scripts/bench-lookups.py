#!/usr/bin/env python3
"""用同一份宿主测试对比当前工作区和可选的本地基线提交。"""
from pathlib import Path
from statistics import median
import argparse
import os
import re
import subprocess
import tempfile

PATTERNS = ("fixed", "varied", "short", "prefix", "suffix")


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
        required = ("macho-symbols.c", "image-registry.c", "dyldSyms-modern.c")
        missing = [name for name in required if not (source / "dyld" / name).is_file()]
        if missing:
            raise SystemExit(f"基线 {baseline} 缺少 {', '.join(missing)}，请使用含有现代查询接口的提交。")
    flags = ["xcrun", "clang", "-O2", "-DLH_ROOTHIDE", f"-I{source}/dyld",
             f"-I{source}/include/apple", f"-I{source}/include"]
    symbols = out / "macho-symbols.o"
    subprocess.run([*flags, "-c", source / "dyld/macho-symbols.c", "-o", symbols], check=True)
    subprocess.run([*flags, "tests/bench-symbols.c", symbols, "-o", out / "symbols"], check=True)
    subprocess.run([*flags, "tests/image-paths.c", "-o", out / "paths"], check=True)
    subprocess.run([*flags, "tests/symbol-cache.c", symbols, "-o", out / "cache"], check=True)
    return out


def samples(outputs, binary, args, runs):
    """交替启动两个版本，减少调度、温度和频率变化造成的顺序偏差。"""
    for run in range(runs):
        order = outputs if run % 2 == 0 else reversed(outputs)
        for out in order:
            yield out, subprocess.check_output([out / binary, *args], text=True)


def measure(outputs, names, table_runs):
    """只有符号表输入与名字分布有关，路径与缓存每版只测一组。"""
    values = {out: {} for out in outputs}
    patterns = PATTERNS if names == "all" else (names,)
    for pattern in patterns:
        label = f"table {pattern}" if names == "all" else "table"
        for out, table in samples(outputs, "symbols", [pattern], table_runs):
            for line in table.splitlines()[1:]:
                count, group, value, unit = line.split()
                if unit != "us":
                    raise ValueError(line)
                values[out].setdefault(f"{label} {count} {group}", []).append(float(value))
    cases = [("paths", [], ("4096 selected", "4096 first path", "100 snapshots"))]
    for width in ("narrow", "wide"):
        for order in ("ordered", "shuffled"):
            cases.append(("cache", [width, order], ("setup", "hits", "misses")))
    for binary, args, labels in cases:
        for out, result in samples(outputs, binary, [*args, "--bench"], 9):
            times = re.findall(r"([0-9.]+) ms", result)
            if len(times) != len(labels):
                raise ValueError(result)
            for label, elapsed in zip(labels, times):
                key = " ".join([binary, *args, label])
                values[out].setdefault(key, []).append(float(elapsed) * 1000)
    return [{key: median(column) for key, column in values[out].items()} for out in outputs]


def main():
    """只用合成数据，输出本次实测及可选的相对倍数。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", nargs="?", help="用于对比的本地提交")
    parser.add_argument("--names", choices=(*PATTERNS, "all"), default="fixed",
                        help="默认 fixed，all 一次测完五种分布并共用路径与缓存测试")
    parser.add_argument("--table-runs", type=int, default=1, help="符号表进程启动次数，默认 1")
    args = parser.parse_args()
    if args.table_runs < 1:
        parser.error("--table-runs 必须为正数")
    os.chdir(Path(__file__).resolve().parent.parent)
    Path("worker/host-tests").mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="lookup-bench-", dir="worker") as folder:
        outputs = [build(Path(folder) / "current")]
        if args.baseline:
            outputs.append(build(Path(folder) / "baseline", args.baseline))
        measurements = measure(outputs, args.names, args.table_runs)
    current = measurements[0]
    base = measurements[1] if args.baseline else None
    print(f"{'median (us)':32} {'current':>12}", end="")
    print(f" {'baseline':>12} {'speedup':>10}" if base else "")
    for name, value in current.items():
        print(f"{name:32} {value:12.3f}", end="")
        print(f" {base[name]:12.3f} {base[name] / value:9.2f}x" if base and value else "")


if __name__ == "__main__":
    main()
