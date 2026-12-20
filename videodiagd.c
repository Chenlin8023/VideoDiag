// =============================================================================
//  videodiagd.c — 相册视频诊断 root 采样守护（LaunchDaemon, root, KeepAlive）
//
//  职责（全部只读观察 + 写自己的日志目录）：
//   1. 每 30s 采样媒体相关进程：PID（跳变=崩溃重启）、fd 数、phys footprint；
//   2. 每 300s 读 IOKit IOKitDiagnostics：硬件解码/编码 UserClient 实例数
//      （AppleAVD=解码 kext，AppleAVE2=编码 kext；H11ANEIn 是 NPU，别混）；
//   3. 每 30s 扫 CrashReporter：媒体守护进程/微信/JetsamEvent 新 .ips 即记事件；
//   4. 每 300s 聚合宿主进程容器里的 VideoDiag.log 到统一目录（Filza 取数通道）；
//   5. notify(com.chenlin8023.videodiag.snapshot) 或 trigger 文件 → 立即出快照。
//
//  自描述（build.1 教训：RootHide 上"日志目录只有两个空的 launchd 文件"无从判读）：
//   - 启动即向 stdout 打印 pid/uid/可执行路径/工作目录 + 三个候选基址的探测结果；
//     launchd 把 stdout 落到 daemon-stdout.log，Filza 直接可读，不依赖任何路径假设；
//   - 日志同时镜像到所有可写候选目录的 sampler.log + os_log（PC 侧 syslog live 兜底）；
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
extern int proc_pid_rusage(int pid, int flavor, void *buffer);
#ifndef PROC_PIDLISTFDS
#define PROC_PIDLISTFDS 1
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
#define VD_IOKIT_SEC   300
#define VD_CRASH_SEC   30
#define VD_AGG_SEC     300
#define VD_ROTATE_BYTES (2 * 1024 * 1024)
#define VD_ROTATE_KEEP  (1024 * 1024)
#define VD_HIST        120
#define VD_MAX_BASES   6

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
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_run = 1;

// ------------------------------------------------------------------ 观察名单

static const char *g_watch[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "audiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "mobileslideshow",
    "MobileSlideShow", "WeChat", "SpringBoard", "CallAudioService",
    "CallAssistTool", "backboardd", "photoanalysisd", "mediaanalysisd",
    "containermanagerd", "extensiond"
};
#define NWATCH ((int)(sizeof(g_watch) / sizeof(g_watch[0])))

static const char *g_crash_interest[] = {
    "photolibraryd", "mediaplaybackd", "videocodecd", "mediaparserd",
    "mediaserverd", "audiomxd", "coreaudiod", "audiod", "mediaremoted",
    "medialibraryd", "assetsd", "appstored", "mobileslideshow",
    "MobileSlideShow", "WeChat", "JetsamEvent", "backboardd",
    "SpringBoard", "extensiond", "CallAudioService", "videodiagd"
};
#define NCINTEREST ((int)(sizeof(g_crash_interest) / sizeof(g_crash_interest[0])))

struct sample { long ts; int pid; int fds; double fp_mb; };
struct watched {
    const char *name;
    int last_pid;   // 0=从未见到  -1=已知不在  >0=上次见到的 pid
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

static int vd_body_has_tag(const char *line, const char *tag);   // 定义在路径自描述一节之前

static void vd_open_logfile(struct basedir *b) {
    char path[768];
    snprintf(path, sizeof(path), "%s/sampler.log", b->logdir);
    if (b->fp) { fclose(b->fp); b->fp = NULL; }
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

static void vd_emit(const char *line) {
    // stdout 只回显非高频行（[sample] 每 30s 约 15 行；行首是 "[ts up=..]"，要看行体）
    if (!vd_body_has_tag(line, "[sample]")) { fputs(line, stdout); fputc('\n', stdout); fflush(stdout); }
    os_log(OS_LOG_DEFAULT, "videodiagd %{public}s", line);
    pthread_mutex_lock(&g_log_mutex);
    for (int i = 0; i < g_nbase; i++) {
        if (!g_bases[i].fp) vd_open_logfile(&g_bases[i]);
        if (!g_bases[i].fp) continue;
        fseek(g_bases[i].fp, 0, SEEK_END);
        if (ftell(g_bases[i].fp) > VD_ROTATE_BYTES) {
            vd_open_logfile(&g_bases[i]);   // 重开时执行裁剪
            if (!g_bases[i].fp) continue;
        }
        fprintf(g_bases[i].fp, "%s\n", line);
        fflush(g_bases[i].fp);
    }
    pthread_mutex_unlock(&g_log_mutex);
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

// 启动诊断行：stdout + os_log 双写。build.5 实机教训：launchd 建的 daemon-stdout.log
// 普通用户读不出（Filza 分享/保存都失败），只走 stdout 的诊断等于没有——必须同时进 os_log。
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
            if (ws->last_pid > 0 && ws->last_pid != pid)
                vd_log("[RESTART] %s pid %d -> %d （崩溃重启或被杀，结合 CrashReporter 判读）",
                    ws->name, ws->last_pid, pid);
            else if (ws->last_pid < 0)
                vd_log("[sample] %s 出现 pid=%d（此前不在运行）", ws->name, pid);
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
            int shown = 0;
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
                shown++;
            }
            if (!shown) vd_log("[iokit] Classes=%ld，但无 AVD/AVE/Video/Codec/ANE 命中（类名可能不同，需换关键字）", (long)n);
        }
        free(keys);
        free(vals);
    }
    CFRelease(diag);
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
// 关注的宿主（容器元数据里的 MCMMetadataIdentifier 以明文出现，字节匹配即可）
static const char *g_target_bundles[] = {
    "com.apple.mobileslideshow", "com.tencent.xin", "com.apple.PhotosUIService", "com.apple.PhotosPicker", NULL
};

struct agg_off {
    char uuid[96];
    char bundle[128];   // 命中的 bundle id，未命中为空
    char src[512];      // 实际使用的日志相对路径
    long off;
    struct agg_off *next;
};
static struct agg_off *g_offsets;
static int vd_agg_fail_count = 0;

static struct agg_off *vd_offset_slot(const char *uuid) {
    struct agg_off *o = g_offsets;
    while (o) {
        if (strcmp(o->uuid, uuid) == 0) return o;
        o = o->next;
    }
    o = (struct agg_off *)malloc(sizeof(struct agg_off));
    if (!o) return NULL;
    memset(o, 0, sizeof(*o));
    snprintf(o->uuid, sizeof(o->uuid), "%s", uuid);
    o->next = g_offsets;
    g_offsets = o;
    return o;
}

static void vd_bundle_for_container(const char *appsdir, const char *uuid, char *out, size_t outsz) {
    out[0] = 0;
    char p[1100];
    snprintf(p, sizeof(p), "%s/%s/.com.apple.mobile_container_manager.metadata.plist", appsdir, uuid);
    FILE *f = fopen(p, "rb");
    if (!f) return;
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

static void vd_aggregate_logs(void) {
    if (g_nbase == 0) return;
    char appsdir[700];
    snprintf(appsdir, sizeof(appsdir), "%s/Containers/Data/Application", g_mobile);
    DIR *d = opendir(appsdir);
    if (!d) {
        if ((vd_agg_fail_count++ % 40) == 0)
            vd_log("[agg] opendir %s failed errno=%d（每 40 次记一条）", appsdir, errno);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        struct agg_off *slot = vd_offset_slot(e->d_name);
        if (!slot) break;
        if (!slot->bundle[0] && !slot->src[0]) {
            // 首次见到该容器：识别归属并记一条映射，Filza 里照着 UUID 就能直接找到
            char bundle[128];
            vd_bundle_for_container(appsdir, e->d_name, bundle, sizeof(bundle));
            if (bundle[0]) {
                snprintf(slot->bundle, sizeof(slot->bundle), "%s", bundle);
                vd_log("[container] %s -> %s/%s", bundle, appsdir, e->d_name);
            }
        }
        if (!slot->bundle[0]) continue;   // 只聚合关注宿主的容器，别的 App 不碰

        char logp[1200];
        struct stat st;
        int have = 0;
        for (int c = 0; g_log_cands[c] && !have; c++) {
            // 已锁定某个落点后就不再换（避免两处都有时来回跳）
            if (slot->src[0] && strcmp(slot->src, g_log_cands[c]) != 0) continue;
            snprintf(logp, sizeof(logp), "%s/%s/%s", appsdir, e->d_name, g_log_cands[c]);
            if (stat(logp, &st) == 0 && S_ISREG(st.st_mode)) {
                if (!slot->src[0]) snprintf(slot->src, sizeof(slot->src), "%s", g_log_cands[c]);
                have = 1;
            }
        }
        if (!have || st.st_size == 0) continue;
        long off = slot->off;
        if (st.st_size < off) {
            vd_log("[agg] %s 日志被裁剪（rotate），重读全量", slot->bundle);
            off = 0;
        }
        if (st.st_size == off) continue;
        FILE *src = fopen(logp, "rb");
        if (!src) continue;
        const char *shortn = strrchr(slot->bundle, '.');
        shortn = shortn ? shortn + 1 : slot->bundle;
        char outp[820];
        snprintf(outp, sizeof(outp), "%s/combined-%s.log", g_bases[0].logdir, shortn);
        FILE *dst = fopen(outp, "a");
        if (!dst) { fclose(src); continue; }
        if (off == 0) {
            char first[512];
            first[0] = 0;
            if (fgets(first, sizeof(first), src)) {
                char *nl = strchr(first, '\n');
                if (nl) *nl = 0;
                fprintf(dst, "[agg-head] bundle=%s container=%.8s src=%s\n    %s\n",
                    slot->bundle, e->d_name, slot->src, first);
            }
            vd_log("[agg] %s 新发现日志 → %s", slot->bundle, outp);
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
    closedir(d);
}

// ------------------------------------------- 4b) tweak 侧"我已注入"/心跳通知

static int vd_hb_seen[1024];

static void vd_tweak_notify(const char *kind, int token, int throttle) {
    uint64_t state = 0;
    notify_get_state(token, &state);
    int pid = (int)state;
    char name[128] = "?";
    if (pid <= 0 || proc_name(pid, name, sizeof(name)) <= 0) snprintf(name, sizeof(name), "?");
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
    fclose(g);
}

// ------------------------------------------------------------------- main

static void vd_on_term(int sig) { (void)sig; g_run = 0; }

int main(int argc, char **argv) {
    (void)argc;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    umask(022);   // 自己建的日志文件 0644（launchd 的 umask 可能是 077）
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

    vd_log("===== videodiagd hello build=" VD_STR(VD_BUILD) " pid=%d mobile=%s =====",
        getpid(), g_mobile);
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

    double t0 = vd_mono();
    double next_iokit = t0 + 5, next_agg = t0 + 10, now;
    int loop = 0;
    while (g_run) {
        vd_sample_procs();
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
        if (++loop % 120 == 0)   // 约每小时一条心跳，证明守护仍在
            vd_log("[beat] alive loops=%d bases=%d", loop, g_nbase);
        for (int i = 0; i < VD_SAMPLE_SEC && g_run; i++) sleep(1);
    }
    vd_log("videodiagd exit");
    return 0;
}
