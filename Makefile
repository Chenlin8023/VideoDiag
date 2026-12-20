# VideoDiag — 相册视频无法播放诊断
#
# 双实例：VideoDiag tweak（相册/微信/QQ 注入层）+ videodiagd（root 采样守护）。
# 微信/QQ 是 arm64、相册是 arm64e → 必须 FAT 双切片（EXPERIENCE §一 硬规则 3）。
# 含自有 ObjC 类与捕获块 → 按硬规则 8 走仓库 CI（Apple 工具链）构建；本地只做语法自检。

export ARCHS = arm64 arm64e
export TARGET = iphone:clang:latest:16.0

include $(THEOS)/makefiles/common.mk

TWEAK_NAME = VideoDiag
VideoDiag_FILES = VideoDiag.xm
VideoDiag_CFLAGS = -fobjc-arc -Wno-deprecated-declarations -Wno-error
VideoDiag_FRAMEWORKS = Foundation UIKit AVFoundation CoreMedia VideoToolbox Photos
VideoDiag_INSTALL_PATH = /Library/MobileSubstrate/DynamicLibraries

include $(THEOS_MAKE_PATH)/tweak.mk

TOOL_NAME = videodiagd
videodiagd_FILES = videodiagd.c
videodiagd_CFLAGS = -fblocks -Wno-error
videodiagd_FRAMEWORKS = CoreFoundation IOKit
videodiagd_INSTALL_PATH = /usr/libexec

include $(THEOS_MAKE_PATH)/tool.mk
