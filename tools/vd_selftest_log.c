// =============================================================================
//  vd_selftest_log.c — videodiagd「日志核心」宿主自测（与 selftest_daemon_log.sh 配套）
//
//  被测代码不是副本：脚本用 awk 从 videodiagd.c 原样切出 vd_open_logfile / vd_emit / vd_log /
//  重建回放 / 环形缓冲这几段，生成 vd_logslice.inc 后由本文件 #include。守护本体只能在 iOS 上跑，
//  这里把 Darwin 专有部分换成空实现，只验证逻辑：
//    T1 日志文件缺失时第一条日志就建出文件（build.9 在这里永久冻结）
//    T2 运行中被删 → 下一条日志自动重建，并回放内存里最近 N 行
//    T3 被替换成别的文件 → 接着往新文件写
//    T4 超限裁剪仍然生效
//    T5 多线程并发写 + 反复删文件：不卡死、不丢最终输出
//    T6 多个日志目录同时写
//
//  用法：vd_selftest <recursive:0|1> <workdir>
//  退出码 0 = 全部通过。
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
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>

// 与 videodiagd.c 保持一致的两项被调小，以便 T4 能触发裁剪
#define VD_ROTATE_BYTES (100 * 1024)
#define VD_ROTATE_KEEP   (32 * 1024)
#define VD_RING          400
#define VD_RING_LINE     768

// Darwin 专有部分的空实现
#define OS_LOG_DEFAULT 0
#define os_log(...) ((void)0)

struct basedir {
    char base[420];
    char real[1024];
    char logdir[640];
    int apps;
    FILE *fp;
};
static struct basedir g_bases[4];
static int g_nbase = 1;
static pthread_mutex_t g_log_mutex;
static double vd_uptime(void) { return 1.0; }

static void test_init_recursive(pthread_mutex_t *m) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

#include "vd_logslice.inc"

static int g_fail = 0;
// 被测代码会把每条日志回显到 stdout（守护本体的行为）；结果统一走 stderr，脚本里不会淹掉
#define TOUT stderr
#define CHECK(cond, ...) do { \
    if (!(cond)) { g_fail++; fprintf(TOUT, "  FAIL: "); fprintf(TOUT, __VA_ARGS__); fprintf(TOUT, "\n"); } \
    else         {            fprintf(TOUT, "  ok:   "); fprintf(TOUT, __VA_ARGS__); fprintf(TOUT, "\n"); } \
} while (0)

static int count_str(const char *hay, const char *needle) {
    int n = 0;
    if (!hay) return 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle)) n++;
    return n;
}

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

static void sampler_path(int i, char *out, size_t outsz) {
    snprintf(out, outsz, "%s/sampler.log", g_bases[i].logdir);
}

static void t1_startup_missing(void) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    unlink(p);
    fprintf(TOUT, "T1 日志文件缺失时启动\n");
    vd_log("videodiagd hello");
    CHECK(access(p, F_OK) == 0, "第一条日志即建出文件");
    long n;
    char *s = slurp(p, &n);
    CHECK(s && strstr(s, "videodiagd hello"), "hello 行已落进文件");
    free(s);
}

static void t2_delete_midrun(int expect_replay) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    fprintf(TOUT, "T2 运行中删除日志文件%s\n", expect_replay ? "" : "（旧代码，只看是否还活着）");
    // 环形缓冲此时是 T1 的 1 行 + 这里的 450 行 = 451 行，留最近 400 行 = line51..line450
    for (int i = 1; i <= 450; i++) vd_log("line %d", i);
    unlink(p);
    CHECK(access(p, F_OK) != 0, "文件已被删除");
    vd_log("after-delete");
    CHECK(access(p, F_OK) == 0, "删除后的下一条日志自动重建文件");
    long n;
    char *s = slurp(p, &n);
    CHECK(s && strstr(s, "] after-delete\n"), "重建后的文件含新日志");
    if (expect_replay) {
        CHECK(s && strstr(s, "[log] sampler.log 此前不在磁盘上"), "重建带说明行");
        CHECK(s && strstr(s, "] line 450\n") && strstr(s, "] line 51\n"), "回放含删除前的最后 400 行（51 起）");
        CHECK(s && !strstr(s, "] line 50\n") && !strstr(s, "videodiagd hello"), "第 400 行之前的已滚出缓冲");
        CHECK(s && count_str(s, "] after-delete\n") == 1, "触发重建的那一行只写一次（回放不含它）");
        char *a = s ? strstr(s, "] line 100\n") : NULL, *b = s ? strstr(s, "] line 200\n") : NULL;
        CHECK(a && b && a < b, "回放按时间先后排列");
    }
    free(s);
}

static void t3_replaced(void) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    fprintf(TOUT, "T3 日志文件被替换成另一个文件\n");
    unlink(p);
    FILE *z = fopen(p, "w");
    if (z) { fputs("user-made\n", z); fclose(z); }
    vd_log("x2");
    long n;
    char *s = slurp(p, &n);
    CHECK(s && strstr(s, "user-made") && strstr(s, "] x2\n"), "接着往新文件写（替换前的内容保留）");
    free(s);
}

static void t4_rotation(void) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    fprintf(TOUT, "T4 超限裁剪\n");
    unlink(p);
    vd_log("r0");
    for (int i = 0; i < 1000; i++)
        vd_log("rot %d aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", i);
    struct stat st;
    long n;
    char *s = slurp(p, &n);
    CHECK(s && strstr(s, "[rotate]"), "裁剪标记已写入");
    if (s) free(s);
    CHECK(stat(p, &st) == 0 && st.st_size < VD_ROTATE_BYTES + 8 * 1024, "裁剪后大小回到阈值以下（现 %ld B）",
        stat(p, &st) == 0 ? (long)st.st_size : -1L);
    vd_log("after-rotate");
    s = slurp(p, &n);
    CHECK(s && strstr(s, "] after-rotate\n"), "裁剪后继续正常写");
    if (s) free(s);
}

static void *writer(void *arg) {
    long id = (long)arg;
    for (int i = 0; i < 3000; i++) vd_log("w%ld %d", id, i);
    return NULL;
}

static void *deleter(void *arg) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    (void)arg;
    for (int i = 0; i < 600; i++) {
        usleep(1500);
        unlink(p);
    }
    return NULL;
}

static void t5_threads(void) {
    char p[1024];
    sampler_path(0, p, sizeof(p));
    fprintf(TOUT, "T5 4 个写线程 + 1 个反复删文件的线程\n");
    pthread_t th[5];
    for (long i = 0; i < 4; i++) pthread_create(&th[i], NULL, writer, (void *)i);
    pthread_create(&th[4], NULL, deleter, NULL);
    for (int i = 0; i < 5; i++) pthread_join(th[i], NULL);
    CHECK(1, "全部线程结束（没有卡死）");
    vd_log("final");
    long n;
    char *s = slurp(p, &n);
    CHECK(s && strstr(s, "] final\n"), "收尾日志在文件里");
    free(s);
}

static void t6_two_dirs(void) {
    fprintf(TOUT, "T6 两个日志目录\n");
    g_nbase = 2;
    vd_log("both");
    int ok = 1;
    for (int i = 0; i < 2; i++) {
        char p[1024];
        long n;
        sampler_path(i, p, sizeof(p));
        char *s = slurp(p, &n);
        if (!s || !strstr(s, "] both\n")) ok = 0;
        free(s);
    }
    g_nbase = 1;
    CHECK(ok, "两个目录的 sampler.log 都收到");
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s <recursive:0|1> <expect_replay:0|1> <workdir>\n", argv[0]); return 2; }
    int recursive = atoi(argv[1]), expect_replay = atoi(argv[2]);
    if (recursive) test_init_recursive(&g_log_mutex);
    else g_log_mutex = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    if (vd_mkdir_p(argv[3]) != 0) { perror("mkdir workdir"); return 2; }
    for (int i = 0; i < 2; i++) {
        snprintf(g_bases[i].logdir, sizeof(g_bases[i].logdir), "%s/dir%d", argv[3], i);
        vd_mkdir_p(g_bases[i].logdir);
    }
    // 被测代码往 stdout 回显每条日志（守护本体的行为）；丢掉，免得淹掉测试结果
    int nullfd = open("/dev/null", O_WRONLY);
    if (nullfd >= 0) { dup2(nullfd, 1); close(nullfd); }
    setvbuf(TOUT, NULL, _IOLBF, 0);
    fprintf(TOUT, "== 日志核心自测（%s 锁）==\n", recursive ? "递归" : "非递归");
    t1_startup_missing();
    t2_delete_midrun(expect_replay);
    t3_replaced();
    t4_rotation();
    t5_threads();
    t6_two_dirs();
    fprintf(TOUT, "== %s（失败 %d 项）==\n", g_fail ? "FAILED" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
