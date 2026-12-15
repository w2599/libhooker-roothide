# 在同一并行度限制下编译和运行独立的宿主用例。
.DELETE_ON_ERROR:
out := worker/host-tests
platform := macosx
SDK := $(shell xcrun --sdk "$(or $(SDKROOT),macosx)" --show-sdk-path)
include scripts/test-toolchain.mk
rules := $(MAKEFILE_LIST) scripts/test-host.sh $(toolchain)
flags := -isysroot "$(SDK)" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
         -DLH_ROOTHIDE -Ilibhooker/include/apple -Ilibhooker/include -Ilibhooker/dyld
ctests := jump-encoding thread-safety memory-backend hook-resources header-relay-mask \
          symbol-cache symbol-table symbol-resolution image-paths image-snapshots
binaries := $(addprefix $(out)/,$(ctests))
cpptests := shadow-memory page-bitmap
cppbinaries := $(addprefix $(out)/,$(cpptests))

.PHONY: all check
all: $(binaries) $(cppbinaries)

# 只复用编译结果，每次检查都运行所有测试和额外模式。
tests := $(ctests) $(cpptests)
modes := legacy partial-patch partial-protect unavailable
widths := narrow wide
.PHONY: $(tests) $(modes) $(widths)
check: $(tests) $(modes) $(widths)
$(tests): %: $(out)/%
	$<
$(modes): $(out)/memory-backend
	$< $@
$(widths): $(out)/symbol-cache
	$< $@ ordered
	$< $@ shuffled
	$< $@ shuffled --no-index-memory

$(out)/jump-encoding: $(out)/libhooker/func/entry-window.c.o
$(out)/thread-safety: $(out)/libhooker/mem/threadSafety.c.o
$(out)/symbol-cache $(out)/symbol-resolution: $(out)/libhooker/dyld/macho-symbols.c.o

$(binaries): $(out)/%: $(out)/tests/%.c.o
	"$(CC)" $(flags) $^ -o $@

$(out)/shadow-memory: $(out)/libhooker/mem/shadowMem.cpp.o $(out)/libhooker/mem/shadowMem.c.o

$(cppbinaries): $(out)/%: $(out)/tests/%.cpp.o
	"$(CXX)" $(flags) $^ -o $@

# 记录实际包含的头文件与内嵌 C 文件，构建规则发生变化时也重新编译。
$(out)/%.c.o: %.c $(rules)
	@mkdir -p $(@D)
	"$(CC)" $(flags) -MD -MP -c $< -o $@

$(out)/%.cpp.o: %.cpp $(rules)
	@mkdir -p $(@D)
	"$(CXX)" -std=c++11 $(flags) -MD -MP -c $< -o $@

-include $(wildcard $(out)/tests/*.d $(out)/libhooker/*/*.d)
