#!/bin/bash
# =============================================================================
#  VideoDiag 本地语法自检（在 WSL 下运行；不产出发布物）
#
#    wsl -d Ubuntu-22.04 -- bash /mnt/d/WorkBudy/iOS-Tweaks/VideoDiag/build.sh
#
#  正式构建一律走仓库 CI（Apple 工具链，硬规则 8）：
#    本 tweak 含自有 ObjC 类与捕获块，本地 clang19 缺 Apple 私有 PAC 代码生成，
#    产物不得装机。本脚本只验证 logos 预处理与 C/ObjC 语法能过。
# =============================================================================
set -u
export THEOS="$HOME/theos"
export PATH="$THEOS/bin:$PATH"
SRC=/mnt/d/WorkBudy/iOS-Tweaks/VideoDiag
DST="$HOME/videodiag_syntaxcheck"
TC19="$HOME/tc19/linux/iphone/bin"

die() { echo "!! $*"; exit 1; }
[ -x "$TC19/clang" ] || die "clang 19 工具链不存在（$TC19/clang）"

rm -rf "$DST"; mkdir -p "$DST"
cp -r "$SRC"/. "$DST"/
# Windows 侧编辑过的文件可能带 CRLF，统一转 LF（CRLF 是 deb 维护脚本 ENOENT 的老坑）
find "$DST" -type f \( -name "*.xm" -o -name "*.c" -o -name "*.plist" -o -name "*.sh" \
    -o -name "Makefile" -o -name "control" -o -name "postinst" -o -name "prerm" \) \
    -exec sed -i 's/\r$//' {} \; 2>/dev/null

cd "$DST" || die "无法进入 $DST"
make clean >/dev/null 2>&1 || true
rm -rf .theos packages

echo "=== 语法自检（clang19，只编不链不打包）==="
make -j4 \
    TARGET_CC="$TC19/clang" TARGET_CXX="$TC19/clang++" TARGET_LD="$TC19/clang++" \
    TARGET_CODESIGN="$TC19/ldid" 2>&1 | tee "$SRC/_syntaxcheck.log" | tail -40
RC=${PIPESTATUS[0]}
if [ "$RC" = "0" ]; then
    echo "OK: 语法自检通过（产物仅供检查，禁止装机；正式包走 CI）"
else
    die "语法自检失败 (rc=$RC)"
fi
