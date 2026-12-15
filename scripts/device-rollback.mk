# 与发行库共享源码清单，只对需要的编译单元设置测试选项。
include build-config.mk mk/core-sources.mk
SDK := $(THEOS)/sdks/iPhoneOS$(LH_IOS_SDK).sdk
out := worker/device-rollback
program := DeviceRollback
sources := $(LH_CORE_FILES) tests/device-rollback.c
flags := -O2 -g -fblocks -fvisibility=hidden -DTHEOS -DLH_ROOTHIDE=1 \
         -Ilibhooker/include/apple -Ilibhooker/include -Ilibblackjack/include
linker = $(CXX)
ldflags := -lobjc -Wl,-headerpad,0x4000
include scripts/device-tests.mk

# 测试桩只在原有的两个编译单元内生效。
$(out)/%/libhooker/mem/writeMem-roothide.c.o: extra := -Ddlsym=LHTestDlsym
$(out)/%/libhooker/func/funcHook.c.o: extra := -Dmach_vm_map=LHTestMachVMMap
$(out)/%/libhooker/misc/misc.c.o: extra = $(LH_VERSION_FLAG)
$(filter %/libhooker/misc/misc.c.o,$(all_objects)): control
