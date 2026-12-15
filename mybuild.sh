#!/bin/bash
# 按参数选择引擎，构建 roothide 发行包并按需安装。
set -euo pipefail
cd "$(dirname "$0")"

if (( $# > 1 )); then
    echo "用法：$0 [1|2]（默认 1：构建并安装 libjoker.dylib；2：仅构建打包 libhooker.dylib）" >&2
    exit 2
fi
case "${1:-1}" in
    1) engine=libjoker; target=do ;;
    2) engine=libhooker; target=package ;;
    -h|--help)
        echo "用法：$0 [1|2]（默认 1：构建并安装 libjoker.dylib；2：仅构建打包 libhooker.dylib）"
        exit 0
        ;;
    *)
        echo "用法：$0 [1|2]（默认 1：构建并安装 libjoker.dylib；2：仅构建打包 libhooker.dylib）" >&2
        exit 2
        ;;
esac

: "${THEOS:?请设置 THEOS 为 roothide Theos 的安装目录}"
build_args=(FINALPACKAGE=1 THEOS_PACKAGE_SCHEME=roothide "LH_ENGINE_NAME=$engine")
printf '开始编译：%s.dylib\n' "$engine"
# 两个引擎使用独立的对象目录，打包暂存区由 Theos 每次重建。
if [[ ${LH_CLEAN:-0} == 1 ]]; then
    make "${build_args[@]}" clean
fi
make "${build_args[@]}" "$target"
package=$(cat ".theos/$engine/last_package")
test -f "$package" || { printf '找不到构建产物 %s\n' "$package" >&2; exit 1; }
if [[ "$target" == do ]]; then
    printf '构建并安装完成 %s\n' "$package"
else
    if [[ -f update.sh ]]; then LH_PACKAGE_PATH="$package" sh update.sh; fi
    printf '构建打包完成（未安装）%s\n' "$package"
fi
