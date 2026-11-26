# Install

## 要求

- macOS 26.x（当前验证 26.7.3）
- OpenCore
- Lilu 1.7.x
- 目标显示器 EDID 在 `Target.hpp` 白名单中
- SIP 保持 enabled；不需要关闭 SIP

## 构建

```bash
./scripts/fetch-vendor.sh
cd DisplayHelper/driver
./build.sh Release
```

产物：

```text
DisplayHelper/driver/build/Release/DisplayHelper.kext
```

`vendor/` 是本地构建依赖，不进入 Git。

## OpenCore 配置

1. 复制 `DisplayHelper.kext` 到 `EFI/OC/Kexts/`。
2. 在 `config.plist` 的 `Kernel → Add` 添加条目，放在 Lilu 之后：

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

3. boot-args 先加：

```text
-dhenable
```

验证亮度稳定后，再加音频：

```text
-dhenable -dhaudio
```

## 首次验证

```bash
kmutil showloaded | grep -i displayhelper
ioreg -lw0 -c AppleDisplay | grep -E 'brightness|DisplayHelperBrightnessRange'
```

预期：

- `org.displayhelper.driver (0.1.14)` 已加载；
- `DisplayHelperBrightnessRange` 存在；
- 控制中心亮度滑条可用；
- 加 `-dhaudio` 后出现 RV300 音量滑条。

## 恢复

- 关闭功能：移除 `-dhenable`，kext 保持 passive；
- 禁止加载：移除 `Kernel → Add` 条目，或加 `-dhoff`；
- Safe Mode：`-x` 下强制 no-op。

## 热插拔

DP 插拔或 OSD 输入切换后，如亮度/音量控件消失：

```bash
sudo killall corebrightnessd coreaudiod ControlCenter
```

等待几秒；如控制中心亮度仍不刷新，在“系统设置 → 显示器”里轻微调一次亮度。

这是 macOS 用户态 daemon 的枚举限制，不是 DDC 失败。详见 [LIMITATIONS.md](LIMITATIONS.md)。
