# Changelog

## 0.4.4 — 2026-11-28

- **冷启动与首次热插拔统一无阻塞前置注入**：亮度与音频对称采用「`registerService()` 前无阻塞乐观占位 + 异步 DDC 真实核验 + 不支持则撤销」模型，彻底移除 `IODisplay::doUpdate()` 内的阻塞等待，避免与 `fbLock` 竞争及拖慢启动/解锁：
  - **亮度**：`AppleDisplay::doUpdate()` 处于 pre-register 且所在 framebuffer 存在 `IOFramebufferI2CInterface` 时，零阻塞发布中性占位（`DisplayHelperBrightnessInjectStage = "optimistic-pre-register"`）并立即触发异步 `0x10` 探测；探测完成前仅记录用户主动拖动、不写 DDC，读到真实量程与亮度后再同步/落盘；多次探测不支持 `0x10` 则撤销占位（`optimistic-dropped`）。
  - **音量**：`IOAudioEngine::registerService` 前置挂载；缓存未就绪时按 EDID CEA-861 音频能力（Basic Audio 标志位或 Tag `1` Audio Data Block）挂载中性控件（`DisplayHelperAudioPreSkip = "optimistic-pre-register"`），`cacheValid=false` 期间不写 DDC，`audioPrimeWorker` 读到真实 `0x62` 量程与 `0x8D` 静音语义后再落盘，`0x62` 不支持则撤销控件并清理标记。
- **前置策略与 EDID 单测**：`PreRegisterPolicy.hpp` 统一承载亮度/音频前置准入策略与 CEA-861 音频解析纯函数，并在 `state-test` 中全覆盖。
- **新增诊断属性**：`DisplayHelperAudioPreSkip`、`DisplayHelperBrightnessInjectStage`（`pre-register` / `optimistic-pre-register` / `optimistic-dropped`）。

## 0.4.1 — 2026-11-28

- **多台全 0 序列号同款屏缓存隔离**：`CapabilityCache` 增加物理端口维度（`audio-selector` / `IOFBDependentIndex`），同款零序列号屏各自保存独立亮度与音量，跨端口仅继承能力元数据而不互相覆盖数值。
- **Worker 代次（`generation`）完整校验与负缓存**：4 个异步 worker 在 I/O 唤醒后均校验 `isLeaseCurrent(ctx, gen)`，快速插拔失效时立即复位 `busy` 退出；已证明 I2C 可用但连续 3 次探测 `0x62` 失败的显示器标记 `audioUnsupported` 负缓存，不再重复探测；`installAudioControls` 增加 `ctx` 已绑定引擎防重入保护。
- **前置注入热路径去全局锁**：`tryPreRegisterAudio` 在活跃槽位非空且命中 Tier 1/2 时跳过全局 `IOService::getMatchingServices` 扫描，仅在需要 Tier 3 单屏兜底时才遍历统计引擎数。
- **内核代码模块化拆分 + 状态机单测**：将原 2,315 行的 `Plugin.cpp` 拆分为 `DriverState.hpp`、`DisplayContext.cpp`、`DDCTransport.cpp`、`BrightnessController.cpp`、`AudioController.cpp`、`Plugin.cpp`；抽离纯 C++ `BrightnessStateMachine.hpp` 并新增 `state-test` 宿主机单测；`PluginConfiguration` 补齐 `-dhbeta` 与 `debugArgs`。
- **多屏诊断工具、文档同步与开源 CI**：重写 `tools/ddcprobe.c` 支持遍历所有外接显示器与全部 I2C 总线并放开 `reply[5]`；同步更新 `docs/INSTALL.md`、`docs/TESTING.md`、`tools/verify.command`；新增 `scripts/package-release.sh` 与 GitHub Actions CI 工作流（`.github/workflows/ci.yml`）。

## 0.4.0 — 2026-11-28

- **热插拔 / OSD 输入源切换免 `killall` 自动恢复（M4）**：
  - 新增纯 C++ 跨热插拔能力缓存 `CapabilityCache.hpp`（附 `capability-test` 宿主机单测），保留已验证显示器的亮度/音量 DDC 能力、量程、`0x8D` 静音模式与最后已知值。
  - **亮度前置注入**：重接已缓存 EDID 的显示器时，在 `AppleDisplay::start()` 调用 `doUpdate()`（尚未 `registerService()`）阶段零 I2C 同步发布 `IODisplayParameters.brightness` 与 `model(EDM)`（标记 `DisplayHelperBrightnessInjectStage = "pre-register"`），并维持 2.5s 去抖待 SDR→HDR 稳定后异步校准真实亮度。
  - **音量前置注入**：在 `IOAudioFamily` 上 fail-safe 路由 `IOAudioEngine::registerService(IOOptionBits)`，在通知 `coreaudiod` 之前零 I2C 同步挂好 `IOAudioLevelControl` / `IOAudioToggleControl`（标记 `DisplayHelperAudioInjectStage = "pre-register"`），随后由 `audioPrimeWorker` 异步拆分重读 `0x62`/`0x8D` 并同步最新硬件状态；若路由失败自动降级回 `gIOMatchedNotification`。
  - 真机验证（RX 6900 XT + RV300 Pro Max）：重启后物理插拔 DP 线与 OSD 切换输入源均自动恢复原生亮度条、音量条与键盘音量键，无需 `killall corebrightnessd coreaudiod ControlCenter`。

## 0.3.1 — 2026-11-28

- **SDR↔HDR / 显示模式切换亮度自动同步**：修复开机锁屏（SDR）进入桌面切入 HDR 后系统面板仍停在旧亮度的问题——忽略 CoreBrightness 登录时的同值回写，在 `IODisplay::doUpdate` 后执行 2.5s 去抖两阶段拆分补读（失败时最多有界重试 2 次覆盖慢切换显示器），并通过 `updateBrightnessValue` 原地刷新面板。
- **按 VCP `0x62` 能力门控音频注入**：读取 `0x62` 失败时不再用默认值创建无效音量滑条，标记 `DisplayHelperAudioDiag = "no-ddc-volume"` 并交给有界补扫重试。
- **收紧两阶段拆读回退条件**：仅在 `startIO` 明确返回 `kIOReturnUnsupported` 时才降级到单事务读，避免普通未就绪/解码失败触发 46ms 持锁；修正 `DisplayHelperDdcLockUs` 计时起点为持锁后、释放前，准确反映实际持锁耗时。
- **多 I2C 总线探测限流**：探测未验证成功时 30 秒内不重复全量遍历总线，且 `ddcWrite` 成功后即标记总线可用。
- **静态槽位复用替代 worker 内自释放**：拔出显示器时停用上下文并释放 IOKit 对象，槽位留待复用，不再在 worker 回调中调用 `thread_call_free`。
- **代码清理与体验优化**：移除不触发的 `AppleGFXHDAEngine::start` hook；`-dhtrace` 日志改为滑动窗口并停止记录常规滑条写入；音量（`0x62`）与静音（`0x8D`）写入完全解耦；单屏兜底引擎计数排除已有原生音量控件的引擎；热路径 `updateHook` 缓存已识别上下文避免重复拷贝校验 EDID。
- **新增拓扑采集脚本**：提供 `tools/collect-topology.sh` 用于跨机型测试与 GitHub Issue 拓扑采集。
- **文档修订**：更新 `docs/PRD.md`（补充里程碑进度、Hackintosh 兼容性矩阵、休眠唤醒需求、键盘亮度键说明与实测范围）及 `README.md` / `docs/ARCHITECTURE.md` / `docs/LIMITATIONS.md`。

## 0.3.0 — 2026-11-28

- **多屏架构重构（Per-Display `DisplayContext`）**：彻底清除所有单屏全局变量；每个外接 `AppleDisplay` 拥有独立的锁、DDC 写入/读取队列、缓存与诊断日志。
- **移除硬编码白名单**：删除 `Target.hpp`，默认自动发现所有外接 `AppleDisplay`（跳过内屏及已有原生亮度控制的显示器），无需针对具体显示器修改源码。
- **多 I2C 总线遍历**：支持单个 `IOFramebuffer` 下存在多个 `IOFramebufferI2CInterface` 时自动探测并缓存有效总线。
- **多屏与同款屏硬件拓扑音频配对（`TopologyMatcher.hpp`）**：
  - 第一层：`IOFramebuffer` `audio-selector` ↔ `AppleGFXHDAAudioSelectorControl*` `IOAudioControlValue` 精确 1:1 匹配；
  - 第二层：`IOAudioEngineGlobalUniqueID` `{Vendor-Product-Serial}` + 端口索引消歧；
  - 第三层：单屏兜底；多屏歧义时安全降级（`ambiguous-topology`），绝不误绑。
- **热插拔生命周期**：新增 `AppleDisplay` 与 `IOAudioEngine` 的 `gIOTerminatedNotification` 清理；非 DDC 设备探测失败后不再污染 `IODisplayParameters`。
- **新增纯逻辑单元测试**：新增 `topology-test`，覆盖单屏、双不同屏、双同款全 0 序列号屏与歧义降级匹配逻辑。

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
