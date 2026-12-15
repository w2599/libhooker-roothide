# libhooker roothide

配置好 roothide `THEOS` 和 `build-config.mk` 指定的 iOS SDK 后，在仓库根目录编译、打包并安装：

```sh
make do
```

默认构建发行版，包含 `arm64` 和 `arm64e`，最低系统版本由 `build-config.mk` 指定。通过 SSH 别名 `15` 安装，可用 `make do THEOS_DEVICE_IP=<地址或别名>` 指定设备。只打包用 `make package`，清理用 `make clean`，产物位于 `packages/`。

默认引擎为 `libjoker.dylib`，兼容入口链接到同一引擎。使用 `./mybuild.sh 1` 构建并安装默认引擎，或使用 `./mybuild.sh 2` 仅构建打包 `libhooker.dylib`，不安装到设备；脚本会先清理旧产物。安装后从 bootstrap／越狱工具重启用户空间，使已有进程载入新版。

内存后端优先使用 bootstrap 提供的完整 `substrate_vm_protect`／`substrate_hook_memory` 接口。Dopamine 2.4.9.x 缺少这两个导出时，使用基于进程调试权限的本地 COW 后端；写入器在独立执行页中恢复目标页权限，支持修改补丁器自身所在页。

包信息位于 `control`，安装布局与维护脚本位于 `layout/`。

需要使用原上游构建方式时，执行 `make clean THEOS_PACKAGE_SCHEME=`，再执行 `make package THEOS_PACKAGE_SCHEME=`。

## 代码结构

| 目录或文件 | 职责 |
| --- | --- |
| `libhooker/as-aarch64/`、`libhooker/disas-aarch64/` | AArch64 指令编码与重定位 |
| `libhooker/func/` | 函数入口 Hook、原调用跳板与短函数兼容 |
| `libhooker/mem/` | 内存后端、线程暂停、影子页事务、资源回滚和头部中继 |
| `libhooker/dyld/` | Mach-O 符号解析、镜像生命周期和共享缓存查询 |
| `libblackjack/objc/` | Objective-C 方法 Hook 与继承方法跳板 |
| `compat/` | Substrate 与 ElleKit 兼容接口 |
| `injector/`、`safemode/` | 插件筛选加载、崩溃保护与安全模式界面 |
| `roothide.mk`、`build-config.mk`、`layout/` | roothide 构建配置、安装布局和维护脚本 |
| `packaging/` | 原上游包信息与独立安装布局 |
| `tests/`、`scripts/` | 回归用例、包校验及设备测试工具 |

`roothide.mk` 按符号、重定位、内存、Objective-C 和兼容层分组维护实际源码清单。上游实现继续由根 `Makefile` 的非 roothide 分支管理。

## 本地验证

以下命令在仓库根目录执行：

```sh
bash scripts/test-host.sh
make package
python3 scripts/verify-package.py packages/org.coolstar.libhooker_1.6.9-25+roothide_iphoneos-arm64e.deb
bash scripts/build-device-rollback.sh
bash scripts/build-device-compat.sh
```

宿主测试在 macOS 上使用 Xcode 命令行工具及 AddressSanitizer、UndefinedBehaviorSanitizer，覆盖指令编码、影子页、线程暂停、内存后端、Hook 资源、头部中继和符号缓存。包校验另需 `dpkg-deb`，检查元数据、相对链接、双架构、最低系统版本、引擎依赖及导出接口；更改包版本后应传入对应 DEB。校验 `libhooker` 名称的产物时，在命令末尾追加 `libhooker`。

宿主测试默认最多并行执行 4 个任务。可用 `HOST_TEST_JOBS=1 bash scripts/test-host.sh` 串行排查。每次都会执行全部测试，只复用源文件、头文件和构建规则均未变化的编译结果。切换 Xcode 或 SDK 后可运行 `make -B -f scripts/host-tests.mk -j4 check` 强制重建。

`build-device-rollback.sh` 使用 `tests/device-rollback.entitlements.plist` 签名独立的双架构回滚测试程序，输出到 `worker/device-rollback/`，不连接或安装到设备。

`build-device-compat.sh` 使用含 XPC 头文件的 Xcode SDK 生成 `worker/device-compat/DeviceCompat-{arm64,arm64e}`。在设备上以引擎真实路径为参数运行，可验证 Mach-O 同页 Hook 与 launchd 使用的 `xpc_receive_mach_msg` 拦截及回复；测试仅修改自身进程。回滚工具的 `legacy-self-page` 案例额外验证本地后端重写自身代码页。

本地测试与打包通过不代表设备验收完成。注入、安全模式和实际 Hook 行为仍需在目标设备上验证。构建中间文件位于 `.theos/`、`worker/`，发行包位于 `packages/`，均不纳入版本控制。

## 查询性能复测

在仓库根目录运行 `python3 scripts/bench-lookups.py de6aac8 --table-runs 5`，对比本轮重构前后的查询耗时。省略提交号时只测工作区。要包含此前三次索引优化的收益，可将基线改为 `4dc4096`。最初的 `4f85a68` 尚无这套查询接口。

脚本用同一份合成数据和宿主 Clang 的 `-O2` 编译两版代码。多轮运行时交替执行新旧版本，核对结果并以微秒报告中位数。符号表每个进程预热后计时 9 次，`--table-runs` 指定进程轮数（默认 1），多轮时再取各轮中位数。路径和缓存各启动 9 次。

| 输出 | 计时范围 |
| --- | --- |
| `table` | 在 32,768 个符号中查询 1 至 1,024 个名字，分别统计全命中、半数命中和全未命中。首个请求匹配表尾或缺失，计时包含本轮索引的创建和释放。可用 `--names` 选择定长（`fixed`，默认）、变长（`varied`）、短名（`short`）、长公共前缀（`prefix`）或公共后缀（`suffix`）。 |
| `paths` | 打乱顺序后逐一复制 4,096 个地址对应的路径，再测按地址取首条路径并模拟打开，另测 100 次全量快照。包含结果核对和释放，不调用真实的 `dlopen`。 |
| `cache` | 分别测量窄表、宽表的有序和乱序布局。映射初始化单独计时，命中和未命中各查 262,144 次。 |

单查只比较指定长度内的字节。批量查询先用最长 24 字节的前缀筛选，再连同终止符核对完整名字。前缀太短或不能有效区分请求时，改用完整名字分桶。少于 16 条记录的表直接扫描。索引只计入尚未命中的非空指针，最多 8 项时使用栈空间，超过 8 项时按每项 24 字节分配，分配失败则顺序匹配。

按地址打开镜像时只复制首条路径，常规路径使用栈空间，超过 `PATH_MAX` 时在锁外分配。路径和缓存分桶共使用约 12 KiB 的固定存储，64 位平台每条路径另增 16 字节。

### 真机查询对照

以下是相对 `de6aac8` 的耗时中位数，单位为微秒，箭头左侧为基线。每台设备分别运行两种架构的独立测试程序。符号表使用 `fixed` 数据，交替测 5 轮，路径交替测 31 轮。计时只涵盖合成数据上的查询和模拟打开，无法推算应用启动耗时。

| 设备与架构 | 单查命中 | 4 个全未命中 | 1,024 个全命中 | 4,096 次取首条路径并模拟打开 | 100 次全量快照 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 14 Pro · iOS 16.4.1 · arm64 | 56.9 → 44.0 | 345.7 → 100.5 | 269.7 → 136.7 | 355 → 136 | 4,431 → 4,313 |
| 14 Pro · iOS 16.4.1 · arm64e | 56.9 → 43.8 | 345.5 → 100.5 | 272.2 → 135.6 | 350 → 138 | 4,309 → 4,305 |
| 15 Pro Max · iOS 17.3.1 · arm64 | 52.5 → 33.8 | 295.5 → 84.4 | 227.7 → 108.3 | 341 → 145 | 4,128 → 4,045 |
| 15 Pro Max · iOS 17.3.1 · arm64e | 52.5 → 33.8 | 293.5 → 83.1 | 225.3 → 107.0 | 369 → 146 | 4,030 → 4,026 |

### 查询回归清单

在已配置 Xcode 命令行工具的 macOS 上，从仓库根目录运行下列命令。

| 目标 | 操作 | 预期结果 |
| --- | --- | --- |
| 逐字节匹配和稀疏请求 | `make -f scripts/host-tests.mk symbol-table` | 重名取首项，截断字符串不匹配，保留预填结果，索引分配失败时结果一致。 |
| 路径变动与镜像身份 | `make -f scripts/host-tests.mk image-paths` | 顺序与快照独立性保持不变，常规首条路径无需分配，超长路径能回退，移除或身份不符时返回空。 |
| 公共前缀和缓存查询 | `python3 scripts/bench-lookups.py de6aac8 --names prefix --table-runs 5` | 两个版本通过结果校验，输出各组中位数与相对倍数。 |
