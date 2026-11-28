# Testing

## 1. 宿主机单元测试

```bash
cd DisplayHelper/driver
./build.sh Release
```

构建过程会自动编译并执行 5 组无内核依赖的宿主机单元测试（`-Wall -Wextra -Werror`）：

- `ddc-test`：DDC/CI GetVCP/SetVCP 编解码、非连续 VCP（`reply[5] != 0`）、`0x8D` 三种静音模式（`Binary01`、`Mccs12`、`VolumeFallback`）及百分比换算。
- `safety-test`：默认启用、Safe Mode（`-x`）、`-dhoff`、`-dhnobrightness`、`-dhnoaudio` 门控策略。
- `topology-test`：单屏、多不同屏、多同款全 0 序列号屏、带序列号同款屏及歧义安全降级的三层拓扑配对逻辑。
- `capability-test`：按 `(EDID + 物理端口)` 隔离的跨热插拔能力与数值缓存（确保多台全 0 序列号同款屏数值互不串台）。
- `state-test`：亮度状态机与去抖逻辑（覆盖 CoreBrightness 登录同值回写过滤、前置注入后突发 `doUpdate` 保持 2.5s 去抖、SDR↔HDR 切换补读等回归场景）。

## 2. 用户态多屏 DDC 诊断（无需重启）

```bash
clang -O2 -Wall -Wextra -Werror -o tools/ddcprobe tools/ddcprobe.c -framework IOKit -framework CoreFoundation
./tools/ddcprobe
```

- 自动遍历所有挂有外接 `AppleDisplay` 的 `IOFramebuffer` 及其全部 I2C 总线，输出 `0x10`（亮度）、`0x62`（音量）、`0x8D`（静音）等 VCP 当前值、量程与类型。
- 指定显示器写入测试（会改变硬件状态）：

```bash
./tools/ddcprobe --display 0 --set 0x10=50
./tools/ddcprobe --display 0 --set 0x62=40
```

## 3. 真机验收清单

| 场景 | 操作 | 预期结果 |
|---|---|---|
| **默认零配置启动** | 不带任何 DisplayHelper boot-arg 启动 | 驱动正常加载，亮度与音量滑条、键盘音量/静音键可用，无 Panic |
| **初始值与 SDR→HDR 同步** | 开启 HDR 的显示器重启进入桌面 | 锁屏切入桌面 HDR 后约 2.5s，系统亮度自动与显示器 OSD 的 HDR 亮度一致 |
| **流畅度验证** | 5K@120Hz 下开机、唤醒、拖动滑条 | 无周期性或单次肉眼可见光标卡顿（`-dhtrace` 下 `DisplayHelperDdcLockUs` 稳态 ≤ 5000 μs） |
| **DP 热插拔 / 切信号源** | 拔插 DP 线或 OSD 切输入源再切回（不执行 `killall`） | 亮度条与音量条自动存活（`InjectStage = "pre-register"`），数值准确 |
| **逃生开关** | 分别测试 `-dhnobrightness`、`-dhnoaudio`、`-dhoff` | 对应子系统或整个驱动按预期关闭 |

## 4. 一键采集拓扑与状态

```bash
./tools/collect-topology.sh
# 或交互式检查（含无用户态进程核验）：
./tools/verify.command
```
