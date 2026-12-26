// =============================================================================
//  videodiagd.c — 相册视频诊断 root 采样守护（LaunchDaemon, root, KeepAlive）
//
//  职责（全部只读观察 + 写自己的日志目录）：
//   1. 每 30s 采样媒体相关进程：PID（跳变=崩溃重启）、fd 数、phys footprint；
//   2. 每 300s 读 IOKit IOKitDiagnostics：硬件解码/编码 UserClient 实例数
//      （AppleAVD=解码 kext，AppleAVE2=编码 kext；H11ANEIn 是 NPU，别混）；
//   3. 每 30s 扫 CrashReporter：媒体守护进程/微信/JetsamEvent 新 .ips 即记事件；
//   4. 每 300s 聚合宿主进程容器里的 VideoDiag.log 到统一目录（Filza 取数通道）；
//      扫描容器之外，再读注入宿主进程的文件描述符表，直接找出它实际打开的日志文件路径；
//   5. notify(com.chenlin8023.videodiag.snapshot) 或 trigger 文件 → 立即出快照
//      （附带各注入层日志尾部 + 守护自身最近日志）；
//   6. 看门狗：主循环 15 分钟不推进 = 卡死 → abort，由 launchd KeepAlive 拉起并留下线程栈。
//
//  自描述（build.1 教训：RootHide 上"日志目录只有两个空的 launchd 文件"无从判读）：
//   - 启动即打印 pid/uid/可执行路径/工作目录 + 三个候选基址的探测结果；
//   - 这些诊断行进 os_log，并在日志目录确定后回放进 sampler.log
//     （build.5 实机：launchd 把 stdout 文件落到 jbroot 内部路径，Filza 取不出，
//       所以不再依赖 launchd 的 StandardOutPath，plist 里已去掉该键）；
//   - 不调用任何 shell（jbroot 语境下 /bin/sh 未必可见）。
// =============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <dispatch/dispatch.h>
#include <notify.h>
#include <os/log.h>
#include <mach-o/dyld.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOKitKeys.h>

// libSystem 导出但 Theos SDK 无 libproc.h，手动声明（xnu bsd/sys/proc_info.c 契约）
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
extern int proc_pid_rusage(int pid, int flavor, void *buffer);
#ifndef PROC_PIDLISTFDS
#define PROC_PIDLISTFDS 1
#endif
// 两个 flavor 命名空间编号不同：proc_pidfdinfo 的 PROC_PIDFDVNODEPATHINFO=2
// （proc_pidinfo 的 3 是 PROC_PIDTBSDINFO，不是 fd 路径——build.11 用错，npath 恒 0）
#ifndef PROC_PIDFDVNODEPATHINFO
#define PROC_PIDFDVNODEPATHINFO 2
#endif
// proc_fdinfo.proc_fdtype：1=vnode（普通文件）、2=socket……0 是已废弃的 ATALK（build.11 误当 vnode）
#ifndef PROX_FDTYPE_VNODE
#define PROX_FDTYPE_VNODE 1
#endif

#define VD_STR2(x) #x
#define VD_STR(x) VD_STR2(x)
#ifndef VD_BUILD
#define VD_BUILD local
#endif

#define VD_NOTIFY_NAME "com.chenlin8023.videodiag.snapshot"
#define VD_NOTIF_LOADED "com.chenlin8023.videodiag.loaded"
#define VD_NOTIF_HB     "com.chenlin8023.videodiag.hb"
#define VD_SAMPLE_SEC  30
#define VD_IOKIT_SEC   60
#define VD_CRASH_SEC   30
#define VD_AGG_SEC     300
#define VD_ROTATE_BYTES (2 * 1024 * 1024)
#define VD_ROTATE_KEEP  (1024 * 1024)
#define VD_HIST        120
#define VD_MAX_BASES   6
#define VD_RING        400            // 内存里保留的最近日志行数（快照 / 文件重建回放用）
#define VD_RING_LINE   768
#define VD_WATCHDOG_SEC 900           // 主循环这么久（休眠不计的时钟）不推进 = 卡死
#define VD_WATCHDOG_MAX 3             // 24 小时内最多 abort 这么多次（防必现卡死刷崩溃报告）
#define VD_FDVI_BUF    (16 * 1024)    // proc_pidfdinfo(PROC_PIDFDVNODEPATHINFO) 缓冲区（结构体 2~4KB，留余量）
#define VD_TAIL_BYTES  (12 * 1024)    // 快照里每份注入层日志附带的尾部长度

struct basedir {
    char base[420];      // 探测时用的基址字符串
    char real[1024];     // realpath 结果（被映射过的路径在这里露出真身）
    char logdir[640];    // <base>/Library/Logs/VideoDiag
    int apps;            // <base>/Containers/Data/Application 下条目数
    FILE *fp;            // sampler.log
};

static struct basedir g_bases[VD_MAX_BASES];
static int g_nbase = 0;
static char g_mobile[512] = "/var/mobile";   // 选定的真实基址（容器/CrashReporter 用）
// 两把锁都是递归锁（main() 最先初始化）。build.9 实机事故：vd_emit 抱着非递归的日志锁调 vd_log，
// 同一线程再次加锁 → 永久睡死且不放锁，守护冻结 5 天零产出。现在锁内不再记日志，递归属性只做兜底。
static pthread_mutex_t g_log_mutex;
static pthread_mutex_t g_agg_mutex;   // 聚合源表 g_offsets：主循环与快照线程都会访问
static volatile int g_run = 1;

// ------------------------------------------------------------------ 观察名单

// 进程名取自 proc_name（= p_comm，最多 16 字符），按前 16 字符不区分大小写匹配；
// 同一进程只允许被第一个命中的观察名认领（build.5 实机：mobileslideshow / MobileSlideShow
// 两个写法同时命中相册，采样行成对重复，且 name 字段从未赋值，全表打印 (null)）。
static const char *g_watch[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "MobileSlideShow",
    "WeChat", "SpringBoard", "CallAudioService",
    "CallAssistTool", "backboardd", "photoanalysisd", "mediaanalysisd",
    "containermanagerd", "extensiond"
};
#define NWATCH ((int)(sizeof(g_watch) / sizeof(g_watch[0])))

// 注入层目标宿主：这些进程在运行却收不到 [tweak] LOADED / 心跳，就是注入没有发生
static const char *g_inject_hosts[] = { "MobileSlideShow", "WeChat", NULL };

static const char *g_crash_interest[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "mobileslideshow",
    "MobileSlideShow", "Photos", "PHPicker", "WeChat", "JetsamEvent", "backboardd",
    "SpringBoard", "extensiond", "CallAudioService", "sandboxd", "kernel", "videodiagd"
};
#define NCINTEREST ((int)(sizeof(g_crash_interest) / sizeof(g_crash_interest[0])))

struct sample { long ts; int pid; int fds; double fp_mb; };
struct watched {
    const char *name;
    int last_pid;   // 0=从未见到  -1=已知不在  >0=上次见到的 pid
    double seen_since;   // 当前 pid 首次被采到的单调时刻（注入检查的宽限期起点）
    int report_pid;    // 最近一次上报 LOADED/心跳的 pid（0=从未）
    int warned_pid;    // 已提示过"运行中但未上报"的 pid
    int hist_n;
    struct sample hist[VD_HIST];
};
static struct watched g_w[NWATCH];
static int g_dup_logged[NWATCH];   // 同名多实例提示（每个观察名只记一次）
static long g_last_crash_scan = 0;

// ------------------------------------------------------------------ 工具

static double vd_mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double vd_uptime(void) {
    struct timeval boot;
    size_t sz = sizeof(boot);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boot, &sz, NULL, 0) != 0) return -1;
    return (double)time(NULL) - (double)boot.tv_sec;
}

static int vd_mkdir_p(const char *path) {
    char tmp[768];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return -1;
    if (tmp[len - 1] == '/') tmp[len - 1] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { *p = '/'; return -1; }
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int vd_count_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (e->d_name[0] != '.') n++;
    closedir(d);
    return n;
}

static void vd_init_recursive(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

static int vd_body_has_tag(const char *line, const char *tag);   // 定义在路径自描述一节之前

static void vd_open_logfile(struct basedir *b) {
    char path[768];
    snprintf(path, sizeof(path), "%s/sampler.log", b->logdir);
    if (b->fp) { fclose(b->fp); b->fp = NULL; }
    // 目录被整个删掉也能重建；建出来的目录归还给 mobile，Filza 才进得去、删得掉
    if (vd_mkdir_p(b->logdir) == 0) chown(b->logdir, 501, 501);
    // 超限则裁剪留尾部
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > VD_ROTATE_BYTES) {
        FILE *in = fopen(path, "rb");
        if (in) {
            fseek(in, st.st_size - VD_ROTATE_KEEP, SEEK_SET);
            char *buf = (char *)malloc((size_t)VD_ROTATE_KEEP);
            size_t n = buf ? fread(buf, 1, (size_t)VD_ROTATE_KEEP, in) : 0;
            fclose(in);
            FILE *out = fopen(path, "w");
            if (out) {
                fputs("[rotate] trimmed to last 1MiB\n", out);
                if (n) fwrite(buf, 1, n, out);
                fclose(out);
            }
            free(buf);
        }
    }
    b->fp = fopen(path, "a");
    if (b->fp) { chmod(path, 0644); chown(path, 501, 501); }   // Filza 可读可取
}

// 内存环形缓冲：最近 VD_RING 行日志。sampler.log 被删/没生成时，快照里仍有守护的近期上下文，
// 文件重建时也回放进去。
static char g_ring[VD_RING][VD_RING_LINE];
static int g_ring_n = 0, g_ring_head = 0;   // head = 下一个写入位置

static void vd_ring_push(const char *line) {   // 调用方持 g_log_mutex
    snprintf(g_ring[g_ring_head], VD_RING_LINE, "%s", line);
    g_ring_head = (g_ring_head + 1) % VD_RING;
    if (g_ring_n < VD_RING) g_ring_n++;
}

// stdout + os_log，不碰日志文件、不加锁（重建提示、看门狗用）
static void vd_note(const char *msg) {
    fputs(msg, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    os_log(OS_LOG_DEFAULT, "videodiagd %{public}s", msg);
}

// sampler.log 还是不是我们打开的那个文件。Filza 删掉文件后句柄仍指向已 unlink 的 inode，
// 守护会一直往"不存在的文件"里写（build.8 实机）。按设备号 + inode 比对，删除/替换都算没了。
// 调用方保证 b->fp 非空、且持 g_log_mutex。
static int vd_logfile_gone(struct basedir *b) {
    char path[768];
    snprintf(path, sizeof(path), "%s/sampler.log", b->logdir);
    struct stat onDisk, held;
    if (stat(path, &onDisk) != 0) return 1;
    if (fstat(fileno(b->fp), &held) != 0) return 1;
    return !(onDisk.st_dev == held.st_dev && onDisk.st_ino == held.st_ino);
}

// 文件重建后把环形缓冲回放进去：新文件不是从零开始，删文件之前的上下文还在
// （调用方持 g_log_mutex；只写这个文件，不再产生新日志行）
static void vd_logfile_replay(struct basedir *b) {
    if (!b->fp || g_ring_n == 0) return;
    fprintf(b->fp, "[%ld up=%.1f] [log] sampler.log 此前不在磁盘上（被删除/替换）。以下是内存里保留的最近 %d 行：\n",
        (long)time(NULL), vd_uptime(), g_ring_n);
    for (int i = 0; i < g_ring_n; i++)
        fprintf(b->fp, "%s\n", g_ring[(g_ring_head - g_ring_n + i + VD_RING) % VD_RING]);
    fprintf(b->fp, "[%ld up=%.1f] [log] 回放结束，以下恢复实时输出\n", (long)time(NULL), vd_uptime());
    fflush(b->fp);
}

static long g_emit_count = 0;

static void vd_emit(const char *line) {
    // stdout 只回显非高频行（[sample] 已限频；行首是 "[ts up=..]"，要看行体）
    if (!vd_body_has_tag(line, "[sample]")) { fputs(line, stdout); fputc('\n', stdout); fflush(stdout); }
    os_log(OS_LOG_DEFAULT, "videodiagd %{public}s", line);
    // build.9 的致命缺陷：锁内发现 sampler.log 没了就调 vd_log("…重建…")，而 vd_log → vd_emit 要再拿
    // 同一把非递归锁 → 当前线程抱着锁永久睡死，其余线程写日志全部跟着挂。sampler.log 只要不存在，
    // 守护一启动在 hello 行就冻结：不采样、不聚合，只剩快照的前半段能写出来。
    // 规矩：锁内只写文件，任何日志一律出了锁再记。
    int rebuilt = 0;
    pthread_mutex_lock(&g_log_mutex);
    g_emit_count++;
    for (int i = 0; i < g_nbase; i++) {
        struct basedir *b = &g_bases[i];
        // 每条输出都核对文件还在不在（比对 inode）：被 Filza 删除/替换就立即重建
        int was_open = (b->fp != NULL);
        if (!b->fp || vd_logfile_gone(b)) {
            vd_open_logfile(b);
            if (b->fp && was_open) { vd_logfile_replay(b); rebuilt++; }
        }
        if (!b->fp) continue;
        fseek(b->fp, 0, SEEK_END);
        if (ftell(b->fp) > VD_ROTATE_BYTES) {
            vd_open_logfile(b);   // 重开时执行裁剪
            if (!b->fp) continue;
            fseek(b->fp, 0, SEEK_END);
        }
        fprintf(b->fp, "%s\n", line);
        fflush(b->fp);
    }
    // 当前行最后才入缓冲：重建时回放的是"这一行之前"的最近 400 行，当前行随后只写一次
    int kept = g_ring_n;
    vd_ring_push(line);
    pthread_mutex_unlock(&g_log_mutex);
    if (rebuilt) {
        char msg[300];
        snprintf(msg, sizeof(msg), "[log] sampler.log 不在磁盘上（被删除/替换），已重建并回放内存里保留的最近 %d 行",
            kept);
        vd_note(msg);
    }
}

static void vd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vd_log(const char *fmt, ...) {
    char body[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(body, sizeof(body), fmt, a);
    va_end(a);
    char line[2304];
    snprintf(line, sizeof(line), "[%ld up=%.1f] %s", (long)time(NULL), vd_uptime(), body);
    vd_emit(line);
}

// 启动诊断行：stdout + os_log 双写，并攒进缓冲；找到可写目录后回放进 sampler.log
// （build.5 实机：launchd 把 stdout 文件落在 jbroot 内部路径，Filza 取不出；
//   sampler.log 才是稳定通道，所以 [path] 等诊断行必须也进 sampler.log）。
static char g_diag_buf[8192];
static size_t g_diag_len;

static void vd_diag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vd_diag(const char *fmt, ...) {
    char buf[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    os_log(OS_LOG_DEFAULT, "videodiagd %{public}s", buf);
    size_t len = strlen(buf);
    if (g_diag_len + len + 1 < sizeof(g_diag_buf)) {
        memcpy(g_diag_buf + g_diag_len, buf, len);
        g_diag_len += len;
        g_diag_buf[g_diag_len++] = '\n';
    }
}

// 行体（跳过开头的 "[ts up=..]"）是否以 tag 开头
static int vd_body_has_tag(const char *line, const char *tag) {
    const char *p = strchr(line, ']');
    if (!p) return 0;
    p++;
    while (*p == ' ') p++;
    return strncmp(p, tag, strlen(tag)) == 0;
}

// ------------------------------------------------------------- 路径自描述

static void vd_discover_paths(void) {
    // 顺序即优先级：/private/var/mobile 是真实规范路径（前缀式映射可能只改写了 /var/mobile），
    // /rootfs/var/mobile 是 RootHide 给 jbroot 语境留的真实根入口，最后才是裸 /var/mobile。
    const char *cands[] = { "/private/var/mobile", "/rootfs/var/mobile", "/var/mobile", NULL };
    for (int c = 0; cands[c]; c++) {
        const char *base = cands[c];
        struct stat st;
        char real[1024];
        real[0] = 0;
        if (stat(base, &st) != 0 || !S_ISDIR(st.st_mode)) {
            vd_diag("[path] base=%s stat=FAIL errno=%d", base, errno);
            continue;
        }
        if (!realpath(base, real)) snprintf(real, sizeof(real), "(realpath failed errno=%d)", errno);
        char apps[640];
        snprintf(apps, sizeof(apps), "%s/Containers/Data/Application", base);
        int napps = vd_count_dir(apps);
        int apps_err = (napps < 0) ? errno : 0;
        char logdir[680];
        snprintf(logdir, sizeof(logdir), "%s/Library/Logs/VideoDiag", base);
        int mk = vd_mkdir_p(logdir);
        int mk_err = (mk != 0) ? errno : 0;
        char probe[800];
        snprintf(probe, sizeof(probe), "%s/.write-probe", logdir);
        errno = 0;
        FILE *pf = fopen(probe, "w");
        int werr = errno;
        int wr = (pf != NULL);
        if (pf) { fclose(pf); unlink(probe); }
        // errno 释义：1=EPERM（沙盒拒绝的典型值）13=EACCES 2=ENOENT 30=EROFS
        vd_diag("[path] base=%s realpath=%s appContainers=%d(errno=%d) mkdir=%d(errno=%d) writable=%d(errno=%d)",
            base, real, napps, apps_err, mk, mk_err, wr, werr);
        if (!wr) continue;
        int dup = 0;
        for (int i = 0; i < g_nbase; i++)
            if (strcmp(g_bases[i].real, real) == 0) dup = 1;
        if (dup || g_nbase >= VD_MAX_BASES) continue;
        struct basedir *b = &g_bases[g_nbase++];
        snprintf(b->base, sizeof(b->base), "%s", base);
        snprintf(b->real, sizeof(b->real), "%s", real);
        snprintf(b->logdir, sizeof(b->logdir), "%s", logdir);
        b->apps = napps;
        b->fp = NULL;
    }
    const char *chosen = NULL;
    for (int i = 0; i < g_nbase; i++)
        if (g_bases[i].apps > 0) { chosen = g_bases[i].base; break; }
    if (!chosen && g_nbase > 0) chosen = g_bases[0].base;
    if (chosen) snprintf(g_mobile, sizeof(g_mobile), "%s", chosen);
    vd_diag("[path] chosen mobile base = %s (%d writable log dir(s))", g_mobile, g_nbase);
    for (int i = 0; i < g_nbase; i++) vd_diag("[path]   logdir[%d] = %s", i, g_bases[i].logdir);
    fflush(stdout);
}

// ------------------------------------------------------------ 1) 进程采样

static void vd_count_fds(int pid, int *fds) {
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    // struct proc_fdinfo = { int32 proc_fd; uint32 proc_fdtype; } = 8 字节
    *fds = (bytes > 0) ? bytes / 8 : -1;
}

static int vd_is_inject_host(int w) {
    for (int i = 0; g_inject_hosts[i]; i++)
        if (strcmp(g_watch[w], g_inject_hosts[i]) == 0) return 1;
    return 0;
}

static void vd_sample_procs(int loop) {
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) { vd_log("[sample] proc_listallpids failed=%d", n); return; }
    n += 16;
    int *pids = (int *)malloc((size_t)n * sizeof(int));
    if (!pids) return;
    int cnt = proc_listallpids(pids, n * (int)sizeof(int));
    if (cnt <= 0) { free(pids); return; }

    int found[NWATCH];
    memset(found, 0, sizeof(found));
    int claimed[NWATCH];
    memset(claimed, 0, sizeof(claimed));
    double now = vd_mono();
    for (int i = 0; i < cnt; i++) {
        int pid = pids[i];
        if (pid <= 0) continue;
        char name[128];
        if (proc_name(pid, name, sizeof(name)) <= 0) continue;
        int hit = -1;
        for (int w = 0; w < NWATCH; w++)
            if (strncasecmp(name, g_watch[w], 16) == 0) { hit = w; break; }
        if (hit < 0) continue;
        int w = hit;
        if (claimed[w]) {
            // 同名多实例（build.8 实机：containermanagerd 有两个常驻进程 56715/56782）。
            // 一轮只认领第一个命中的 pid，否则两个 pid 交替"认领"互相刷 RESTART。
            if (!g_dup_logged[w]) {
                g_dup_logged[w] = 1;
                vd_log("[sample] %s 同名多实例：pid=%d 与已采样 pid 并存（只采样序号小的）",
                    g_watch[w], pid);
            }
            continue;
        }
        claimed[w] = 1;
        found[w] = 1;
        struct watched *ws = &g_w[w];
        int fds = -1;
        double fp = -1;
        vd_count_fds(pid, &fds);
        struct rusage_info_v4 ru;
        memset(&ru, 0, sizeof(ru));
        if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (void *)&ru) == 0)
            fp = (double)ru.ri_phys_footprint / 1048576.0;
        int changed = (ws->last_pid != pid);
        if (changed) { ws->hist_n = 0; ws->seen_since = now; }
        if (ws->last_pid > 0 && changed)
            vd_log("[RESTART] %s pid %d -> %d （崩溃重启/被杀/空闲退出，结合 CrashReporter 判读）",
                ws->name, ws->last_pid, pid);
        else if (ws->last_pid <= 0 && changed)
            vd_log("[sample] %s 出现 pid=%d（此前不在运行）", ws->name, pid);
        ws->last_pid = pid;
        struct sample *s = &ws->hist[ws->hist_n % VD_HIST];
        s->ts = (long)time(NULL);
        s->pid = pid;
        s->fds = fds;
        s->fp_mb = fp;
        ws->hist_n++;
        // 常规采样行每 10 轮（5 分钟）记一条；PID 刚变化那一轮必记。历史值始终进快照。
        if (changed || loop % 10 == 0)
            vd_log("[sample] %-18s pid=%-6d fds=%-6d fp=%.0fMB", ws->name, pid, fds, fp);
        // 注入检查：目标宿主已运行 90s（心跳 60s 一发）而注入层从未为这个 pid 上报
        if (vd_is_inject_host(w) && ws->report_pid != pid && ws->warned_pid != pid &&
            now - ws->seen_since >= 90.0) {
            ws->warned_pid = pid;
            vd_log("[inject] %s pid=%d 已运行 %.0fs，注入层未上报 —— tweak 没进这个进程。%s",
                ws->name, pid, now - ws->seen_since,
                (strcmp(g_watch[w], "WeChat") == 0 ?
                 "微信：RootHide Bootstrap → App List 打开微信的注入开关后彻底退出微信重开。" :
                 "相册是系统 App 本应默认注入：检查 Bootstrap App List 里相册是否被关。"));
        }
    }
    free(pids);
    for (int w = 0; w < NWATCH; w++) {
        struct watched *ws = &g_w[w];
        if (found[w] || ws->last_pid < 0) continue;   // -1 = 已知不在，不刷屏
        if (ws->last_pid > 0)
            vd_log("[sample] %s pid=%d 消失（进程退出且本轮回采未见重启）", ws->name, ws->last_pid);
        else
            vd_log("[sample] %s not-running（观察名单内，当前不在运行）", ws->name);
        ws->last_pid = -1;
    }
}

// ------------------------------------------------------------ 2) IOKit 计数

static long g_iokit_beat = 0;

static void vd_iokit_counts(void) {
    // theos vendor IOKitLib：IORegistryGetRootEntry(masterPort) 单参直接返回根
    io_registry_entry_t root = IORegistryGetRootEntry(MACH_PORT_NULL);
    if (root == 0) {
        vd_log("[iokit] IORegistryGetRootEntry failed");
        return;
    }
    CFDictionaryRef diag = (CFDictionaryRef)IORegistryEntryCreateCFProperty(
        root, CFSTR("IOKitDiagnostics"), kCFAllocatorDefault, 0);
    IOObjectRelease(root);
    if (!diag) {
        vd_log("[iokit] IOKitDiagnostics property missing");
        return;
    }
    CFDictionaryRef classes = (CFDictionaryRef)CFDictionaryGetValue(diag, CFSTR("Classes"));
    if (!classes || CFGetTypeID(classes) != CFDictionaryGetTypeID()) {
        vd_log("[iokit] IOKitDiagnostics.Classes missing");
        CFRelease(diag);
        return;
    }
    // 只认四个确切类名：AppleAVD=解码 kext，AppleAVDUserClient=硬解会话（系统级计数），
    // AppleAVE2Driver/AppleAVE2UserClient=编码 kext/会话。build.5 实机教训：按子串大小写不敏感
    // 匹配 AVD/AVE/ANE 会误中 RTBuddySlaveMemoryBuffer(Sl-AVE-)、IORegistryPlane(-ANE-) 等，
    // 每 5 分钟刷 90 行噪声。
    static const char *want[] = { "AppleAVD", "AppleAVDUserClient", "AppleAVE2Driver", "AppleAVE2UserClient" };
    long vals[4] = { -1, -1, -1, -1 };
    CFIndex n = CFDictionaryGetCount(classes);
    if (n > 0) {
        const void **keys = (const void **)malloc((size_t)n * sizeof(void *));
        const void **vals2 = (const void **)malloc((size_t)n * sizeof(void *));
        if (keys && vals2) {
            CFDictionaryGetKeysAndValues(classes, keys, vals2);
            for (CFIndex i = 0; i < n; i++) {
                char kb[128];
                if (!CFStringGetCString((CFStringRef)keys[i], kb, sizeof(kb), kCFStringEncodingUTF8))
                    continue;
                long cnt = -1;
                if (vals2[i] && CFGetTypeID(vals2[i]) == CFNumberGetTypeID())
                    CFNumberGetValue((CFNumberRef)vals2[i], kCFNumberLongType, &cnt);
                // 首轮把名字里含 AVD/AVE（大小写敏感）的类各列一次，用来核对类名是否换过
                if (g_iokit_beat == 0 && (strstr(kb, "AVD") || strstr(kb, "AVE")))
                    vd_log("[iokit-dump] %-40s live=%ld", kb, cnt);
                for (int j = 0; j < 4; j++)
                    if (strcmp(kb, want[j]) == 0) vals[j] = cnt;
            }
        }
        free(keys);
        free(vals2);
    }
    CFRelease(diag);

    char body[200];
    snprintf(body, sizeof(body), "[iokit] AppleAVD=%ld 硬解会话(AppleAVDUserClient)=%ld "
        "AppleAVE2Driver=%ld 编码会话(AppleAVE2UserClient)=%ld%s",
        vals[0], vals[1], vals[2], vals[3],
        (vals[1] < 0 && vals[2] < 0) ? "（类名未命中，对照 [iokit-dump]）" : "");
    // 数值变化才记一条，另每 15 轮（15 分钟）留一条基线
    static char last[200];
    if (strcmp(body, last) != 0 || g_iokit_beat % 15 == 0) vd_log("%s", body);
    snprintf(last, sizeof(last), "%s", body);
    g_iokit_beat++;
}

// ------------------------------------------------------- 3) 崩溃报告监控

static int vd_crash_fail_count = 0;

static void vd_watch_crash(void) {
    char crashdir[700];
    snprintf(crashdir, sizeof(crashdir), "%s/Library/Logs/CrashReporter", g_mobile);
    DIR *d = opendir(crashdir);
    if (!d) {
        if ((vd_crash_fail_count++ % 40) == 0)
            vd_log("[crash] opendir %s failed errno=%d（每 40 次记一条）", crashdir, errno);
        return;
    }
    long newest = g_last_crash_scan;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t len = strlen(nm);
        if (len < 5 || strcmp(nm + len - 4, ".ips") != 0) continue;
        char p[1100];
        snprintf(p, sizeof(p), "%s/%s", crashdir, nm);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if ((long)st.st_mtime <= g_last_crash_scan) continue;
        int interesting = 0;
        for (int i = 0; i < NCINTEREST; i++)
            if (strncmp(nm, g_crash_interest[i], strlen(g_crash_interest[i])) == 0) { interesting = 1; break; }
        if (interesting)
            vd_log("[crash] %s size=%ld （详情：设置-隐私与安全性-分析数据，或 pymobiledevice3 crash pull）",
                nm, (long)st.st_size);
        if ((long)st.st_mtime > newest) newest = (long)st.st_mtime;
    }
    closedir(d);
    g_last_crash_scan = newest;
}

// ------------------------------------------------------ 4) 容器日志聚合

// tweak 日志落点（与 VideoDiag.xm 的解析顺序一致）：Library/Logs → Library/Caches → tmp
static const char *g_log_cands[] = { "Library/Logs/VideoDiag.log", "Library/Caches/VideoDiag.log", "tmp/VideoDiag.log", NULL };
// 容器根（相对 g_mobile）：普通 App / App 扩展（PHPicker、PhotosUIService 之类）
static const char *g_agg_roots[] = { "Containers/Data/Application", "Containers/Data/PluginKitPlugin", NULL };
// 关注的宿主（容器元数据里的 MCMMetadataIdentifier 以明文出现，字节匹配即可）
static const char *g_target_bundles[] = {
    "com.apple.mobileslideshow", "com.tencent.xin", "com.apple.PhotosUIService", "com.apple.PhotosPicker", NULL
};

struct agg_off {
    char key[544];      // "A:<uuid>" 普通容器 / "P:<uuid>" 扩展容器 / "F:<path>" fd 扫描发现
    char bundle[128];   // 宿主 bundle id（来自容器元数据、tweak 日志头或宿主进程名）
    char src[512];      // 日志文件完整路径
    long off;
    int seen_round;     // 最近一次确认文件还在的聚合轮次（g_agg_round）
    int gone_logged;    // "文件消失"只记一次；文件重新出现时清零
    struct agg_off *next;
};
static struct agg_off *g_offsets;
static int vd_agg_fail_count = 0;
static int g_agg_round = 0;

static struct agg_off *vd_offset_slot(const char *key) {
    struct agg_off *o = g_offsets;
    while (o) {
        if (strcmp(o->key, key) == 0) return o;
        o = o->next;
    }
    o = (struct agg_off *)malloc(sizeof(struct agg_off));
    if (!o) return NULL;
    memset(o, 0, sizeof(*o));
    snprintf(o->key, sizeof(o->key), "%s", key);
    o->next = g_offsets;
    g_offsets = o;
    return o;
}

// 宿主归属：先读容器元数据；读不到再从 tweak 日志头行取 bundle=
// （build.5 实机：只认出了微信容器，相册容器靠元数据没识别出来——不能再依赖它）
static void vd_bundle_for_container(const char *dir, char *out, size_t outsz) {
    out[0] = 0;
    char p[1100];
    snprintf(p, sizeof(p), "%s/.com.apple.mobile_container_manager.metadata.plist", dir);
    FILE *f = fopen(p, "rb");
    if (f) {
        char buf[16384];
        size_t n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        for (int i = 0; g_target_bundles[i]; i++) {
            size_t bl = strlen(g_target_bundles[i]);
            if (n >= bl && memmem(buf, n, g_target_bundles[i], bl)) {
                snprintf(out, outsz, "%s", g_target_bundles[i]);
                return;
            }
        }
    }
    for (int c = 0; g_log_cands[c]; c++) {
        snprintf(p, sizeof(p), "%s/%s", dir, g_log_cands[c]);
        FILE *lf = fopen(p, "r");
        if (!lf) continue;
        char line[1024];
        while (fgets(line, sizeof(line), lf)) {
            char *b = strstr(line, "bundle=");
            if (!b) continue;
            char *e = strchr(b + 7, ' ');
            if (e) *e = 0;
            snprintf(out, outsz, "%s", b + 7);
            fclose(lf);
            return;
        }
        fclose(lf);
    }
}

// 同一日志文件只登记一个聚合源（容器扫描与 fd 扫描可能先后命中同一个文件）
static struct agg_off *vd_agg_lookup_src(const char *src) {
    for (struct agg_off *o = g_offsets; o; o = o->next)
        if (o->src[0] && strcmp(o->src, src) == 0) return o;
    return NULL;
}

static void vd_agg_shortname(const struct agg_off *slot, char *out, size_t outsz) {
    const char *dot = strrchr(slot->bundle, '.');
    snprintf(out, outsz, "%s", slot->bundle[0] ? (dot ? dot + 1 : slot->bundle) : "unknown");
    for (char *q = out; *q; q++)   // UUID 一类的宿主名里可能带括号，文件名只留安全字符
        if (!isalnum((unsigned char)*q) && *q != '-' && *q != '_') *q = '_';
}

// 把 slot->src 里 slot->off 之后的新字节追加到 combined-<短名>.log（调用方持 g_agg_mutex）
static void vd_agg_pull(struct agg_off *slot, size_t srcsize, const char *contname) {
    if (srcsize == 0) return;
    long off = slot->off;
    if ((long)srcsize < off) {
        vd_log("[agg] %s 日志被裁剪（rotate），重读全量", slot->bundle);
        off = 0;
    }
    if ((long)srcsize == off) return;
    FILE *src = fopen(slot->src, "rb");
    if (!src) {
        vd_log("[agg] %s 日志打不开 errno=%d：%s", slot->bundle, errno, slot->src);
        return;
    }
    char shortn[64], outp[820];
    vd_agg_shortname(slot, shortn, sizeof(shortn));
    snprintf(outp, sizeof(outp), "%s/combined-%s.log", g_bases[0].logdir, shortn);
    FILE *dst = fopen(outp, "a");
    if (!dst) {
        fclose(src);
        vd_log("[agg] %s 写不了 %s errno=%d", slot->bundle, outp, errno);
        return;
    }
    if (off == 0) {
        char first[512];
        first[0] = 0;
        if (!fgets(first, sizeof(first), src)) first[0] = 0;   // 读不到首行也无妨，聚合照常
        char *nl = strchr(first, '\n');
        if (nl) *nl = 0;
        fprintf(dst, "[agg-head] bundle=%s container=%s src=%s\n    %s\n",
            slot->bundle, contname, slot->src, first);
        vd_log("[agg] %s 日志从头聚合 → %s", slot->bundle, outp);
    }
    fseek(src, off, SEEK_SET);
    char buf[65536];
    size_t rn;
    long copied = 0;
    while ((rn = fread(buf, 1, sizeof(buf), src)) > 0) {
        fwrite(buf, 1, rn, dst);
        copied += (long)rn;
    }
    slot->off = off + copied;
    fclose(dst);
    fclose(src);
}

// ------------------------------------------------------ 4a) 按文件描述符找日志
// 容器扫描之外的第二条路：直接问内核"注入宿主进程打开着的文件里有没有 VideoDiag.log、路径是什么"
// （build.8~10 实机：combined-mobileslideshow.log 一直没出现，相册侧日志到底在哪没有证据）。
// proc_pidinfo(PROC_PIDLISTFDS) 列 fd，proc_pidfdinfo(pid, fd, PROC_PIDFDVNODEPATHINFO=2) 取路径。
// 返回的 struct vnode_fdinfowithpath 布局随内核版本变过（路径 vnode_info_path.vip_path[MAXPATHLEN]
// 在两段结构体的最后），这里不依赖布局：缓冲区给足、清零，调用后在返回的字节里逐个看 NUL 分隔的串——
// 以 '/' 开头且以 "/VideoDiag.log" 结尾的是目标；其中最长的一个留作"路径样本"（验证解析是否正确）。
// build.11 实机教训：① 这个 flavor 属于 proc_pidfdinfo（=2），不是 proc_pidinfo（3 是 TBSDINFO），
// 用错时每次调用都失败 npath=0；② proc_fdinfo.proc_fdtype 的 vnode 是 1 不是 0（0=ATALK）。
// 两条叠加 → 实机 [fdscan] 恒为 "fds=3 有路径的文件=0"，等于从未工作过。

struct fdscan { int nfd; int npath; char path[1024]; char sample[512]; };
struct vd_fdinfo { int32_t fd; uint32_t type; };   // struct proc_fdinfo；type 1 = vnode（文件）

static int vd_fd_scan_pid(int pid, struct fdscan *out) {
    memset(out, 0, sizeof(*out));
    // 传 NULL 时内核回 (fd 表槽位数 + 20) * 8 字节
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (bytes <= 0) return -1;
    int cap = bytes / 8 + 32;
    struct vd_fdinfo *fds = (struct vd_fdinfo *)calloc((size_t)cap, sizeof(struct vd_fdinfo));
    uint8_t *buf = (uint8_t *)malloc(VD_FDVI_BUF);
    if (!fds || !buf) { free(fds); free(buf); errno = ENOMEM; return -1; }
    int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, cap * (int)sizeof(struct vd_fdinfo));
    if (got < 0) got = 0;
    got /= (int)sizeof(struct vd_fdinfo);
    out->nfd = got;
    size_t best = 0;
    for (int i = 0; i < got; i++) {
        if (fds[i].type != PROX_FDTYPE_VNODE) continue;   // socket/pipe 等没有文件路径
        memset(buf, 0, VD_FDVI_BUF);
        int ret = proc_pidfdinfo(pid, fds[i].fd, PROC_PIDFDVNODEPATHINFO, buf, VD_FDVI_BUF);
        if (ret <= 0) continue;
        if (ret > VD_FDVI_BUF) ret = VD_FDVI_BUF;
        out->npath++;
        for (size_t s = 0; s < (size_t)ret; ) {
            while (s < (size_t)ret && buf[s] == 0) s++;
            size_t e = s;
            while (e < (size_t)ret && buf[e] != 0) e++;
            if (e >= (size_t)ret) break;   // 顶到缓冲区末尾都没有 NUL = 被截断，不算完整的串
            size_t len = e - s;
            if (len > 0 && buf[s] == '/') {
                const char *t = (const char *)buf + s;
                if (!out->path[0] && len >= 14 && strcmp(t + len - 14, "/VideoDiag.log") == 0)
                    snprintf(out->path, sizeof(out->path), "%.*s", (int)len, t);
                if (len > best && len < sizeof(out->sample)) {
                    memcpy(out->sample, t, len + 1);
                    best = len;
                }
            }
            s = e + 1;
        }
    }
    free(buf);
    free(fds);
    return 0;
}

static const char *vd_host_bundle(const char *name) {
    if (strcmp(name, "MobileSlideShow") == 0) return "com.apple.mobileslideshow";
    if (strcmp(name, "WeChat") == 0) return "com.tencent.xin";
    return "unknown";
}

// fd 扫描发现的日志登记为聚合源（调用方持 g_agg_mutex）
static void vd_agg_add_fd_source(const char *bundle, const char *path) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return;
    struct agg_off *slot = vd_agg_lookup_src(path);
    if (!slot) {
        char key[600];
        snprintf(key, sizeof(key), "F:%s", path);
        slot = vd_offset_slot(key);
        if (!slot) return;
        snprintf(slot->src, sizeof(slot->src), "%s", path);
        snprintf(slot->bundle, sizeof(slot->bundle), "%s", bundle);
        vd_log("[container] %s -> %s（fd 扫描发现：注入宿主进程正打开着的日志文件）", bundle, path);
    }
    slot->seen_round = g_agg_round;
    slot->gone_logged = 0;
    vd_agg_pull(slot, (size_t)st.st_size, "fd");
}

// 注入宿主的 fd 扫描结果；只在"结论变了"时记一行（pid 变、找到/没找到变）
struct hostscan { int pid; int resolvable; int logged; char path[1024]; };
static struct hostscan g_hscan[NWATCH];

static void vd_scan_host_fds(void) {   // 调用方持 g_agg_mutex
    for (int w = 0; w < NWATCH; w++) {
        if (!vd_is_inject_host(w)) continue;
        int pid = g_w[w].last_pid;
        if (pid <= 0) continue;
        struct hostscan *hs = &g_hscan[w];
        struct fdscan fs;
        if (vd_fd_scan_pid(pid, &fs) != 0) {
            if (!hs->logged || hs->pid != pid) {
                hs->logged = 1; hs->pid = pid; hs->resolvable = -1; hs->path[0] = 0;
                vd_log("[fdscan] %s pid=%d 读不到文件描述符表 errno=%d（proc_pidinfo）", g_watch[w], pid, errno);
            }
            continue;
        }
        int resolvable = (fs.npath > 0);
        if (!hs->logged || hs->pid != pid || hs->resolvable != resolvable || strcmp(hs->path, fs.path) != 0) {
            hs->logged = 1; hs->pid = pid; hs->resolvable = resolvable;
            memcpy(hs->path, fs.path, sizeof(hs->path));
            if (fs.path[0]) {
                vd_log("[fdscan] %s pid=%d fds=%d 有路径的文件=%d → 注入层日志打开在：%s",
                    g_watch[w], pid, fs.nfd, fs.npath, fs.path);
            } else {
                vd_log("[fdscan] %s pid=%d fds=%d 有路径的文件=%d → 进程里没有打开着的 VideoDiag.log%s%s%s",
                    g_watch[w], pid, fs.nfd, fs.npath,
                    resolvable ? "（注入层没加载，或三处落点都写不进去）" : "（路径一条都解析不出来，此项无结论）",
                    fs.sample[0] ? "；路径样本：" : "", fs.sample);
            }
        }
        if (fs.path[0]) vd_agg_add_fd_source(vd_host_bundle(g_watch[w]), fs.path);
    }
}

static void vd_aggregate_logs(void) {
    if (g_nbase == 0) return;
    pthread_mutex_lock(&g_agg_mutex);
    g_agg_round++;
    int ncont[2] = { 0, 0 }, nhit = 0;
    for (int r = 0; g_agg_roots[r]; r++) {
        char root[760];
        snprintf(root, sizeof(root), "%s/%s", g_mobile, g_agg_roots[r]);
        DIR *d = opendir(root);
        if (!d) {
            if ((vd_agg_fail_count++ % 40) == 0)
                vd_log("[agg] opendir %s failed errno=%d（每 40 次记一条）", root, errno);
            continue;
        }
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char dir[1100];
            snprintf(dir, sizeof(dir), "%s/%s", root, e->d_name);
            struct stat st;
            if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            ncont[r]++;

            // 直接按三个落点探测日志文件：有文件才算命中，不依赖容器元数据可读
            char logp[1200];
            int have = 0;
            for (int c = 0; g_log_cands[c] && !have; c++) {
                snprintf(logp, sizeof(logp), "%s/%s", dir, g_log_cands[c]);
                if (stat(logp, &st) == 0 && S_ISREG(st.st_mode)) have = 1;
            }
            if (!have) continue;
            nhit++;

            struct agg_off *slot = vd_agg_lookup_src(logp);
            if (!slot) {
                char key[128];
                snprintf(key, sizeof(key), "%c:%s", r == 0 ? 'A' : 'P', e->d_name);
                slot = vd_offset_slot(key);
                if (!slot) break;
                snprintf(slot->src, sizeof(slot->src), "%s", logp);
            }
            if (!slot->bundle[0]) {
                char bundle[128];
                vd_bundle_for_container(dir, bundle, sizeof(bundle));
                if (bundle[0]) {
                    snprintf(slot->bundle, sizeof(slot->bundle), "%s", bundle);
                    vd_log("[container] %s -> %s", slot->bundle, dir);
                } else {
                    snprintf(slot->bundle, sizeof(slot->bundle), "unknown(%.8s)", e->d_name);
                    vd_log("[container] 未识别宿主（日志头无 bundle=） -> %s", dir);
                }
            }
            slot->seen_round = g_agg_round;
            slot->gone_logged = 0;
            vd_agg_pull(slot, (size_t)st.st_size, e->d_name);
        }
        closedir(d);
    }
    vd_scan_host_fds();

    // 已登记的日志源消失（App 卸载 / 文件被删 / 宿主退出后 fd 扫描不再命中）只记一次，再出现时从头聚合
    for (struct agg_off *o = g_offsets; o; o = o->next) {
        if (o->seen_round == g_agg_round || o->gone_logged) continue;
        o->gone_logged = 1;
        o->off = 0;
        vd_log("[agg] %s 日志文件已不存在：%s（再出现时从头聚合）", o->bundle, o->src);
    }

    // 启动首轮 + 之后每小时一条：扫了多少容器、发现几个日志——"没发现"也必须看得见，
    // 否则 combined-*.log 不出现时无从区分"守护没在跑"和"注入层没写出文件"
    if (g_agg_round == 1 || g_agg_round % 12 == 0) {
        char list[1024];
        list[0] = 0;
        size_t used = 0;
        int n = 0;
        for (struct agg_off *o = g_offsets; o; o = o->next) {
            if (o->seen_round != g_agg_round) continue;
            struct stat st;
            n++;
            int w = snprintf(list + used, sizeof(list) - used, " %s(%ldB)",
                o->bundle, (stat(o->src, &st) == 0) ? (long)st.st_size : -1L);
            if (w < 0 || (size_t)w >= sizeof(list) - used) break;
            used += (size_t)w;
        }
        vd_log("[agg] 第 %d 轮：应用容器 %d + 扩展容器 %d，命中日志文件 %d，在用的日志源 %d 个%s%s",
            g_agg_round, ncont[0], ncont[1], nhit, n,
            n ? "：" : "（注入层没写出日志文件，或落点不在扫描范围）", n ? list : "");
    }
    pthread_mutex_unlock(&g_agg_mutex);
}

// ------------------------------------------- 4b) tweak 侧"我已注入"/心跳通知

static int vd_hb_seen[1024];

static void vd_tweak_notify(const char *kind, int token, int throttle) {
    uint64_t state = 0;
    notify_get_state(token, &state);
    int pid = (int)state;
    char name[128] = "?";
    if (pid <= 0 || proc_name(pid, name, sizeof(name)) <= 0) snprintf(name, sizeof(name), "?");
    // 记到观察槽位，供 [inject] 检查判断"宿主在跑却没上报"
    for (int w = 0; w < NWATCH; w++)
        if (strncasecmp(name, g_watch[w], 16) == 0) { g_w[w].report_pid = pid; g_w[w].warned_pid = 0; break; }
    if (throttle) {
        int slot = pid > 0 ? pid % 1024 : 1023;
        int n = ++vd_hb_seen[slot];
        if (n != 1 && n % 10 != 0) return;   // 首次 + 每 10 次记一条（心跳 60s ≈ 每 10 分钟）
        vd_log("[tweak] heartbeat pid=%d proc=%s (第 %d 次)", pid, name, n);
    } else {
        vd_log("[tweak] LOADED pid=%d proc=%s —— 注入层已在目标进程就位", pid, name);
    }
}

// ------------------------------------------------------------- 5) 快照

struct ips_ent { char name[160]; long mtime; long size; };

static int vd_ips_cmp(const void *a, const void *b) {
    const struct ips_ent *x = (const struct ips_ent *)a;
    const struct ips_ent *y = (const struct ips_ent *)b;
    return (y->mtime > x->mtime) - (y->mtime < x->mtime);
}

static void vd_snapshot(const char *why) {
    if (g_nbase == 0) { vd_diag("[snapshot] skipped: no writable log dir (%s)", why); return; }
    char path[800];
    snprintf(path, sizeof(path), "%s/snapshot-%ld.txt", g_bases[0].logdir, (long)time(NULL));
    FILE *f = fopen(path, "w");
    if (!f) { vd_log("[snapshot] open failed errno=%d (%s)", errno, why); return; }
    fprintf(f, "VideoDiag snapshot build=" VD_STR(VD_BUILD) " @ %ld (%s)\nuptime=%.1fs\nmobile=%s\n\n",
        (long)time(NULL), why, vd_uptime(), g_mobile);
    fprintf(f, "== 进程采样（含近 %d 条历史） ==\n", VD_HIST);
    for (int w = 0; w < NWATCH; w++) {
        struct watched *ws = &g_w[w];
        if (ws->hist_n == 0) continue;
        fprintf(f, "%-18s last_pid=%d hist_n=%d\n", ws->name, ws->last_pid, ws->hist_n);
        int start = ws->hist_n > VD_HIST ? ws->hist_n - VD_HIST : 0;
        for (int i = start; i < ws->hist_n; i++) {
            struct sample *s = &ws->hist[i % VD_HIST];
            fprintf(f, "  [%ld] pid=%d fds=%d fp=%.0fMB\n", s->ts, s->pid, s->fds, s->fp_mb);
        }
    }
    fclose(f);
    vd_log("[snapshot] %s (%s)", path, why);
    vd_iokit_counts();   // 结果进 sampler.log / stdout 的 [iokit] 行
    vd_aggregate_logs(); // 顺手把注入层日志拉到最新：下面要附日志尾部，combined-*.log 也同步刷新

    // 最近崩溃报告（mtime 倒序 30 条），纯 C 遍历，不依赖 shell
    FILE *g = fopen(path, "a");
    if (!g) return;
    fprintf(g, "\n== 最近崩溃报告（mtime 倒序 30 条） ==\n");
    char crashdir[700];
    snprintf(crashdir, sizeof(crashdir), "%s/Library/Logs/CrashReporter", g_mobile);
    DIR *d = opendir(crashdir);
    if (d) {
        int cap = 4096, n = 0;
        struct ips_ent *arr = (struct ips_ent *)malloc((size_t)cap * sizeof(struct ips_ent));
        struct dirent *e;
        while (arr && n < cap && (e = readdir(d)) != NULL) {
            size_t len = strlen(e->d_name);
            if (len < 5 || strcmp(e->d_name + len - 4, ".ips") != 0) continue;
            char p[1100];
            snprintf(p, sizeof(p), "%s/%s", crashdir, e->d_name);
            struct stat st;
            if (stat(p, &st) != 0) continue;
            snprintf(arr[n].name, sizeof(arr[n].name), "%s", e->d_name);
            arr[n].mtime = (long)st.st_mtime;
            arr[n].size = (long)st.st_size;
            n++;
        }
        closedir(d);
        if (arr) {
            qsort(arr, (size_t)n, sizeof(struct ips_ent), vd_ips_cmp);
            for (int i = 0; i < n && i < 30; i++)
                fprintf(g, "  %ld  %8ld  %s\n", arr[i].mtime, arr[i].size, arr[i].name);
            free(arr);
        }
    } else {
        fprintf(g, "  (opendir %s failed errno=%d)\n", crashdir, errno);
    }
    struct statfs sfs;
    if (statfs(g_mobile, &sfs) == 0)
        fprintf(g, "\ndisk free=%.1fGB\n", (double)sfs.f_bavail * (double)sfs.f_bsize / 1073741824.0);

    // 已发现的注入层日志各附尾部：只取回这一份快照，也能看到注入层最近写了什么
    pthread_mutex_lock(&g_agg_mutex);
    fprintf(g, "\n== 注入层日志（每份附最后 %dKB；完整版在 combined-*.log） ==\n", VD_TAIL_BYTES / 1024);
    if (!g_offsets) fprintf(g, "（没有发现任何注入层日志文件）\n");
    for (struct agg_off *o = g_offsets; o; o = o->next) {
        struct stat st;
        if (stat(o->src, &st) != 0 || !S_ISREG(st.st_mode)) {
            fprintf(g, "\n-- %s  %s（文件已不存在）\n", o->bundle, o->src);
            continue;
        }
        fprintf(g, "\n-- %s  %s  size=%ld\n", o->bundle, o->src, (long)st.st_size);
        FILE *sf = fopen(o->src, "rb");
        if (!sf) { fprintf(g, "   (打开失败 errno=%d)\n", errno); continue; }
        long from = ((long)st.st_size > VD_TAIL_BYTES) ? (long)st.st_size - VD_TAIL_BYTES : 0;
        if (from > 0) { fseek(sf, from, SEEK_SET); fprintf(g, "…（前面省略）\n"); }
        char buf[16384];
        size_t rn;
        while ((rn = fread(buf, 1, sizeof(buf), sf)) > 0) fwrite(buf, 1, rn, g);
        fclose(sf);
    }
    pthread_mutex_unlock(&g_agg_mutex);

    // 守护自身最近日志：sampler.log 没生成/被删时，这里仍留着上下文
    fprintf(g, "\n== 守护日志最近 %d 行（内存环形缓冲） ==\n", g_ring_n);
    pthread_mutex_lock(&g_log_mutex);
    for (int i = 0; i < g_ring_n; i++)
        fprintf(g, "%s\n", g_ring[(g_ring_head - g_ring_n + i + VD_RING) % VD_RING]);
    pthread_mutex_unlock(&g_log_mutex);
    fclose(g);
}

// ------------------------------------------------------------- 6) 看门狗

// build.9 实机事故：一行递归加锁让守护冻结 5 天，外部没有任何征兆（不崩、不退出、只是不再产出）。
// 主循环每轮刷新 g_loop_beat_ms；看门狗线程发现它 VD_WATCHDOG_SEC 没动就 abort —— launchd KeepAlive
// 拉起新进程，崩溃报告里留着卡死时各线程的栈。
// build.11 实机教训：Darwin 的 CLOCK_MONOTONIC 在整机休眠时**照走**（man: will continue to
// increment while the system is asleep），而主循环的 sleep(1) 随休眠冻住——设备睡 ≥15 分钟后
// 一醒来，看门狗若先于主循环被调度，就把这段睡眠算成"卡死"并 abort（12-26 一天误杀 3 次，
// 24 小时重启额度当天用光，之后看门狗形同虚设）。改用 CLOCK_UPTIME_RAW（mach_absolute_time，
// 休眠时不走），只累计清醒时间。
static volatile uint64_t g_loop_beat_ms = 0;
static int g_watchdog_armed = 1;

static uint64_t vd_now_ms(void) {
    struct timespec ts;
#ifdef CLOCK_UPTIME_RAW
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) != 0)
#endif
        clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// 节流计数文件 <logdir>/.watchdog（内容 "<次数> <墙钟秒>"）：24 小时内最多 abort VD_WATCHDOG_MAX 次，
// 防止"必现卡死 → 重启 → 再卡死"把崩溃报告刷满。bump=0 只读当前计数；bump=1 计数加一并写回。
static int vd_watchdog_count(int bump) {
    if (g_nbase <= 0) return 0;
    char path[800];
    snprintf(path, sizeof(path), "%s/.watchdog", g_bases[0].logdir);
    long now = (long)time(NULL);
    int cnt = 0;
    long ts = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d %ld", &cnt, &ts) != 2) { cnt = 0; ts = 0; }
        fclose(f);
    }
    if (now - ts > 86400 || now < ts) cnt = 0;
    if (bump) {
        cnt++;
        f = fopen(path, "w");
        if (f) { fprintf(f, "%d %ld\n", cnt, now); fclose(f); }
    }
    return cnt;
}

static void *vd_watchdog(void *arg) {
    (void)arg;
    uint64_t start = vd_now_ms(), last_report = 0;
    while (g_run) {
        sleep(60);
        uint64_t now = vd_now_ms();
        uint64_t beat = __atomic_load_n(&g_loop_beat_ms, __ATOMIC_RELAXED);
        uint64_t idle = now - (beat ? beat : start);
        if (idle < (uint64_t)VD_WATCHDOG_SEC * 1000 || now - last_report < (uint64_t)VD_WATCHDOG_SEC * 1000) continue;
        last_report = now;
        char msg[400];
        snprintf(msg, sizeof(msg), "[%ld up=%.1f] [watchdog] 主循环已 %.0f 秒没有推进（卡死）%s",
            (long)time(NULL), vd_uptime(), (double)idle / 1000.0,
            g_watchdog_armed ? "，abort 交由 launchd 重启；videodiagd-*.ips 里有各线程的栈。"
                             : "；24 小时内重启次数已达上限，本次只记录不重启。");
        // 不走 vd_log、不碰日志锁：卡死的可能正是它。直接往 sampler.log 追加一行。
        for (int i = 0; i < g_nbase; i++) {
            char path[800];
            snprintf(path, sizeof(path), "%s/sampler.log", g_bases[i].logdir);
            int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
            if (fd >= 0) {
                (void)!write(fd, msg, strlen(msg));
                (void)!write(fd, "\n", 1);
                close(fd);
            }
        }
        vd_note(msg);
        if (!g_watchdog_armed) continue;
        vd_watchdog_count(1);
        sleep(2);   // 让 os_log 落盘
        abort();
    }
    return NULL;
}

// ------------------------------------------------------------------- main

static void vd_on_term(int sig) { (void)sig; g_run = 0; }

int main(int argc, char **argv) {
    (void)argc;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    umask(022);   // 自己建的日志文件 0644（launchd 的 umask 可能是 077）
    // 两把锁最先初始化成递归锁（必须早于任何一条 vd_log）
    vd_init_recursive(&g_log_mutex);
    vd_init_recursive(&g_agg_mutex);
    // 观察槽位的 name 必须先赋值（build.5 实机：漏了这一步，采样行进程名全是 (null)）
    for (int w = 0; w < NWATCH; w++) g_w[w].name = g_watch[w];
    // launchd 建的 daemon-std*.log 普通用户读不出（build.5 实机：Filza 分享/保存都失败）→ 立刻放开
    (void)fchmod(1, 0644);
    (void)fchown(1, 501, 501);
    (void)fchmod(2, 0644);
    (void)fchown(2, 501, 501);
    signal(SIGTERM, vd_on_term);
    signal(SIGINT, vd_on_term);
    signal(SIGPIPE, SIG_IGN);

    // 第一时间自报身份：stdout + os_log 双写，任何后续步骤出问题都能从这里判读
    char exe[1024];
    uint32_t exelen = sizeof(exe);
    int exeok = (_NSGetExecutablePath(exe, &exelen) == 0);
    char cwd[1024];
    cwd[0] = 0;
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), "(getcwd failed errno=%d)", errno);
    vd_diag("videodiagd build=" VD_STR(VD_BUILD) " start pid=%d ppid=%d uid=%d euid=%d",
        getpid(), getppid(), getuid(), geteuid());
    vd_diag("argv0=%s exe=%s", argv[0] ? argv[0] : "(null)", exeok ? exe : "(unknown)");
    vd_diag("cwd=%s uptime=%.1fs", cwd, vd_uptime());
    // 运行语境线索：是否被注入 libroothide、是否在 jbroot 语境
    const char *envs[] = { "DYLD_INSERT_LIBRARIES", "JBROOT", "HOME", "CFFIXED_USER_HOME", "PATH", NULL };
    for (int i = 0; envs[i]; i++) {
        const char *v = getenv(envs[i]);
        vd_diag("[env] %s=%s", envs[i], v ? v : "(unset)");
    }

    vd_discover_paths();
    if (g_nbase == 0) {
        vd_diag("videodiagd FATAL: 没有任何可写日志目录，后续只写 stdout/os_log");
    }
    for (int i = 0; i < g_nbase; i++) {
        chmod(g_bases[i].logdir, 0755);
        chown(g_bases[i].logdir, 501, 501);
    }
    // 启动即创建 sampler.log：hello 行必须落进文件，而不是等第一条日志顺带打开
    for (int i = 0; i < g_nbase; i++) vd_open_logfile(&g_bases[i]);

    vd_log("===== videodiagd hello build=" VD_STR(VD_BUILD) " pid=%d uid=%d euid=%d mobile=%s =====",
        getpid(), getuid(), geteuid(), g_mobile);
    // 回放启动诊断（[path]/[env] 等）：日志目录已确定，这些行必须进 sampler.log
    {
        char *save = NULL;
        for (char *ln = strtok_r(g_diag_buf, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save))
            vd_log("[diag] %s", ln);
    }
    vd_log("watch list: %d names, sample=%ds iokit=%ds crash=%ds agg=%ds",
        NWATCH, VD_SAMPLE_SEC, VD_IOKIT_SEC, VD_CRASH_SEC, VD_AGG_SEC);

    // tweak 的取证即时快照信号
    int token = NOTIFY_TOKEN_INVALID;
    uint32_t nstat = notify_register_dispatch(VD_NOTIFY_NAME, &token,
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(int ntk) {
            (void)ntk;
            vd_snapshot("notify-from-tweak");
        });
    if (nstat != NOTIFY_STATUS_OK)
        vd_log("[notify] register failed %u（trigger 文件兜底仍可用）", nstat);

    // tweak 侧"我已注入"/心跳：不依赖文件写入的独立证据链
    dispatch_queue_t nq = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    int tok_loaded = NOTIFY_TOKEN_INVALID, tok_hb = NOTIFY_TOKEN_INVALID;
    uint32_t s1 = notify_register_dispatch(VD_NOTIF_LOADED, &tok_loaded, nq,
        ^(int t) { vd_tweak_notify("loaded", t, 0); });
    uint32_t s2 = notify_register_dispatch(VD_NOTIF_HB, &tok_hb, nq,
        ^(int t) { vd_tweak_notify("hb", t, 1); });
    if (s1 != NOTIFY_STATUS_OK || s2 != NOTIFY_STATUS_OK)
        vd_log("[notify] tweak 通道注册失败 loaded=%u hb=%u", s1, s2);
    else
        vd_log("[notify] 已监听 tweak 加载/心跳通知（注入层就位会在这里出现 [tweak] LOADED）");

    // 看门狗：24 小时内已因卡死重启达上限的，本次只记录不 abort
    int wc = vd_watchdog_count(0);
    g_watchdog_armed = (wc < VD_WATCHDOG_MAX);
    vd_log("[watchdog] 主循环 %d 秒不推进即 abort 交 launchd 重启（24 小时内已因此重启 %d 次%s）",
        VD_WATCHDOG_SEC, wc, g_watchdog_armed ? "" : "，已达上限，本次只记录");
    pthread_t wid;
    if (pthread_create(&wid, NULL, vd_watchdog, NULL) == 0) pthread_detach(wid);
    else vd_log("[watchdog] 线程创建失败 errno=%d（无看门狗，其余功能不受影响）", errno);

    double t0 = vd_mono();
    double next_iokit = t0 + 5, next_agg = t0 + 10, now;
    int loop = 0;
    while (g_run) {
        vd_sample_procs(loop);
        vd_watch_crash();
        now = vd_mono();
        if (now >= next_iokit) { vd_iokit_counts(); next_iokit = now + VD_IOKIT_SEC; }
        if (now >= next_agg)   { vd_aggregate_logs(); next_agg = now + VD_AGG_SEC; }
        for (int i = 0; i < g_nbase; i++) {
            char trig[800];
            snprintf(trig, sizeof(trig), "%s/trigger", g_bases[i].logdir);
            if (access(trig, F_OK) == 0) {
                unlink(trig);
                vd_snapshot("trigger-file");
            }
        }
        loop++;
        __atomic_store_n(&g_loop_beat_ms, vd_now_ms(), __ATOMIC_RELAXED);   // 喂狗
        if (loop % 120 == 0)   // 约每两小时一条心跳（30s × 120），证明守护仍在
            vd_log("[beat] alive loops=%d lines=%ld bases=%d", loop, g_emit_count, g_nbase);
        for (int i = 0; i < VD_SAMPLE_SEC && g_run; i++) sleep(1);
    }
    vd_log("videodiagd exit");
    return 0;
}
