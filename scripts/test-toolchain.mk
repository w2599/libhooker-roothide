# 在直接 make 单项测试时也检查工具链。配置相同则不更新依赖文件时间。
.DEFAULT_GOAL := all
CC := $(shell xcrun --sdk $(platform) --find clang)
CXX := $(shell xcrun --sdk $(platform) --find clang++)
toolchain := $(out)/toolchain
.PHONY: check-toolchain
$(toolchain): check-toolchain
	@set -eu; \
	test -d "$(SDK)" || { echo "找不到 SDK $(SDK)" >&2; exit 1; }; \
	version=$$("$(CC)" --version); \
	metadata=$$(stat -Lf '%i %m %z' "$(SDK)" "$(CC)" "$(CXX)"); \
	config=$$(printf '%s\n' "$(CC)" "$(CXX)" "$(SDK)" "$(SIGNER)" "$$version" "$$metadata"); \
	if [ ! -f "$@" ] || [ "$$(cat "$@")" != "$$config" ]; then \
	    mkdir -p "$(@D)"; \
	    printf '%s\n' "$$config" > "$@.$$$$" && mv "$@.$$$$" "$@"; \
	fi
