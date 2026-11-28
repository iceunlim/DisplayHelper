# Install

## 环境要求

- Hackintosh（`x86_64` + OpenCore，不支持 Apple Silicon）
- macOS Ventura (13) – Tahoe (26)（当前实测 26.7.3）
- Lilu 1.7.0+
- 外接显示器支持 DDC/CI（MCCS VCP `0x10` 亮度 / `0x62` 音量）
- SIP 保持 enabled（无需关闭 SIP，无需任何用户态 App）

## 构建

```bash
./scripts/fetch-vendor.sh
cd DisplayHelper/driver
./build.sh Release
```

产物：`DisplayHelper/driver/build/Release/DisplayHelper.kext`。
（或直接运行 `./scripts/package-release.sh` 生成 Release / Debug 压缩包到 `dist/`。）

## OpenCore 配置

1. 将 `DisplayHelper.kext` 复制到 `EFI/OC/Kexts/`。
2. 在 `config.plist` 的 `Kernel → Add` 中添加条目，确保顺序位于 **Lilu 之后**：

```xml
<dict>
  <key>Arch</key><string>x86_64</string>
  <key>BundlePath</key><string>DisplayHelper.kext</string>
  <key>Comment</key><string>DisplayHelper</string>
  <key>Enabled</key><true/>
  <key>ExecutablePath</key><string>Contents/MacOS/DisplayHelper</string>
  <key>MaxKernel</key><string></string>
  <key>MinKernel</key><string></string>
  <key>PlistPath</key><string>Contents/Info.plist</string>
</dict>
```

3. **无需配置任何 boot-arg**：驱动默认启用亮度与音量，自动跳过内屏与已有原生控件的显示器。

## 可选排障与逃生参数

| 参数 | 作用 |
|---|---|
| `-dhoff` | 完全禁用插件 |
| `-dhnobrightness` | 仅关闭亮度注入，保留音量 |
| `-dhnoaudio` | 仅关闭音频注入，保留亮度 |
| `-dhtrace` | 在 IORegistry 输出 Per-Display 诊断日志 |
| `-dhbeta` | 在高于 `KernelVersion::Tahoe` 的新 macOS 版本上强制启用 |
| `-x` | Safe Mode 下自动禁用 |

## 验证

重启后运行：

```bash
./tools/collect-topology.sh
```

预期：
- `kmutil showloaded` 中可见 `org.displayhelper.driver`；
- 支持 DDC 亮度的外接屏出现 `DisplayHelperBrightnessRange`，控制中心与系统设置出现亮度滑条；
- 支持 DDC 音量的外接屏音频引擎出现 `DisplayHelperAudioControls = Yes`、`DisplayHelperAudioDiag = "ok"`，控制中心与键盘音量/静音键可用；
- 重启、物理插拔 DP 线或切换显示器 OSD 输入源再切回后，滑条自动恢复。
