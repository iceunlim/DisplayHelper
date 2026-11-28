# Architecture

## 概览

DisplayHelper 是一个纯内核态 Lilu 插件 kext，直接挂在 `IOGraphicsFamily` 和 `IOAudioFamily` 上，按 **Per-Display `DisplayContext`** 管理每台外接显示器：

```text
系统亮度 UI (每台屏独立)
    ↕ IODisplayParameters / DisplayServices
AppleDisplay[i] ──→ DisplayContext[i]
                         ↕ IOFramebufferI2CInterface (多总线自动探测 / 两阶段拆读)
                    显示器[i] DDC/CI (0x10)

系统音量 UI / 键盘 (每台屏独立)
    ↕ IOAudioControl
AppleGFXHDAEngineOutputDP/HDMI[j] ──→ TopologyMatcher ──→ DisplayContext[i]
                                                               ↕ IOFramebufferI2CInterface
                                                          显示器[i] DDC/CI (0x62 / 0x8D)
```

没有用户态 Helper、LaunchAgent 或 App。

## 组件

### 内核模块层（`DisplayHelper/driver/src/`）
- `Kmod.cpp` / `Plugin.cpp`：Lilu 插件入口、生命周期与 `IOGraphicsFamily` / `IOAudioFamily` 加载挂钩（支持 `-dhoff`、`-dhtrace`、`-dhbeta`）。
- `DriverState.hpp` / `DisplayContext.cpp`：Per-Display 静态槽位复用、代次（`generation`）与 `inFlight` 租约校验、滑动窗口诊断日志。
- `DDCTransport.cpp`：多 I2C 总线限流探测、两阶段拆分读与单事务回退。
- `BrightnessController.cpp`：`IODisplay` hooks、合成 `IODisplayParameters`、前置注入与 SDR↔HDR 去抖补读。
- `AudioController.cpp`：多类音频引擎监听、前置注入、`0x62` 负缓存与 `IOAudioControl` 挂载。

### 纯逻辑可测试层（宿主机单测）
- `DDCProtocol.hpp`：DDC/CI 编解码、量程换算与 `0x8D` 静音模式判别。
- `TopologyMatcher.hpp`：EDID 指纹解析、`IOAudioEngineGlobalUniqueID` 解析与三层硬件拓扑配对算法。
- `CapabilityCache.hpp`：按 `(EDID + 物理端口)` 隔离的跨热插拔能力与最近值缓存（最多 16 项）。
- `BrightnessStateMachine.hpp`：亮度生命周期、同值回写过滤与去抖状态机。
- `Safety.hpp`：默认启用策略、Safe Mode 与独立关闭开关策略。

## 亮度路径（Per-Display）

1. Hook `IODisplay::doIntegerSet`、`setProperties`、`doUpdate`，全部按 `self`（`AppleDisplay*`）查找对应 `DisplayContext`。
2. 自动跳过内屏（`AppleBacklightDisplay`）及已有非本驱动发布的 `IODisplayParameters.brightness` 的显示器；若某显示器仅在 HDR 开启时具备原生亮度，关闭 HDR 原生参数消失后自动接管，重新开启 HDR 后自动让位。
3. UI 调节时只更新 range 内的 `OSNumber` 并 `messageClients("brightness")`，异步 worker 合并连续滑条事件并保持 45ms 写入间隔。
4. 首次探测失败且从未证明过 DDC 能力的设备（如采集卡）不会发布无效亮度滑条。

## 音量路径（多屏与同款屏拓扑配对）

1. 运行时解析 `IOAudioFamily` 符号，支持 `AppleGFXHDAEngineOutputDP`、`AppleGFXHDAEngineOutputHDMI`、`AppleHDAEngineOutputDP`、`AppleHDAEngineOutputHDMI`。
2. 自动跳过已存在原生 `IOAudioLevelControl` 的音频引擎（诊断标记 `native-present`）。
3. 通过 `TopologyMatcher` 建立 `AudioEngine ↔ DisplayContext` 1:1 绑定：
   - **Tier 1（`selector`）**：比对 `IOFramebuffer` 的 `audio-selector`（如 `<"dpA4">` = `876703844`）与引擎子节点 `AppleGFXHDAAudioSelectorControl*` 的 `IOAudioControlValue`，可唯一区分完全同款且序列号全 0 的显示器。
   - **Tier 2（`edid`）**：解析 `IOAudioEngineGlobalUniqueID` 尾部 `{Vendor-Product-Serial}`（自动处理 Vendor 字节序）并与端口索引联合消歧。
   - **Tier 3（`single`）**：仅在 1 台外接屏 + 1 个目标音频引擎时兜底；多屏无法唯一消歧时安全跳过（`ambiguous-topology`）。
4. 自动探测 VCP `0x8D` 静音模式：`Binary01`（`max=1`, `0/1`）、`Mccs12`（`max=2`, `1/2`）或 `VolumeFallback`（通过 `0x62=0` 模拟静音）。

## 两阶段拆分 DDC 读

同步 `GetVCP` 若在持有 `IOFramebuffer::fbLock` 时等待 40ms `minReplyDelay`，会阻塞 WindowServer 光标更新与帧提交（实测持锁 ~46–47ms）。

v0.2.0 起 `ddcRead` 默认执行两阶段拆分读：
1. 持 `ddcLock` + `fbLock` 发 5 字节 `GetVCP` 写请求 → **立即释放 `fbLock`**（~2–3ms）。
2. 无 `fbLock` 状态下等待 40ms（仅持单屏 `ddcLock` 防止并发 DDC 交错，不阻塞显示管线）。
3. 再次持 `fbLock` 发 11 字节纯读事务（`minReplyDelay = 0`）→ 释放 `fbLock` 与 `ddcLock`（~2–3ms）。

本机 5K@120Hz 稳态实测单次持 `fbLock` 为 **3.2–3.5ms**（开机冷启动首读受初始化影响曾观测到 ~13ms）。仅当 `startIO` 明确返回 `kIOReturnUnsupported` 不支持纯读事务时，才回退单事务读并在 `-dhtrace` 的 `DisplayHelperDdcReadMode` 中标注为 `fallback`；普通未就绪或解码失败直接快速返回，不触发 46ms 持锁。

## 热插拔前置注入（v0.4.0）

热插拔或 OSD 切换输入源时，若等异步 DDC 探测完成再发布亮度参数或音频控件，`corebrightnessd` / `coreaudiod` 在收到 `registerService()` 通知时已将新设备快照为无控件状态。

v0.4.0 通过 `CapabilityCache` + 前置注入解决该时序竞态：
1. **亮度**：显示器重接时，`AppleDisplay::start()` 会在 `registerService()` 之前调用 `doUpdate()`。`updateHook` 命中 `CapabilityCache` 后零 I2C 同步发布 `IODisplayParameters.brightness` 与 `model(EDM)`（标记 `DisplayHelperBrightnessInjectStage = "pre-register"`），并维持 2.5s 去抖待模式/HDR 稳定后异步校准真实 `0x10`。
2. **音量**：在 `IOAudioFamily` 上 fail-safe 路由 `IOAudioEngine::registerService(IOOptionBits)`，在调用原 `registerService` 通知 `coreaudiod` 之前命中 `TopologyMatcher` + `CapabilityCache`，零 I2C 同步挂载 `IOAudioLevelControl` / `IOAudioToggleControl`（标记 `DisplayHelperAudioInjectStage = "pre-register"`），随后由 `audioPrimeWorker` 异步拆分重读 `0x62`/`0x8D` 并同步硬件状态。

### 冷启动无缓存（v0.4.4）

冷启动时还没有 `CapabilityCache`，但 `AppleDisplay::doUpdate()` / `IOAudioEngine::registerService()` 仍发生在注册通知之前，这是赶在 `corebrightnessd` / `coreaudiod` 快照前的唯一窗口。亮度与音量统一采用**无阻塞乐观前置 + 异步 DDC 核验 + 不支持则撤销**模型：

1. **亮度**：`getState() & kIOServiceRegisteredState == 0` 且 framebuffer 存在 `IOFramebufferI2CInterface` 时，不执行任何 DDC I/O 或 `IOSleep`，直接发布中性占位与 `model(EDM)`（标记 `DisplayHelperBrightnessInjectStage = "optimistic-pre-register"`），并立即触发异步 prime。`hardwareReadOk=false` 期间不向 DDC 写入；prime 读到真实 `0x10` 后同步真实亮度（或落盘用户已拖动的目标值）；多次探测仍不支持 `0x10` 则撤销占位（`optimistic-dropped`）。HDR 开/关仍由 2.5s 去抖统一处理。
2. **音量**：`IOAudioEngine::registerService` 时缓存未就绪，则按 EDID CEA-861 音频能力（Basic Audio 标志位或 Tag `1` Audio Data Block）挂载中性控件（`DisplayHelperAudioPreSkip = "optimistic-pre-register"`）。`cacheValid=false` 期间只记录用户拖动值、不写 DDC；`audioPrimeWorker` 读到真实 `0x62` 量程与 `0x8D` 静音语义后再落盘，`0x62` 不支持则撤销控件并清理 `DisplayHelperAudioControls` 标记。

这样冷启动和运行期首次热插拔都不再依赖 `killall corebrightnessd coreaudiod`，且绝不阻塞 `IOFramebuffer` 匹配链。

## 并发与生命周期模型

- 严格锁序：`managerLock` → `ctx->stateLock`；绝不在持有短锁时获取 `ddcLock`、调用 `IOSleep`、执行 I2C I/O 或 `IOWorkLoop::runAction`。
- `DisplayContext` 采用最多 8 个静态槽位复用模型（每个约 1.5KB）：监听 `gIOTerminatedNotification` 停用槽位、递增 `generation` 并释放持有的 IOKit 对象，但不在 worker 回调内调用 `thread_call_free`；所有 worker 均通过 `acquireContextLease()` 持有局部 `IOService*` 引用与 `inFlight` 租约，直到 `inFlight == 0` 槽位才可被新设备复用。

## Fail-safe

- Safe Mode（`-x`）与 `-dhoff` 强制 no-op；
- `-dhnobrightness` / `-dhnoaudio` 支持独立关闭任一子系统；
- 音频初始化或配对失败不影响亮度，单台显示器异常不影响其他显示器或系统启动。
