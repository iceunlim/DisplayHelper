# Architecture

## 概览

DisplayHelper 是一个 Lilu 插件 kext，直接挂在 IOGraphics 和 AppleGFXHDA 上，完成：

```text
系统亮度 UI
    ↕ IODisplayParameters / DisplayServices
AppleDisplay (合成 brightness provider)
    ↕ IOFramebufferI2CInterface
显示器 DDC/CI (0x10)

系统音量 UI / 键盘
    ↕ IOAudioControl
AppleGFXHDAEngineOutputDP
    ↕ IOFramebufferI2CInterface
显示器 DDC/CI (0x62 / 0x8D)
```

没有用户态 Helper、LaunchAgent 或 App。

## 组件

- `Kmod.cpp`：Lilu 插件入口。
- `Plugin.cpp`：IOGraphics 亮度 hook、DDC endpoint、音频 control 注入。
- `DDCProtocol.hpp`：DDC/CI GetVCP / SetVCP 包构造与校验、百分比换算。
- `Target.hpp`：目标显示器 EDID 匹配。
- `Safety.hpp`：passive / Safe Mode / 音频 opt-in 策略。

## 亮度路径

1. Hook `IODisplay::doIntegerSet`、`setProperties`、`doUpdate`。
2. 在目标 `AppleDisplay` 上发布合成的 `IODisplayParameters.brightness`，并设置 `model(EDM)` capability，让 CoreBrightness 把它当成外部显示器亮度 provider。
3. UI 调节时，只更新 range 内的 `OSNumber`，再 `messageClients("brightness")`；不原地修改 registry 集合。
4. DDC worker 通过 `IOFramebufferI2CInterface::startIO` 写 `0x10`。
5. 开机时读一次显示器原始值。开机早期 `IOFramebufferI2CInterface` 往往还没注册（读会以"端点发现失败"告终），因此以事件驱动补读：监听该接口的 `gIOPublishNotification` / `gIOMatchedNotification`，并在 `IODisplay::doUpdate` 到达时补读（分别 1s / 5s 限流）；只有这些事件都没等到时才走 6 次 × 5s 的兜底重试。写入（包括 CoreBrightness 登录时推来的值）不算"已读到硬件值"，不会终止补读。
6. 显示器重新枚举时（热插拔、HDR 切换、CoreBrightness 重建参数）由 worker 异步补读一次真实值，30 秒限流，读放在自己的线程上，不占 IODisplay 的调用线程。

## 音量路径

1. 运行时解析 IOAudioFamily 的关键符号，避免 OpenCore prelinked 注入的未定义符号问题。
2. 以 `gIOMatchedNotification` 监听 `AppleGFXHDAEngineOutputDP`：引擎匹配（start 完成）后由 worker 先补读一次真实音量/静音，再注入 control，覆盖注册前已存在的引擎。`AppleGFXHDAEngine::start` 的 hook 保留作补充，但子类可能覆盖 `start` 导致它不可靠。安装失败时（符号未就绪等）做最多 10 次、间隔 3 秒的 registry 补扫；仅在缓存无效时补读 DDC。
   安装结果写进引擎属性便于诊断：成功 `DisplayHelperAudioControls = Yes` + `DisplayHelperAudioDiag = ok`，失败 `DisplayHelperAudioDiag` 为 `symbols-missing` / `create-volume-failed` / `create-mute-failed` / `publish-failed`。
3. 在目标 DP 音频引擎上添加 `IOAudioLevelControl` / `IOAudioToggleControl`。
4. 音量/静音 handler 通过 DDC 写 `0x62` / `0x8D`。
5. 引擎匹配后读一次真实音量/静音作为初值；创建控件后把该值通过 `IOAudioControl::hardwareValueChanged` 推回系统，避免 coreaudiod 的旧记忆与硬件各说各话。之后只写不读。

## DDC 读的代价

`GetVCP` 需要给显示器留回复窗口（请求里 `minReplyDelay = 40ms`），本机实测：

| 事务 | 实测耗时 |
|---|---|
| 读 `0x10` / `0x62` / `0x8D` | 约 47 ms |
| 写 `0x10`（无回复事务） | 约 3 ms |

把读的 `minReplyDelay` 降到 20ms 仍要 27ms，降到 10ms 时读取开始失败，没有可用空间：读的延迟下限由显示器的回复时间决定，异步提交也改变不了。

实测补充：用 CVDisplayLink 观测 vsync 间隔，每秒 25 次 DDC 读下回调间隔没有出现空洞（最差 9.3ms，与基线一致）。所以"读会冻结整条显示管线"不能作为结论——被占用的是哪一层我们没能从用户态定位到。可以确定的是读的代价比写高一个数量级，且轮询在高刷高分屏上容易被感知为周期性卡顿。

因此设计上运行期不做任何轮询读，也不在每次调节后读回，和 Windows / Linux 对 MCCS 显示器的处理一致：

- 量程和初始值只在挂上显示器时读（开机、重新枚举各一次，重枚举 30 秒限流）；
- 调节只发写事务；
- 代价是显示器 OSD 的手动改动不会回同步到系统滑条。

## 并发模型

- `stateLock`：pending / busy / cache 等短状态。
- `ddcLock`：DDC endpoint 发现与 I2C 事务。
- `thread_call`：亮度写、音频写。
- 亮度 worker 合并滑条事件：只保留最新值，连续输入时继续合并。

## Fail-safe

`begin()` 在任何分配/hook/DDC 之前检查：

- Safe Mode `-x` → no-op；
- 缺少 `-dhenable` → passive；
- 音频缺少 `-dhaudio` → 只启用亮度；
- 分配或 hook 失败 → 释放资源并保持 passive。

因此 kext 加载失败或功能异常不应影响启动或其他显示器。

## 已知边界

CoreBrightness / CoreAudio / Control Center 是用户态组件。kext 可以重建 DDC endpoint 和合成 provider/control，但无法强制这些 daemon 在热插拔后重新枚举。详见 [LIMITATIONS.md](LIMITATIONS.md)。
