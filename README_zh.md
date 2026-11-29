# DisplayHelper

[English](README.md) | 简体中文

DisplayHelper 是一个面向 Hackintosh（x86_64 + OpenCore + Lilu）的纯内核态外接显示器原生亮度与音量驱动，通过 DDC/CI 为外接显示器还原 macOS 原生亮度、音量、静音与重启恢复体验，不依赖任何用户态 App、LaunchAgent 或守护进程。

## 特性

- **开箱即用、零必填参数**：默认自动发现所有外接 `AppleDisplay`，按硬件实际 DDC/CI 能力启用亮度与音量，无需维护 EDID 白名单或修改源码。
- **原生亮度体验**：控制中心、系统设置亮度滑条、OSD 同步、HDR 开启/关闭自动让位与接管（原生亮度存在时自动跳过，消失时自动接管）。
- **原生音量与静音**：支持外接显示器 HDA 音频引擎，仅在确认显示器支持 VCP `0x62` 时注入控件（不给无扬声器显示器生成无效滑条）；自动适配 MCCS `0x8D` 静音语义（`1/2`、`0/1` 及不支持 `0x8D` 时的 `0x62=0` 降级）。
- **多屏架构就绪**：每台显示器独立 `DisplayContext`（静态槽位复用、独立锁与写入合并队列、多 I2C 总线探测限流）；音频采用三层拓扑配对（`audio-selector` → `GlobalUniqueID` EDID 指纹+端口索引 → 单屏兜底），多屏歧义时安全跳过、绝不误绑。
- **热插拔与信号源切换自动恢复**：借助 `CapabilityCache` 与 `registerService()` 前置注入，已识别显示器在 DP 物理插拔或 OSD 切换输入源后无需 `killall` 即可自动恢复原生亮度条、音量条与键盘音量键。
- **两阶段拆分 DDC 读**：将 40ms 显示器回复等待移出 `IOFramebuffer::fbLock`，RX 6900 XT + RV300 Pro Max 稳态实测单次持锁 **3.2–3.5ms**（此前单事务约 46–47ms），仅在驱动不支持纯读事务时回退。
- **安全设计**：Safe Mode（`-x`）与 `-dhoff` 强制 no-op；SIP 保持 enabled；所有初始化失败自动退回 passive，不阻塞启动。

## 兼容性与验证状态

当前版本：**0.4.4**（支持 macOS Ventura – Tahoe / x86_64，不支持 Apple Silicon）

- **已真机单屏验证**：macOS 26.7.3 / OpenCore + Lilu 1.7.2 / **AMD RX 6900 XT** / **RV300 Pro Max**（DP，两阶段拆读稳态 3.2–3.5ms，第一层 `selector` 匹配，开机 SDR→HDR 自动同步，**DP 热插拔与 OSD 输入源切换免 `killall` 自动恢复**）。
- **待实测项**：
  - 其他品牌/型号单屏及 HDMI / USB-C 接口；
  - 多屏 / 同款多屏真实硬件环境（当前纯逻辑单元测试覆盖 DDC 编解码、启动策略与拓扑匹配算法，真实多屏硬件待社区补充）；
  - Intel 核显 / NVIDIA / MST 菊花链。

欢迎使用 `tools/collect-topology.sh` 采集你的显示与音频拓扑并在 Issue 中反馈，帮助完善多屏与多显卡适配。

## 快速开始

### 1. 获取源码和构建依赖（或直接下载 Release）

可直接在 [GitHub Releases](https://github.com/iceunlim/DisplayHelper/releases) 下载预编译的 `DisplayHelper.kext`，或按以下步骤自行构建：

```bash
git clone https://github.com/iceunlim/DisplayHelper.git
cd DisplayHelper

./scripts/fetch-vendor.sh
```

`vendor/` 是构建依赖（MacKernelSDK 头文件和 Lilu 的 `plugin_start.cpp`），不会提交到仓库。

### 2. 构建

```bash
cd DisplayHelper/driver
./build.sh Release
```

产物：`DisplayHelper/driver/build/Release/DisplayHelper.kext`。

构建过程会同时运行宿主机纯逻辑单元测试：
- `ddc-test`：DDC/CI 编解码、非连续 VCP、`0x8D` 三种静音模式
- `safety-test`：默认启用与 Safe Mode / 独立关闭策略
- `topology-test`：单屏、多不同屏、多同款屏（含全 0 序列号）与歧义降级拓扑配对逻辑
- `capability-test`：按 `(EDID + 物理端口)` 隔离的跨热插拔能力与数值缓存
- `state-test`：亮度状态机与去抖逻辑（回写过滤、前置注入去抖、SDR↔HDR 切换）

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

### 4. 可选参数（日常无需填写）

驱动默认启用亮度与音量，日常使用不需要配置任何 boot-arg。仅在排障或逃生时使用：

| 参数 | 作用 |
|---|---|
| `-dhoff` | 完全禁用插件（Lilu 标准逃生开关） |
| `-dhnobrightness` | 仅关闭亮度注入，保留音量 |
| `-dhnoaudio` | 仅关闭音频注入，保留亮度 |
| `-dhtrace` | 在 IORegistry 输出 Per-Display 诊断属性（排障用） |
| `-dhbeta` | 在高于 `KernelVersion::Tahoe` 的新 macOS 版本上强制启用 |
| `-x` | Safe Mode 下强制 no-op |

## 验证与问题反馈

```bash
./tools/collect-topology.sh
```

将输出的拓扑与诊断信息（含 `DisplayHelper*` 与 `ddcprobe` 结果）附在 Issue 中即可快速定位多屏或跨显卡问题。

## 文档

- [docs/INSTALL.md](docs/INSTALL.md)：安装与排障指南
- [docs/TESTING.md](docs/TESTING.md)：单元测试、多屏 DDC 探测与真机验收清单
- [docs/PRD.md](docs/PRD.md)：产品定位、兼容性矩阵、需求与里程碑进度
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)：内核架构与并发模型
- [docs/LIMITATIONS.md](docs/LIMITATIONS.md)：已知边界与说明

## License

MIT。见 [LICENSE](LICENSE)。
