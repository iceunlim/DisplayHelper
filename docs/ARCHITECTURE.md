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
- `Plugin.cpp`：IOGraphics 亮度 hook、DDC endpoint、音频 control 注入、轮询。
- `DDCProtocol.hpp`：DDC/CI GetVCP / SetVCP 包构造与校验。
- `Target.hpp`：目标显示器 EDID 匹配。
- `Safety.hpp`：passive / Safe Mode / 音频 opt-in 策略。

## 亮度路径

1. Hook `IODisplay::doIntegerSet`、`setProperties`、`doUpdate`。
2. 在目标 `AppleDisplay` 上发布合成的 `IODisplayParameters.brightness`，并设置 `model(EDM)` capability，让 CoreBrightness 把它当成外部显示器亮度 provider。
3. UI 调节时，只更新 range 内的 `OSNumber`，再 `messageClients("brightness")`；不原地修改 registry 集合。
4. DDC worker 通过 `IOFramebufferI2CInterface::startIO` 写 `0x10`。
5. 轮询读回 `0x10`，把 OSD 变化同步到系统滑条。

## 音量路径

1. 运行时解析 IOAudioFamily 的关键符号，避免 OpenCore prelinked 注入的未定义符号问题。
2. Hook `AppleGFXHDAEngine::start`；另有一次已存在 `AppleGFXHDAEngineOutputDP` 的扫描 fallback。
3. 在目标 DP 音频引擎上添加 `IOAudioLevelControl` / `IOAudioToggleControl`。
4. 音量/静音 handler 通过 DDC 写 `0x62` / `0x8D`。
5. 轮询读回并同步硬件状态。

## 并发模型

- `stateLock`：pending / busy / cache 等短状态。
- `ddcLock`：DDC endpoint 发现与 I2C 事务。
- `thread_call`：亮度写、音频写、刷新、轮询。
- 亮度 worker 合并滑条事件：只保留最新值，停手后再读回/刷新 UI。

## Fail-safe

`begin()` 在任何分配/hook/DDC 之前检查：

- Safe Mode `-x` → no-op；
- 缺少 `-dhenable` → passive；
- 音频缺少 `-dhaudio` → 只启用亮度；
- 分配或 hook 失败 → 释放资源并保持 passive。

因此 kext 加载失败或功能异常不应影响启动或其他显示器。

## 已知边界

CoreBrightness / CoreAudio / Control Center 是用户态组件。kext 可以重建 DDC endpoint 和合成 provider/control，但无法强制这些 daemon 在热插拔后重新枚举。详见 [LIMITATIONS.md](LIMITATIONS.md)。
