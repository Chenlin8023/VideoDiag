// =============================================================================
//  vd_selftest_agg.c — videodiagd「日志聚合 + fd 扫描」宿主自测（与 selftest_daemon_log.sh 配套）
//
//  被测代码同样不是副本：脚本从 videodiagd.c 切出「日志核心」和「4) 容器日志聚合」两段原样编入。
//  Darwin 专有部分换成模拟：
//    - proc_pidinfo：按 xnu 的布局伪造返回缓冲（vnode_info 头部状态字段 → vi_statfs → vi_name →
//      vi_path，后面再跟 proc_fileinfo），并在状态字段/尾部掺入 "NUL + /x" 之类的干扰串；
//    - 容器目录：在工作目录下搭一棵假的 /var/mobile/Containers/Data 树。
//  验证的是用户实机反馈"combined-mobileslideshow.log 一直没生成"这条链路：
//    A1 首轮聚合：四个容器的日志各自产出 combined-<宿主>.log，[agg-head] 正确，摘要行正确
//    A2 增量：只追加新字节，旧内容不重复
//    A3 日志被裁剪变小：从头重读
//    A4 日志消失/重现：只记一次"已不存在"，重现后从头聚合
//    F1 fd 扫描：从伪造的内核缓冲里准确取出 VideoDiag.log 路径，路径样本取最长的一条
//    F2 fd 扫描发现的日志登记为聚合源并产出 combined
//    F3 与容器扫描命中同一文件时不重复登记
//    F4 进程没打开日志 / fd 表读不到：各自的说明行
//    A5 两个线程并发聚合 + 一个线程写日志：不崩、不卡
//
//  用法：vd_selftest_agg <workdir>   退出码 0 = 全部通过。
// =============================================================================
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>

#define VD_ROTATE_BYTES (2 * 1024 * 1024)
#define VD_ROTATE_KEEP   (1024 * 1024)
#define VD_RING          400
#define VD_RING_LINE     768
#define VD_FDVI_BUF      (16 * 1024)
#define PROC_PIDLISTFDS  1
#define PROC_PIDFDVNODEPATHINFO 2
#define PROX_FDTYPE_VNODE 1

#define OS_LOG_DEFAULT 0
#define os_log(...) ((void)0)

struct basedir {
    char base[420];
    char real[1024];
    char logdir[640];
    int apps;
    FILE *fp;
};
static struct basedir g_bases[2];
static int g_nbase = 1;
static pthread_mutex_t g_log_mutex;
static pthread_mutex_t g_agg_mutex;
static char g_mobile[512];
static double vd_uptime(void) { return 1.0; }

// 观察名单只留两个注入宿主；采样函数不在被测范围，last_pid 由测试直接写
static const char *g_watch[] = { "MobileSlideShow", "WeChat" };
#define NWATCH 2
struct watched { int last_pid; };
static struct watched g_w[NWATCH];
static int vd_is_inject_host(int w) { (void)w; return 1; }

// ---------------------------------------------------------------- proc_pidinfo 模拟
struct fakefd { int fd; unsigned type; const char *statfs; const char *name; const char *path; };
static struct fakefd g_fake[16];
static int g_nfake = 0;
static int g_fake_fail = 0;
#define FS_OFF_STATFS 2900
#define FS_OFF_NAME  3950
#define FS_OFF_PATH  4980
#define FS_OFF_PFI   6004
#define FS_SIZE      6100

int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize) {
    (void)pid;
    if (g_fake_fail) { errno = ESRCH; return -1; }
    if (flavor == PROC_PIDLISTFDS) {
        if (!buffer) return g_nfake * 8;
        int cap = buffersize / 8, n = g_nfake < cap ? g_nfake : cap;
        for (int i = 0; i < n; i++) {
            int32_t fd = g_fake[i].fd;
            uint32_t type = g_fake[i].type;
            memcpy((uint8_t *)buffer + i * 8, &fd, 4);
            memcpy((uint8_t *)buffer + i * 8 + 4, &type, 4);
        }
        return n * 8;
    }
    errno = EINVAL;
    return -1;
}

// 与 xnu 一致：路径 flavor 属于 proc_pidfdinfo（=2），vnode 的 proc_fdtype 是 1
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int buffersize) {
    (void)pid;
    if (g_fake_fail) { errno = ESRCH; return -1; }
    if (flavor == PROC_PIDFDVNODEPATHINFO) {
        if (buffersize < FS_SIZE) { errno = ENOMEM; return -1; }
        const struct fakefd *ff = NULL;
        for (int i = 0; i < g_nfake; i++)
            if (g_fake[i].fd == fd) { ff = &g_fake[i]; break; }
        if (!ff || ff->type != PROX_FDTYPE_VNODE) { errno = EBADF; return -1; }
        uint8_t *b = (uint8_t *)buffer;   // 调用方已清零（与 xnu 的 bzero 对应）
        // vnode_info 头部的状态字段：非零字节，并掺一个 "NUL '/' NUL" 干扰串
        for (int i = 0; i < 48; i++) b[i] = (uint8_t)(i * 3 + 1);
        b[40] = 0; b[41] = '/'; b[42] = 0;
        strcpy((char *)b + FS_OFF_STATFS, ff->statfs);
        strcpy((char *)b + FS_OFF_NAME, ff->name);
        strcpy((char *)b + FS_OFF_PATH, ff->path);
        // vip_path 之后的 proc_fileinfo：同样掺一个以 '/' 开头的短串
        b[FS_OFF_PFI + 8] = 0; b[FS_OFF_PFI + 9] = '/'; b[FS_OFF_PFI + 10] = 'x'; b[FS_OFF_PFI + 11] = 0;
        return FS_SIZE;
    }
    errno = EINVAL;
    return -1;
}

#include "vd_logslice.inc"
#include "vd_aggslice.inc"

// ------------------------------------------------------------------------ 测试
static int g_fail = 0;
#define TOUT stderr
#define CHECK(cond, ...) do { \
    if (!(cond)) { g_fail++; fprintf(TOUT, "  FAIL: "); fprintf(TOUT, __VA_ARGS__); fprintf(TOUT, "\n"); } \
    else         {            fprintf(TOUT, "  ok:   "); fprintf(TOUT, __VA_ARGS__); fprintf(TOUT, "\n"); } \
} while (0)

static char *slurp(const char *path, long *len) {
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    size_t r = fread(b, 1, (size_t)n, f);
    b[r] = 0;
    fclose(f);
    *len = (long)r;
    return b;
}

static int count_str(const char *hay, const char *needle) {
    int n = 0;
    if (!hay) return 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

static void wf(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fputs(content, f);
    fclose(f);
}

static void af(const char *path, const char *content) {
    FILE *f = fopen(path, "a");
    if (!f) { perror(path); exit(2); }
    fputs(content, f);
    fclose(f);
}

static const char *UA = "11111111-2222-3333-4444-555555555555";   // 相册
static const char *UB = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";   // 微信
static const char *UC = "CCCCCCCC-0000-0000-0000-000000000001";   // 识别不出宿主
static const char *UP = "PPPPPPPP-0000-0000-0000-000000000001";   // 扩展容器
static char g_logA[1024], g_logB[1024], g_logC[1024], g_logP[1024];
static char g_comb_dir[1024], g_sampler[1024];

static void combined(const char *name, char *out, size_t outsz) {
    snprintf(out, outsz, "%s/combined-%s.log", g_comb_dir, name);
}

// sampler.log 里含有某片段的行（从最近一次标记之后找）
static int sampler_has(const char *needle) {
    long n;
    char *s = slurp(g_sampler, &n);
    int ok = (s && strstr(s, needle)) ? 1 : 0;
    free(s);
    return ok;
}

static void fd_table(const char *video_path) {
    g_nfake = 0;
    g_fake[g_nfake++] = (struct fakefd){ 0, 1, "/", "sandbox.log", "/private/var/mobile/Library/Logs/sandbox.log" };
    g_fake[g_nfake++] = (struct fakefd){ 1, 2, "", "", "" };   // socket（type 2）：没有路径
    g_fake[g_nfake++] = (struct fakefd){ 3, 1, "/", "VideoDiag.log", video_path ? video_path : "" };
    g_fake[g_nfake++] = (struct fakefd){ 7, 1, "/", "x.sqlite",
        "/private/var/mobile/Containers/Data/Application/AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE/Library/Caches/x.sqlite" };
}

static int count_slots_with_src(const char *src) {
    int n = 0;
    for (struct agg_off *o = g_offsets; o; o = o->next)
        if (strcmp(o->src, src) == 0) n++;
    return n;
}

static void *agg_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 15; i++) vd_aggregate_logs();
    return NULL;
}

static void *log_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000; i++) vd_log("noise %d", i);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <workdir>\n", argv[0]); return 2; }
    int nullfd = open("/dev/null", O_WRONLY);
    if (nullfd >= 0) { dup2(nullfd, 1); close(nullfd); }
    setvbuf(TOUT, NULL, _IOLBF, 0);
    vd_init_recursive(&g_log_mutex);
    vd_init_recursive(&g_agg_mutex);
    if (vd_mkdir_p(argv[1]) != 0) { perror("workdir"); return 2; }

    snprintf(g_mobile, sizeof(g_mobile), "%s/mobile", argv[1]);
    snprintf(g_comb_dir, sizeof(g_comb_dir), "%s/logs", argv[1]);
    snprintf(g_bases[0].logdir, sizeof(g_bases[0].logdir), "%s", g_comb_dir);
    snprintf(g_sampler, sizeof(g_sampler), "%s/sampler.log", g_comb_dir);
    vd_mkdir_p(g_comb_dir);
    vd_open_logfile(&g_bases[0]);

    char p[2048];
    snprintf(p, sizeof(p), "%s/Containers/Data/Application/%s/Library/Logs", g_mobile, UA); vd_mkdir_p(p);
    snprintf(p, sizeof(p), "%s/Containers/Data/Application/%s", g_mobile, UA);
    // 元数据文件里 bundle id 以明文出现（与真实二进制 plist 一致，代码用 memmem 找）
    char meta[2048];
    snprintf(meta, sizeof(meta), "%s/.com.apple.mobile_container_manager.metadata.plist", p);
    wf(meta, "\x01\x02" "MCMMetadataIdentifier" "\x03" "com.apple.mobileslideshow" "\x04");
    snprintf(g_logA, sizeof(g_logA), "%s/Library/Logs/VideoDiag.log", p);
    wf(g_logA, "===== LOAD VideoDiag build=\"t\" proc=MobileSlideShow pid=10 bundle=com.apple.mobileslideshow uptime=1.0h =====\n[1] photo request\n");
    snprintf(p, sizeof(p), "%s/Containers/Data/Application/%s/Library/Caches", g_mobile, UB); vd_mkdir_p(p);
    snprintf(g_logB, sizeof(g_logB), "%s/Containers/Data/Application/%s/Library/Caches/VideoDiag.log", g_mobile, UB);
    wf(g_logB, "===== LOAD VideoDiag build=\"t\" proc=WeChat pid=11 bundle=com.tencent.xin uptime=1.0h =====\n[1] play\n");
    snprintf(p, sizeof(p), "%s/Containers/Data/Application/%s/tmp", g_mobile, UC); vd_mkdir_p(p);
    snprintf(g_logC, sizeof(g_logC), "%s/Containers/Data/Application/%s/tmp/VideoDiag.log", g_mobile, UC);
    wf(g_logC, "no header here\n[1] x\n");
    snprintf(p, sizeof(p), "%s/Containers/Data/PluginKitPlugin/%s/tmp", g_mobile, UP); vd_mkdir_p(p);
    snprintf(g_logP, sizeof(g_logP), "%s/Containers/Data/PluginKitPlugin/%s/tmp/VideoDiag.log", g_mobile, UP);
    wf(g_logP, "===== LOAD bundle=com.apple.PhotosPicker =====\n[ext]\n");

    char cA[1024], cB[1024], cU[1024], cP[1024], *s;
    long n;

    fprintf(TOUT, "A1 首轮聚合（3 个应用容器 + 1 个扩展容器）\n");
    vd_aggregate_logs();
    combined("mobileslideshow", cA, sizeof(cA));
    combined("xin", cB, sizeof(cB));
    combined("unknown_CCCCCCCC_", cU, sizeof(cU));
    combined("PhotosPicker", cP, sizeof(cP));
    s = slurp(cA, &n);
    CHECK(s && strstr(s, "[agg-head] bundle=com.apple.mobileslideshow container=11111111-2222-3333-4444-555555555555 src=")
          && strstr(s, "===== LOAD VideoDiag") && strstr(s, "[1] photo request"), "combined-mobileslideshow.log 产出，头部与首行正确");
    free(s);
    s = slurp(cB, &n);
    CHECK(s && strstr(s, "[agg-head] bundle=com.tencent.xin") && strstr(s, "[1] play"), "combined-xin.log 产出（宿主名取自日志头）");
    free(s);
    s = slurp(cU, &n);
    CHECK(s && strstr(s, "[agg-head] bundle=unknown(CCCCCCCC) container=CCCCCCCC-0000-0000-0000-000000000001"),
          "识别不出宿主的容器也聚合，名字带 UUID 前缀");
    free(s);
    s = slurp(cP, &n);
    CHECK(s && strstr(s, "bundle=com.apple.PhotosPicker") && strstr(s, "[ext]"), "扩展容器的日志也聚合");
    free(s);
    CHECK(sampler_has("[agg] 第 1 轮：应用容器 3 + 扩展容器 1，命中日志文件 4，在用的日志源 4 个："), "首轮摘要行（容器数/命中数/日志源数）");
    CHECK(sampler_has(" com.apple.mobileslideshow(") && sampler_has(" com.tencent.xin(") &&
          sampler_has(" unknown(CCCCCCCC)(") && sampler_has(" com.apple.PhotosPicker("), "摘要行列出全部 4 个日志源及大小");

    fprintf(TOUT, "A2 增量\n");
    af(g_logA, "[2] second\n");
    vd_aggregate_logs();
    s = slurp(cA, &n);
    CHECK(s && count_str(s, "[2] second\n") == 1 && count_str(s, "[1] photo request\n") == 1, "只追加新字节，旧内容不重复");
    free(s);

    fprintf(TOUT, "A3 日志被裁剪变小（tweak 自己的 rotate）\n");
    wf(g_logA, "[rotate] trimmed\n[3] third\n");
    vd_aggregate_logs();
    s = slurp(cA, &n);
    CHECK(s && strstr(s, "[3] third") && count_str(s, "[agg-head] bundle=com.apple.mobileslideshow container=1111") == 2,
          "从头重读并再记一次头部");
    free(s);

    fprintf(TOUT, "A4 日志消失与重现\n");
    unlink(g_logB);
    vd_aggregate_logs();
    CHECK(sampler_has("[agg] com.tencent.xin 日志文件已不存在："), "消失只记一次说明行");
    vd_aggregate_logs();
    s = slurp(g_sampler, &n);
    CHECK(s && count_str(s, "[agg] com.tencent.xin 日志文件已不存在：") == 1, "下一轮不重复记");
    free(s);
    wf(g_logB, "[1] play again\n");
    vd_aggregate_logs();
    s = slurp(cB, &n);
    CHECK(s && strstr(s, "[1] play again") && count_str(s, "[agg-head] bundle=com.tencent.xin") == 2, "重现后从头聚合");
    free(s);

    fprintf(TOUT, "F1 fd 扫描解析（伪造内核缓冲，含干扰串）\n");
    char elsewhere[1024];
    snprintf(elsewhere, sizeof(elsewhere), "%s/elsewhere/VideoDiag.log", argv[1]);
    snprintf(p, sizeof(p), "%s/elsewhere", argv[1]);
    vd_mkdir_p(p);
    wf(elsewhere, "fd-source\n");
    fd_table(elsewhere);
    struct fdscan fs;
    CHECK(vd_fd_scan_pid(10, &fs) == 0 && fs.nfd == 4 && fs.npath == 3, "fd 数与有路径的文件数正确");
    CHECK(strcmp(fs.path, elsewhere) == 0, "准确取出 VideoDiag.log 的完整路径（不受 /x 干扰串影响）");
    CHECK(strstr(fs.sample, "x.sqlite") != NULL, "路径样本取最长的一条真实路径");

    fprintf(TOUT, "F2 fd 扫描发现的日志登记为聚合源\n");
    g_w[0].last_pid = 10;
    vd_aggregate_logs();
    CHECK(count_slots_with_src(elsewhere) == 1, "登记了一个 F: 聚合源");
    s = slurp(cA, &n);
    CHECK(s && strstr(s, "container=fd src=") && strstr(s, elsewhere) && strstr(s, "fd-source"), "内容进了 combined-mobileslideshow.log");
    free(s);
    CHECK(sampler_has("[fdscan] MobileSlideShow pid=10 fds=4 有路径的文件=3 → 注入层日志打开在："), "[fdscan] 结论行");

    fprintf(TOUT, "F3 与容器扫描命中同一文件时不重复登记\n");
    fd_table(g_logA);
    vd_aggregate_logs();
    CHECK(count_slots_with_src(g_logA) == 1, "同一文件只有一个聚合源");
    s = slurp(cA, &n);
    CHECK(s && count_str(s, "src=") >= 1, "聚合照常");
    free(s);

    fprintf(TOUT, "F4 进程没打开日志 / fd 表读不到\n");
    fd_table(NULL);
    vd_aggregate_logs();
    CHECK(sampler_has("→ 进程里没有打开着的 VideoDiag.log（注入层没加载，或三处落点都写不进去）；路径样本："),
          "没找到时给出说明与路径样本");
    g_fake_fail = 1;
    g_w[0].last_pid = 77;
    vd_aggregate_logs();
    CHECK(sampler_has("[fdscan] MobileSlideShow pid=77 读不到文件描述符表 errno=3"), "fd 表读不到时给出 errno");
    g_fake_fail = 0;

    fprintf(TOUT, "A5 并发：2 个聚合线程 + 1 个日志线程\n");
    pthread_t th[3];
    pthread_create(&th[0], NULL, agg_worker, NULL);
    pthread_create(&th[1], NULL, agg_worker, NULL);
    pthread_create(&th[2], NULL, log_worker, NULL);
    for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
    CHECK(1, "全部线程结束（没有卡死、没有崩）");

    fprintf(TOUT, "== %s（失败 %d 项）==\n", g_fail ? "FAILED" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
