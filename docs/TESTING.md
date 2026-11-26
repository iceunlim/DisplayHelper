# Testing

## 主机侧测试

```bash
cd DisplayHelper/driver
./build.sh Release
```

构建会运行：

- `ddc-test`：DDC/CI 包校验、亮度/音量/静音编解码、百分比换算、目标 EDID 匹配；
- `safety-test`：passive、Safe Mode、音频 opt-in 策略。

## DDC 诊断

```bash
cd tools
clang -O2 -o ddcprobe ddcprobe.c -framework IOKit -framework CoreGraphics
./ddcprobe
```

读取目标显示器：

```text
vcp=0x10 current=... maximum=100
vcp=0x62 current=... maximum=100
vcp=0x8d current=... maximum=1
```

写入测试（会改变显示器状态）：

```bash
./ddcprobe --set 0x10=50
./ddcprobe --set 0x62=40
```

## 实机启动验证

按阶段进行，避免把多个变量混在一起：

| 阶段 | boot-args | 预期 |
|---|---|---|
| Passive | 无 `-dhenable` | 正常启动，kext 不执行功能 |
| 亮度 | `-dhenable` | 亮度滑条可用，调节时不出现光标卡顿，无 panic |
| 音频 | `-dhenable -dhaudio` | 出现音量/静音控制，初始值与显示器实际音量一致 |
| 持久化 | 重启 | 亮度/音量/静音保持 |
| HDR | HDR 开关 | 控件和 DDC 仍可用 |
| 卡顿回归 | 任意阶段 | 静置 1 分钟不应出现周期性（约数秒一次）的光标冻结 |
| 热插拔 | 插拔 DP | 需按 Limitations 刷新 daemon |

## 系统验证

```bash
cd tools
./verify.command
```

检查：

- `kmutil showloaded` 是否有 DisplayHelper；
- `AppleDisplay` 上是否有 `DisplayHelperBrightnessRange`；
- 音频引擎是否有 `DisplayHelperAudioControls`；
- 最近日志中是否有 `DisplayHelper` 错误。
