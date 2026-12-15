#!/bin/bash
# 用宿主接口桩检查事务边界，不连接设备或改写宿主代码页。
set -euo pipefail
cd "$(dirname "$0")/.."
exec make -s -f scripts/host-tests.mk -j "${HOST_TEST_JOBS:-4}" check
