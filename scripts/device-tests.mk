# 双架构共用一个 make 任务队列，编译依赖与重签名依赖分开跟踪。
.DELETE_ON_ERROR:
platform := iphoneos
SIGNER := $(shell command -v ldid)
ifeq ($(SIGNER),)
$(error 找不到 ldid)
endif
include scripts/test-toolchain.mk
archs := arm64 arm64e
rules := $(MAKEFILE_LIST) $(toolchain)
entitlements := tests/device-rollback.entitlements.plist
common = -arch $(arch) -isysroot "$(SDK)" -miphoneos-version-min=$(LH_IOS_MIN)
objects = $(addprefix $(out)/$(1)/,$(addsuffix .o,$(sources)))
binaries := $(addprefix $(out)/$(program)-,$(archs))
.PHONY: all
all: $(binaries)
	@printf '已生成 %s\n' $(binaries)

# 每个架构独立链接，只将对象文件传给链接器。
define architecture
$(out)/$(program)-$(1) $(call objects,$(1)): arch := $(1)
$(out)/$(program)-$(1): $(call objects,$(1)) $(entitlements)
$(call objects,$(1)): $(out)/$(1)/%.o: % $(rules)
endef
$(foreach arch,$(archs),$(eval $(call architecture,$(arch))))

$(binaries):
	"$(linker)" $(common) -O2 -g $(filter %.o,$^) $(ldflags) -o "$@"
	"$(SIGNER)" -S$(entitlements) "$@"

all_objects := $(foreach arch,$(archs),$(call objects,$(arch)))
$(all_objects):
	@mkdir -p "$(@D)"
	$(if $(filter %.cpp,$<),"$(CXX)" -std=c++11,"$(CC)" -std=gnu11) $(common) $(flags) $(extra) \
	    -MD -MP -c "$<" -o "$@"

-include $(all_objects:.o=.d)
