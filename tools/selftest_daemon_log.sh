#!/bin/bash
# =============================================================================
#  VideoDiag 守护「日志核心」宿主自测 —— 在 WSL/Linux 上跑：
#
#    bash /mnt/d/WorkBudy/iOS-Tweaks/VideoDiag/tools/selftest_daemon_log.sh
#
#  守护本体只能在 iOS 上运行；这里把 vd_open_logfile / vd_emit / vd_log / 重建回放 /
#  环形缓冲这几段从 videodiagd.c 原样切出来（awk 按标记取行，不是副本），在 Linux 上编译运行。
#
#  背景：build.9 的 vd_emit 抱着非递归日志锁调 vd_log，sampler.log 一缺失守护就永久冻结
#  （实机 5 天零产出）。编译检查抓不到这种逻辑死锁，所以把出事的路径做成可重复的测试：
#    新代码 + 递归锁（生产形态）        → 必须全部通过
#    新代码 + 非递归锁（最严苛）        → 必须全部通过：证明锁内已无任何递归加锁
#    旧代码（HEAD 版本，能取到才跑）    → 预期卡死超时：复现事故
#  退出码 0 = 新代码全部通过（旧代码的结果只作对照）。
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="${1:-$(cd "$HERE/.." && pwd)}"
OLD="${2:-}"
CC="$(command -v gcc || command -v cc || command -v clang)"
[ -n "$CC" ] || { echo "!! 没有可用的 C 编译器（gcc/cc/clang）"; exit 2; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vdselftest.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# 切片 1：工具函数 + 日志核心（vd_mkdir_p … vd_log），止于「启动诊断行」注释之前；
# 切片 2：vd_body_has_tag 的定义（在 vd_emit 之后才定义）。
slice() {   # $1=源文件：日志核心 + vd_body_has_tag
    awk '/^static int vd_mkdir_p\(const char \*path\) \{/{f=1} /^\/\/ 启动诊断行/{f=0} f' "$1" > "$WORK/vd_logslice.inc"
    awk '/^static int vd_body_has_tag\(const char \*line, const char \*tag\) \{/{f=1} f{print} f&&/^}/{exit}' "$1" >> "$WORK/vd_logslice.inc"
    grep -q 'vd_emit' "$WORK/vd_logslice.inc" && grep -q 'vd_body_has_tag' "$WORK/vd_logslice.inc" \
        || { echo "!! 切片失败：$1 里没找到日志核心的标记行"; return 1; }
}

# 聚合段：从「4) 容器日志聚合」到「4b) tweak 侧通知」之前（含 fd 扫描）
agg_slice() {
    awk '/4\) 容器日志聚合/{f=1} /4b\) tweak 侧/{f=0} f' "$1" > "$WORK/vd_aggslice.inc"
    grep -q 'vd_aggregate_logs' "$WORK/vd_aggslice.inc" && grep -q 'vd_fd_scan_pid' "$WORK/vd_aggslice.inc" \
        || { echo "!! 切片失败：$1 里没找到聚合段的标记行"; return 1; }
}

build() {   # $1=源文件 $2=输出名 [$3=额外编译参数]
    slice "$1" || return 1
    cp "$HERE/vd_selftest_log.c" "$WORK/" || return 1
    ( cd "$WORK" && "$CC" -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result \
        -Wno-format-truncation ${3:-} -pthread -o "$WORK/$2" vd_selftest_log.c 2>&1 )
}

build_agg() {   # $1=源文件 $2=输出名 [$3=额外编译参数]
    slice "$1" || return 1
    agg_slice "$1" || return 1
    cp "$HERE/vd_selftest_agg.c" "$WORK/" || return 1
    ( cd "$WORK" && "$CC" -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-result \
        -Wno-format-truncation ${3:-} -pthread -o "$WORK/$2" vd_selftest_agg.c 2>&1 )
}

run() {     # $1=可执行 $2=超时秒 其余=传给被测程序的参数（最后统一追加工作目录）→ 退出码
    local exe="$1" tmo="$2"
    shift 2
    timeout "$tmo" "$WORK/$exe" "$@" "$WORK/run.$$.$RANDOM" 2>&1
}

echo "=== 源文件：$REPO/videodiagd.c ==="
build "$REPO/videodiagd.c" vd_selftest_new || { echo "!! 新代码编译失败"; exit 1; }
rc_all=0

echo; echo "### [A] 新代码 + 递归锁（生产形态）"
run vd_selftest_new 60 1 1; rc=$?
[ "$rc" = 0 ] || { echo "!! [A] 未通过（rc=$rc，124=卡死超时）"; rc_all=1; }

echo; echo "### [B] 新代码 + 非递归锁（最严苛：锁内只要有递归加锁就会卡死）"
run vd_selftest_new 60 0 1; rc=$?
[ "$rc" = 0 ] || { echo "!! [B] 未通过（rc=$rc，124=卡死超时）"; rc_all=1; }

echo; echo "### [D] 新代码：日志聚合 + fd 扫描（模拟容器目录 / 模拟 proc_pidinfo 返回）"
if build_agg "$REPO/videodiagd.c" vd_selftest_agg; then
    run vd_selftest_agg 60; rc=$?
    [ "$rc" = 0 ] || { echo "!! [D] 未通过（rc=$rc，124=卡死超时）"; rc_all=1; }
else
    echo "!! [D] 编译失败"; rc_all=1
fi

# ThreadSanitizer：有就用它再跑一遍并发段（只报告，不作为通过条件——守护里主循环与通知线程之间
# 有几处早就存在的无害整数竞争，不归这次改动管）。WSL2 上内核内存映射随机化偏高时 TSan 起不来
# （FATAL: unexpected memory mapping，退出码同样是 66），用 setarch -R 关掉 ASLR 再试；仍不行就跳过。
if echo 'int main(void){return 0;}' > "$WORK/ts.c" && "$CC" -fsanitize=thread -o "$WORK/ts" "$WORK/ts.c" 2>/dev/null; then
    echo; echo "### [E] ThreadSanitizer 复跑 [D]（数据竞争报告）"
    TPRE=""
    "$WORK/ts" >/dev/null 2>&1 || { command -v setarch >/dev/null 2>&1 && TPRE="setarch $(uname -m) -R"; }
    if build_agg "$REPO/videodiagd.c" vd_selftest_agg_tsan "-fsanitize=thread"; then
        timeout 120 $TPRE "$WORK/vd_selftest_agg_tsan" "$WORK/run.$$.$RANDOM" > "$WORK/tsan.out" 2>&1; rc=$?
        if grep -q "FATAL: ThreadSanitizer" "$WORK/tsan.out"; then
            echo "    ThreadSanitizer 在本机跑不起来（$(grep -m1 -o 'FATAL: ThreadSanitizer.*' "$WORK/tsan.out" | cut -c1-80)），跳过"
        else
            races=$(grep -c "WARNING: ThreadSanitizer" "$WORK/tsan.out" || true)
            grep -E "^  (ok|FAIL)|^== " "$WORK/tsan.out"
            echo "    ThreadSanitizer 报告 $races 条（rc=$rc）"
            [ "$races" = 0 ] || grep -A14 "WARNING: ThreadSanitizer" "$WORK/tsan.out" | head -80
        fi
    fi
else
    echo; echo "### [E] ThreadSanitizer 不可用，跳过"
fi

if [ -z "$OLD" ]; then
    if git -C "$REPO" rev-parse --git-dir >/dev/null 2>&1; then
        OLD="$WORK/videodiagd_old.c"
        git -C "$REPO" show HEAD:videodiagd.c > "$OLD" 2>/dev/null || OLD=""
    fi
fi
if [ -n "$OLD" ] && [ -s "$OLD" ] && ! cmp -s "$OLD" "$REPO/videodiagd.c"; then
    echo; echo "### [C] 旧代码对照（$(basename "$OLD")）：预期卡死超时"
    if build "$OLD" vd_selftest_old; then
        run vd_selftest_old 20 0 0; rc=$?
        case "$rc" in
            124) echo "    旧代码卡死超时 —— 事故已复现（sampler.log 缺失时第一条日志就冻结）" ;;
            *)   echo "    旧代码 rc=$rc（未卡死；若是非 0 说明断言失败，同样不符合预期行为）" ;;
        esac
    else
        echo "    旧代码无法编译，跳过对照"
    fi
else
    echo; echo "### [C] 旧代码对照：没有可用的旧版源文件，跳过"
fi

echo
if [ "$rc_all" = 0 ]; then echo "SELFTEST PASS：新代码日志核心 + 聚合/fd 扫描全部通过"; else echo "SELFTEST FAILED"; fi
exit $rc_all
