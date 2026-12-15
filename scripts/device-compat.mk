# 兼容性测试需要 Xcode 的完整设备 SDK，不依赖 Theos。
include build-config.mk
SDK := $(shell xcrun --sdk iphoneos --show-sdk-path)
out := worker/device-compat
program := DeviceCompat
sources := tests/device-roothide-compat.c
flags := -O2 -g -Ilibhooker/include
linker = $(CC)
include scripts/device-tests.mk
