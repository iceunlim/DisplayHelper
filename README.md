# DisplayHelper

DisplayHelper 是一个自用的 macOS 外接显示器控制 kext，通过 DDC/CI 为外接显示器提供原生亮度、音量、静音和持久化体验。

项目是 **Lilu 插件**，运行在 macOS 内核中，不依赖用户态 App、LaunchAgent 或守护进程。默认 passive：未显式启用时不会执行任何功能代码。

## 特性

- 原生亮度滑条、控制中心、OSD 同步
- DDC 音量/静音，Control Center 与键盘音量键可用
- 亮度、音量、静音在重启后恢复（依赖显示器保存的 DDC 状态）
- HDR 开启/关闭后控件继续可用
- 目标显示器 EDID 白名单，只对指定设备写 DDC
- 运行期只写不读：DDC 读要等显示器回复，会占住显示管线约 47ms，导致光标和画面可见卡顿
- 失败安全：驱动加载失败或功能异常不会阻塞启动
- SIP 保持 enabled，不需要关闭 SIP

## 状态

当前版本：**0.1.14**

已在以下环境验证：

- macOS 26.7.3 / Darwin 25.6.0 / x86_64
- OpenCore + Lilu 1.7.2
- AMD RX 6900 XT
- 目标显示器：RV300 Pro Max（5120×2880，HDR）

其他显示器需要修改 `DisplayHelper/driver/src/Target.hpp` 中的 EDID 匹配规则。

## 快速开始

### 1. 获取源码和构建依赖

```bash
git clone <your-repo-url> DisplayHelper
cd DisplayHelper

./scripts/fetch-vendor.sh
```

`vendor/` 是构建依赖（MacKernelSDK 头文件和 Lilu 的 `plugin_start.cpp`），不会提交到仓库。

### 2. 构建

```bash
cd DisplayHelper/driver
./build.sh Release
```

产物：

```text
DisplayHelper/driver/build/Release/DisplayHelper.kext
```

构建过程会同时运行：

- `ddc-test`：DDC 编解码与目标匹配
- `safety-test`：fail-safe / audio 策略

### 3. 安装到 OpenCore

把 `DisplayHelper.kext` 放入：

```text
EFI/OC/Kexts/DisplayHelper.kext
```

在 `config.plist` 的 `Kernel → Add` 中加入，放在 Lilu 之后：

```xml
<dict>
  <key>Arch</key>
  <string>x86_64</string>
  <key>BundlePath</key>
  <string>DisplayHelper.kext</string>
  <key>Comment</key>
  <string>DisplayHelper</string>
  <key>Enabled</key>
  <true/>
  <key>ExecutablePath</key>
  <string>Contents/MacOS/DisplayHelper</string>
  <key>MaxKernel</key>
  <string></string>
  <key>MinKernel</key>
  <string></string>
  <key>PlistPath</key>
  <string>Contents/Info.plist</string>
</dict>
```

### 4. 启用功能

默认 passive，需要 boot-arg 显式开启：

```text
-dhenable
```

音频是独立选项：

```text
-dhenable -dhaudio
```

完整参数：

| 参数 | 作用 |
|---|---|
| `-dhenable` | 启用 kext；不添加时完全 passive |
| `-dhaudio` | 启用音量/静音；未添加时只启用亮度 |
| `-dhtrace` | 输出 DDC/调试日志 |
| `-dhtargetall` | 对所有显示器生效（调试用，不建议） |
| `-dhoff` | Lilu 禁用插件 |
| `-x` | Safe Mode 下强制 no-op |

> 建议先只加 `-dhenable` 验证亮度，确认稳定后再加 `-dhaudio`。

## 验证

```bash
kmutil showloaded | grep -i displayhelper
ioreg -lw0 -c AppleDisplay | grep -E 'brightness|DisplayHelperBrightness'
```

控制中心应出现亮度/音量滑条；键盘音量键、静音键应产生系统 HUD。

DDC 诊断工具：

```bash
cd tools
clang -O2 -o ddcprobe ddcprobe.c -framework IOKit -framework CoreGraphics
./ddcprobe
```

## 已知限制

- **DP 插拔 / OSD 输入切换**：macOS 的 CoreBrightness、CoreAudio、Control Center 是用户态组件，不会重新枚举 kext 合成的 provider/control。热插拔后可能需要：

  ```bash
  sudo killall corebrightnessd coreaudiod ControlCenter
  ```

  等待几秒；若控制中心亮度仍不刷新，在“系统设置 → 显示器”里轻微调一次亮度。

- **自动亮度**：该显示器 OSD 自动亮度不更新 DDC `0x10`，macOS 无法同步，v1 不支持。

- **显示器 OSD 手动改动不会回同步**：运行期不做 DDC 读，用显示器按键改亮度/音量不会反映到系统滑条；系统滑条显示的是系统最后写入的值。原因见下一条。

- **为什么不轮询**：DDC 读必须等显示器回复（`minReplyDelay = 40ms`，实测整笔事务约 47ms），写不需要回复（实测约 3ms），读的代价高一个数量级，且延迟下限由显示器回复时间决定，异步提交也省不掉。因此 kext 采用与 Windows / Linux 相同的模型：只在挂上显示器时读（开机、重新枚举），之后只写不读。
- **键盘亮度键**：macOS 外接屏亮度键支持有限，F1/F2 通常只作用于内屏。
- **音量曲线**：系统音量百分比与 DDC `0x62` 数值非线性对应，属于 macOS 音量曲线，不是故障。
- **目标设备**：只对白名单 EDID 生效，避免误写其他显示器。

详见 [docs/LIMITATIONS.md](docs/LIMITATIONS.md)。

## 项目结构

```text
.
├── DisplayHelper/driver/     # kext 源码、Info.plist、构建脚本、测试
├── docs/                     # 安装、架构、限制、测试
├── scripts/fetch-vendor.sh   # 拉取固定版本构建依赖
└── tools/                    # DDC 诊断、系统验证脚本
```

## 安全设计

- kext 默认 passive；只有 `-dhenable` 才安装 hook。
- Safe Mode（`-x`）和 `-dhoff` 强制 no-op。
- 音频需要额外 `-dhaudio`，失败不影响亮度。
- 所有初始化失败都会回到 passive，不阻塞启动。
- 不修改 SIP，不引入用户态运行时组件。

## 构建依赖

- macOS SDK / Xcode Command Line Tools
- MacKernelSDK（固定提交）
- Lilu（固定提交）

运行 `./scripts/fetch-vendor.sh` 自动获取；版本见脚本内固定 commit。

## License

MIT。见 [LICENSE](LICENSE)。
