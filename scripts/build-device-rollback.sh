#!/bin/bash
# 仅构建设备测试，两个架构共享并行上限。
set -euo pipefail
cd "$(dirname "$0")/.."
: "${THEOS:?请设置 THEOS 为 roothide Theos 的安装目录}"
jobs=${DEVICE_TEST_JOBS:-4}
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || { echo 'DEVICE_TEST_JOBS 必须为正整数' >&2; exit 2; }
exec make -s -f scripts/device-rollback.mk -j "$jobs" all
