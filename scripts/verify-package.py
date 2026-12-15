#!/usr/bin/env python3
"""检查最终 deb 的元数据、链接布局、架构及公开兼容接口。"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile

if not __debug__:
    raise SystemExit("Package validation requires Python assertions enabled")
if len(sys.argv) not in (2, 3):
    raise SystemExit(f"Usage: {sys.argv[0]} package.deb [libjoker|libhooker]")
engine_name = sys.argv[2] if len(sys.argv) == 3 else "libjoker"
if engine_name not in ("libjoker", "libhooker"):
    raise SystemExit("Engine must be libjoker or libhooker")
alias_name = "libhooker" if engine_name == "libjoker" else "libjoker"
package = Path(sys.argv[1]).resolve()
dpkg = shutil.which("dpkg-deb")
if not dpkg:
    raise SystemExit("dpkg-deb is required")
build_config = dict(line.split("=", 1) for line in Path("build-config.mk").read_text().splitlines()
                    if line and not line.startswith("#"))
minimum_ios = build_config["LH_IOS_MIN"]
Path("worker").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix="verify-package-", dir="worker") as directory:
    base = Path(directory).resolve()
    root = base / "payload"
    # 控制区和文件区各解压一次，直接使用归档列出的路径，忽略解包后 Finder 生成的文件。
    control = base / "DEBIAN"
    subprocess.run([dpkg, "--control", str(package), control], check=True)
    for path in control.rglob("*"):
        if path.is_symlink():
            assert not os.path.isabs(os.readlink(path)), path
            assert path.exists() and path.resolve().is_relative_to(control), path
    metadata = (control / "control").read_text()
    fields = dict(line.split(": ", 1) for line in metadata.splitlines()
                  if ": " in line and not line.startswith(" "))
    assert fields["Package"] == "org.coolstar.libhooker"
    assert fields["Architecture"] == "iphoneos-arm64e"
    assert "ellekit" in fields["Conflicts"].split(", ")
    assert "ellekit" in fields["Replaces"].split(", ")
    assert "ellekit (= 1.2-3)" in fields["Provides"]
    assert fields["Version"] in package.name
    assert f"firmware (>= {minimum_ios})" in fields["Depends"]

    listing = subprocess.check_output([dpkg, "--vextract", str(package), root], text=True)
    (root / ".jbroot").symlink_to(".")  # 模拟 bootstrap 中已存在的根链接。
    payload_files = set()
    for name in listing.splitlines():
        relative = Path(name)
        assert not relative.is_absolute() and ".." not in relative.parts, name
        path = root / relative
        if path.is_symlink():
            assert not os.path.isabs(os.readlink(path)), path
            target = path.resolve()
            assert target.exists() and target.is_relative_to(root), path
        elif path.is_file():
            payload_files.add(relative.as_posix())
        else:
            assert path.is_dir(), name
    engine = root / f"usr/lib/{engine_name}.dylib"
    assert engine.is_file() and not engine.is_symlink(), f"Expected {engine_name} engine in {package}"
    for name in (f"usr/lib/{alias_name}.dylib", "usr/lib/libellekit.dylib", "usr/lib/libsubstrate.dylib",
                 "usr/lib/libblackjack.dylib", "Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate"):
        assert (root / name).is_symlink() and (root / name).resolve() == engine
    assert not (root / "usr/lib/libjoker.a").exists() and not (root / "usr/lib/libhooker.a").exists()
    injector = root / "usr/lib/libhooker/libinjector.dylib"
    safety = root / "usr/lib/libhooker/MobileSafety.dylib"
    binaries = (engine, injector, safety)
    # 每个工具只启动一次，仍逐个校验文件和架构，避免不同切片的导出相互抵消。
    info = subprocess.check_output(["xcrun", "lipo", "-info", *binaries], text=True)
    archs = {Path(name): values.split() for name, values in
             re.findall(r"^Architectures in the fat file: (.+) are: (.*)$", info, re.M)}
    reports = subprocess.check_output(["xcrun", "dyld_info", "-load_commands", "-exports",
                                       "-linked_dylibs", "-section", "__TEXT", "__cstring", *binaries], text=True)
    sections = re.split(r"^(.+\.dylib) \[([^]]+)\]:\n", reports, flags=re.M)
    slices = {}
    for name, arch, report in zip(sections[1::3], sections[2::3], sections[3::3]):
        key = (Path(name), arch)
        assert key not in slices, key
        slices[key] = report
    assert set(slices) == {(binary, arch) for binary in binaries for arch in ("arm64", "arm64e")}
    identity = f"@loader_path/.jbroot/usr/lib/{engine_name}.dylib"
    required = ("LHHookFunctions", "LHPatchMemory", "LHExecMemory", "LHOpenImage", "LHFindSymbols", "LHCloseImage",
                "LHWriteMemory", "LHVersion", "LHStrError",
                "LBHookMessage", "MSHookFunction", "MSHookMessageEx", "MSGetImageByName", "MSFindSymbol",
                "MSCloseImage", "MSHookClassPair", "MSHookMemory", "MSHookIvar", "EKHookFunction",
                "EKHookMemoryRaw", "EKEnableThreadSafety")
    for binary in binaries:
        assert sorted(archs[binary]) == ["arm64", "arm64e"], binary
        for arch in archs[binary]:
            report = slices[binary, arch]
            assert re.findall(r'min-OS:\s+(\S+)', report) == [minimum_ios], (binary, arch)
            if binary == injector:
                deps = report.split("-linked_dylibs:\n", 1)[1].split("\n    -", 1)[0]
                paths = [line.split()[-1] for line in deps.splitlines() if line.strip()]
                assert paths.count(identity) == 1 and f"/{alias_name}.dylib" not in deps, arch
                continue
            exported = re.findall(r'^[ \t]*0x[0-9A-Fa-f]+[ \t]+(_\S+)$', report, re.M)
            if binary == engine:
                versions = re.findall(r'"libhooker ([^ ]+) \(experimental\)\.', report)
                assert versions == [fields["Version"]], (arch, "engine version", versions, fields["Version"])
                ids = re.findall(r'cmd: LC_ID_DYLIB\s+cmdsize:[^\n]+\s+name: "([^"]+)"', report)
                assert ids == [identity], (arch, ids)
                assert sorted(exported) == sorted("_" + symbol for symbol in required), (arch, exported)
            else:
                assert exported.count("_LHCrashGuardIsReady") == 1, arch
                assert exported.count("_LHIsSafeModeRequested") == 1, arch
    for name in ("preinst", "postinst"):
        assert (control / name).stat().st_mode & 0o111
        subprocess.run(["bash", "-n", str(control / name)], check=True)
    assert (root / "usr/share/doc/libhooker/LICENSE").is_file()
    assert (root / "usr/share/doc/libhooker/ELLEKIT-LICENSE").is_file()
    # 发行包仅包含运行库、许可证和操作说明，防止历史报告或构建产物混入。
    runtime_files = {f"usr/lib/{engine_name}.dylib", "usr/lib/libhooker/libinjector.dylib",
                     "usr/lib/libhooker/MobileSafety.dylib"}
    document_files = {"usr/share/doc/libhooker/" + name
                      for name in ("LICENSE", "ELLEKIT-LICENSE")}
    assert payload_files == runtime_files | document_files, payload_files
print(f"PASS package metadata, runtime-only payload, {engine_name} identity, injector dependencies, aliases, architectures and exports")
