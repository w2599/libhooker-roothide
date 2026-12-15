#!/bin/bash
# 仅构建设备测试，两个架构共享并行上限。
set -euo pipefail
cd "$(dirname "$0")/.."
source build-config.mk
: "${THEOS:?请设置 THEOS 为 roothide Theos 的安装目录}"
sdk_path="$THEOS/sdks/iPhoneOS${LH_IOS_SDK}.sdk"
test -d "$sdk_path" || { printf '找不到 SDK %s\n' "$sdk_path" >&2; exit 1; }
jobs=${DEVICE_TEST_JOBS:-4}
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || { echo 'DEVICE_TEST_JOBS 必须为正整数' >&2; exit 2; }

compiler=$(xcrun --find clang)
compiler_cxx=$(xcrun --find clang++)
signer=$(command -v ldid)
out=worker/device-rollback
mkdir -p "$out"
# 切换 Xcode 或 SDK 路径后，使已有编译结果失效。
config=$(printf '%s\n' "$compiler" "$compiler_cxx" "$sdk_path" "$signer")
if [[ ! -f "$out/toolchain" || $(cat "$out/toolchain") != "$config" ]]; then
    printf '%s\n' "$config" > "$out/toolchain"
fi
exec make -s -f scripts/device-rollback.mk -j "$jobs" "CC=$compiler" "CXX=$compiler_cxx" \
    "SDK=$sdk_path" "SIGNER=$signer" all
