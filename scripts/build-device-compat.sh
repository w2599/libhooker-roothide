#!/bin/bash
# 使用带 XPC 头文件的 Xcode SDK 构建独立测试，不连接或安装到设备。
set -euo pipefail
cd "$(dirname "$0")/.."
jobs=${DEVICE_TEST_JOBS:-4}
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || { echo 'DEVICE_TEST_JOBS 必须为正整数' >&2; exit 2; }
exec make -s -f scripts/device-compat.mk -j "$jobs" all
