# DisplayHelper 产品需求文档（PRD）

- **文档状态**：Accepted v1.1
- **基准版本**：v0.1.14（单屏验证 Demo）
- **目标版本**：v0.2.0 → v0.5.0（通用多屏原生驱动）
- **运行形态**：纯内核态 Lilu 插件（`.kext`），不引入用户态 App / LaunchAgent / LaunchDaemon，保持 SIP Enabled

---

## 1. 背景与产品定位

### 1.1 现状评估
v0.1.14 已验证核心技术路径可行：在纯内核态通过 Hook `IOGraphicsFamily` 发布合成 `IODisplayParameters.brightness` + `model(EDM)`，并通过运行时解析 `IOAudioFamily` 符号向 `AppleGFXHDAEngineOutputDP` 注入 `IOAudioLevelControl` / `IOAudioToggleControl`，还原了控制中心、系统设置与键盘音量键的原生体验。

但当前实现仍属于单机验证 Demo：全局单例状态、硬编码单一显示器 EDID 与音频引擎名、单 I2C 总线假设、同步 DDC 读持有 `fbLock` 导致 UI 阻塞，以及多处内核并发安全隐患。

### 1.2 产品定位
将 DisplayHelper 演进为一个**通用、稳定、零用户态依赖的 macOS 原生外接显示器亮度与音量驱动**：
- **纯驱动形态**：用户只需将 `.kext` 加入 OpenCore（Lilu 之后），无需安装或常驻任何用户态软件。
- **开箱通用**：默认启用亮度与音量（按硬件能力自动探测），不再针对特定显示器改代码重新编译，极简 boot-arg。
- **多屏就绪**：架构原生支持单显示器、多个不同款显示器、多个同款显示器。
- **原生体验优先**：优先保证系统滑条、控制中心、键盘音量键、重启/唤醒状态一致与界面零卡顿。

### 1.3 非目标（Non-Goals）
- 不开发配套用户态 App、菜单栏图标或 LaunchDaemon。
- 不伪造环境光传感器（ALS），不实现 macOS 原生自动亮度。
- 不以牺牲画面/光标流畅度为代价强制开启高频 DDC 轮询。
- 不修改 SIP 设置，不使用未签名热加载路径。

---

## 2. 使用场景与验证约束

### 2.1 目标场景矩阵

| 场景 | 亮度需求 | 音量/静音需求 | 当前是否可真机实测 |
|---|---|---|---|
| **S1：单显示器（不同品牌/型号）** | 免改代码即插即用，独立滑条与量程映射 | 自动匹配对应音频引擎，支持 DP/HDMI 及 MCCS 差异 | **是**（RV300 Pro Max、AOC U27N3C 两台不同型号独立单屏环境） |
| **S2：多台不同款显示器同时连接** | 每台屏独立上下文、独立亮度控制，互不串台 | 每台带扬声器的屏独立绑定对应音频引擎 | **否**（当前无双屏硬件条件） |
| **S3：多台同款显示器同时连接** | 按 `AppleDisplay`/`IOFramebuffer` 实例隔离控制 | 即使 EDID/名称完全相同，仍按硬件端口/拓扑 1:1 绑定 | **否**（当前无双屏硬件条件） |

### 2.2 验证约束带来的产品与工程原则
由于现阶段**仅能真机验证单屏下的不同显示器表现，无法真机验证多屏同时连接**，本 PRD 确立以下原则：
1. **架构一步到位**：数据结构与控制流严格按多屏（Per-Display `DisplayContext`）设计，禁止新增任何单屏全局变量，避免日后推倒重来。
2. **双轨验证机制**：
   - **真机轨**：在 RV300 Pro Max、AOC U27N3C 两台不同型号显示器上完成兼容性、流畅度（UI 零阻塞）、稳定性与唤醒/插拔测试。
   - **宿主机仿真轨**：将多屏路由、同款屏拓扑配对、DDC 编解码与 quirks、并发合并状态机抽离为无内核依赖的纯 C++ 模块，在宿主机通过单元测试模拟「单屏 / 2 台不同屏 / 2 台同款屏 / 热插拔交错」全量场景。
3. **多屏歧义安全降级**：在未经真机实测的多屏音频配对路径上，若拓扑绑定存在歧义（例如无法唯一确定某音频引擎对应哪块 Framebuffer），**宁可跳过该引擎的音量注入，也绝不误绑或引发 Panic**，确保亮度控制与系统启动不受影响。

---

## 3. 核心功能需求

### FR-1：通用外接显示器发现、能力探测与极简配置
1. **默认启用 + 极简 boot-arg**：
   - 移除 `-dhenable`、`-dhaudio`、`-dhtargetall` 等冗余开关；kext 加载后默认启用亮度与音量（Safe Mode `-x` 下始终强制 no-op）。
   - 精简后的 boot-arg 集合：

     | 参数 | 作用 |
     |---|---|
     | `-dhoff` | 完全禁用插件（Lilu 标准逃生开关） |
     | `-dhnobrightness` | 仅关闭亮度注入，保留音量 |
     | `-dhnoaudio` | 仅关闭音频注入，保留亮度 |
     | `-dhtrace` | 输出 Per-Display 诊断属性到 IORegistry（排障用） |

   - **自动让位与独立解耦**：亮度与音量既支持手动独立关闭，也支持自动检测——若系统/显示器已原生提供 `IODisplayParameters.brightness`（包括部分显示器仅在 HDR 开启时原生支持亮度、关闭 HDR 后失去原生亮度的动态切换场景），驱动自动让位给原生亮度并在失去原生亮度时接管，且始终不影响 DDC 音量端点发现；若音频引擎已原生存在输出音量控件，自动跳过重复注入。

   - （按需扩展）后续如遇个别固件有缺陷的显示器，再引入黑名单参数（如 `-dhignore=VID:PID`）。
2. **移除硬编码白名单**：默认匹配所有外接 `AppleDisplay` 实例，自动跳过内屏（`AppleBacklightDisplay`）及系统/厂商已原生提供 `IODisplayParameters.brightness` 的显示器。
3. **多 I2C 总线探测**：取消 `IOFramebufferI2CInterface` 数量必须为 `1` 的限制；当单个 `IOFramebuffer` 下存在多个 I2C 接口时，依次探测可响应 DDC/CI（`0x6e`）的有效总线并缓存。
4. **按能力按需启用**：
   - 探测 VCP `0x10` 成功 → 启用该屏的原生亮度控制并记录其 `brightnessMax`。
   - 探测 VCP `0x62` 成功 → 标记该屏具备 DDC 音量能力并记录其 `audioMax`；再探测 `0x8D` 判别静音模式。
   - 探测失败（如采集卡、不支持 DDC/CI 的显示器）→ 标记为不支持，静默跳过，不污染其 `IODisplayParameters`。

### FR-2：原生亮度控制（Per-Display）
1. **实例级路由**：`IODisplay::doIntegerSet`、`setProperties`、`doUpdate` 必须按 `self`（`AppleDisplay*`）定位对应的 `DisplayContext`，仅更新目标显示器，彻底消除多屏串台。
2. **量程换算与滑条合并**：
   - UI 统一暴露 `0–100`，写入时按该屏实测 `brightnessMax` 换算。
   - 每台显示器独立的写入合并队列（coalescing）与 45ms 写后节流，连续拖动滑条只发最新值。
3. **初值同步**：开机、重枚举、HDR 切换或唤醒后异步读取一次真实亮度并同步至 `IODisplayParameters`，写入事件不覆盖“尚未完成硬件初值读取”状态。

### FR-3：原生音量与静音控制（Per-Display & 通用协议兼容）
1. **扩展音频引擎覆盖面**：除 `AppleGFXHDAEngineOutputDP` 外，支持 HDMI（`AppleGFXHDAEngineOutputHDMI`）及核显/兼容路径（`AppleHDAEngineOutputDP` / `AppleHDAEngineOutputHDMI`）。
2. **多屏（含多同款屏）硬件拓扑绑定**：
   - 建立分层匹配优先级：
     1. **物理端口 / 硬件选择器匹配（优先，已在本机实测确认）**：比对 `IOFramebuffer` 的 `audio-selector`（4 字节 FourCC，如 `<"dpA4">` = `0x34417064` = `876703844`）与音频引擎子节点 `AppleGFXHDAAudioSelectorControl*` 的 `IOAudioControlValue`（精确相等，**即使多台完全同款且序列号全 0 的显示器也能 1:1 唯一区分**）；结合 `IOAudioEngineGlobalUniqueID` 中的 PCI/端口索引辅助校验。
     2. **ELD / EDID 唯一标识匹配（次优）**：解析 `IOAudioEngineGlobalUniqueID` 尾部 `{Vendor-Product-Serial}` 与 `AppleDisplay` 的 `IODisplayEDID` 完整指纹比对。
     3. **单屏兜底匹配**：仅当系统当前**仅有 1 台外接显示器且仅有 1 个目标音频输出引擎**时允许直接配对；若存在多屏且上述两级均无法唯一消歧，则放弃注入并记录诊断码，绝不盲配。
3. **MCCS 协议 Quirks 兼容**：
   - 放宽 `DDCProtocol::decode` 中对 `reply[5]`（VCP Type Code）的校验，允许非连续型 VCP 返回非 0 值。
   - 自动识别 VCP `0x8D` 静音语义：
     - 模式 A（MCCS 2.2 标准，`max == 2`）：`1 = Mute`，`2 = Unmute`。
     - 模式 B（非标 `0/1` 实现，`max == 1`）：`1 = Mute`，`0 = Unmute`。
     - 模式 C（不支持 `0x8D`）：静音时写入 `0x62 = 0`，取消静音时恢复缓存音量。
4. **音频写入稳定性**：
   - `audioWriteWorker` 补齐与亮度一致的 `busy` + 合并重试闭环。
   - 连续发送 `0x62` 与 `0x8D` 时插入 ≥ 45ms 间隔，避免显示器丢弃第二条命令。

### FR-4：DDC 传输零阻塞优化与 OSD 同步策略
1. **必做：两阶段拆分读（Two-Phase Split DDC Read）**
   - 根因：当前同步 `GetVCP` 在持有 `IOFramebuffer::fbLock` 的状态下等待 40ms `minReplyDelay`，阻塞 WindowServer 光标与合成提交。
   - 方案：将 `GetVCP` 拆分为：
     1. 持 `ddcLock` + `fbLock` 发 5B 读请求（无回复事务，~2–3ms）→ **立即释放 `fbLock`**。
     2. 无 `fbLock` 状态下等待 40ms（worker 线程等待，不阻塞显示管线）。
     3. 再次持 `fbLock` 发 11B 纯读事务（`minReplyDelay = 0`，~2–3ms）→ 释放 `fbLock` 与 `ddcLock`。
   - 兜底：若特定显卡的 `startIO` 不支持纯读事务，自动回退到单事务读并在诊断属性中标注。
2. **OSD 回同步策略**：
   - **默认行为**：维持「挂接/重枚举时读一次，运行期只写不读」，不回同步显示器 OSD 手动按键改动，保证对所有显示器零干扰。
   - **实验性探索**：在两阶段拆读实测确认 0 卡顿后，再评估是否需要低频 OSD 同步；如不必要则保持零轮询，不增加多余 boot-arg。

### FR-5：热插拔与生命周期管理
1. **干净清理**：监听 `AppleDisplay`、`IOFramebufferI2CInterface` 及音频引擎的 `gIOTerminatedNotification`，设备拔出时释放引用与上下文，无残留句柄。
2. **注入时机前移（探索目标）**：
   - 尝试在 `AppleDisplay` / 音频引擎完成 `registerService()` 暴露给用户态之前注入亮度参数与 `IOAudioControl`，使 `corebrightnessd` / `coreaudiod` 首次枚举即识别控件，争取消除热插拔后需要 `killall` 的限制。
   - 若受系统框架限制无法彻底消除，需在文档中明确边界。

---

## 4. 非功能需求与内核安全红线

### 4.1 内核稳定性（零 Kernel Panic 红线）
1. **消除全部并发数据竞争**：所有跨线程共享字段（上下文表、读写缓存、重试计数、诊断日志缓冲）必须由明确的锁或原子变量保护；严格定义锁序（如 `managerLock → context->stateLock`，绝不在持有短锁时调用 `IOSleep` 或 I2C I/O）。
2. **对象生命周期与引用计数**：
   - 修复 `installAudioControls` 中 `createVolumeControl`/`createMuteControl` 多余 `retain` 导致的内核对象泄漏。
   - 保存所有 `IONotifier*`，初始化失败或卸载路径必须注销。
   - 音频 handler 回调不得持有裸 `DisplayContext*`，须经受锁保护的上下文表或引用计数访问。
3. **非阻塞回调**：Lilu `onKextLoad` 回调、IOKit 通知回调与 `IODisplay` hook 线程禁止执行同步 DDC I/O，全部异步投递到低优先级 worker。

### 4.2 性能指标
- 单次持有 `fbLock` 时长：**≤ 5 ms**（目标 ~2–3 ms，较当前 ~47 ms 降低一个数量级）。
- 高刷高分屏（如 5K@120Hz）下：初始化读、唤醒读、连续滑条拖动均**无肉眼可见光标卡顿或掉帧**。

### 4.3 可观测性
- 保留 `-dhtrace` 诊断模式，并将诊断属性改为 **Per-Display** 挂载在对应 `IODisplayConnect` / 音频引擎节点下，包含：检测到的能力（`0x10`/`0x62`/`0x8D` 模式）、使用的读模式（split / fallback）、配对结果与失败阶段码，方便在不同显示器环境下通过 `ioreg` 直接对比排查。

---

## 5. 目标架构与模块划分

```mermaid
flowchart TD
    Lilu["Kmod / Lilu Entry & Config"] --> DM["DisplayManager (Per-Display Context Table)"]
    DM --> DC1["DisplayContext #1"]
    DM --> DC2["DisplayContext #N"]

    subgraph PerDisplay["Per-Display Pipeline"]
        DC1 --> BC["BrightnessController (IODisplay Hooks)"]
        DC1 --> AC["AudioController (HDA Engine Binding)"]
        BC --> DT["DDCTransport (I2C Bus + Split Read + Coalescing)"]
        AC --> DT
        DT --> Proto["DDCProtocol & Quirks (Pure C++ / Unit-Tested)"]
    end
```

### 核心代码分层
| 模块 | 职责 | 宿主机可测试性 |
|---|---|---|
| `DDCProtocol.hpp` | VCP 编解码、量程换算、`0x8D` 模式判定、Quirks | **完全可测** |
| `Safety.hpp` | 默认启用策略、Safe Mode、精简 boot-arg 解析 | **完全可测** |
| `TopologyMatcher.hpp` | 多屏/同款屏 Framebuffer ↔ AudioEngine 配对算法与歧义降级 | **完全可测**（核心多屏保障） |
| `DDCTransport.hpp/.cpp` | 多 I2C 接口探测、两阶段拆读、单屏 `ddcLock` 与写入节流 | 内核态（协议层已解耦） |
| `DisplayManager.hpp/.cpp` | `DisplayContext` 生命周期、插拔/终止通知、并发锁管理 | 内核态 |
| `BrightnessController.hpp/.cpp` | `IODisplay` hooks、合成 `IODisplayParameters`、早期注入 | 内核态 |
| `AudioController.hpp/.cpp` | 多类音频引擎监听、运行时符号解析、`IOAudioControl` 注入 | 内核态 |

---

## 6. 分阶段里程碑与双轨验收标准

### M1（v0.2.0）：内核安全加固 + 两阶段拆读 + 协议 Quirks + 极简 boot-arg
- **交付内容**：
  - 修复全部并发竞态、音频引用计数泄漏、`IONotifier` 泄漏、`audioWriteWorker` 合并队列、连续写间隔、`hardwareValueChanged` 重复解析。
  - 实现两阶段拆分读（带自动回退）。
  - 放宽 `reply[5]` 校验，支持 `0x8D`（`1/2`、`0/1`、降级 `0x62=0`）自动判别。
  - 改为默认启用并精简 boot-arg 至 `-dhoff` / `-dhnobrightness` / `-dhnoaudio` / `-dhtrace`。
- **验收标准**：
  - **宿主机单测**：覆盖 `0x8D` 三种模式、非 0 `reply[5]`、合并队列状态机、默认启用与逃生策略。
  - **真机验证（RV300 Pro Max / AOC U27N3C）**：记录两阶段拆读成功与否及单次持锁耗时；两台显示器均无 Panic、静音/取消静音与亮度正常；开机/唤醒无光标卡顿。

### M2（v0.3.0）：多屏上下文重构 + 通用能力探测
- **交付内容**：
  - 引入 `DisplayManager` / `DisplayContext`，彻底清除单屏全局变量。
  - 移除 `Target.hpp` 硬编码 EDID 白名单，改为外接屏动态能力探测 + 多 I2C 总线遍历。
  - `integerSetHook` / `propsHook` / `updateHook` 全量按 `self` 路由。
- **验收标准**：
  - **宿主机仿真测试**：模拟 2 台不同屏、2 台同款屏、1 台支持 DDC + 1 台不支持 DDC 的混合场景，验证亮度路由互不干扰且热插拔释放无泄漏。
  - **真机验证（RV300 Pro Max / AOC U27N3C）**：**同一份编译产物、不改任何代码、无需任何额外 boot-arg**，在两台不同显示器上均开箱即用，亮度与量程正确。

### M3（v0.4.0）：通用音频引擎 + 拓扑配对
- **交付内容**：
  - 扩展匹配 DP/HDMI 及核显音频引擎类。
  - 基于 RV300 Pro Max 与 AOC U27N3C 的真实 `ioreg` 音频/显示树，实现 `TopologyMatcher`（端口拓扑 → ELD/EDID 指纹 → 单屏兜底 → 多屏歧义安全降级）。
- **验收标准**：
  - **宿主机仿真测试**：构造真实抓取的 IORegistry 拓扑快照，模拟 2 台同款显示器 + 2 个同名音频引擎，验证 1:1 精确绑定；模拟缺拓扑信息的多屏场景，验证安全降级不误绑。
  - **真机验证（RV300 Pro Max / AOC U27N3C）**：两台屏分别在 DP/HDMI 下均自动注入原生音量/静音，重启后音量与硬件一致。

### M4（v0.5.0）：热插拔体验优化与可选 OSD 同步评估
- **交付内容**：
  - 实验性前移亮度/音频注入时机至 `registerService` 之前，验证热插拔后 `corebrightnessd` / `coreaudiod` 是否自动识别。
  - 若 M1 两阶段拆读在两台屏上均实现零卡顿，评估是否需要低频 OSD 同步。
- **验收标准**：
  - **真机验证（RV300 Pro Max / AOC U27N3C）**：记录热插拔 / OSD 切换输入 / 休眠唤醒后的恢复表现；明确标注已验证项与待后续多屏硬件补测项。

---

## 7. 风险与缓解措施

| 风险 | 影响 | 缓解措施 |
|---|---|---|
| 部分显卡的 `IOFramebufferI2CInterface::startIO` 不支持纯读事务（`kIOI2CNoTransactionType` 发送） | 两阶段拆读失败，无法读取硬件初值 | 探测阶段自动检测并回退单事务读，在 `-dhtrace` 中明确上报读模式 |
| 多屏同时使用目前无法真机验证 | 真实多屏下可能暴露未预见的 IORegistry 拓扑差异或并发边界 | 1) 拓扑匹配逻辑完全宿主机单测化；2) 遇歧义宁可跳过音频注入也不误绑；3) 在文档中清晰标注“多屏待实测”并提供 `ioreg` 采集脚本 |
| 某些显示器收到 DDC 探测包会黑屏/重启 OSD | 通用自动探测可能误伤非兼容设备 | 仅探测最安全的标准只读 `GetVCP(0x10)`，不发写命令做探测；必要时提供按 VID/PID 排除的黑名单 |
| 注入时机前移依赖更底层的私有符号 | 跨 macOS 大版本符号变动风险 | 所有新增符号继续采用运行时解析 + 失败自动降级回现有 `gIOMatchedNotification` 路径 |
