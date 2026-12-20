// =============================================================================
//  videodiagd.c — 相册视频诊断 root 采样守护（LaunchDaemon, root, KeepAlive）
//
//  职责（全部只读观察 + 写自己的日志目录）：
//   1. 每 30s 采样媒体相关进程：PID（跳变=崩溃重启）、fd 数、phys footprint；
//   2. 每 300s 读 IOKit IOKitDiagnostics：硬件解码/编码 UserClient 实例数
//      （AppleAVD=解码 kext，AppleAVE2=编码 kext；H11ANEIn 是 NPU，别混）；
//   3. 每 30s 扫 CrashReporter：媒体守护进程/微信/QQ/JetsamEvent 新 .ips 即记事件；
//   4. 每 300s 聚合三个宿主进程容器里的 VideoDiag.log 到统一目录（Filza 取数通道）；
//   5. notify(com.chenlin8023.videodiag.snapshot) 或 trigger 文件 → 立即出快照。
//
//  路径：RootHide 下维护脚本/守护可能跑在 jbroot 映射语境里，
//  /rootfs 前缀指向真实根——启动时探测，二选一。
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
#include <dispatch/dispatch.h>
#include <notify.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOKitKeys.h>

// libSystem 导出但 Theos SDK 无 libproc.h，手动声明（xnu bsd/sys/proc_info.c 契约）
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_name(int pid, void *buffer, uint32_t buffersize);
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
extern int proc_pid_rusage(int pid, int flavor, void *buffer);
#ifndef PROC_PIDLISTFDS
#define PROC_PIDLISTFDS 1
#endif

#define VD_NOTIFY_NAME "com.chenlin8023.videodiag.snapshot"
#define VD_SAMPLE_SEC  30
#define VD_IOKIT_SEC   300
#define VD_CRASH_SEC   30
#define VD_AGG_SEC     300
#define VD_ROTATE_BYTES (2 * 1024 * 1024)
#define VD_ROTATE_KEEP  (1024 * 1024)
#define VD_HIST        120

static const char *g_mobile = "/var/mobile";
static const char *g_logdir = "/var/mobile/Library/Logs/VideoDiag";
static char g_logpath[512];
static FILE *g_fp;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_run = 1;

// ------------------------------------------------------------------ 观察名单

static const char *g_watch[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "audiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "mobileslideshow",
    "MobileSlideShow", "WeChat", "QQ", "SpringBoard", "CallAudioService",
    "CallAssistTool", "backboardd", "photoanalysisd", "mediaanalysisd",
    "containermanagerd", "extensiond"
};
#define NWATCH ((int)(sizeof(g_watch) / sizeof(g_watch[0])))

static const char *g_crash_interest[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "audiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "mobileslideshow",
    "MobileSlideShow", "WeChat", "QQ", "JetsamEvent", "backboardd",
    "SpringBoard", "extensiond", "CallAudioService", "videodiagd"
};
#define NCINTEREST ((int)(sizeof(g_crash_interest) / sizeof(g_crash_interest[0])))

struct sample { long ts; int pid; int fds; double fp_mb; };
struct watched {
    const char *name;
    int last_pid;
    int hist_n;
    struct sample hist[VD_HIST];
};
static struct watched g_w[NWATCH];
static long g_last_crash_scan = 0;

// ------------------------------------------------------------------ 工具

static double vd_uptime(void) {
    struct timeval boot;
    size_t sz = sizeof(boot);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boot, &sz, NULL, 0) != 0) return -1;
    return (double)time(NULL) - (double)boot.tv_sec;
}

static double vd_mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void vd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vd_log(const char *fmt, ...) {
    char line[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);

    pthread_mutex_lock(&g_log_mutex);
    if (!g_fp) g_fp = fopen(g_logpath, "a");
    if (g_fp) {
        fseek(g_fp, 0, SEEK_END);
        long sz = ftell(g_fp);
        if (sz > VD_ROTATE_BYTES && sz > VD_ROTATE_KEEP) {
            fseek(g_fp, sz - VD_ROTATE_KEEP, SEEK_SET);
            char *buf = (char *)malloc((size_t)VD_ROTATE_KEEP);
            size_t n = buf ? fread(buf, 1, (size_t)VD_ROTATE_KEEP, g_fp) : 0;
            fclose(g_fp);
            g_fp = fopen(g_logpath, "w");
            if (g_fp && n) fwrite(buf, 1, n, g_fp);
            free(buf);
            if (g_fp) fprintf(g_fp, "\n[rotate] trimmed to last %d bytes\n", VD_ROTATE_KEEP);
        }
        fseek(g_fp, 0, SEEK_END);
        fprintf(g_fp, "[%ld up=%.1f] %s\n", (long)time(NULL), vd_uptime(), line);
        fflush(g_fp);
    }
    pthread_mutex_unlock(&g_log_mutex);
}

static int vd_strcasestr(const char *h, const char *n) {
    if (!h || !n) return 0;
    for (; *h; h++) {
        size_t i = 0;
        while (n[i] && h[i] &&
               tolower((unsigned char)h[i]) == tolower((unsigned char)n[i])) i++;
        if (!n[i]) return 1;
    }
    return 0;
}

// ------------------------------------------------------------ 1) 进程采样

static void vd_count_fds(int pid, int *fds) {
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    // struct proc_fdinfo = { int32 proc_fd; uint32 proc_fdtype; } = 8 字节
    *fds = (bytes > 0) ? bytes / 8 : -1;
}

static void vd_sample_procs(void) {
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) { vd_log("[sample] proc_listallpids failed=%d", n); return; }
    n += 16;
    int *pids = (int *)malloc((size_t)n * sizeof(int));
    if (!pids) return;
    int cnt = proc_listallpids(pids, n * (int)sizeof(int));
    if (cnt <= 0) { free(pids); return; }

    int found[NWATCH];
    memset(found, 0, sizeof(found));
    for (int i = 0; i < cnt; i++) {
        int pid = pids[i];
        if (pid <= 0) continue;
        char name[128];
        if (proc_name(pid, name, sizeof(name)) <= 0) continue;
        for (int w = 0; w < NWATCH; w++) {
            if (strcasecmp(name, g_watch[w]) != 0) continue;
            found[w] = 1;
            struct watched *ws = &g_w[w];
            int fds = -1;
            double fp = -1;
            vd_count_fds(pid, &fds);
            struct rusage_info_v4 ru;
            memset(&ru, 0, sizeof(ru));
            if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (void *)&ru) == 0)
                fp = (double)ru.ri_phys_footprint / 1048576.0;
            if (ws->last_pid != 0 && ws->last_pid != pid)
                vd_log("[RESTART] %s pid %d -> %d （崩溃重启或被杀，结合 CrashReporter 判读）",
                    ws->name, ws->last_pid, pid);
            if (ws->last_pid != pid) ws->hist_n = 0;
            ws->last_pid = pid;
            struct sample *s = &ws->hist[ws->hist_n % VD_HIST];
            s->ts = (long)time(NULL);
            s->pid = pid;
            s->fds = fds;
            s->fp_mb = fp;
            ws->hist_n++;
            vd_log("[sample] %-18s pid=%-6d fds=%-6d fp=%.0fMB", ws->name, pid, fds, fp);
        }
    }
    for (int w = 0; w < NWATCH; w++)
        if (!found[w] && g_w[w].last_pid != 0)
            vd_log("[sample] %-18s pid=%d 消失（进程退出且未见重启）", g_w[w].name, g_w[w].last_pid);
    free(pids);
}

// ------------------------------------------------------------ 2) IOKit 计数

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
    CFIndex n = CFDictionaryGetCount(classes);
    if (n > 0) {
        const void **keys = (const void **)malloc((size_t)n * sizeof(void *));
        const void **vals = (const void **)malloc((size_t)n * sizeof(void *));
        if (keys && vals) {
            CFDictionaryGetKeysAndValues(classes, keys, vals);
            for (CFIndex i = 0; i < n; i++) {
                char kb[128];
                if (!CFStringGetCString((CFStringRef)keys[i], kb, sizeof(kb), kCFStringEncodingUTF8))
                    continue;
                // 只挑媒体相关类：AVD(解码)/AVE(编码)/Video/Codec/ANE(神经网络，仅对照)
                if (!vd_strcasestr(kb, "AVD") && !vd_strcasestr(kb, "AVE") &&
                    !vd_strcasestr(kb, "Video") && !vd_strcasestr(kb, "Codec") &&
                    !vd_strcasestr(kb, "ANE"))
                    continue;
                long cnt = -1;
                if (vals[i] && CFGetTypeID(vals[i]) == CFNumberGetTypeID())
                    CFNumberGetValue((CFNumberRef)vals[i], kCFNumberLongType, &cnt);
                vd_log("[iokit] %-40s live=%ld", kb, cnt);
            }
        }
        free(keys);
        free(vals);
    }
    CFRelease(diag);
}

// ------------------------------------------------------- 3) 崩溃报告监控

static void vd_watch_crash(void) {
    static char crashdir[512];
    snprintf(crashdir, sizeof(crashdir), "%s/Library/Logs/CrashReporter", g_mobile);
    DIR *d = opendir(crashdir);
    if (!d) { vd_log("[crash] opendir %s failed errno=%d（一次即可）", crashdir, errno); return; }
    long newest = g_last_crash_scan;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        size_t len = strlen(nm);
        if (len < 5 || strcmp(nm + len - 4, ".ips") != 0) continue;
        if (strcmp(nm, "Retired") == 0) continue;
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", crashdir, nm);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if ((long)st.st_mtime <= g_last_crash_scan) continue;
        int interesting = 0;
        for (int i = 0; i < NCINTEREST; i++)
            if (strncmp(nm, g_crash_interest[i], strlen(g_crash_interest[i])) == 0) { interesting = 1; break; }
        if (interesting)
            vd_log("[crash] %s size=%ld mtime=%ld（详情：设置-分析数据 或 pymobiledevice3 crash pull）",
                nm, (long)st.st_size, (long)st.st_mtime);
        if ((long)st.st_mtime > newest) newest = (long)st.st_mtime;
    }
    closedir(d);
    g_last_crash_scan = newest;
}

// ------------------------------------------------------ 4) 容器日志聚合

struct agg_off { char uuid[96]; long off; struct agg_off *next; };
static struct agg_off *g_offsets;

static void vd_offset_update(const char *uuid, long off) {
    struct agg_off *o = g_offsets;
    while (o) {
        if (strcmp(o->uuid, uuid) == 0) { o->off = off; return; }
        o = o->next;
    }
}

static long vd_offset_for(const char *uuid, int *fresh) {
    struct agg_off *o = g_offsets;
    while (o) {
        if (strcmp(o->uuid, uuid) == 0) { *fresh = 0; return o->off; }
        o = o->next;
    }
    o = (struct agg_off *)malloc(sizeof(struct agg_off));
    snprintf(o->uuid, sizeof(o->uuid), "%s", uuid);
    o->off = 0;
    o->next = g_offsets;
    g_offsets = o;
    *fresh = 1;
    return 0;
}

static void vd_aggregate_logs(void) {
    static char appsdir[512];
    snprintf(appsdir, sizeof(appsdir), "%s/Containers/Data/Application", g_mobile);
    DIR *d = opendir(appsdir);
    if (!d) { vd_log("[agg] opendir %s failed errno=%d（一次即可）", appsdir, errno); return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char logp[1024];
        snprintf(logp, sizeof(logp), "%s/%s/Library/Logs/VideoDiag.log", appsdir, e->d_name);
        struct stat st;
        if (stat(logp, &st) != 0 || st.st_size == 0) continue;
        int fresh = 0;
        long off = vd_offset_for(e->d_name, &fresh);
        if (st.st_size < off) {
            vd_log("[agg] container %.8s… 日志被裁剪（rotate），重读全量", e->d_name);
            off = 0;
        }
        if (st.st_size == off) continue;
        FILE *src = fopen(logp, "rb");
        if (!src) continue;
        char outp[1024];
        snprintf(outp, sizeof(outp), "%s/combined-%.8s.log", g_logdir, e->d_name);
        FILE *dst = fopen(outp, "a");
        if (!dst) { fclose(src); continue; }
        if (fresh) {
            char first[512];
            first[0] = 0;
            if (fgets(first, sizeof(first), src)) {
                fprintf(dst, "[agg-head] container=%.8s first-line: %s", e->d_name, first);
                off = (long)ftell(src); // 头行已复制，避免重复
            }
            vd_log("[agg] container %.8s… 新发现，归属行已写入 combined-%.8s.log",
                e->d_name, e->d_name);
        }
        fseek(src, off, SEEK_SET);
        char buf[65536];
        size_t rn;
        long copied = 0;
        while ((rn = fread(buf, 1, sizeof(buf), src)) > 0) {
            fwrite(buf, 1, rn, dst);
            copied += (long)rn;
        }
        long newoff = off + copied;
        vd_offset_update(e->d_name, newoff);
        fclose(dst);
        fclose(src);
    }
    closedir(d);
}

// ------------------------------------------------------------- 5) 快照

static void vd_snapshot(const char *why) {
    char path[640];
    snprintf(path, sizeof(path), "%s/snapshot-%ld.txt", g_logdir, (long)time(NULL));
    FILE *f = fopen(path, "w");
    if (!f) { vd_log("[snapshot] open %s failed errno=%d", path, errno); return; }
    fprintf(f, "VideoDiag snapshot @ %ld (%s)\nuptime=%.1f\n\n== 进程采样（含近 %d 条历史） ==\n",
        (long)time(NULL), why, vd_uptime(), VD_HIST);
    for (int w = 0; w < NWATCH; w++) {
        struct watched *ws = &g_w[w];
        if (!ws->last_pid && !ws->hist_n) continue;
        fprintf(f, "%-18s last_pid=%d hist_n=%d\n", ws->name, ws->last_pid, ws->hist_n);
        int start = ws->hist_n > VD_HIST ? ws->hist_n - VD_HIST : 0;
        for (int i = start; i < ws->hist_n; i++) {
            struct sample *s = &ws->hist[i % VD_HIST];
            fprintf(f, "  [%ld] pid=%d fds=%d fp=%.0fMB\n", s->ts, s->pid, s->fds, s->fp_mb);
        }
    }
    fprintf(f, "\n== IOKit 媒体类实例数 ==\n");
    // 借 vd_log 落一份到 sampler.log，同时抓到快照里太复杂就直接再调一次
    vd_iokit_counts();
    fprintf(f, "（本轮 IOKit 行已写入 sampler.log，见 [iokit] 条目）\n");
    fprintf(f, "\n== 最近崩溃报告（mtime 倒序 30 条） ==\n");
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "ls -t %s/Library/Logs/CrashReporter/*.ips 2>/dev/null | head -30", g_mobile);
    FILE *p = popen(cmd, "r");
    if (p) {
        char line[512];
        while (fgets(line, sizeof(line), p)) fputs(line, f);
        pclose(p);
    }
    struct statfs sfs;
    if (statfs(g_mobile, &sfs) == 0)
        fprintf(f, "\ndisk free=%.1fGB\n", (double)sfs.f_bavail * (double)sfs.f_bsize / 1073741824.0);
    fclose(f);
    vd_log("[snapshot] %s (%s)", path, why);
}

// ------------------------------------------------------------------- main

static void vd_on_term(int sig) { (void)sig; g_run = 0; }

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    signal(SIGTERM, vd_on_term);
    signal(SIGINT, vd_on_term);
    signal(SIGPIPE, SIG_IGN);

    // 真实根探测：jbroot 映射语境里 /rootfs 指向真实根
    struct stat st;
    if (stat("/rootfs/var/mobile", &st) == 0 && S_ISDIR(st.st_mode)) {
        g_mobile = "/rootfs/var/mobile";
    }
    static char logdirbuf[512];
    snprintf(logdirbuf, sizeof(logdirbuf), "%s/Library/Logs/VideoDiag", g_mobile);
    g_logdir = logdirbuf;

    mkdir(g_logdir, 0755);
    chown(g_logdir, 501, 501);
    chmod(g_logdir, 0755);
    snprintf(g_logpath, sizeof(g_logpath), "%s/sampler.log", g_logdir);

    vd_log("===== videodiagd hello pid=%d mobile_root=%s uptime=%.1f =====",
        getpid(), g_mobile, vd_uptime());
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

    double t0 = vd_mono();
    double next_iokit = t0 + 5, next_agg = t0 + 10, now;
    while (g_run) {
        vd_sample_procs();
        vd_watch_crash();
        now = vd_mono();
        if (now >= next_iokit) { vd_iokit_counts(); next_iokit = now + VD_IOKIT_SEC; }
        if (now >= next_agg)   { vd_aggregate_logs(); next_agg = now + VD_AGG_SEC; }
        char trig[512];
        snprintf(trig, sizeof(trig), "%s/trigger", g_logdir);
        if (access(trig, F_OK) == 0) {
            unlink(trig);
            vd_snapshot("trigger-file");
        }
        for (int i = 0; i < VD_SAMPLE_SEC && g_run; i++) sleep(1);
    }
    vd_log("videodiagd exit");
    return 0;
}
