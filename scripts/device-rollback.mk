# 与发行库共享源码清单，按架构记录对象文件和传递依赖。
.DELETE_ON_ERROR:
include build-config.mk mk/core-sources.mk
out := worker/device-rollback
archs := arm64 arm64e
sources := $(LH_CORE_FILES) tests/device-rollback.c
rules := $(MAKEFILE_LIST) scripts/build-device-rollback.sh $(out)/toolchain
entitlements := tests/device-rollback.entitlements.plist
common = -arch $(arch) -isysroot "$(SDK)" -miphoneos-version-min=$(LH_IOS_MIN)
flags := -O2 -g -fblocks -fvisibility=hidden -DTHEOS -DLH_ROOTHIDE=1 \
         -Ilibhooker/include/apple -Ilibhooker/include -Ilibblackjack/include
objects = $(addprefix $(out)/$(1)/,$(addsuffix .o,$(sources)))
binaries := $(addprefix $(out)/DeviceRollback-,$(archs))
.PHONY: all
all: $(binaries)
	@printf '已生成 %s\n' $(binaries)

# 每个架构独立链接，只将对象文件传给链接器。
define architecture
$(out)/DeviceRollback-$(1): arch := $(1)
$(out)/DeviceRollback-$(1): $(call objects,$(1)) $(entitlements)
$(call objects,$(1)): $(out)/$(1)/%.o: % $(rules)
endef
$(foreach arch,$(archs),$(eval $(call architecture,$(arch))))

$(binaries):
	"$(CXX)" $(common) -O2 -g $(filter %.o,$^) -lobjc -Wl,-headerpad,0x4000 -o "$@"
	"$(SIGNER)" -S$(entitlements) "$@"

# 测试桩只在原有的两个编译单元内生效。
$(out)/%/libhooker/mem/writeMem-roothide.c.o: extra := -Ddlsym=LHTestDlsym
$(out)/%/libhooker/func/funcHook.c.o: extra := -Dmach_vm_map=LHTestMachVMMap
$(out)/%/libhooker/misc/misc.c.o: extra = $(LH_VERSION_FLAG)
all_objects := $(foreach arch,$(archs),$(call objects,$(arch)))
$(filter %/libhooker/misc/misc.c.o,$(all_objects)): control
$(all_objects):
	@mkdir -p "$(@D)"
	$(if $(filter %.cpp,$<),"$(CXX)" -std=c++11,"$(CC)" -std=gnu11) $(common) $(flags) $(extra) \
	    -MD -MP -c "$<" -o "$@"

-include $(all_objects:.o=.d)
