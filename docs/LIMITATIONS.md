# Limitations

## 1. 热插拔 / OSD 输入切换

物理 DP 插拔或 OSD 输入切换会重建 `AppleDisplay` / `AppleGFXHDAEngineOutputDP` 对象。

kext 可以：

- 重建 DDC endpoint；
- 重新发布合成 brightness provider；
- 给新音频引擎补 control。

但以下用户态组件不会自动重新枚举合成对象：

- `corebrightnessd`
- `coreaudiod`
- `ControlCenter`

结果可能是亮度条消失、值不更新、音量条消失。恢复方式：

```bash
sudo killall corebrightnessd coreaudiod ControlCenter
```

等待几秒；如控制中心亮度仍不刷新，在“系统设置 → 显示器”里轻微调一次亮度。

这是 macOS 对第三方合成 provider 的热插拔限制，纯 kext 无法可靠强制用户态 daemon 重新枚举。项目选择不加 App/LaunchDaemon 来规避该限制。

## 2. 自动亮度

显示器 OSD 的自动亮度不会更新 DDC `0x10`，macOS 看不到任何可同步的值，因此：

- 不实现 macOS 原生自动亮度；
- 不伪造 ALS；
- 不做 OSD 自动亮度单向同步（没有可读变化）。

## 3. 显示器 OSD 手动改动不回同步

运行期不做 DDC 读，所以用显示器按键改亮度/音量不会反映到系统滑条；系统滑条显示的是最后一次写入的值。

原因是 DDC 读的代价：`GetVCP` 必须等显示器回复（`minReplyDelay = 40ms`），整笔事务持有显示管线锁，本机实测单次约 47ms。5K@120Hz 下一帧约 8.3ms，一次读就是约 5 帧的光标/画面冻结，5 秒一次的轮询会被感知为周期性卡顿。DDC 写不需要回复，实测约 3ms，基本无感。

因此策略是：只在初始化阶段读（开机时等 `IOFramebufferI2CInterface` 出现、`doUpdate` 事件或 6 次 × 5s 兜底）；显示器重新枚举时（热插拔、HDR 切换、daemon 重启）再补读一次，30 秒限流。其余时间只写不读。要恢复 OSD 回同步，只能重新引入轮询，也就重新引入卡顿。

这套逻辑与 Windows / Linux 对 MCCS 显示器的处理一致：系统在挂上显示器时读一次，之后只写；显示器侧的手动改动两者都不会感知。

另经实测（`-dhtrace` 下的 `DisplayHelperDoUpdateCount` 计数）：打开控制中心、打开「系统设置 → 显示器」都不会触发 `IODisplay::doUpdate`，内核里没有任何"面板被打开"的信号，因此无法在面板打开时读一次——这条思路不可行。

## 4. 键盘亮度键

macOS 的外接屏亮度键支持有限。F1/F2 通常只路由到内屏/背光；MacPro 没有内屏时可能无效果。亮度可通过 OSD 或系统设置/控制中心调节。

## 5. 音量曲线

系统音量百分比与 DDC `0x62` 不是 1:1，属于 macOS 非线性音量曲线，不是 DDC 写入错误。实测（本机 5K 屏）：系统 10% → DDC 32、20% → 45、30% → 55、40% → 63、50% → 71、70% → 84、90% → 95、100% → 100。

因此系统滑条数字与显示器 OSD 数字永远不同，但两者通过同一条曲线一一对应，写读闭环一致、不会漂移。亮度没有这层曲线（`IODisplayParameters` 0–100 线性），系统值与 DDC 值 1:1。

## 6. 目标显示器

只对 `Target.hpp` 中 EDID 匹配的显示器生效。更换显示器需要改源码并重新构建，避免误写其他设备。

## 7. SIP

SIP 必须保持 enabled；项目不使用 `kmutil load`、不关闭 SIP、不引入用户态组件。
