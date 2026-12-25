# VideoDiag — 相册视频"用一段时间后播不了"诊断

> 2026-12-20 立项。纯只读诊断工具：不 hook 改行为、不写系统配置，只记录。
> 分诊定案与嫌疑排序见主仓库会话调研定稿；本 README 只写装机与取数。

## 背景（一句话）

iPhone 15 Pro / iOS 17.2.1 / RootHide：用一段时间后相册视频播不了、微信选视频预览黑、
相册编辑黑；但**转码发送后聊天里能播**；**用户态重启即恢复**；故障期间**其他 App 视频全部正常**。
→ 嫌疑集中在"相册库视频访问管线"（photolibraryd / PhotoKit / 库文件沙盒扩展）。

## 架构

| 组件 | 形态 | 作用 |
|---|---|---|
| `VideoDiag.dylib` | FAT arm64+arm64e，注入相册/微信/PHPicker 宿主 | 注入清单+媒体类 swizzle 溯源；PhotoKit 三类请求与 AVPlayer/AVPlayerItem/导出全程记录；故障时自证探针（VT 硬解、探针 MP4 试播、文件可读性）+ 资源快照 |
| `videodiagd` | root LaunchDaemon（KeepAlive） | 每 30s 采样媒体守护进程 PID/fd/内存（PID 跳变=崩溃重启）；每 60s 读 IOKit 硬解/编码会话数（变化才记）；CrashReporter 新 `.ips` 监控；聚合容器日志；宿主在运行却收不到注入层上报时直接给出 `[inject]` 行；快照 |

**QQ 不注入**：QQ 对越狱做了屏蔽，保持其注入开关关闭，诊断只覆盖相册 + 微信。

## 装机步骤（设备无终端，全程 GUI）

1. **安装 deb**：Filza 打开 deb → Install（roothide 原生包直接装，不过转换器）。
2. **给微信开注入**（RootHide 默认不注入第三方 App，必做）：
   RootHide Bootstrap App → App List → 找到 **微信** → 打开注入开关。
   （相册是系统 App，默认注入；**QQ 不要开**。）
3. **注销**（Respring）。
4. **验收**（三条都在才算装好）：
   - `/var/mobile/Library/Logs/VideoDiag/sampler.log` 开头有 `videodiagd hello … uid=0` 和
     `[diag] [path] … writable=1` 几行（守护进程自报身份，`uid=0` 才是 root）；
   - 打开一次相册，90 秒内 sampler.log 出现 `[tweak] LOADED pid=… proc=MobileSlideShow`
     （相册在运行却没有这行、反而出现 `[inject] … 注入层未上报` = tweak 没进相册）；
   - 相册播放一段视频后，`combined-mobileslideshow.log` 里出现 `[agg-head]` 与
     `===== LOAD VideoDiag build=…`。

## 日志位置（Filza 全部可达）

```
/var/mobile/Library/Logs/VideoDiag/
  install.log         安装时 launchd 对本任务的理解（program 路径/state/last exit code）——排障第一站
  sampler.log         守护进程全部输出：启动诊断 [diag]、进程采样/RESTART、[iokit]、崩溃事件、
                      [tweak] LOADED/心跳、[inject]、[container]；超 2MiB 裁剪
  combined-<宿主>.log 宿主进程 tweak 日志的聚合副本（mobileslideshow=相册 / xin=微信）
  snapshot-*.txt      快照（notify 或 trigger 触发时生成）
<各容器>/Library/Logs/VideoDiag.log   tweak 原始日志（目录不存在会自动创建；不可写则退到 Library/Caches、tmp）
```

**装好后 90 秒内应看到的三行关键证据**（都在 sampler.log 里）：
1. `videodiagd hello … uid=0 …` —— 守护进程真的在跑、而且是 root；
2. `[diag] [path] base=/private/var/mobile … writable=1` —— 日志目录是真实路径下的这一个；
3. `[tweak] LOADED pid=… proc=MobileSlideShow` —— 注入层在相册进程里就位（走 Darwin 通知，不依赖文件写入）。

> build.5 及更早版本由 launchd 生成的 `daemon-stdout.log` / `daemon-stderr.log` 实际落在
> `<jbroot>/var/mobile/Library/Logs/VideoDiag/`（jbroot 内部路径），已不再使用；build.7 起守护的
> 启动诊断全部回放进 sampler.log，安装时会顺手清掉 jbroot 内部的那两个旧文件。

## 手动触发

- **tweak 侧全套探针**（VT 硬解 + 探针 MP4 试播 + 音频会话）：在对应 App 容器的
  `Library/Logs/` 下新建文件 `VideoDiag.trigger`（Filza 长按 → New File），心跳 60s 内消费并删除。
- **守护进程快照**：在 `/var/mobile/Library/Logs/VideoDiag/` 下新建文件 `trigger`。
- PC 侧（iOS 17.2.1 免管理员隧道可用）：
  `pymobiledevice3 syslog live -m ideoDiag`（一个关键字同时抓 tweak 的 `VideoDiag` 行、
  守护的 `videodiagd` 行、以及 launchd 关于 `com.chenlin8023.videodiagd` 的报错）。

## 排障

| 现象 | 含义 | 下一步 |
|---|---|---|
| 目录里只有两个空的 `daemon-*.log`，没有 `install.log` | 旧版本（build.1~6）产物；postinst 没跑到落盘那步 | 确认包真的装上了（Sileo 已安装列表搜 videodiag）；重新安装 build.7 |
| `sampler.log` 不存在 | 守护进程没跑或找不到可写目录 | 看 `install.log` 里 `launchctl print` 的 `program =` 与 `last exit code`；再看 os_log（PC 侧 `pymobiledevice3 syslog live -m videodiagd`）里的 `[path]` 行 |
| `sampler.log` 里 `[path] … writable=0` | 守护在跑但被沙盒挡住（`uid` 非 0 或 entitlements 未生效） | 看 hello 行的 `uid=`；把 `sampler.log` + `install.log` 取回分析 |
| 采样行进程名是 `(null)`、同一 pid 成对出现 | build.5 及更早版本的守护缺陷（name 未赋值、观察名大小写重复） | 装 build.7 |
| 有 `[inject] MobileSlideShow … 注入层未上报` | 相册在运行但 tweak 没进相册进程 | build.7 起 dylib 已改链 roothide substrate stub；仍出现则查 Bootstrap App List 里相册是否被关 |
| 有 `[inject] WeChat … 注入层未上报` | 微信没开注入 | RootHide Bootstrap → App List → 微信 → 打开注入开关 → 彻底退出微信重开 |
| 有 `[tweak] LOADED` 没有 `combined-*.log` | 聚合没找到容器日志（每 5 分钟扫一次） | 等 5 分钟；或按 `[container]` 行给出的容器路径去看 `Library/Logs`、`Library/Caches`、`tmp` 三处 |

## 复发时照做的阶梯（零安装，配合本工具）

1. 黑屏视频：进度条走不走/有无声/能否拖帧；
2. 微信聊天内视频、抖音、Safari 是否可播；
3. 强杀 App → 注销 → Bootstrap 用户态重启，逐级恢复测试；
4. 设置 → 隐私与安全性 → 分析与改进 → 分析数据：搜 `photolibraryd` `mediaplaybackd`
   `videocodecd` `audiomxd` `mediaserverd` `JetsamEvent` `WeChat`；
5. Filza 看 `/var/log/CallAudioService.log`（电话助手录音守护）故障时段有无刷错；
6. 取 `/var/mobile/Library/Logs/VideoDiag/` 全目录回来分析。

## 配置项（defaults 域 `com.chenlin8023.videodiag`）

| 键 | 默认 | 说明 |
|---|---|---|
| Enable | YES | NO 则 tweak 完全静默（os_log 留一行） |
| ForensicsCooldownSec | 10 | 完整取证（含探针）的最小间隔 |
| HeartbeatSec | 60 | 资源心跳周期（fd/端口/内存/liveItems 曲线） |

## 构建

- **正式构建一律走仓库 CI**（含自有 ObjC 类与捕获块 → 硬规则 8，Apple 工具链）：
  push 即 `build-deb`，产物在 Actions artifact（`VideoDiag-<版本>`）。
  CI 四道闸：FAT 双切片断言、维护脚本执行位+LF、**deb 属主归一 root:wheel**
  （theos `dm.pl` 在非 root 构建环境保留构建者 uid）、**守护进程 entitlements 断言**
  （`no-sandbox` + `platform-application`）。
- **tweak 必须链接 roothide 版 substrate stub**（`libsubstrate_roothide.tbd` +
  `VideoDiag_LDFLAGS = -L$(THEOS_PROJECT_DIR) -lsubstrate_roothide`）。roothide 原生包不能用
  theos 默认链接：它产出绝对路径依赖 `/Frameworks/CydiaSubstrate.framework/CydiaSubstrate`，
  设备上不存在，dyld 直接拒载且不崩不报错（build.1~6 的注入层因此从未进入相册）。CI 断言
  `otool -L` 含 `@loader_path/.jbroot/usr/lib/libsubstrate.dylib` 且不含 `CydiaSubstrate.framework`。
- **守护进程必须签免沙盒 entitlements**（`videodiagd.entitlements`）。RootHide 官方文档
  [entitlements.md](https://github.com/RootHide/Developer/blob/main/entitlements.md) 原文：
  *"all binaries of jailbreak are sandboxed (containerized) by default"* —— 裸签的 jbroot
  LaunchDaemon 会在沙盒里运行，写不了 `/var/mobile`、读不了其他进程，且**不崩不报错**。
  这是本工作区第一个 CI 构建的 root LaunchDaemon，此前所有项目都是注入 dylib，没踩过。
- 本地只做语法自检：`wsl -d Ubuntu-22.04 -- bash /mnt/d/WorkBudy/iOS-Tweaks/VideoDiag/build.sh`
  （clang19 只编不装，产物禁止装机）。**出包终审**：`py -3 -I tools/audit_deb.py <deb>`（Windows 直接跑；
  查属主 root/root、维护脚本 755 无 CR、双切片、substrate 必须是 jbroot 形态且不含
  `CydiaSubstrate.framework`、filter 无 QQ、launchd plist 无 StandardOutPath）。
- CI 首跑若被平台取消（annotation `The job was not acquired by Runner of type hosted`，arm64 机
  排队 15 分钟无空闲），不是代码问题：`gh run rerun <run-id>` 重跑。

## 版本

- 0.1.0+build.10：注入层补强（build.9 微信侧日志 12-22~12-23 驱动）。① **修探针视频生成**：
  `.mp4` 路径却用 `AVFileTypeQuickTimeMovie`，每次启动 `status=3`（失败）→ 试播探针全程停用；
  改 `AVFileTypeMPEG4` 并记录 writer 错误。② **新增 `[auth]` 相册授权自报**：每次启动记一条、
  心跳里变化时再记、取证必记——`+[PHPhotoLibrary authorizationStatus]` 在微信里的 IMP 归属
  `BioProtectPhotosProtection.dylib`（应用锁的相册保护模块），若故障时读到 1=受限/2=拒绝而系统设置
  是允许，就是它在进程内改了授权答案；两个授权方法分开读，不一致即 hook 铁证。③ hook 判据按地址
  归属兜底：dlsym 到的地址不在系统映像/查不到映像 = 疑似 hook 跳板（实机微信里 `AudioUnitSetProperty`
  每次启动地址都不同、不在共享缓存段，被 hook 了但首条指令不是 B/BL，旧判据漏报）。④ LOAD 行
  uptime 单位修正、`ExtAudioFileCreateNew` 换成真实导出符号 `ExtAudioFileCreateWithURL`。
- 0.1.0+build.9：守护两处健壮性（build.8 实机反馈）。① Filza 删掉 `sampler.log` 后守护
  一直往已 unlink 的 inode 里写、文件永不重建（重装插件才恢复）——现在每 60 条输出检查一次
  文件存在性，被删即自动重建并记 `[log]` 行；② containermanagerd 实机存在两个同名常驻进程，
  一轮只认领序号最小的一个，不再互相刷 RESTART（首次发现记 `同名多实例` 说明行）。
- 0.1.0+build.8：**实机验收通过**（`uid=0` / `[path] writable=1` / `[tweak] LOADED
  proc=MobileSlideShow`，相册播放不再闪退）。修 build.7 相册闪退——`dlsym` 返回的 arm64e
  签名指针未剥 PAC 直接解引用（`MobileSlideShow-2026-12-20-232243.ips`）。
- 0.1.0+build.7：**注入层首次可加载**。build.5 实机 sampler.log 证实：守护在跑，相册
  20:27→22:42 运行了 2 小时 14 分，注入层零上报——根因是 dylib 用了 theos 默认 substrate 链接，
  依赖写成绝对路径 `/Frameworks/CydiaSubstrate.framework/CydiaSubstrate`（设备上不存在，dyld 拒载）。
  改链 roothide stub（`@loader_path/.jbroot/usr/lib/libsubstrate.dylib`，与 LSTimeSeconds /
  CallAssistPortLeak 同形），CI 加断言防回归。同版修复守护进程：进程名 `(null)`（name 字段未赋值）、
  相册被两个观察名重复认领、IOKit 按子串误中 90 行噪声（改为四个确切类名、变化才记）、
  launchd 把 stdout 文件落到 jbroot 内部路径（plist 去掉 StandardOutPath，启动诊断回放进
  sampler.log）；新增 `[inject]` 行（宿主运行 90s 未收到注入层上报即点名）；ctor 改为最先上报
  LOADED，类扫描/探针生成推迟到启动 15s 后；容器日志聚合改为按文件探测（build.5 实机相册容器
  靠元数据没识别出来）。
- 0.1.0+build.6：诊断通道可读性修复（已被 build.7 取代：stdout 文件在 RootHide 上由 launchd
  改写到 jbroot 内部路径，放开权限也取不出）。
- 0.1.0+build.5：CI 换 Apple Silicon runner（Intel + Homebrew 已不可用，build.4 因此失败）。
  RootHide 官方文档：jbroot 二进制默认带沙盒运行——这解释了 build.1"无崩溃、无日志、空 stderr"。
- 0.1.0+build.3：注入层自动建日志目录 + 三级落点兜底（Library/Logs → Caches → tmp）；
  注入层经 Darwin 通知向守护报"已注入"/心跳（不依赖文件写入的证据链）；守护按容器元数据
  识别宿主归属（`[container]` 行直接给出相册容器 UUID）；postinst 落盘 `install.log`。
- 0.1.0+build.2：守护进程自描述（stdout 启动诊断 + 日志多目录镜像 + os_log）、deb 属主归一、
  移除 QQ 注入（QQ 有越狱屏蔽）、构建号写进二进制（日志头版本行）。
- 0.1.0+build.1：首版。注入层六层（清单/溯源/捕获/探针/心跳/日志）+ root 采样守护。
  实机问题：容器里默认没有 `Library/Logs` 目录导致 tweak 日志静默失败；守护日志去向不明。
