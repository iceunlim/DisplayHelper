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

## 3. 键盘亮度键

macOS 的外接屏亮度键支持有限。F1/F2 通常只路由到内屏/背光；MacPro 没有内屏时可能无效果。亮度可通过 OSD 或系统设置/控制中心调节。

## 4. 音量曲线

系统音量百分比与 DDC `0x62` 不是 1:1，属于 macOS 非线性音量曲线，不是 DDC 写入错误。

## 5. 目标显示器

只对 `Target.hpp` 中 EDID 匹配的显示器生效。更换显示器需要改源码并重新构建，避免误写其他设备。

## 6. SIP

SIP 必须保持 enabled；项目不使用 `kmutil load`、不关闭 SIP、不引入用户态组件。
