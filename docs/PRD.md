# DisplayHelper 产品需求文档（PRD）

- **文档状态**：Living v1.4
- **当前版本**：v0.4.4
- **目标平台**：Hackintosh（x86_64 + OpenCore + Lilu，macOS Ventura – Tahoe）
- **运行形态**：纯内核态 Lilu 插件（`.kext`），不引入用户态 App / LaunchAgent / LaunchDaemon，保持 SIP Enabled

---

## 1. 背景、定位与平台边界

### 1.1 产品定位
DisplayHelper 是一个面向 Hackintosh 的**通用、纯内核态 macOS 外接显示器原生亮度与音量驱动**：
- **纯驱动形态**：用户只需将 `.kext` 加入 OpenCore（位于 Lilu 之后），无需安装或常驻任何用户态软件。
- **开箱通用**：默认启用亮度与音量，自动探测外接显示器的 DDC/CI 能力，无需为不同显示器维护 EDID 白名单或重新编译。
- **多屏就绪**：架构按 Per-Display 上下文设计，目标覆盖单显示器、多台不同款显示器、多台同款显示器。
- **原生体验优先**：还原系统设置、控制中心滑条、键盘音量/静音键与重启状态一致，并保证界面与光标流畅。

### 1.2 非目标（Non-Goals）
- 不支持 Apple Silicon（仅面向 x86_64 Hackintosh + OpenCore + Lilu）。
- 不开发配套用户态 App、菜单栏图标或 LaunchDaemon。
- 不伪造环境光传感器（ALS），不实现 macOS 原生自动亮度。
- 不以牺牲画面/光标流畅度为代价强制开启高频 DDC 轮询。
- 不修改 SIP 设置，不使用未签名热加载路径。

### 1.3 兼容性矩阵（平台与硬件）

| 维度 | 范围 | 当前验证状态 |
|---|---|---|
| **架构与引导** | x86_64 + OpenCore + Lilu 1.7+ | 已验证 |
| **macOS 版本** | Ventura (13) – Tahoe (26) | 已验证 macOS 26.7.3；其余版本按符号兼容性支持 |
| **显卡（维护者主测）** | AMD 独显（如 RX 6900 XT / Navi 21） | **已验证**（维护者仅在 AMD 显卡下测试） |
| **其他显卡** | Intel 核显 / NVIDIA（OCLP） | **未实测**（依赖社区反馈 `collect-topology.sh`） |
| **接口类型** | DisplayPort / HDMI / USB-C DP Alt Mode | 已验证 DP；HDMI / USB-C 待补测 |
| **特殊拓扑** | MST 菊花链 / KVM / DisplayLink | **未实测**（DisplayLink 非原生 I2C 路径，预期不适用） |

---

## 2. 使用场景与验证策略

### 2.1 目标场景矩阵

| 场景 | 亮度需求 | 音量/静音需求 | 当前验证状态 |
|---|---|---|---|
| **S1：单显示器（不同型号）** | 免改代码即插即用，独立量程映射 | 按 `0x62` 能力启用，自动适配 MCCS `0x8D` 语义 | RV300 Pro Max **已实测**；其他机型 **待补测** |
| **S2：多台不同款显示器** | 每台屏独立上下文，互不串台 | 每台带扬声器的屏独立绑定对应音频引擎 | 逻辑单测已覆盖，**双屏硬件待社区/后续实测** |
| **S3：多台同款显示器** | 按 `AppleDisplay` 实例隔离控制 | 即使型号与全 0 序列号相同，仍按硬件拓扑 1:1 绑定 | 逻辑单测已覆盖，**双屏硬件待社区/后续实测** |

### 2.2 工程与验证原则
由于当前仅具备单屏实测环境，暂不具备多屏同时连接的硬件条件：
1. **架构原生多屏**：严格按 Per-Display `DisplayContext` 设计，无单屏全局变量。
2. **纯逻辑单测 + 真机单屏实测 + 社区数据闭环**：将 DDC 编解码、启动策略、多屏拓扑匹配抽离为宿主机可测试纯函数，通过 `tools/collect-topology.sh` 收集多屏/不同显卡真实 IORegistry 快照持续完善适配。
3. **多屏歧义安全降级**：多屏音频绑定若无法唯一消歧，跳过注入并写入诊断码，绝不误绑或影响亮度与启动。

---

## 3. 核心功能需求

### FR-1：通用发现、按能力启用与极简配置
1. **默认启用 + 极简排障参数**：
   - 日常使用**零 boot-arg**；Safe Mode（`-x`）强制 no-op。
   - 仅保留 4 个逃生/排障参数：

     | 参数 | 作用 |
     |---|---|
     | `-dhoff` | 完全禁用插件（Lilu 标准逃生开关） |
     | `-dhnobrightness` | 仅关闭亮度注入，保留音量 |
     | `-dhnoaudio` | 仅关闭音频注入，保留亮度 |
     | `-dhtrace` | 输出 Per-Display 诊断属性到 IORegistry（排障用） |
     | `-dhbeta` | 在高于 `KernelVersion::Tahoe` 的新 macOS 版本上强制启用 |

2. **原生控件自动让位**：
   - 自动跳过内屏（`AppleBacklightDisplay`）及系统/厂商已原生提供 `IODisplayParameters.brightness` 的显示器（包括仅在 HDR 开启时原生支持亮度、关闭 HDR 后失去原生亮度的动态切换场景：HDR 开自动让位，HDR 关自动接管），且始终不影响 DDC 音量端点发现。
   - 若音频引擎已原生存在 `IOAudioLevelControl`，自动跳过注入（标记 `native-present`）。
3. **多 I2C 总线探测与限流**：
   - 支持单个 `IOFramebuffer` 下多条 `IOFramebufferI2CInterface` 自动遍历，找到响应 DDC/CI 的有效总线并缓存；探测失败时 30 秒限流，不在滑条拖动时反复全量重探。
4. **按硬件 DDC 能力按需启用**：
   - 探测 VCP `0x10` 成功才发布亮度滑条，非 DDC 设备（如采集卡）静默跳过、不污染 `IODisplayParameters`。
   - 探测 VCP `0x62` 成功才注入音量/静音控件；不支持 `0x62` 的显示器（如无扬声器屏）标记 `no-ddc-volume`，不注入无效滑条。

### FR-2：原生亮度控制（Per-Display）与键盘亮度键
1. **实例级路由**：`IODisplay::doIntegerSet`、`setProperties`、`doUpdate` 按 `self` 定位对应 `DisplayContext`，彻底隔离多屏操作。
2. **量程换算与写入合并**：UI 统一暴露 `0–100`，按每台屏实测 `brightnessMax` 换算；每屏独立 coalescing 队列与 45ms 写入间隔。
3. **键盘亮度键**：通过原生 `IODisplayParameters` + `model(EDM)` 接入 macOS 原生外接屏亮度管线，不做额外 HID 拦截。外接键盘亮度快捷键（如苹果键盘 F1/F2、部分标准键盘 F14/F15 或 ScrollLock/Pause）由 macOS 系统自行路由；桌面机型无内屏环境下待补充带原生亮度键键盘实测。

### FR-3：原生音量与静音控制（Per-Display & 拓扑配对）
1. **音频引擎覆盖**：监听 `IOAudioEngine`，支持 `AppleGFXHDAEngineOutputDP`、`AppleGFXHDAEngineOutputHDMI`、`AppleHDAEngineOutputDP`、`AppleHDAEngineOutputHDMI`（其中非 AMD DP 类名待对应硬件实测验证）。
2. **三层拓扑配对策略**：
   - **Tier 1（`selector`）**：比对 `IOFramebuffer` 的 `audio-selector`（4 字节 FourCC，如 `<"dpA4">` = `876703844`）与音频引擎子节点 `AppleGFXHDAAudioSelectorControl*` 的 `IOAudioControlValue`（已于 RX 6900 XT + RV300 Pro Max 实测命中）。
   - **Tier 2（`edid`）**：解析 `IOAudioEngineGlobalUniqueID` 尾部 `{Vendor-Product-Serial}`（自动处理 Vendor 字节序）与 `IODisplayEDID` 指纹比对，并用端口索引联合消歧。
   - **Tier 3（`single`）**：仅当存在 1 台外接显示器且仅有 1 个无原生音量控件的目标音频引擎时兜底；多屏无法消歧时安全跳过（`ambiguous-topology`）。
3. **MCCS `0x8D` 兼容与写入稳定性**：
   - 放宽 `decode()` 对 `reply[5]`（VCP Type Code）的限制。
   - 自动识别 `0x8D` 静音语义：`Mccs12`（`max == 2`, `1=Mute / 2=Unmute`）、`Binary01`（`max == 1`, `1=Mute / 0=Unmute`）、`VolumeFallback`（不支持 `0x8D` 时用 `0x62 = 0` 模拟静音并保留音量缓存）。
   - 音量（`0x62`）与静音（`0x8D`）与 CoreAudio 两个独立控件保持 1:1 解耦，不隐式改写对方状态；连续写操作间保持 ≥ 45ms 间隔。

### FR-4：两阶段拆分 DDC 读与 OSD 同步策略
1. **两阶段拆分读**：
   - 将 `GetVCP` 拆分为「持 `fbLock` 发 5B → 释放 `fbLock` 无锁等 40ms → 持 `fbLock` 收 11B」，避免持显示管线大锁空等 40ms 阻塞光标。
   - **严格回退条件**：仅当 `startIO` 明确返回 `kIOReturnUnsupported` 时才降级到单事务读；普通解码失败或设备未就绪时直接快速失败交给重试逻辑，不触发 46ms 持锁。
2. **OSD 回同步策略**：默认保持“挂接/重枚举时读一次，运行期只写不读”，不回同步显示器物理按键 OSD 改动，避免高频轮询干扰不同显示器固件。

### FR-5：热插拔、休眠唤醒与显示器待机
1. **热插拔清理与槽位复用**：监听 `AppleDisplay` 与 `IOAudioEngine` 的 `gIOTerminatedNotification`，设备拔出时停用上下文并释放 IOKit 对象；上下文槽位保留复用，避免在运行中的 worker 回调内释放 `thread_call`。
2. **休眠唤醒与显示器待机**：
   - **系统休眠唤醒 / 显示器待机唤醒**：若唤醒触发 `IODisplay::doUpdate` 且参数被系统重建，驱动在 30 秒限流保护下异步重读一次显示器当前亮度并同步回 UI；若参数未被重建，macOS 唤醒推送的亮度值按正常写入路径生效。
   - **显示器断电再开机**：若触发 DP HPD 热插拔，按新设备挂接流程重新探测并读取硬件初值；若未掉线（如 HDMI 保活），下次滑条操作直接写入生效。
3. **热插拔注入时机前移（M4 探索）**：探索在 `registerService()` 之前完成亮度参数与 `IOAudioControl` 注入，争取消除热插拔后 `killall corebrightnessd coreaudiod ControlCenter` 依赖。

### FR-6：可观测性与社区反馈闭环
1. **Per-Display 诊断**：`-dhtrace` 下在对应 `IODisplayConnect` / 音频引擎发布 `DisplayHelperDdcReadMode`、`DisplayHelperDdcLockUs`、`DisplayHelperAudioMatchTier`、`DisplayHelperAudioDiag` 及环形截断的 `DisplayHelperDiagLog`（仅记录关键生命周期与错误事件，不因拖动滑条撑爆日志）。
2. **标准拓扑采集脚本**：提供 `tools/collect-topology.sh`，一键采集系统版本、Framebuffer / I2C / AppleDisplay / AudioEngine 关键 IORegistry 属性与 `ddcprobe` 输出，作为 GitHub Issue 反馈和多屏/多显卡适配的标准数据来源。

---

## 4. 非功能需求（NFR）

### 4.1 内核稳定性
- 严格锁序（`managerLock` → `ctx->stateLock`），禁止持短锁执行 `IOSleep`、I2C I/O 或 `IOWorkLoop::runAction`。
- 禁止在 Lilu 加载回调或 IOKit 通知回调线程上执行同步 DDC I/O。
- 避免依赖 XNU 内部实现的 `thread_call` 自释放行为；所有 IOKit 对象在跨线程 I/O 前必须持有局部引用。
- 最小化内核 Hook 表面：不保留无效或不触发的内核函数路由。

### 4.2 性能指标（`fbLock` 持锁时长）
- **Split 读稳态目标**：单次 `startIO` 持 `fbLock` 耗时 **≤ 5 ms**（RX 6900 XT + RV300 Pro Max 稳态实测 **3.2–3.5 ms**）。
- **开机冷启动首读**：受显卡初始化与总线状态影响允许偏高（曾观测到 ~13 ms），发生在桌面未就绪阶段，无用户感知影响。
- **Fallback 兜底路径**：仅当显卡驱动返回 `kIOReturnUnsupported` 不支持纯读事务时启用单事务读（~46 ms），且仅在挂接/重枚举极低频初始化时执行，不用于运行期。

---

## 5. 里程碑与当前进度

| 里程碑 | 对应版本 | 核心内容 | 状态 |
|---|---|---|---|
| **M1** | v0.2.0 | 内核并发加固、两阶段拆读、默认启用与极简 boot-arg、`0x8D` Quirks | **已完成**（RV300 Pro Max 实测通过） |
| **M2 + M3（核心）** | v0.3.0 / v0.3.1 | Per-Display `DisplayContext` 槽位复用、移除白名单、多 I2C 总线限流探测、`TopologyMatcher`、按 `0x62` 能力门控、`collect-topology.sh` | **已完成**（RV300 Pro Max 实测通过） |
| **M3（跨机型验证）** | v0.3.x | 补充其他型号显示器与 HDMI 接口的真实 `ioreg` 拓扑与实测（含 `0x8D` 语义、HDR 切换） | **待补测** |
| **M4** | v0.4.0 / v0.4.1 | 按端口隔离 `CapabilityCache` + 亮度/音量 `registerService()` 前置注入（热插拔免 `killall`）、内核模块化拆分、状态机单测、多屏 `ddcprobe` 与 GitHub Actions CI | **已完成**（RV300 Pro Max 实测通过） |
| **M4.1** | v0.4.4 | 冷启动与首次热插拔统一无阻塞乐观前置注入 + 异步 DDC 核验（prime 前不写 DDC，不支持则撤销），修复 CEA-861 Audio Data Block 解析；修复 macOS 26 第三方 DP 外接屏亮度条灰化、音量条需 `killall coreaudiod` | **已完成**（U27N3G6R4B + macOS 26.7.3 实测通过） |

---

## 6. 风险与缓解措施

| 风险 | 影响 | 缓解措施 |
|---|---|---|
| 部分显卡驱动不支持两阶段纯读事务 | 拆分读失败，无法读初值 | 仅在 `kIOReturnUnsupported` 时自动回退单事务读，在 `-dhtrace` 标注 `fallback` |
| 部分拓扑假设（多端口 `audio-selector` 差异、HDMI/核显引擎类名、端口索引对应）样本不足 | 多屏或非 AMD 显卡下可能无法命中 Tier 1/2 | 歧义时安全跳过音频注入不误绑；通过 `tools/collect-topology.sh` 持续收集多机型与社区多屏快照 |
| 某些显示器对 DDC 探测异常敏感 | 自动探测可能导致闪屏或无响应 | 仅使用只读 `GetVCP` 探测，不写探测包；保留 `-dhoff` / `-dhnobrightness` / `-dhnoaudio` 逃生开关 |
| M4 前置注入依赖私有符号 | 跨 macOS 大版本符号变动 | 全部运行时解析 + 失败自动降级回现有 `gIOMatchedNotification` 路径 |
