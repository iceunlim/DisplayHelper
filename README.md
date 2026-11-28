# DisplayHelper

DisplayHelper 是一个纯内核态的 macOS 通用外接显示器原生亮度与音量驱动（Lilu 插件），通过 DDC/CI 为外接显示器还原 macOS 原生亮度、音量、静音与重启恢复体验，不依赖任何用户态 App、LaunchAgent 或守护进程。

## 特性

- **开箱即用、零必填参数**：默认自动发现所有外接 `AppleDisplay`，按硬件实际 DDC/CI 能力启用亮度与音量，无需修改源码或维护 EDID 白名单。
- **原生亮度体验**：控制中心、系统设置亮度滑条、OSD 同步、HDR 开启/关闭自动让位与接管（原生亮度存在时自动跳过，消失时自动接管）。
- **原生音量与静音**：支持 DP/HDMI 及核显音频引擎（`AppleGFXHDAEngineOutputDP` / `HDMI`、`AppleHDAEngineOutputDP` / `HDMI`），控制中心与键盘音量/静音键可用；自动适配 MCCS `0x8D` 静音语义（`1/2`、`0/1` 及不支持 `0x8D` 时的 `0x62=0` 降级）。
- **多屏与同款屏架构就绪**：每台显示器独立 `DisplayContext` 上下文（独立锁、写入队列、多 I2C 总线自动探测与热插拔释放）；音频采用三层硬件拓扑配对（`audio-selector` 精确 1:1 → EDID+端口索引 → 单屏兜底），多屏歧义时安全降级、绝不误绑。
- **两阶段拆分 DDC 读（UI 零阻塞）**：将 40ms 显示器回复等待移出 `IOFramebuffer::fbLock`，单次持锁时间从 ~47ms 降至 ~3.4ms（实测 5K@120Hz 无感知卡顿）。
- **安全设计**：Safe Mode（`-x`）与 `-dhoff` 强制 no-op；SIP 保持 enabled；所有初始化失败自动退回 passive，不阻塞启动。

## 状态

当前版本：**0.3.0**

验证状态：
- **真机单屏已验证**：macOS 26.7.3 / Darwin 25.6.0 / x86_64、OpenCore + Lilu 1.7.2、AMD RX 6900 XT、RV300 Pro Max（5120×2880，HDR，两阶段拆读 `3.4ms`，第一层 `selector` 精确匹配）。
- **多屏 / 同款屏**：已通过宿主机仿真测试（单屏、双不同屏、双同款全 0 序列号屏、歧义安全降级）；真实双屏硬件环境待补测。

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

构建过程会同时运行宿主机单元测试：
- `ddc-test`：DDC/CI 编解码、非连续 VCP、`0x8D` 三种静音模式
- `safety-test`：默认启用与 Safe Mode / 独立关闭策略
- `topology-test`：单屏、多不同屏、多同款屏（含全 0 序列号）与歧义降级拓扑配对

### 3. 安装到 OpenCore

把 `DisplayHelper.kext` 放入 `EFI/OC/Kexts/DisplayHelper.kext`，在 `config.plist` 的 `Kernel → Add` 中加入并放在 **Lilu 之后**：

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

### 4. 配置参数（日常无需填写）

v0.2.0 起驱动**默认启用**亮度与音量，日常使用不需要任何 boot-arg。仅在排障或特殊逃生场景下提供以下可选参数：

| 参数 | 作用 |
|---|---|
| `-dhoff` | 完全禁用插件（Lilu 标准逃生开关） |
| `-dhnobrightness` | 仅关闭亮度注入，保留音量 |
| `-dhnoaudio` | 仅关闭音频注入，保留亮度 |
| `-dhtrace` | 在 IORegistry 输出 Per-Display 诊断属性（排障用） |
| `-x` | Safe Mode 下强制 no-op |

## 验证

```bash
kmutil showloaded | grep -i displayhelper
ioreg -r -l -w0 -c IODisplayConnect | grep -E 'DisplayHelper'
ioreg -r -l -w0 -c AppleGFXHDAEngineOutputDP | grep -E 'DisplayHelper'
```

控制中心应出现亮度/音量滑条；键盘音量键、静音键应产生系统 HUD。

DDC 诊断工具：

```bash
cd tools
clang -O2 -o ddcprobe ddcprobe.c -framework IOKit -framework CoreGraphics
./ddcprobe
```

## 已知限制

- **DP 插拔 / OSD 输入切换**：macOS 用户态组件（`corebrightnessd`、`coreaudiod`、`ControlCenter`）在部分热插拔场景下不会自动重新枚举合成的 provider/control，详见 [docs/LIMITATIONS.md](docs/LIMITATIONS.md)。
- **显示器 OSD 手动改动不回同步**：运行期采用“挂接/重枚举时读一次，调节只写不读”模型，避免高频轮询干扰不同品牌显示器固件。
- **自动亮度**：显示器 OSD 自动亮度不更新 DDC `0x10`，不支持原生自动亮度。
- **音量曲线**：系统音量百分比与 DDC `0x62` 为 macOS 对数曲线一一对应（写读闭环一致，非故障）。

详见 [docs/PRD.md](docs/PRD.md)、[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) 与 [docs/LIMITATIONS.md](docs/LIMITATIONS.md)。

## License

MIT。见 [LICENSE](LICENSE)。
