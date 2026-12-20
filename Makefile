# VideoDiag — 相册视频无法播放诊断
#
# 双实例：VideoDiag tweak（相册/微信注入层）+ videodiagd（root 采样守护）。
# 微信是 arm64、相册是 arm64e → 必须 FAT 双切片（EXPERIENCE §一 硬规则 3）。
# 含自有 ObjC 类与捕获块 → 按硬规则 8 走仓库 CI（Apple 工具链）构建；本地只做语法自检。

export ARCHS = arm64 arm64e
export TARGET = iphone:clang:latest:16.0

# 构建标识写进二进制：容器日志头/守护 stdout 都带版本行，实机证据要对得上产物
VD_BUILD ?= local

include $(THEOS)/makefiles/common.mk

TWEAK_NAME = VideoDiag
VideoDiag_FILES = VideoDiag.xm
VideoDiag_CFLAGS = -fobjc-arc -Wno-deprecated-declarations -Wno-error -DVD_BUILD='"$(VD_BUILD)"'
VideoDiag_FRAMEWORKS = Foundation UIKit AVFoundation CoreMedia VideoToolbox Photos
# roothide 原生包必须链接 roothide 版 substrate stub（install-name =
# @loader_path/.jbroot/usr/lib/libsubstrate.dylib），与 LSTimeSeconds / CallAssistPortLeak 同形。
# build.1~6 漏了这一行：theos 默认链接产出绝对路径依赖
# /Frameworks/CydiaSubstrate.framework/CydiaSubstrate，设备上不存在 → dyld 拒载，
# 注入层从未进入相册（实机 sampler.log：相册运行 2h14m 零上报）。
VideoDiag_LDFLAGS = -L$(THEOS_PROJECT_DIR) -lsubstrate_roothide
VideoDiag_INSTALL_PATH = /Library/MobileSubstrate/DynamicLibraries

include $(THEOS_MAKE_PATH)/tweak.mk

TOOL_NAME = videodiagd
videodiagd_FILES = videodiagd.c
videodiagd_CFLAGS = -fblocks -Wno-error -DVD_BUILD='"$(VD_BUILD)"'
videodiagd_FRAMEWORKS = CoreFoundation IOKit
# RootHide：jbroot 二进制默认带沙盒运行，守护进程必须签免沙盒 entitlements 才能写
# /var/mobile 与读其他进程信息（RootHide Developer/entitlements.md）
videodiagd_CODESIGN_FLAGS = -S$(THEOS_PROJECT_DIR)/videodiagd.entitlements
videodiagd_INSTALL_PATH = /usr/libexec

include $(THEOS_MAKE_PATH)/tool.mk
