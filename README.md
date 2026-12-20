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
| `videodiagd` | root LaunchDaemon（KeepAlive） | 每 30s 采样媒体守护进程 PID/fd/内存（PID 跳变=崩溃重启）；IOKit 解码会话数；CrashReporter 新 `.ips` 监控；聚合容器日志；快照 |

**QQ 不注入**：QQ 对越狱做了屏蔽，保持其注入开关关闭，诊断只覆盖相册 + 微信。

## 装机步骤（设备无终端，全程 GUI）

1. **安装 deb**：Filza 打开 deb → Install（roothide 原生包直接装，不过转换器）。
2. **给微信开注入**（RootHide 默认不注入第三方 App，必做）：
   RootHide Bootstrap App → App List → 找到 **微信** → 打开注入开关。
   （相册是系统 App，默认注入；**QQ 不要开**。）
3. **注销**（Respring）。
4. **验收**（三条都在才算装好）：
   - `/var/mobile/Library/Logs/VideoDiag/daemon-stdout.log` 有
     `videodiagd build=… start pid=…` 与 `[path] …` 几行（守护进程自报身份）；
   - 同目录出现 `sampler.log`，里面有 `videodiagd hello` 与 `[sample] photolibraryd …` 行；
   - 打开一次相册并播放一段视频后，`combined-*.log` 里出现 `[agg-head]` 与 `===== LOAD VideoDiag build=…`。

## 日志位置（Filza 全部可达）

```
/var/mobile/Library/Logs/VideoDiag/
  install.log         安装时 launchd 对本任务的理解（program 路径/state/last exit code）——排障第一站
  daemon-stdout.log   守护进程启动诊断（pid/uid/可执行路径/三个候选基址探测）+ 非采样类事件回显
  daemon-stderr.log   launchd 标准错误
  sampler.log         守护进程采样（进程 PID/fd/内存、IOKit、崩溃事件、RESTART 行；2MiB 裁剪）
  combined-<宿主>.log 宿主进程 tweak 日志的聚合副本（mobileslideshow=相册 / xin=微信）
  snapshot-*.txt      快照（notify 或 trigger 触发时生成）
<各容器>/Library/Logs/VideoDiag.log   tweak 原始日志（目录不存在会自动创建；不可写则退到 Library/Caches、tmp）
```

**装好后 60 秒内应看到的三行关键证据**（都在上面这个目录里）：
1. `daemon-stdout.log`：`videodiagd build=… start pid=…` —— 守护进程真的在跑；
2. `sampler.log` 或 `daemon-stdout.log`：`[container] com.apple.mobileslideshow -> /var/mobile/Containers/Data/Application/<UUID>` —— 相册容器是哪个文件夹；
3. 同处 `[tweak] LOADED pid=… proc=MobileSlideShow` —— 注入层在相册进程里就位（走 Darwin 通知，不依赖文件写入）。

> 守护进程会把 sampler.log **镜像到所有可写候选目录**（`/private/var/mobile`、`/rootfs/var/mobile`、
> `/var/mobile` 三者去重后的真实位置）。`daemon-stdout.log` 的 `[path]` 行会列出它选了哪个、
> 写到了哪里——RootHide 路径映射再怎么变，都能对上。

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
| 目录里只有两个空的 `daemon-*.log`，没有 `install.log` | postinst 没跑到落盘那步 | 确认包真的装上了（Sileo 已安装列表搜 videodiag）；重新安装 |
| 有 `install.log` 但 `daemon-stdout.log` 为空 | 看安装日志里 `launchctl print` 的 `program =` 与 `last exit code`：路径没带 jbroot = exec 失败 | 把 `install.log` 全文取回分析 |
| `daemon-stdout.log` 有 `[path]` 但 `writable=0` | 守护在跑但找不到可写目录 | 看 `[path]` 行的失败原因（mkdir failed / errno） |
| 有 `sampler.log` 没有 `[tweak] LOADED` | 注入层没进目标进程 | 相册是系统 App 默认注入；微信需 Bootstrap App List 开注入；注销后等 60s 心跳 |
| 有 `[tweak] LOADED` 没有 `combined-*.log` | 聚合没找到容器日志 | 看 `[container]` 行的 UUID，到该容器看 `Library/Logs`、`Library/Caches`、`tmp` 三处 |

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
- **守护进程必须签免沙盒 entitlements**（`videodiagd.entitlements`）。RootHide 官方文档
  [entitlements.md](https://github.com/RootHide/Developer/blob/main/entitlements.md) 原文：
  *"all binaries of jailbreak are sandboxed (containerized) by default"* —— 裸签的 jbroot
  LaunchDaemon 会在沙盒里运行，写不了 `/var/mobile`、读不了其他进程，且**不崩不报错**。
  这是本工作区第一个 CI 构建的 root LaunchDaemon，此前所有项目都是注入 dylib，没踩过。
- 本地只做语法自检：`wsl -d Ubuntu-22.04 -- bash /mnt/d/WorkBudy/iOS-Tweaks/VideoDiag/build.sh`
  （clang19 只编不装，产物禁止装机）。打包结构验证：`tools-local-pkgcheck.sh`。

## 版本

- 0.1.0+build.6：诊断通道可读性修复。build.5 实机：守护进程已在运行（stdout 在增长）但
  `daemon-stdout.log` 无法被 Filza 分享/保存（launchd 以更严权限创建并持有），而它正是
  `[path]` 路径诊断的所在。现在：守护进程启动即 `fchmod/fchown` 放开 stdout/stderr 文件、
  自己创建的日志文件显式 0644+属主 mobile、全部启动诊断与 `[path]` 行同时写入 os_log
  （PC 侧 `pymobiledevice3 syslog live -m ideoDiag` 可读）、postinst 安装后 chmod 两个
  launchd 文件并把目录 `ls -l` 记入 `install.log`；修正 `[sample]` 行的 stdout 抑制判断
  （原先因行首是时间戳而全部回显）。
- 0.1.0+build.5：CI 换 Apple Silicon runner（Intel + Homebrew 已不可用，build.4 因此失败）。
  RootHide 官方文档：jbroot 二进制默认带沙盒运行——这解释了 build.1"无崩溃、无日志、空 stderr"。
- 0.1.0+build.3：注入层自动建日志目录 + 三级落点兜底（Library/Logs → Caches → tmp）；
  注入层经 Darwin 通知向守护报"已注入"/心跳（不依赖文件写入的证据链）；守护按容器元数据
  识别宿主归属（`[container]` 行直接给出相册容器 UUID）；postinst 落盘 `install.log`。
- 0.1.0+build.2：守护进程自描述（stdout 启动诊断 + 日志多目录镜像 + os_log）、deb 属主归一、
  移除 QQ 注入（QQ 有越狱屏蔽）、构建号写进二进制（日志头版本行）。
- 0.1.0+build.1：首版。注入层六层（清单/溯源/捕获/探针/心跳/日志）+ root 采样守护。
  实机问题：容器里默认没有 `Library/Logs` 目录导致 tweak 日志静默失败；守护日志去向不明。
