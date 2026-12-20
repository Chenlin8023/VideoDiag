# VideoDiag — 相册视频"用一段时间后播不了"诊断

> 2026-12-20 立项。纯只读诊断工具：不 hook 改行为、不写系统配置，只记录。
> 分诊定案与嫌疑排序见主仓库会话调研定稿；本 README 只写装机与取数。

## 背景（一句话）

iPhone 15 Pro / iOS 17.2.1 / RootHide：用一段时间后相册视频播不了、微信/QQ 选视频预览黑、
相册编辑黑；但**转码发送后聊天里能播**；**用户态重启即恢复**；故障期间**其他 App 视频全部正常**。
→ 嫌疑集中在"相册库视频访问管线"（photolibraryd / PhotoKit / 库文件沙盒扩展）。

## 架构

| 组件 | 形态 | 作用 |
|---|---|---|
| `VideoDiag.dylib` | FAT arm64+arm64e，注入相册/微信/QQ/PHPicker 宿主 | 注入清单+媒体类 swizzle 溯源；PhotoKit 三类请求与 AVPlayer/AVPlayerItem/导出全程记录；故障时自证探针（VT 硬解、探针 MP4 试播、文件可读性）+ 资源快照 |
| `videodiagd` | root LaunchDaemon（KeepAlive） | 每 30s 采样媒体守护进程 PID/fd/内存（PID 跳变=崩溃重启）；IOKit 解码会话数；CrashReporter 新 `.ips` 监控；聚合三容器日志；快照 |

## 装机步骤（设备无终端，全程 GUI）

1. **安装 deb**：Filza 打开 deb → Install（roothide 原生包直接装，不过转换器）。
   装完守护进程自动 bootstrap，`/var/mobile/Library/Logs/VideoDiag/sampler.log` 出现 hello 行即成功。
2. **给微信/QQ 开注入**（RootHide 默认不注入第三方 App，必做）：
   RootHide Bootstrap App → App List → 找到 **微信 / QQ** → 打开注入开关。
   （相册是系统 App，默认注入；PhotosUIService/PhotosPicker 若 bundle id 猜错会静默不注入，
   不影响主流程。）
3. **注销**（Respring）。
4. 验证：Filza → 微信/QQ/相册容器 `Library/Logs/VideoDiag.log` 出现 `===== LOAD` 头行
   （或看 `/var/mobile/Library/Logs/VideoDiag/combined-*.log` 的 `[agg-head]` 归属行）。

## 日志位置（Filza 全部可达）

```
/var/mobile/Library/Logs/VideoDiag/
  sampler.log        守护进程采样（进程 PID/fd/内存、IOKit、崩溃事件、RESTART 行）
  combined-*.log     三个宿主进程 tweak 日志的聚合副本（agg-head 行标明归属）
  snapshot-*.txt     快照（notify 或 trigger 触发时生成）
  daemon-stdout/stderr.log
<各容器>/Library/Logs/VideoDiag.log   tweak 原始日志（2MiB 自动裁剪留尾部 1MiB）
```

## 手动触发

- **tweak 侧全套探针**（VT 硬解 + 探针 MP4 试播 + 音频会话）：在对应 App 容器的
  `Library/Logs/` 下新建文件 `VideoDiag.trigger`（Filza 长按 → New File），心跳 60s 内消费并删除。
- **守护进程快照**：在 `/var/mobile/Library/Logs/VideoDiag/` 下新建文件 `trigger`。
- 或者 PC 侧：`pymobiledevice3 syslog live`（iOS 17.2.1 免管理员隧道可用）实时看 os_log 镜像，
  子系统 `com.chenlin8023.videodiag`。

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
- 本地只做语法自检：`wsl -d Ubuntu-22.04 -- bash /mnt/d/WorkBudy/iOS-Tweaks/VideoDiag/build.sh`
  （clang19 只编不装，产物禁止装机）。
- 验证硬规则 3：CI 有 FAT 断言步（`lipo -info` 必须含 arm64+arm64e）。

## 版本

- 0.1.0：首版。注入层六层（清单/溯源/捕获/探针/心跳/日志）+ root 采样守护。
