# Changelog

## 0.3.0 — 2026-11-28

- **多屏架构重构（Per-Display `DisplayContext`）**：彻底清除所有单屏全局变量；每个外接 `AppleDisplay` 拥有独立的锁、DDC 写入/读取队列、缓存、诊断日志与引用计数生命周期。
- **移除硬编码白名单**：删除 `Target.hpp`，默认自动发现所有外接 `AppleDisplay`（跳过内屏及已有原生亮度控制的显示器），无需针对具体显示器修改源码。
- **多 I2C 总线遍历**：支持单个 `IOFramebuffer` 下存在多个 `IOFramebufferI2CInterface` 时自动探测并缓存有效总线。
- **多屏与同款屏硬件拓扑音频配对（`TopologyMatcher.hpp`）**：
  - 第一层：`IOFramebuffer` `audio-selector` ↔ `AppleGFXHDAAudioSelectorControl*` `IOAudioControlValue` 精确 1:1 匹配（可区分同款且序列号全 0 的显示器）；
  - 第二层：`IOAudioEngineGlobalUniqueID` `{Vendor-Product-Serial}` + 端口索引消歧；
  - 第三层：单屏兜底；多屏歧义时安全降级（`ambiguous-topology`），绝不误绑。
- **热插拔生命周期**：新增 `AppleDisplay` 与 `IOAudioEngine` 的 `gIOTerminatedNotification` 清理；非 DDC 设备探测失败后不再污染 `IODisplayParameters`。
- **宿主机多屏仿真单测**：新增 `topology-test`，覆盖单屏、双不同屏、双同款全 0 序列号屏与歧义降级场景。

## 0.2.0 — 2026-11-28

- **两阶段拆分 DDC 读**：将 `GetVCP` 拆分为「发 5B（持 `fbLock`）→ 无锁等 40ms → 收 11B（持 `fbLock`）」，本机实测单次持 `fbLock` 从 ~46.3ms 降至 ~3.2–3.4ms（降低 14 倍），带单事务自动回退。
- **默认启用 + 极简 boot-arg**：移除 `-dhenable`、`-dhaudio`、`-dhtargetall`，默认启用亮度与音量；保留 `-dhoff`、`-dhnobrightness`、`-dhnoaudio`、`-dhtrace` 与 Safe Mode `-x`。
- **原生控件自动让位**：检测已有原生 `IODisplayParameters.brightness`（含 HDR 开启/关闭动态切换）及已有原生 `IOAudioLevelControl` 时自动让位，且不影响 DDC 音频端点发现。
- **MCCS 协议 Quirks 兼容**：放宽 `decode()` 对 `reply[5]` 的校验；自动识别 VCP `0x8D` 的 `Binary01`（`0/1`）、`Mccs12`（`1/2`）与不支持时的 `0x62=0` 降级静音。
- **内核并发安全加固**：修复全量无锁共享状态、音频引用计数泄漏、`IONotifier` 泄漏、`audioWriteWorker` 合并闭环与连续写 45ms 间隔、Lilu 回调线程同步 DDC 读及重复符号解析。
- 新增项目产品需求文档 `docs/PRD.md`。

## 0.1.14 — 2026-11-26

- 移除运行期 DDC 轮询：`GetVCP` 需要等显示器回复（`minReplyDelay = 40ms`），本机实测单次约 47ms，写（无回复事务）约 3ms。
- 亮度、音量、静音运行期只写不读，UI 直接采用请求值；DDC 读只发生在开机/重枚举的初始化阶段。
- 开机读取改为事件驱动：监听 `IOFramebufferI2CInterface` 的 `gIOPublishNotification` / `gIOMatchedNotification`（1s 限流）和 `IODisplay::doUpdate`（5s 限流）；只有事件缺失时才走 6 次 × 5s 的兜底重试。
- 音频 control 改为事件驱动安装，并在创建控件后通过 `hardwareValueChanged` 将硬件初值推回系统。

## 0.1.13 — 2026-11-26

- 独立 Lilu 插件实现，不依赖任何用户态 App。
- DDC/CI 亮度控制：`IODisplayParameters` 合成 provider、EDM 标记、0–100 原始映射。
- DDC 音量/静音：AppleGFXHDA `IOAudioLevelControl` / `IOAudioToggleControl` 注入。
