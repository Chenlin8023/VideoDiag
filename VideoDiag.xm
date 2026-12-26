// =============================================================================
//  VideoDiag.xm — 相册视频"用一段时间后播不了"诊断注入层
//
//  注入面：com.apple.mobileslideshow（相册）/ com.tencent.xin（微信）/
//          com.tencent.mqq（QQ）/ PhotosUIService / PhotosPicker（PHPicker 宿主）
//
//  纯只读观察：所有 hook 只记录，不改变任何返回值/行为。
//  分诊定案（2026-12-20）：故障期其他 App 视频正常、黑屏完全不动无声、ldrestart 恢复
//  → 嫌疑集中在"相册库视频访问管线"（photolibraryd/PhotoKit/库文件沙盒扩展）。
//  本层要回答：库视频请求到底死在哪一环（PhotoKit 回调没来 / 沙盒扩展拒了 /
//  文件读不了 / item 永不就绪 / 解码资源忙），以及当时是谁 hook 着媒体类。
//
//  日志：容器 NSHomeDirectory()/Library/Logs/VideoDiag.log（Filza 取）+ os_log 镜像。
//  root 守护 videodiagd 定期聚合本日志到 /var/mobile/Library/Logs/VideoDiag/。
// =============================================================================

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <Photos/Photos.h>
#import <CoreMedia/CoreMedia.h>
#import <VideoToolbox/VideoToolbox.h>
#import <AudioToolbox/AudioToolbox.h>
#import <os/log.h>
#import <os/proc.h>
#import <notify.h>
#import <dlfcn.h>
#import <mach-o/dyld.h>
#import <ptrauth.h>
#import <objc/runtime.h>
#import <mach/mach.h>
#import <mach/mach_port.h>
#import <sys/sysctl.h>
#import <sys/mount.h>
#import <sys/fcntl.h>
#import <sys/resource.h>
#import <unistd.h>
#import <stdio.h>
#import <errno.h>
#import <string.h>
#import <pthread.h>

// iOS 头文件把硬解 spec 键藏在 #if !TARGET_OS_IPHONE 里，符号实际有导出（SDK tbd 已核）
extern const CFStringRef kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder
    __attribute__((weak_import));
extern const CFStringRef kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder
    __attribute__((weak_import));

#define VD_STR2(x) #x
#define VD_STR(x) VD_STR2(x)
#ifndef VD_BUILD
#define VD_BUILD local
#endif

#define VD_LOG_PATH_REL @"Library/Logs/VideoDiag.log"
#define VD_LOG_CACHE_REL @"Library/Caches/VideoDiag.log"
#define VD_LOG_TMP_NAME  @"VideoDiag.log"
#define VD_TRIGGER_NAME  @"VideoDiag.trigger"
#define VD_PROBE_NAME   @"videodiag-probe.mp4"
#define VD_ROTATE_BYTES (2 * 1024 * 1024)
#define VD_ROTATE_KEEP  (1024 * 1024)
#define VD_MAX_ITEMS    256
#define VD_NOTIF_NAME   "com.chenlin8023.videodiag.snapshot"
#define VD_NOTIF_LOADED "com.chenlin8023.videodiag.loaded"
#define VD_NOTIF_HB     "com.chenlin8023.videodiag.hb"

static os_log_t vd_oslog;
static FILE *vd_fp;
static pthread_mutex_t vd_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t vd_q;        // 一切诊断工作串行在这条队列
static dispatch_source_t vd_hb;      // 心跳定时器（必须全局持有，LeakGuard 2.0.8 教训）
static int vd_enabled = 1;
static double vd_cooldown = 10.0;
static double vd_last_forensics = 0;
static NSHashTable *vd_items;        // weak，只在 vd_q 上访问
static int vd_skip_attach = 0;
static NSMutableString *vd_dyld_summary;
static NSMutableString *vd_imp_summary;
static NSMutableString *vd_prologue_summary;
static NSString *vd_probe_path;
static volatile int vd_probe_ready = 0;
static NSMutableArray *vd_recent;    // 最近事件环形缓冲（日志锁内访问）
static void *kVDContext = &kVDContext;
static void *kVDAssocKey = &kVDAssocKey;

// ------------------------------------------------------------------ 时间工具

static double vd_mono(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static double vd_uptime(void) {
    struct timeval boot;
    size_t sz = sizeof(boot);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boot, &sz, NULL, 0) != 0) return -1;
    struct timeval now;
    gettimeofday(&now, NULL);
    return (double)now.tv_sec - (double)boot.tv_sec;
}

static NSString *vd_wall(void) {
    static NSDateFormatter *fmt;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        fmt = [[NSDateFormatter alloc] init];
        fmt.dateFormat = @"MM-dd HH:mm:ss.SSS";
    });
    return [fmt stringFromDate:[NSDate date]];
}

// -------------------------------------------------------------------- 日志

// 日志落点按优先级解析：Library/Logs（首选，守护聚合器认这个）→ Library/Caches → tmp。
// build.1 教训：容器里默认没有 Library/Logs 目录，不建目录 fopen 会静默失败，
// 结果"没有 VideoDiag.log"被误读成"没注入"。
static NSString *vd_log_path;

static NSString *vd_resolve_log_path(void) {
    if (vd_log_path) return vd_log_path;
    NSFileManager *fm = [NSFileManager defaultManager];
    NSArray<NSString *> *cands = @[
        [NSHomeDirectory() stringByAppendingPathComponent:VD_LOG_PATH_REL],
        [NSHomeDirectory() stringByAppendingPathComponent:VD_LOG_CACHE_REL],
        [NSTemporaryDirectory() stringByAppendingPathComponent:VD_LOG_TMP_NAME],
    ];
    for (NSString *p in cands) {
        NSString *dir = [p stringByDeletingLastPathComponent];
        BOOL isDir = NO;
        if (![fm fileExistsAtPath:dir isDirectory:&isDir] || !isDir) {
            NSError *err = nil;
            if (![fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&err]) {
                if (vd_oslog) os_log(vd_oslog, "VideoDiag logdir create failed %{public}@ : %{public}@", dir, err ?: @"-");
                continue;
            }
        }
        if (![fm isWritableFileAtPath:dir]) {
            if (vd_oslog) os_log(vd_oslog, "VideoDiag logdir not writable %{public}@", dir);
            continue;
        }
        vd_log_path = p;
        break;
    }
    if (vd_oslog)
        os_log(vd_oslog, "VideoDiag logfile=%{public}@ home=%{public}@",
            vd_log_path ?: @"(none, os_log only)", NSHomeDirectory());
    return vd_log_path;
}

// 向守护进程报平安：notify state 带 pid，守护侧用 proc_name 还原进程名后落盘——
// 这条通道不依赖任何文件写入，是"tweak 到底注入了没有"的独立证据。
static void vd_notify(const char *name) {
    int tok = 0;
    if (notify_register_check(name, &tok) == NOTIFY_STATUS_OK)
        notify_set_state(tok, (uint64_t)getpid());
    notify_post(name);
}

static void vd_log_raw(NSString *line) {
    pthread_mutex_lock(&vd_log_mutex);
    NSString *path = vd_resolve_log_path();
    if (!vd_fp && path) vd_fp = fopen(path.fileSystemRepresentation, "a");
    if (vd_fp) {
        fseek(vd_fp, 0, SEEK_END);
        long sz = ftell(vd_fp);
        if (sz > VD_ROTATE_BYTES) {
            long keep = VD_ROTATE_KEEP;
            if (sz > keep) {
                fseek(vd_fp, sz - keep, SEEK_SET);
                char *buf = (char *)malloc((size_t)keep);
                size_t n = buf ? fread(buf, 1, (size_t)keep, vd_fp) : 0;
                fclose(vd_fp);
                vd_fp = path ? fopen(path.fileSystemRepresentation, "w") : NULL;
                if (vd_fp && n) fwrite(buf, 1, n, vd_fp);
                free(buf);
                if (vd_fp) fprintf(vd_fp, "\n[rotate] log trimmed to last %ld bytes\n", keep);
            }
        }
        fseek(vd_fp, 0, SEEK_END);
        fprintf(vd_fp, "%s\n", line.UTF8String);
        fflush(vd_fp);
    }
    pthread_mutex_unlock(&vd_log_mutex);
}

static void vd_log(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void vd_log(NSString *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    NSString *line = [[NSString alloc] initWithFormat:fmt arguments:a];
    va_end(a);
    NSString *full = [NSString stringWithFormat:@"[%@ %8.1f] %@", vd_wall(), vd_uptime(), line];
    vd_log_raw(full);
    // os_log 文本自带 VideoDiag 字样：PC 侧 `pymobiledevice3 syslog live -m ideoDiag` 一把抓出 tweak 与守护
    if (vd_oslog) os_log(vd_oslog, "VideoDiag %{public}s", full.UTF8String);
    pthread_mutex_lock(&vd_log_mutex);
    if (!vd_recent) vd_recent = [NSMutableArray new];
    [vd_recent addObject:line];
    if (vd_recent.count > 80) [vd_recent removeObjectsInRange:NSMakeRange(0, vd_recent.count - 80)];
    pthread_mutex_unlock(&vd_log_mutex);
}

// ------------------------------------------------------------------ 资源指标

static int vd_fd_count(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return -1;
    rlim_t lim = rl.rlim_cur;
    if (lim > 4096) lim = 4096;
    int n = 0;
    for (rlim_t i = 0; i < lim; i++) if (fcntl((int)i, F_GETFD) >= 0) n++;
    return n;
}

static int vd_port_count(void) {
    mach_port_name_array_t names = NULL;
    mach_msg_type_number_t nc = 0;
    mach_port_type_array_t types = NULL;
    mach_msg_type_number_t tc = 0;
    kern_return_t kr = mach_port_names(mach_task_self(), &names, &nc, &types, &tc);
    int r = (kr == KERN_SUCCESS) ? (int)nc : -1;
    vm_size_t nsz = (vm_size_t)nc * sizeof(mach_port_name_t);
    vm_size_t tsz = (vm_size_t)tc * sizeof(mach_port_type_t);
    if (names) vm_deallocate(mach_task_self(), (vm_address_t)names, nsz);
    if (types) vm_deallocate(mach_task_self(), (vm_address_t)types, tsz);
    return r;
}

static double vd_footprint_mb(void) {
    struct task_vm_info v;
    mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &c) == KERN_SUCCESS)
        return (double)v.phys_footprint / 1048576.0;
    return -1;
}

static double vd_avail_mem_mb(void) {
    return (double)os_proc_available_memory() / 1048576.0;
}

static int vd_thread_count(void) {
    thread_act_array_t list = NULL;
    mach_msg_type_number_t c = 0;
    if (task_threads(mach_task_self(), &list, &c) == KERN_SUCCESS) {
        int n = (int)c;
        if (list) vm_deallocate(mach_task_self(), (vm_address_t)list, (vm_size_t)c * sizeof(thread_act_t));
        return n;
    }
    return -1;
}

static double vd_disk_free_gb(void) {
    struct statfs s;
    if (statfs(NSHomeDirectory().fileSystemRepresentation, &s) == 0)
        return (double)s.f_bavail * (double)s.f_bsize / 1073741824.0;
    return -1;
}

static NSString *vd_metrics_line(void) {
    return [NSString stringWithFormat:
        @"[metrics] fd=%d ports=%d fp=%.0fMB avail=%.0fMB thr=%d liveItems=%lu diskFree=%.1fGB uptime=%.1fh",
        vd_fd_count(), vd_port_count(), vd_footprint_mb(), vd_avail_mem_mb(),
        vd_thread_count(), (unsigned long)vd_items.count, vd_disk_free_gb(), vd_uptime() / 3600.0];
}

// --------------------------------------------------- 层1：注入清单与 hook 溯源

static uintptr_t vd_strip_pac(uintptr_t p) {
#if __has_builtin(__builtin_ptrauth_strip)
#if defined(__PTRAUTH__) || defined(__arm64e__)
    return (uintptr_t)__builtin_ptrauth_strip((void *)p, ptrauth_key_asia);
#else
    return p;
#endif
#else
    return p;
#endif
}

static NSString *vd_basename(NSString *path) {
    NSString *b = [path lastPathComponent];
    return b ?: path;
}

// 某方法当前 IMP 落在哪个映像里（被哪个插件接管）
static NSString *vd_imp_owner(Class cls, SEL sel) {
    Method m = class_getClassMethod(cls, sel) ?: class_getInstanceMethod(cls, sel);
    if (!m) return @"(no method)";
    Dl_info d;
    if (!dladdr((void *)vd_strip_pac((uintptr_t)method_getImplementation(m)), &d) || !d.dli_fname)
        return @"(非映像地址)";
    return vd_basename([NSString stringWithUTF8String:d.dli_fname]);
}

// 相册授权状态自报。build.9 微信侧实机：`+[PHPhotoLibrary authorizationStatus]` 的 IMP 归属
// BioProtectPhotosProtection.dylib（应用锁的「相册保护」模块）。若故障时这里读到 1=受限/2=拒绝，
// 而系统设置里相册权限是允许——就是插件在进程内把授权答案改了。两个方法分开读：插件通常只
// hook 旧的那个，两者不一致本身就是 hook 的铁证。
static NSString *vd_auth_line(void) {
    long s = (long)[PHPhotoLibrary authorizationStatus];
    long s2 = -1;
    if ([PHPhotoLibrary respondsToSelector:@selector(authorizationStatusForAccessLevel:)])
        s2 = (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
    return [NSString stringWithFormat:
        @"[auth] 相册授权 status=%ld accessLevel(readWrite)=%ld  (0=未决定 1=受限 2=拒绝 3=允许 4=仅选中)  IMP: authorizationStatus<-%@  ForAccessLevel<-%@",
        s, s2,
        vd_imp_owner([PHPhotoLibrary class], @selector(authorizationStatus)),
        vd_imp_owner([PHPhotoLibrary class], @selector(authorizationStatusForAccessLevel:))];
}

static void vd_collect_dyld(void) {
    NSMutableString *o = [NSMutableString new];
    uint32_t n = _dyld_image_count();
    int kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        const char *nm = _dyld_get_image_name(i);
        if (!nm) continue;
        NSString *p = [NSString stringWithUTF8String:nm];
        if ([p hasPrefix:@"/System/Library"]) continue;
        if ([p hasPrefix:@"/usr/lib"]) continue;
        NSString *kind = @"other";
        if ([p containsString:@"/.jbroot-"] || [p containsString:@"TweakInject"] ||
            [p containsString:@"MobileSubstrate"] || [p containsString:@"roothide"] ||
            [p containsString:@"/Library/PreferenceLoader"]) kind = @"TWEAK";
        else if ([p containsString:@"/Containers/"]) kind = @"app";
        [o appendFormat:@"  [%@] %@\n", kind, p];
        kept++;
    }
    [o insertString:[NSString stringWithFormat:@"dyld images total=%u, non-system=%d:\n", n, kept]
            atIndex:0];
    vd_dyld_summary = o;
}

static void vd_collect_imp(void) {
    NSArray *clsNames = @[
        @"AVPlayer", @"AVPlayerItem", @"AVPlayerLayer", @"AVURLAsset", @"AVAsset",
        @"AVAssetExportSession", @"AVAssetReader", @"AVAssetWriter", @"AVAudioSession",
        @"AVAudioEngine", @"AVPlayerViewController", @"PHImageManager", @"PHPhotoLibrary",
        @"PHPickerViewController", @"UIImagePickerController"
    ];
    NSMutableDictionary<NSString *, NSMutableArray<NSString *> *> *byImg = [NSMutableDictionary new];
    int total = 0;
    for (NSString *cn in clsNames) {
        Class c = objc_getClass(cn.UTF8String);
        if (!c) continue;
        for (int pass = 0; pass < 2; pass++) {
            Class target = pass == 0 ? c : object_getClass(c);
            unsigned int cnt = 0;
            Method *ms = class_copyMethodList(target, &cnt);
            for (unsigned int i = 0; i < cnt; i++) {
                uintptr_t imp = (uintptr_t)method_getImplementation(ms[i]);
                uintptr_t a = vd_strip_pac(imp);
                Dl_info info;
                if (!dladdr((void *)a, &info) || !info.dli_fname) continue;
                NSString *f = [NSString stringWithUTF8String:info.dli_fname];
                if ([f hasPrefix:@"/System/Library"] || [f hasPrefix:@"/usr/lib"]) continue;
                SEL sel = method_getName(ms[i]);
                NSString *entry = [NSString stringWithFormat:@"%@%@%@",
                    cn, pass == 0 ? @" " : @"+", NSStringFromSelector(sel)];
                NSString *img = vd_basename(f);
                NSMutableArray *arr = byImg[img];
                if (!arr) { arr = [NSMutableArray new]; byImg[img] = arr; }
                [arr addObject:entry];
                total++;
            }
            free(ms);
        }
    }
    NSMutableString *o = [NSMutableString new];
    [o appendFormat:@"non-framework IMPs on media classes: %d\n", total];
    for (NSString *img in byImg) {
        NSMutableArray *arr = byImg[img];
        NSString *head = [[arr objectsAtIndexes:[NSIndexSet indexSetWithIndexesInRange:
            NSMakeRange(0, (NSUInteger)MIN((NSInteger)12, (NSInteger)arr.count))]]
            componentsJoinedByString:@", "];
        [o appendFormat:@"  <-- %@ (%lu): %@\n", img, (unsigned long)arr.count, head];
    }
    if (total == 0) [o appendString:@"  (none — no tweak swizzles media classes in this process)\n"];
    vd_imp_summary = o;
}

static void vd_collect_prologues(void) {
    const char *fns[] = {
        "VTDecompressionSessionCreate", "VTDecompressionSessionDecodeFrame",
        "VTDecompressionSessionInvalidate", "CVPixelBufferCreate",
        "CMSampleBufferCreateForImageBuffer", "AudioUnitSetProperty",
        "AudioComponentInstanceNew", "AudioQueueStart", "AudioQueueNewOutput",
        "AudioUnitRender", "ExtAudioFileCreateWithURL", "CMBlockBufferCreateContiguous"
    };
    NSMutableString *o = [NSMutableString new];
    [o appendString:@"C function prologues (B/BL first-insn = substrate hook suspect):\n"];
    for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
        void *h = dlsym(RTLD_DEFAULT, fns[i]);
        if (!h) { [o appendFormat:@"  %-40s sym-miss\n", fns[i]]; continue; }
        // arm64e 上 dlsym 返回带 PAC 签名的指针，直接解引用 = EXC_BAD_ACCESS
        // （build.7 实机相册闪退根因：MobileSlideShow-2026-12-20-232243.ips，
        //   崩在启动 15s 采集块的 ldr [x0]，x0 即签名指针原值 0x6f118001b9194be8）
        uintptr_t a = vd_strip_pac((uintptr_t)h);
        uint32_t insn = *(volatile uint32_t *)a;
        NSString *tag = @"";
        if ((insn & 0xFC000000) == 0x14000000) tag = @"  ** B-HOOK **";
        else if ((insn & 0xFC000000) == 0x94000000) tag = @"  ** BL-HOOK **";
        // 地址归属：正常系统函数落在共享缓存里的系统映像（地址跨启动稳定）；hook 跳板是运行期
        // 另开的页。build.9 微信侧实机：AudioUnitSetProperty 每次启动地址都不同且不在共享缓存段
        // （被 hook 了），但首条指令不是 B/BL，旧判据漏报——所以按地址归属兜底判。
        Dl_info di;
        NSString *owner = @"(非映像地址)";
        if (dladdr((void *)a, &di) && di.dli_fname) {
            NSString *f = [NSString stringWithUTF8String:di.dli_fname];
            owner = vd_basename(f);
            BOOL sys = [f hasPrefix:@"/System/Library/"] || [f hasPrefix:@"/usr/lib/"];
            if (!sys && ![tag containsString:@"HOOK"]) tag = @"  ** 非系统映像（疑似 hook）**";
        } else if (![tag containsString:@"HOOK"]) {
            tag = @"  ** 非映像地址：疑似 hook 跳板 **";
        }
        [o appendFormat:@"  %-40s %p insn=%08x  <- %@%@\n", fns[i], (void *)a, insn, owner, tag];
    }
    vd_prologue_summary = o;
}

// ------------------------------------------------------------ item 跟踪与观察

@class VDItemCtx;

static void vd_forensics(NSString *reason, AVPlayerItem *item);
static void vd_probe_player_async(void);

@interface VDItemCtx : NSObject
@property (nonatomic, weak) AVPlayerItem *item;
@property (nonatomic) double created;
@property (nonatomic, copy) NSString *tag;
@property (nonatomic, copy) NSArray *notifTokens;
- (void)installObservations;
@end

@implementation VDItemCtx

- (void)installObservations {
    AVPlayerItem *it = self.item;
    if (!it) return;
    @try {
        [it addObserver:self forKeyPath:@"status"
                options:NSKeyValueObservingOptionNew | NSKeyValueObservingOptionInitial
                context:kVDContext];
        // timeControlStatus/reasonForWaitingToPlay 是 AVPlayer 的属性，item 上只有这些信号
        [it addObserver:self forKeyPath:@"playbackBufferEmpty" options:0 context:kVDContext];
        [it addObserver:self forKeyPath:@"playbackLikelyToKeepUp" options:0 context:kVDContext];
    } @catch (NSException *e) {
        vd_log(@"[track] KVO attach failed: %@", e);
    }
    NSMutableArray *tokens = [NSMutableArray new];
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    __weak AVPlayerItem *weakIt = it; // 防 retain 环：item→assoc(ctx)→token→block→item
    [tokens addObject:[nc addObserverForName:AVPlayerItemFailedToPlayToEndTimeNotification
                                      object:it queue:nil
                                  usingBlock:^(NSNotification *note) {
        NSError *err = note.userInfo[AVPlayerItemFailedToPlayToEndTimeErrorKey];
        vd_log(@"[event] FailedToPlayToEndTime err=%@", err ?: @"-");
        vd_forensics(@"failed-to-play-to-end", weakIt);
    }]];
    [tokens addObject:[nc addObserverForName:AVPlayerItemPlaybackStalledNotification
                                      object:it queue:nil
                                  usingBlock:^(NSNotification *note) {
        vd_log(@"[event] PlaybackStalled");
    }]];
    [tokens addObject:[nc addObserverForName:AVPlayerItemNewErrorLogEntryNotification
                                      object:it queue:nil
                                  usingBlock:^(NSNotification *note) {
        AVPlayerItem *pi = note.object;
        AVPlayerItemErrorLog *lg = pi.errorLog;
        AVPlayerItemErrorLogEvent *ev = lg.events.lastObject;
        if (ev) {
            NSString *evCode = [[ev valueForKey:@"errorStatusCode"] description];
            vd_log(@"[event] ErrorLogEntry code=%@ domain=%@ comment=%@ uri=%@",
                evCode, [ev errorDomain] ?: @"-", [ev errorComment] ?: @"-", [ev URI]);
        }
    }]];
    self.notifTokens = tokens;
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)obj
                        change:(NSDictionary *)change context:(void *)ctx {
    if (ctx != kVDContext) { [super observeValueForKeyPath:keyPath ofObject:obj change:change context:ctx]; return; }
    AVPlayerItem *it = obj;
    if ([keyPath isEqualToString:@"status"]) {
        long st = (long)it.status;
        vd_log(@"[item] status->%ld tag=%@ live=%.1fs", st, self.tag ?: @"?", vd_mono() - self.created);
        if (st == AVPlayerItemStatusFailed) vd_forensics(@"item-failed", it);
    } else if ([keyPath isEqualToString:@"playbackBufferEmpty"]) {
        if (it.playbackBufferEmpty) vd_log(@"[item] playbackBufferEmpty=YES tag=%@", self.tag ?: @"?");
    } else if ([keyPath isEqualToString:@"playbackLikelyToKeepUp"]) {
        vd_log(@"[item] likelyToKeepUp=%d tag=%@", it.playbackLikelyToKeepUp ? 1 : 0, self.tag ?: @"?");
    }
}

- (void)dealloc {
    for (id t in self.notifTokens) [[NSNotificationCenter defaultCenter] removeObserver:t];
}

@end

static void vd_track_item(AVPlayerItem *item, NSString *tag) {
    if (!item) return;
    dispatch_async(vd_q, ^{
        if (!vd_items) return;
        if ([vd_items containsObject:item]) return;
        if (vd_items.count >= VD_MAX_ITEMS) {
            vd_skip_attach++;
            if (vd_skip_attach % 100 == 1)
                vd_log(@"[track] item cap reached, skipped=%d", vd_skip_attach);
            return;
        }
        [vd_items addObject:item];
        VDItemCtx *ctx = [[VDItemCtx alloc] init];
        ctx.item = item;
        ctx.created = vd_mono();
        ctx.tag = tag;
        objc_setAssociatedObject(item, kVDAssocKey, ctx, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [ctx installObservations];
        AVAsset *as = item.asset;
        NSString *url = [as isKindOfClass:[AVURLAsset class]] ?
            ((AVURLAsset *)as).URL.absoluteString : @"(non-URL asset)";
        NSString *loc = [url containsString:@"/Media/DCIM/"] ? @" [DCIM]" : @"";
        vd_log(@"[track] +item tag=%@ status=%ld asset=%@ url=%@%@",
            tag, (long)item.status, NSStringFromClass([as class]), url, loc);
    });
}

// ----------------------------------------------------------------- 取证与探针

static void vd_vt_out_cb(void *refCon, void *frameRefCon, OSStatus status,
                         VTDecodeInfoFlags infoFlags, CVPixelBufferRef imageBuffer,
                         CMTime PTS, CMTime duration) {
    // record.decompressionOutputRefCon 承载 decode 状态（回调第 1 参）
    if (refCon) *(OSStatus *)refCon = status;
}

static void vd_probe_asset_and_vt(NSMutableString *o) {
    if (!vd_probe_ready || !vd_probe_path) {
        [o appendString:@"[probe] probe file unavailable\n"];
        return;
    }
    AVURLAsset *as = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:vd_probe_path] options:nil];
    NSError *err = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:as error:&err];
    if (!reader) { [o appendFormat:@"[probe-assetreader] create failed: %@\n", err]; return; }
    AVAssetTrack *track = [as tracksWithMediaType:AVMediaTypeVideo].firstObject;
    if (!track) { [o appendString:@"[probe-assetreader] no video track\n"]; return; }
    AVAssetReaderTrackOutput *out = [[AVAssetReaderTrackOutput alloc] initWithTrack:track
        outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey:
            @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)}];
    [reader addOutput:out];
    if (![reader startReading]) {
        [o appendFormat:@"[probe-assetreader] startReading failed: %@ (转码路径也走这里，坏了=AVAssetReader 层故障)\n",
            reader.error ?: @"/"];
        return;
    }
    CMSampleBufferRef sb = [out copyNextSampleBuffer];
    if (!sb) {
        [o appendFormat:@"[probe-assetreader] no sample: %@\n", reader.error ?: @"/"];
        return;
    }
    [o appendString:@"[probe-assetreader] OK (first frame readable — AVAssetReader/转码层在本进程健康)\n"];

    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
    FourCharCode codec = CMFormatDescriptionGetMediaSubType(fd);
    [o appendFormat:@"[probe-vt] source %ldx%ld codec=%c%c%c%c\n",
        (long)dim.width, (long)dim.height,
        (int)((codec >> 24) & 0xff), (int)((codec >> 16) & 0xff),
        (int)((codec >> 8) & 0xff), (int)(codec & 0xff)];

    [o appendFormat:@"[probe-vtishw] h264=%d hevc=%d\n",
        VTIsHardwareDecodeSupported(kCMVideoCodecType_H264) ? 1 : 0,
        VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) ? 1 : 0];

    // 1) 强制硬解建会话（资源耗尽/繁忙会在这里以 -12913 kVTVideoDecoderNotAvailableNowErr 显形）
    if (kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder) {
        const void *keys[1] = { kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder };
        const void *vals[1] = { kCFBooleanTrue };
        CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, vals, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        OSStatus dec = -1;
        VTDecompressionOutputCallbackRecord rec;
        rec.decompressionOutputCallback = vd_vt_out_cb;
        rec.decompressionOutputRefCon = &dec;
        VTDecompressionSessionRef sess = NULL;
        OSStatus st = VTDecompressionSessionCreate(NULL, fd, spec, NULL, &rec, &sess);
        [o appendFormat:@"[probe-vt] create(RequireHW)= %d %@\n", (int)st,
            st != 0 ? [NSError errorWithDomain:NSOSStatusErrorDomain code:st userInfo:nil].description : @"OK"];
        if (sess) {
            // decodeFlags=0：bit0(async) 不置位 = 同步解码，回调带回状态
            OSStatus st2 = VTDecompressionSessionDecodeFrame(sess, sb, 0, NULL, NULL);
            [o appendFormat:@"[probe-vt] decode(sync)= call=%d cb=%d (-12913=busy/-12909=baddata)\n",
                (int)st2, (int)dec];
            VTDecompressionSessionInvalidate(sess);
            CFRelease(sess);
        }
        CFRelease(spec);
    } else {
        [o appendString:@"[probe-vt] RequireHW key not exported on this OS\n"];
    }

    // 2) 普通（系统自选）会话
    VTDecompressionOutputCallbackRecord rec2;
    rec2.decompressionOutputCallback = vd_vt_out_cb;
    rec2.decompressionOutputRefCon = NULL;
    VTDecompressionSessionRef sess2 = NULL;
    OSStatus st3 = VTDecompressionSessionCreate(NULL, fd, NULL, NULL, &rec2, &sess2);
    [o appendFormat:@"[probe-vt] create(auto)= %d %@\n", (int)st3,
        st3 != 0 ? [NSError errorWithDomain:NSOSStatusErrorDomain code:st3 userInfo:nil].description : @"OK"];
    if (sess2) { VTDecompressionSessionInvalidate(sess2); CFRelease(sess2); }

    CFRelease(sb);
    [reader cancelReading];
}

static void vd_probe_player_async(void) {
    if (!vd_probe_ready || !vd_probe_path) return;
    dispatch_async(vd_q, ^{
        if (!vd_probe_ready) return;
        NSURL *u = [NSURL fileURLWithPath:vd_probe_path];
        AVPlayerItem *it = [AVPlayerItem playerItemWithURL:u];
        AVPlayer *pl = [[AVPlayer alloc] initWithPlayerItem:it];
        [pl play];
        double t0 = CMTimeGetSeconds(it.currentTime);
        vd_log(@"[probe-player] started t0=%.2f", t0);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), vd_q, ^{
            vd_log(@"[probe-player] @1s status=%ld tcs=%ld reason=%@ t=%.2f rate=%.2f",
                (long)it.status, (long)pl.timeControlStatus,
                pl.reasonForWaitingToPlay ?: @"-", CMTimeGetSeconds(it.currentTime), pl.rate);
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.0 * NSEC_PER_SEC)), vd_q, ^{
            double t3 = CMTimeGetSeconds(it.currentTime);
            BOOL advanced = (t3 - t0) >= 1.0;
            BOOL failed = it.status == AVPlayerItemStatusFailed;
            vd_log(@"[probe-player] verdict=%@ t3=%.2f status=%ld err=%@ —— 自己沙盒里的探针文件%@",
                failed ? @"FAILED" : (advanced ? @"OK" : @"STUCK"),
                t3, (long)it.status, it.error ?: @"-",
                advanced ? @"能播：实时播放管线健康，问题在相册库资产一侧"
                         : @"也播不动：本进程实时播放管线整体故障");
            [pl pause];
        });
    });
}

static void vd_probe_audio_session(void) {
    AVAudioSession *s = [AVAudioSession sharedInstance];
    vd_log(@"[probe-audio] category=%ld active=%d", (long)s.category, s.isOtherAudioPlaying);
    NSError *e = nil;
    BOOL ok = [s setActive:YES withOptions:0 error:&e];
    vd_log(@"[probe-audio] setActive(YES)= %d err=%@", ok, e ?: @"-");
    if (ok) { NSError *e2 = nil; [s setActive:NO withOptions:0 error:&e2]; }
}

static void vd_forensics(NSString *reason, AVPlayerItem *item) {
    dispatch_async(vd_q, ^{
        double now = vd_mono();
        BOOL full = (now - vd_last_forensics) >= vd_cooldown;
        if (full) vd_last_forensics = now;

        if (item) {
            AVPlayerItemErrorLog *lg = item.errorLog;
            AVPlayerItemErrorLogEvent *ev = lg.events.lastObject;
            // errorStatusCode 在不同 SDK 里是 NSNumber 或 NSInteger，KVC 取两边都稳
            NSString *evCode = ev ? [[ev valueForKey:@"errorStatusCode"] description] : @"-";
            NSString *evDom = ev ? ([ev errorDomain] ?: @"-") : @"-";
            NSString *evCmt = ev ? ([ev errorComment] ?: @"-") : @"-";
            AVAsset *as = item.asset;
            NSString *url = [as isKindOfClass:[AVURLAsset class]] ?
                ((AVURLAsset *)as).URL.absoluteString : @"(non-URL)";
            NSString *loc = [url containsString:@"/Media/DCIM/"] ? @" [DCIM]" : @"";
            vd_log(@"[forensics-item] reason=%@ status=%ld asset=%@ url=%@%@ err=%@ lastLog=%@/%@/%@",
                reason, (long)item.status, NSStringFromClass([as class]), url, loc,
                item.error ?: @"-", evCode, evDom, evCmt);
            // 文件可读性直测：沙盒扩展被拒在这里以 EPERM/EACCES 显形
            if ([as isKindOfClass:[AVURLAsset class]]) {
                NSURL *u = ((AVURLAsset *)as).URL;
                if (u.isFileURL) {
                    const char *p = u.path.fileSystemRepresentation;
                    int rc = p ? access(p, R_OK) : -1;
                    FILE *t = p ? fopen(p, "rb") : NULL;
                    size_t got = 0;
                    if (t) { char b[16]; got = fread(b, 1, 16, t); fclose(t); }
                    vd_log(@"[file-check] path=%s access(R_OK)=%d errno=%d fopen=%@ first16=%zu",
                        p ? p : "(nil)", rc, rc ? errno : 0,
                        t != NULL ? @"OK" : @"FAIL", got);
                }
            }
        }

        if (!full) {
            vd_log(@"[forensics] (cooldown %.1fs) %@ — 只记事件，探针跳过", vd_cooldown, reason);
            return;
        }
        vd_log(@"===== FORENSICS reason=%@ =====", reason);
        vd_log(@"%@", vd_metrics_line());
        vd_log(@"%@", vd_auth_line());
        vd_log(@"%@", vd_dyld_summary ?: @"[dyld] (unavailable)");
        vd_log(@"%@", vd_imp_summary ?: @"[imp] (unavailable)");
        vd_log(@"%@", vd_prologue_summary ?: @"[prologue] (unavailable)");
        NSMutableString *o = [NSMutableString new];
        vd_probe_asset_and_vt(o);
        for (NSString *l in [o componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
            if (l.length) vd_log(@"%@", l);
        vd_log(@"===== FORENSICS END =====");
        vd_probe_player_async();
        notify_post(VD_NOTIF_NAME);
    });
}

// -------------------------------------------------------------- 探针文件生成

static void vd_generate_probe(void) {
    dispatch_async(vd_q, ^{
        NSString *p = [NSTemporaryDirectory() stringByAppendingPathComponent:VD_PROBE_NAME];
        vd_probe_path = p;
        NSDictionary *st = [[NSFileManager defaultManager] attributesOfItemAtPath:p error:nil];
        if (st && [st fileSize] > 10240) { vd_probe_ready = 1; return; }
        [[NSFileManager defaultManager] removeItemAtPath:p error:nil];

        NSError *err = nil;
        // 文件类型必须与扩展名配套：.mp4 配 AVFileTypeMPEG4。build.9 实机（微信侧日志）用
        // QuickTimeMovie 配 .mp4 → status=3(Failed) 每次启动都失败，试播探针全程停用。
        AVAssetWriter *w = [[AVAssetWriter alloc] initWithURL:[NSURL fileURLWithPath:p]
                                                      fileType:AVFileTypeMPEG4
                                                         error:&err];
        if (!w) { vd_log(@"[probe-gen] writer create failed: %@", err); return; }
        NSDictionary *settings = @{
            AVVideoCodecKey: AVVideoCodecTypeH264,
            AVVideoWidthKey: @320,
            AVVideoHeightKey: @180,
            AVVideoCompressionPropertiesKey: @{
                AVVideoAverageBitRateKey: @600000,
                AVVideoProfileLevelKey: AVVideoProfileLevelH264BaselineAutoLevel
            }
        };
        AVAssetWriterInput *in = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo
                                                                outputSettings:settings];
        in.expectsMediaDataInRealTime = NO;
        [w addInput:in];
        // build.11 实机：把 CVPixelBuffer 包成 CMSampleBuffer 直接 appendSampleBuffer 仍然失败
        // （append failed at frame 0: AVErrorUnknown -11800 / OSStatus -12780，FigFormatWriter 拒收），
        // 探针视频从没生成成功过（[probe] probe file unavailable）。改走 Apple 文档的像素缓冲
        // 适配器路径（AVAssetWriterInputPixelBufferAdaptor appendPixelBuffer:withPresentationTime:），
        // 并优先用适配器自带的缓冲池（池建出来的缓冲属性一定与 input 要求匹配）。
        NSDictionary *pbAttr = @{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
            (id)kCVPixelBufferWidthKey: @320,
            (id)kCVPixelBufferHeightKey: @180,
        };
        AVAssetWriterInputPixelBufferAdaptor *ad =
            [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in
                                                                         sourcePixelBufferAttributes:pbAttr];
        if (![w startWriting]) { vd_log(@"[probe-gen] startWriting failed: %@", w.error); return; }
        [w startSessionAtSourceTime:CMTimeMake(0, 30)];

        for (int i = 0; i < 60; i++) {
            CVPixelBufferRef pb = NULL;
            CVReturn cr = kCVReturnError;
            if (ad.pixelBufferPool)
                cr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, ad.pixelBufferPool, &pb);
            if (!pb)
                cr = CVPixelBufferCreate(kCFAllocatorDefault, 320, 180,
                    kCVPixelFormatType_32BGRA, NULL, &pb);
            if (cr != kCVReturnSuccess || !pb) { vd_log(@"[probe-gen] pb create %d", cr); break; }
            CVPixelBufferLockBaseAddress(pb, 0);
            uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
            size_t stride = CVPixelBufferGetBytesPerRow(pb);
            size_t h = CVPixelBufferGetHeight(pb);
            for (size_t y = 0; y < h; y++) {
                uint8_t *row = base + y * stride;
                memset(row, (uint8_t)((y * 4 + i * 8) & 0xff), stride);
            }
            CVPixelBufferUnlockBaseAddress(pb, 0);

            int spins = 0;
            while (!in.readyForMoreMediaData && spins++ < 500)
                [NSThread sleepForTimeInterval:0.01];
            BOOL appended = [ad appendPixelBuffer:pb withPresentationTime:CMTimeMake(i, 30)];
            CVPixelBufferRelease(pb);
            if (!appended) {
                vd_log(@"[probe-gen] append failed at frame %d: %@ status=%ld",
                    i, w.error ?: @"-", (long)w.status);
                break;
            }
        }
        [in markAsFinished];
        [w endSessionAtSourceTime:CMTimeMake(60, 30)];
        [w finishWritingWithCompletionHandler:^{
            dispatch_async(vd_q, ^{
                vd_probe_ready = (w.status == AVAssetWriterStatusCompleted) ? 1 : 0;
                NSDictionary *st2 = [[NSFileManager defaultManager] attributesOfItemAtPath:p error:nil];
                vd_log(@"[probe-gen] status=%ld size=%llu ready=%d err=%@ —— 探针视频生成%@",
                    (long)w.status, (unsigned long long)(st2.fileSize), vd_probe_ready,
                    w.error ?: @"-",
                    vd_probe_ready ? @"完成" : @"失败（试播探针停用）");
            });
        }];
    });
}

// ------------------------------------------------------------------- hooks

%hook AVPlayer
- (instancetype)initWithURL:(NSURL *)url {
    id r = %orig;
    vd_log(@"[avp] init-URL %@", url.absoluteString);
    return r;
}
- (instancetype)initWithPlayerItem:(AVPlayerItem *)item {
    id r = %orig;
    if (item) {
        vd_track_item(item, @"AVPlayer.init");
        vd_log(@"[avp] init-item asset=%@", NSStringFromClass([item.asset class]));
    }
    return r;
}
- (void)play {
    %orig;
    AVPlayer *pl = self;
    double t0 = CMTimeGetSeconds(pl.currentTime);
    dispatch_async(vd_q, ^{
        vd_log(@"[avp] play t0=%.2f tcs=%ld", t0, (long)pl.timeControlStatus);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.0 * NSEC_PER_SEC)), vd_q, ^{
        double t3 = CMTimeGetSeconds(pl.currentTime);
        if ((t3 - t0) < 0.15 && pl.timeControlStatus != AVPlayerTimeControlStatusPlaying
            && (long)pl.status != (long)AVPlayerItemStatusFailed) {
            vd_log(@"[stuck] play() 3s 未推进 t0=%.2f t3=%.2f tcs=%ld reason=%@ —— 实时管线起不来",
                t0, t3, (long)pl.timeControlStatus, pl.reasonForWaitingToPlay ?: @"-");
        }
    });
}
%end

%hook AVPlayerItem
+ (id)playerItemWithURL:(NSURL *)url {
    id r = %orig;
    vd_track_item(r, @"+URL");
    return r;
}
+ (id)playerItemWithAsset:(AVAsset *)asset {
    id r = %orig;
    vd_track_item(r, @"+Asset");
    return r;
}
%end

%hook AVAssetExportSession
+ (id)exportSessionWithAsset:(AVAsset *)asset exportPreset:(NSString *)exportPreset {
    id r = %orig;
    NSString *u = [asset isKindOfClass:[AVURLAsset class]] ?
        ((AVURLAsset *)asset).URL.absoluteString : @"(composition)";
    vd_log(@"[export] create preset=%@ asset=%@ url=%@", exportPreset,
        NSStringFromClass([asset class]), u);
    return r;
}
- (void)exportAsynchronouslyWithCompletionHandler:(void (^)(void))handler {
    AVAssetExportSession *s = self;
    %orig(^{
        vd_log(@"[export] done status=%ld url=%@ err=%@", (long)s.status,
            s.outputURL.absoluteString ?: @"-", s.error ?: @"-");
        if (s.status == AVAssetExportSessionStatusFailed) vd_forensics(@"export-failed", nil);
        if (handler) handler();
    });
}
%end

%hook PHImageManager
- (PHImageRequestID)requestPlayerItemForVideo:(PHAsset *)asset
                                      options:(PHVideoRequestOptions *)options
                                resultHandler:(void (^)(AVPlayerItem *, NSDictionary *))resultHandler {
    double t0 = vd_mono();
    __block BOOL done = NO;
    vd_log(@"[photo] req-player asset=%@ netAllowed=%d version=%ld delivery=%ld",
        asset.localIdentifier, options.networkAccessAllowed,
        (long)options.version, (long)options.deliveryMode);
    PHImageRequestID rid = %orig(asset, options, ^(AVPlayerItem *it, NSDictionary *info) {
        done = YES;
        vd_log(@"[photo] cb-player elapsed=%.2f item=%@ isInCloud=%@ degraded=%@ err=%@",
            vd_mono() - t0, NSStringFromClass([it class]) ?: @"(nil)",
            info[PHImageResultIsInCloudKey] ?: @"-",
            info[PHImageResultIsDegradedKey] ?: @"-",
            info[PHImageErrorKey] ?: @"-");
        if (it) vd_track_item(it, @"photo-player");
        if (info[PHImageErrorKey]) vd_forensics(@"photo-error", it);
        if (resultHandler) resultHandler(it, info);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10.0 * NSEC_PER_SEC)), vd_q, ^{
        if (!done) vd_log(@"[photo] TIMEOUT req-player asset=%@ —— 10s 无回调，photolibraryd/PhotoKit 疑似挂起",
            asset.localIdentifier);
    });
    return rid;
}
- (PHImageRequestID)requestAVAssetForVideo:(PHAsset *)asset
                                   options:(PHVideoRequestOptions *)options
                             resultHandler:(void (^)(AVAsset *, AVAudioMix *, NSDictionary *))resultHandler {
    double t0 = vd_mono();
    __block BOOL done = NO;
    vd_log(@"[photo] req-avasset asset=%@ netAllowed=%d version=%ld",
        asset.localIdentifier, options.networkAccessAllowed, (long)options.version);
    PHImageRequestID rid = %orig(asset, options, ^(AVAsset *as, AVAudioMix *mix, NSDictionary *info) {
        done = YES;
        NSString *u = [as isKindOfClass:[AVURLAsset class]] ?
            ((AVURLAsset *)as).URL.absoluteString : @"(composition=编辑版)";
        vd_log(@"[photo] cb-avasset elapsed=%.2f asset=%@ url=%@ err=%@",
            vd_mono() - t0, NSStringFromClass([as class]) ?: @"(nil)", u,
            info[PHImageErrorKey] ?: @"-");
        if (info[PHImageErrorKey]) vd_forensics(@"photo-error", nil);
        if (resultHandler) resultHandler(as, mix, info);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10.0 * NSEC_PER_SEC)), vd_q, ^{
        if (!done) vd_log(@"[photo] TIMEOUT req-avasset asset=%@ —— 10s 无回调", asset.localIdentifier);
    });
    return rid;
}
- (PHImageRequestID)requestExportSessionForVideo:(PHAsset *)asset
                                         options:(PHVideoRequestOptions *)options
                                    exportPreset:(NSString *)exportPreset
                                   resultHandler:(void (^)(AVAssetExportSession *, NSDictionary *))resultHandler {
    double t0 = vd_mono();
    __block BOOL done = NO;
    vd_log(@"[photo] req-export asset=%@ preset=%@", asset.localIdentifier, exportPreset);
    PHImageRequestID rid = %orig(asset, options, exportPreset,
        ^(AVAssetExportSession *es, NSDictionary *info) {
        done = YES;
        vd_log(@"[photo] cb-export elapsed=%.2f session=%@ err=%@",
            vd_mono() - t0, NSStringFromClass([es class]) ?: @"(nil)",
            info[PHImageErrorKey] ?: @"-");
        if (info[PHImageErrorKey]) vd_forensics(@"photo-error", nil);
        if (resultHandler) resultHandler(es, info);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10.0 * NSEC_PER_SEC)), vd_q, ^{
        if (!done) vd_log(@"[photo] TIMEOUT req-export asset=%@", asset.localIdentifier);
    });
    return rid;
}
%end

// ---------------------------------------------------------------------- ctor

static void vd_heartbeat_once(void) {
    vd_log(@"%@", vd_metrics_line());
    // 相册授权状态只在变化时记一条（故障发生的那一刻如果它变了，这里会留下时间点）
    static NSString *lastAuth = nil;
    NSString *auth = vd_auth_line();
    if (![auth isEqualToString:lastAuth]) { vd_log(@"%@", auth); lastAuth = auth; }
    NSFileManager *fm = [NSFileManager defaultManager];
    // 触发文件两处都认：固定 Library/Logs（README 写法）与实际日志文件旁边
    NSMutableArray<NSString *> *trigs = [NSMutableArray arrayWithObject:
        [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/VideoDiag.trigger"]];
    if (vd_log_path)
        [trigs addObject:[[vd_log_path stringByDeletingLastPathComponent] stringByAppendingPathComponent:VD_TRIGGER_NAME]];
    for (NSString *trig in trigs) {
        if (![fm fileExistsAtPath:trig]) continue;
        [fm removeItemAtPath:trig error:nil];
        vd_log(@"[trigger] manual trigger file seen — 全套探针（含音频会话）");
        dispatch_async(vd_q, ^{
            vd_forensics(@"manual-trigger", nil);
            vd_probe_audio_session();
        });
        break;
    }
    vd_notify(VD_NOTIF_HB);
}

%ctor {
    @autoreleasepool {
        vd_oslog = os_log_create("com.chenlin8023.videodiag", "diag");
        vd_q = dispatch_queue_create("com.chenlin8023.videodiag.q", DISPATCH_QUEUE_SERIAL);
        vd_items = [NSHashTable weakObjectsHashTable];

        NSUserDefaults *d = [[NSUserDefaults alloc] initWithSuiteName:@"com.chenlin8023.videodiag"];
        id en = [d objectForKey:@"Enable"];
        if (en != nil) vd_enabled = [en boolValue];
        double cd = [d doubleForKey:@"ForensicsCooldownSec"];
        if (cd > 0) vd_cooldown = cd;
        double hb = [d doubleForKey:@"HeartbeatSec"];
        if (hb <= 0) hb = 60;

        // 第一时间向守护进程报"我已注入"——放在一切可能耗时/失败的步骤之前
        // （build.5 实机教训：注入是否发生本身就需要独立证据，不能排在最后）
        vd_notify(VD_NOTIF_LOADED);

        if (!vd_enabled) {
            os_log(vd_oslog, "videodiag disabled by config");
            return;
        }

        NSString *bid = [NSBundle mainBundle].bundleIdentifier ?: @"(none)";
        vd_log(@"===== LOAD VideoDiag build=%s proc=%@ pid=%d bundle=%@ uptime=%.1fh =====",
            VD_STR(VD_BUILD), NSProcessInfo.processInfo.processName, getpid(), bid, vd_uptime() / 3600.0);
        vd_log(@"[log] file=%@", vd_log_path ?: @"(none: 文件写入全部失败，仅 os_log)");

        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserverForName:AVAudioSessionMediaServicesWereLostNotification
                        object:nil queue:nil usingBlock:^(NSNotification *note) {
            vd_log(@"[media-server] WERE LOST —— 音频/媒体服务器被杀");
            vd_forensics(@"media-services-lost", nil);
        }];
        [nc addObserverForName:AVAudioSessionMediaServicesWereResetNotification
                        object:nil queue:nil usingBlock:^(NSNotification *note) {
            vd_log(@"[media-server] WERE RESET —— 音频/媒体服务器重启，未重建的会话全部失效");
            vd_forensics(@"media-services-reset", nil);
        }];

        %init;
        vd_log(@"[ctor] hooks installed");

        // 全量类/IMP/prologue 扫描与探针文件生成都放到启动 15s 之后，不抢宿主启动
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(15.0 * NSEC_PER_SEC)), vd_q, ^{
            vd_collect_dyld();
            for (NSString *l in [vd_dyld_summary componentsSeparatedByString:@"\n"])
                if (l.length) vd_log(@"%@", l);
            vd_collect_imp();
            for (NSString *l in [vd_imp_summary componentsSeparatedByString:@"\n"])
                if (l.length) vd_log(@"%@", l);
            vd_collect_prologues();
            for (NSString *l in [vd_prologue_summary componentsSeparatedByString:@"\n"])
                if (l.length) vd_log(@"%@", l);
            vd_log(@"%@", vd_auth_line());
            vd_generate_probe();
        });

        // 心跳 60s 一发，首次 20s 后
        vd_hb = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, vd_q);
        dispatch_source_set_timer(vd_hb, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(20 * NSEC_PER_SEC)),
            (uint64_t)(hb * NSEC_PER_SEC), (uint64_t)(2 * NSEC_PER_SEC));
        dispatch_source_set_event_handler(vd_hb, ^{ vd_heartbeat_once(); });
        dispatch_resume(vd_hb);
    }
}
