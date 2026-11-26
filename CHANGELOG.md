# Changelog

## 0.1.14 — 2026-11-26

- 移除运行期 DDC 轮询：`GetVCP` 需要等显示器回复（`minReplyDelay = 40ms`），本机实测单次约 47ms，写（无回复事务）约 3ms。
- 亮度、音量、静音运行期只写不读，UI 直接采用请求值；DDC 读只发生在开机/重枚举的初始化阶段。
- 开机读取改为事件驱动：监听 `IOFramebufferI2CInterface` 的 `gIOPublishNotification` / `gIOMatchedNotification`（1s 限流）和 `IODisplay::doUpdate`（5s 限流）；只有事件缺失时才走 6 次 × 5s 的兜底重试。开机早期该接口尚未注册时，读取会以"端点发现失败"告终，等待事件即可。
- 写入不再被视为"已读到硬件值"：CoreBrightness 登录时推送的旧值不会终止补读；读到真实值后会用显示器实际值覆盖系统显示。
- 音频 control 改为事件驱动安装：监听 `AppleGFXHDAEngineOutputDP` 的 `gIOMatchedNotification`（引擎 start 完成后注入）；原 `AppleGFXHDAEngine::start` hook 被子类覆盖、实际不触发，已降级为补充路径。
- 音频初值同样事件驱动：引擎匹配后先补读一次 `0x62`/`0x8D`，再创建 `IOAudioLevelControl`/`IOAudioToggleControl`；读失败才回落到 50/未静音。
- 控件创建后把硬件音量/静音通过 `hardwareValueChanged` 推回系统，关闭"coreaudiod 在安装前恢复旧值"造成 UI 与硬件不一致的窗口。
- 实测系统音量与 DDC 的曲线：10%→32、20%→45、30%→55、40%→63、50%→71、100%→100；两者一一对应但数字不同，属 macOS 音量曲线（亮度为 1:1 线性）。
- 显示器重新枚举（热插拔、HDR 切换、CoreBrightness 重建参数）时补读一次真实值，30 秒限流；读在 worker 线程执行，不占用 `IODisplay` 的调用线程。
- 诊断：`-dhtrace` 下 `DisplayHelperDiagLog` 记录开机 P/R/W 事件与读取失败阶段，`DisplayHelperDoUpdateCount` 记录 `doUpdate` 次数，`DisplayHelperAudioDiag` 记录音频安装结果（本机 IOLog 不可读，改用 registry）。
- 移除 `-dhpollms` / `-dhnopoll`，不再有轮询可调。
- 已实测：打开控制中心/「系统设置 → 显示器」不会触发 `doUpdate`，内核无法感知面板打开，因此"打开面板时读一次"不可行。
- 已知代价：显示器 OSD 手动改亮度/音量不再同步到系统滑条。

## 0.1.13 — 2026-11-26

- 独立 Lilu 插件实现，不依赖任何用户态 App。
- DDC/CI 亮度控制：`IODisplayParameters` 合成 provider、EDM 标记、0–100 原始映射。
- DDC 音量/静音：AppleGFXHDA `IOAudioLevelControl` / `IOAudioToggleControl` 注入。
- 亮度、音量、静音重启持久化（显示器 DDC 状态）。
- 亮度滑条合并写入，减少 DDC 拥塞。
- fail-safe：默认 passive，`-dhenable` / `-dhaudio` 显式启用，Safe Mode no-op。
- 音频注入使用运行时符号解析，避免 OpenCore prelinked 注入失败。
- 已知限制：DP 插拔/OSD 输入切换后需要刷新 `corebrightnessd` / `coreaudiod` / `ControlCenter`。
- 已知限制：显示器 OSD 自动亮度不更新 DDC `0x10`，macOS 自动亮度不支持。
