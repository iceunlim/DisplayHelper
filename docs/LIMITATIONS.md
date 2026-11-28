# Limitations

## 1. 热插拔 / OSD 输入切换

v0.4.0 起通过 `CapabilityCache` 与 `registerService()` 前置注入，**已在本次开机内识别过的显示器**在物理 DP 插拔或 OSD 切换输入源再切回后，可自动恢复原生亮度条、音量条与键盘音量键，无需重启任何用户态进程（已在 RX 6900 XT + RV300 Pro Max 实测通过）。

v0.4.4 起冷启动与**首次热插拔**也会在 `registerService()` 前做无阻塞前置注入（见 `docs/ARCHITECTURE.md`）：亮度与音量均先以中性占位赶在 `DisplayServices` / `CoreAudio` 快照前注册，在异步 prime 读到真实 `0x10` / `0x62` 量程之前不向 DDC 写入；读到后立即同步真实硬件值或落盘用户拖动值；显示器始终不应答 `0x10` / `0x62` 时自动撤销占位。

若仍遇到用户态组件（`corebrightnessd`、`coreaudiod`、`ControlCenter`）没有及时刷新，可手动执行一次：

```bash
sudo killall corebrightnessd coreaudiod ControlCenter
```

等待几秒即可；此后再次插拔同一显示器将直接命中前置注入缓存。

## 2. 自动亮度

显示器 OSD 的自动亮度不会更新 DDC `0x10`，macOS 看不到任何可同步的值，因此：

- 不实现 macOS 原生自动亮度；
- 不伪造 ALS；
- 不做 OSD 自动亮度单向同步（没有可读变化）。

## 3. 显示器 OSD 手动改动不回同步

运行期不做 DDC 轮询读，所以用显示器按键改亮度/音量不会反映到系统滑条；系统滑条显示的是最后一次写入的值。

v0.2.0 起已通过「两阶段拆分读」将单次持有 `fbLock` 的耗时从 ~47ms 降至 ~3.4ms，消除了开机与重枚举阶段的光标卡顿；但考虑到不同品牌显示器固件对高频 `GetVCP` 轮询的耐受度参差不齐（部分显示器高频读会出现闪屏或 OSD 异常），驱动默认仍保持与 Windows / Linux MCCS 一致的策略：只在挂接、重枚举、HDR 切换时读一次，其余时间只写不读。

另经实测（`-dhtrace` 下的 `DisplayHelperDoUpdateCount` 计数）：打开控制中心、打开「系统设置 → 显示器」都不会触发 `IODisplay::doUpdate`，内核无法感知面板打开，因此"打开面板时读一次"不可行。

## 4. 键盘亮度键

驱动通过原生 `IODisplayParameters` 与 `model(EDM)` 接入 macOS 原生外接屏亮度管线，不做额外的键盘 HID 拦截。外接键盘亮度快捷键（如苹果键盘 F1/F2、部分标准键盘 F14/F15 或 ScrollLock/Pause）的路由取决于 macOS 自身；当前维护者仅在无内屏的桌面 Hackintosh + 普通 PC 键盘下测试，待补充带原生亮度键键盘的实测反馈。

## 5. 音量曲线

系统音量百分比与 DDC `0x62` 不是 1:1，属于 macOS 非线性音量曲线，不是 DDC 写入错误。实测（本机 5K 屏）：系统 10% → DDC 32、20% → 45、30% → 55、40% → 63、50% → 71、70% → 84、90% → 95、100% → 100。

因此系统滑条数字与显示器 OSD 数字永远不同，但两者通过同一条曲线一一对应，写读闭环一致、不会漂移。亮度没有这层曲线（`IODisplayParameters` 0–100 线性），系统值与 DDC 值 1:1。

## 6. 多显示器与跨平台实测状态

- 已真机验证：AMD RX 6900 XT + RV300 Pro Max（单屏 DP）。
- 待补测：其他品牌/型号显示器（含 HDMI 接口）、真实多屏与同款多屏同时连接、Intel 核显 / NVIDIA / MST 菊花链。当前宿主机测试仅覆盖纯逻辑模块（DDC 编解码、启动策略、拓扑匹配算法），欢迎运行 `tools/collect-topology.sh` 提交多屏或跨显卡拓扑数据。

## 7. SIP

SIP 必须保持 enabled；项目不使用 `kmutil load`、不关闭 SIP、不引入用户态组件。
