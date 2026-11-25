# Changelog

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
