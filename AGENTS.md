# AGENTS.md — DisplayHelper 工程宪章与 AI 协作规范

本文档为所有参与本仓库开发、重构、评审与排障的 AI Agent（及人类贡献者）设定**不可违背的硬约束**。任何提交或修改若与本文档冲突，一律视为不合格方案，必须重构。

---

## 1. 项目唯一核心目标（North Star）

DisplayHelper 是一个面向 **x86_64 Hackintosh（OpenCore + Lilu，macOS Ventura – Tahoe）** 的**纯内核态通用外接显示器驱动（`.kext`）**。

核心目标只有一件事，且必须全部满足：
1. **通用原生控制**：对任意支持 DDC/CI 的外接显示器，开箱提供 macOS 原生亮度调节（VCP `0x10`）与原生音量/静音调节（VCP `0x62` / `0x8D`），支持单屏与多屏（含同款全 `0` 序列号屏）。
2. **原生兼容 HDR 与 SDR**：在 SDR 模式、HDR 模式以及 SDR↔HDR 动态切换下均保持准确同步或正确让位。
3. **零用户态依赖、零日常配置**：不引入任何用户态 App / LaunchAgent / LaunchDaemon，保持 SIP Enabled，日常无需任何 boot-arg，冷启动与热插拔均不依赖手动 `killall corebrightnessd coreaudiod`。
4. **极致轻量与流畅**：绝不拖慢开机、登录解锁、窗口合成、光标刷新或系统运行。

### 明确非目标（严禁越界）
- 不支持 Apple Silicon，不引入用户态进程或常驻守护程序。
- 不伪造环境光传感器（ALS）或自动亮度。
- 不用软件 Gamma / 遮罩伪造“HDR 亮度调节”（破坏色彩且违背原生驱动定位）。
- 不做运行期 DDC 定时轮询。

---

## 2. 铁律一：通用性高于一切，严禁机型特判与回归

维护者不可能每适配一台新显示器，就把历史上验证过的所有显示器全部搬出来重测一遍。因此**所有逻辑必须通用、自洽、且由宿主机单测守卫**：

1. **严禁显示器白名单 / 黑名单 / 机型硬编码**
   - 禁止基于 EDID Vendor、ProductID、型号字符串或序列号编写任何特判分支。
   - 所有显示器差异必须通过**标准协议与运行时能力探测**统一吸收：
     - 亮度与音量动态按实测 `brightnessMax` / `audioMax` 做 `0–100` 比例映射；
     - `0x8D` 静音自动适配 `Mccs12`（`max=2`, `1=Mute / 2=Unmute`）、`Binary01`（`max=1`, `1=Mute / 0=Unmute`）及 `VolumeFallback`（不支持 `0x8D` 时用 `0x62=0` 模拟）；
     - 放宽 MCCS 响应包 `reply[5]`（VCP Type Code）校验；
     - 单 Framebuffer 下自动遍历多条 `IOFramebufferI2CInterface` 并限流缓存；
     - 音频配对严格遵循 `TopologyMatcher` 三层策略（`selector` → `edid` → `single`），多屏无法唯一消歧时安全跳过（`ambiguous-topology`），绝不误绑。

2. **严禁破坏已验证场景（回归红线）**
   修改任何路径前，必须确认以下全部场景不被破坏：
   - **原生控件自动让位与接管**：内屏（`AppleBacklightDisplay`）、或驱动/系统已提供原生 `IODisplayParameters.brightness` / `IOAudioLevelControl` 的设备必须让位；包括“仅 HDR 开启时具备原生亮度、关闭 HDR 后原生参数消失”的显示器，必须做到 HDR 开让位、HDR 关自动接管，且始终不影响 DDC 音量发现。
   - **HDR 下允许调亮度 vs HDR 下固件锁亮度**：
     - HDR 允许改 `0x10` 的显示器：切入/切出 HDR 后 2.5s 自动同步硬件真实亮度，拖动正常生效；
     - HDR 固件锁死 `0x10` 的显示器（如部分 AOC/LG/Dell）：驱动正常下发不崩溃、不影响 SDR 恢复、不污染状态机。
   - **多屏与同款零序列号屏隔离**：无单屏全局变量；每个 `AppleDisplay` 独立 `DisplayContext`，`CapabilityCache` 按 `(EDID + 物理端口)` 隔离，数值互不串台。
   - **非 DDC 设备安全无害**：采集卡、无扬声器显示器等不支持 `0x10` / `0x62` 的设备，探测失败后必须不残留无效滑条或属主标记。

3. **纯逻辑下沉 + 单测强制护栏**
   - 所有状态转换、策略判断、DDC 编解码、EDID 解析、拓扑匹配、缓存隔离规则**必须**放在无内核依赖的纯 C++ 头文件（`DDCProtocol.hpp`、`Safety.hpp`、`TopologyMatcher.hpp`、`CapabilityCache.hpp`、`BrightnessStateMachine.hpp`、`PreRegisterPolicy.hpp`）中。
   - **每新增一条策略或修一个 Bug，必须在 `DisplayHelper/driver/tests/` 补对应的回归单测**，把历史教训固化在 CI 里，而不是依赖真机全量复测。

---

## 3. 铁律二：极致性能，严禁拖慢系统运行

任何拖慢开机、登录解锁、热插拔响应、帧提交或光标流畅度的实现都**绝对禁止**：

1. **同步 Hook 路径严格 0 I/O、0 `IOSleep`**
   - 严禁在以下任何回调/Hook 线程上执行同步 DDC/I2C 读写或调用 `IOSleep`：
     - `IODisplay::doUpdate()`
     - `IODisplay::doIntegerSet()` / `IODisplay::setProperties()`
     - `IOAudioEngine::registerService()`
     - Lilu `onKextLoad` 回调、IOKit `addMatchingNotification` 回调
   - **历史事故教训（严禁重犯）**：`IODisplay::doUpdate()` 运行在 `IOFramebuffer` 持有 `fbLock` 的上下文中。若在 `updateHook()` 内 `IOSleep` 等待后台 prime 线程读 DDC，后台线程在 `FrameGuard(gFbLock)` 处会被直接阻塞至超时，不仅 100% 错过 `registerService()` 窗口，还会白白卡住 `IOFramebuffer` / `IODisplayConnect` 匹配链。

2. **`fbLock` 持锁时间红线（稳态 ≤ 5 ms）**
   - `ddcRead` 必须默认使用**两阶段拆分读**：持 `fbLock` 发 5B 请求 → **释放 `fbLock`** → 无显示管线大锁等待 40ms → 持 `fbLock` 收 11B 响应。
   - 仅当 `startIO` 明确返回 `kIOReturnUnsupported` 时才允许降级单事务读（`Fallback`）；普通的设备未就绪、校验失败或超时必须快速失败交由异步重试，**严禁**降级到 46ms 持锁读。

3. **零运行期轮询、写入合并与子系统解耦**
   - 禁止在运行期周期性轮询 DDC 读取 OSD 变化；只在挂接、冷启动/热插拔初始化、以及模式/HDR 切换（2.5s 去抖 + 5s 冷却）时读取。
   - 滑条拖动事件必须合并（coalescing）到后台低优先级 `thread_call`（`THREAD_CALL_PRIORITY_LOW`）异步执行，连续写入间隔 ≥ 45ms。
   - **亮度与音频完全解耦**：禁止在亮度 prime 线程内串行执行音频 DDC 探测（防止拉长锁占用和初始化延迟）。
   - **避免热路径全局 IORegistry 扫描**：前置注入优先使用内存中的 `gContexts[]`，仅在 Tier 3 单屏兜底确实必要时才枚举全局音频引擎。

---

## 4. 铁律三：对称前置注入与状态一致性模型

macOS（尤其 macOS 26 Tahoe）的 `DisplayServices` / `corebrightnessd` 与 `coreaudiod` 仅在 `registerService()` 阶段快照设备能力。亮度与音量必须保持**完全对称**的无阻塞前置机制：

1. **有缓存路径（热插拔 / 切输入源）**
   - 命中 `CapabilityCache` 时，在 `registerService()` 前零 I/O 发布缓存值（标记 `pre-register`），随后调度 2.5s 去抖异步校准真实硬件值。

2. **无缓存路径（冷启动 / 首次接入）**
   - 仅依据**纯硬件通用事实**在 `registerService()` 前零阻塞注入中性占位（标记 `optimistic-pre-register`），立即触发异步 prime：
     - **亮度准入**：`AppleDisplay` 未注册 + 无原生 `foreign` 亮度 + 所属 `IOFramebuffer` 存在 `IOFramebufferI2CInterface`。
     - **音量准入**：目标 DP/HDMI `AudioEngine` 未注册 + 无原生 `IOAudioLevelControl` + EDID CEA-861 声明音频能力（**Byte 3 bit 6 `0x40` Basic Audio 标志位，或 Data Block Tag `1` Audio Data Block**；注意 Tag `7` 是 Extended Tag，严禁混淆！）。
   - **Pending 门控（未核验前绝不写硬件）**：
     - 在异步 prime 读到真实 `0x10` / `0x62` 量程与 `0x8D` 语义之前，禁止下发任何 DDC 写包；
     - 仅记录用户主动拖动目标值（且忽略系统对占位默认值的登录回显），prime 成功后若无用户拖动则同步真实硬件值到 UI，若有用户拖动则按真实量程立即落盘；
     - 若多次探测仍确认硬件不支持 `0x10` / `0x62`，必须彻底撤销占位参数/控件并清理 `DisplayHelper*` 属主属性（标记 `optimistic-dropped`）。

3. **状态机与防抖守则**
   - 更新就绪标志（如 `hardwareReadOk = true`）时，必须在**同一把 `stateLock` 临界区内**同步写入关联状态（`brightnessMax`、`lastBrightness`、`brightnessValueValid`），禁止半更新竞态。
   - 保持 `isRedundantEcho` 拦截 `CoreBrightness` 登录同值回写；保持 `shouldSkipForcedReadAfterWrite`（2s 窗口）防止后台补读覆盖用户刚拖动的亮度；保持 `doUpdate` 突发调用期间不把 2.5s 去抖覆盖为 0ms 立即读。

---

## 5. 铁律四：内核安全、并发锁序与 Fail-safe

内核态代码没有“重试机会”，一次竞态或空指针就是整机 Kernel Panic：

1. **严格锁序**
   - 全局唯一合法加锁顺序：`gManagerLock` → `ctx->stateLock`。
   - **绝对禁止**在持有 `gManagerLock`、`ctx->stateLock` 或 `ctx->diagLock` 时：
     - 获取 `ctx->ddcLock` 或 `fbLock`；
     - 调用 `IOSleep`；
     - 执行任何 I2C I/O；
     - 调用 `IOWorkLoop::runAction`。

2. **对象生命周期与零 UAF**
   - `DisplayContext` 固定最多 `kMaxDisplays`（8）个静态槽位，采用停用复用 + `generation` 代次校验 + `inFlight` 租约模型。
   - **严禁**在运行中的 `thread_call` worker 回调内调用 `thread_call_free`。
   - 所有跨线程异步操作前必须通过 `acquireContextLease()` 持有局部 `IOService*` retain 引用，执行中途/写回前通过 `isLeaseCurrent()` 校验代次，退出路径（含所有 early return）必须成对 `releaseContextLease()` / `release()`。
   - 保留 `static_assert(sizeof(IOI2CRequest) == 124 && alignof(IOI2CRequest) == 4)` 等关键内核 ABI 断言，不得删除。

3. **Fail-safe 逃生机制不可破坏**
   - Safe Mode（`-x`）与 `-dhoff` 必须强制完全 no-op，不注册任何 hook 或 notifier。
   - `-dhnobrightness` 与 `-dhnoaudio` 必须能独立关闭各自子系统，互不干扰。
   - 所有私有内核符号（`IOGraphicsFamily`、`IOAudioFamily`）必须运行时动态解析；任意符号缺失或路由失败时优雅降级或保持 passive，绝不触发 Panic。

---

## 6. 仓库结构与职责边界

```text
DisplayHelper/driver/src/
├── Kmod.cpp / Plugin.cpp          # Lilu 入口、安全门控与 kext 加载钩子
├── DriverState.hpp                # 全局状态与 Per-Display DisplayContext 定义
├── DisplayContext.cpp             # 槽位复用、租约/代次校验、端点与诊断日志
├── DDCTransport.cpp               # 多 I2C 总线探测、两阶段拆分读与写传输
├── BrightnessController.cpp       # IODisplay hooks、前置注入、写入队列与撤销
├── AudioController.cpp            # IOAudioEngine 匹配、前置注入、拓扑配对与撤销
├── DDCProtocol.hpp                # [纯逻辑] DDC/CI 编解码、量程与 0x8D 模式
├── Safety.hpp                     # [纯逻辑] boot-arg 与 Safe Mode 安全策略
├── TopologyMatcher.hpp            # [纯逻辑] EDID 指纹与三层音频拓扑配对
├── CapabilityCache.hpp            # [纯逻辑] 按 (EDID + 物理端口) 隔离的缓存
├── BrightnessStateMachine.hpp     # [纯逻辑] 亮度生命周期、回显过滤与去抖状态机
└── PreRegisterPolicy.hpp          # [纯逻辑] 前置注入准入策略与 CEA-861 EDID 解析

DisplayHelper/driver/tests/        # 5 组无内核依赖宿主机单测（-Wall -Wextra -Werror）
tools/ddcprobe.c                   # 用户态多屏 DDC/CI 直测工具（用于隔离硬件与 kext）
tools/collect-topology.sh          # 标准 IORegistry 拓扑采集脚本
docs/                              # PRD.md / ARCHITECTURE.md / TESTING.md / LIMITATIONS.md / INSTALL.md
```

---

## 7. 修改后强制验收门禁（Verification Gate）

任何代码改动在宣称完成前，**必须逐项通过**：

1. **双配置编译 + 全量宿主机单测**
   ```bash
   sh DisplayHelper/driver/build.sh Release && sh DisplayHelper/driver/build.sh Debug
   ```
   - `ddc-test`、`safety-test`、`topology-test`、`capability-test`、`state-test` 全部 PASS；
   - `DisplayHelper/driver/build/Release/*.log` 中 `src/` 下 **0 warning**（`grep -E "^src/" DisplayHelper/driver/build/Release/*.log` 为空）。

2. **版本与文档同步**
   - 若升级版本号，必须同步 `DisplayHelper/driver/Info.plist`（`CFBundleShortVersionString`、`CFBundleVersion`）、`DisplayHelper/driver/build.sh`（`-DMODULE_VERSION=`）、`README.md`、`CHANGELOG.md`、`docs/PRD.md`。
   - 架构、策略或限制有变化时，必须同步更新 `docs/ARCHITECTURE.md` 与 `docs/LIMITATIONS.md`，确保文档与代码 100% 一致。

3. **实机排障标准方法（禁止凭空猜原因）**
   - **区分硬件固件 vs kext 问题**：怀疑亮度/音量不生效（尤其是 HDR 下）时，先用 `tools/ddcprobe` 绕过 kext 直接 `GetVCP` / `SetVCP`（如 `./ddcprobe --set 0x10=50` 再回读）确认显示器固件本身是否响应。
   - **验证前置注入与零阻塞**：检查 `ioreg -rlc IODisplayConnect -d 2` 中的 `busy` 耗时（应为 `0 ms` 级）、`DisplayHelperBrightnessInjectStage`、`IODisplayCapabilityString`、`IODisplayParameters.brightness`，以及音频引擎节点下的 `DisplayHelperAudioInjectStage`、`DisplayHelperAudioDiag`、`DisplayHelperAudioMatchTier`。
   - **排查开机/解锁慢**：先查 `display0` / `AMDFramebuffer` 的 `busy` 耗时，再用 `/usr/bin/log show --predicate 'process == "loginwindow" AND category == "KeyMilestone"'` 定位真实阻塞阶段（区分内核驱动与用户态 `Dock`/`Finder`/`TAL` 超时）。
