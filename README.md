# StickS3 空调红外接收器

当前固件把 M5Stack StickS3 作为空调遥控器红外分析仪使用：

- 从板载 `IR_RX`（ESP32-S3 `GPIO42`）接收红外信号。
- 使用 ESP32-S3 **RMT 外设**采集 mark/space 脉冲，不使用 GPIO 轮询或软件中断采样。
- 使用 IRremoteESP8266 2.9.0 尝试识别协议及解析空调状态。
- 内置针对志高 `SH/XH-01` 的 `CHIGO96AC` 自定义解码器，可显示电源、温度、模式、风速、摆风及按键等字段。
- 每次收到有效信号都刷新 LCD，并在 USB 串口输出协议、数值、空调字段、可复用源码及原始微秒时序。
- 未识别的协议仍会输出原始 mark/space 时序，便于后续分析。
- 环境红外和电气毛刺会被静默过滤，不刷新屏幕或刷串口日志。

改造前的 Moku 电子宠物工程已完整保存在
`backup/moku-pet-20260719/`。更早的语音助手备份仍位于
`backup/pre-moku-carousel-20260717/`。`backup/` 被 Git 忽略，其中可能含本地密钥，
不要移动到可提交目录或对外分享。

## 编译、烧录与串口

```sh
pio run -e m5stack-sticks3
pio run -e m5stack-sticks3 -t upload
pio device monitor -b 115200
```

把空调遥控器对准 StickS3，建议距离至少 30 cm，然后按遥控器按键。屏幕会显示协议、
位数、原始脉冲数、编码值，以及库支持时的空调字段。串口输出更完整，例如：

```text
Protocol     : DAIKIN
Code         : 0x...
Mesg Desc.   : Power: On, Mode: Cool, Temp: 24C, Fan: Auto, ...
Raw timings (583 entries, microseconds):
M3500 S1750 M430 ...
```

实际字段取决于遥控器协议是否被 IRremoteESP8266 支持。部分协议只能识别名称和原始值，
未知协议只显示 `UNKNOWN` 与原始时序；库生成的 UNKNOWN 哈希不会被当成真实遥控编码显示。

## 屏幕引导学习模式

固件启动后先显示模式菜单：

- `KEY1`：启动 SH/XH 协议学习向导。
- `KEY2`：进入原来的普通红外接收模式。

学习向导先要求把遥控器设为 `ON / COOL / 24C / FAN AUTO`，摆风固定、附加功能关闭。
按下机身 `KEY1` 后，照屏幕提示依次按温度、模式、风速、摆风、电源、睡眠、Turbo、
灯光、Hold 和定时按键。每一步都有以下质量门：

1. 必须还原出完整 96 位 SH/XH 帧。
2. 遥控器标识必须为 `A5`。
3. 最后一字节必须等于前 11 字节的 8 位累加和。
4. RMT 缓冲区不能满或截断。
5. 同一类按键第一次自动学习按钮码，后续样本必须与它一致。

坏帧不会推进步骤；连续失败时屏幕会提示保持 `30–80 cm` 并正对接收窗。成功后有 1 秒
释放保护时间，避免长按产生的重复帧被标成下一按钮。遥控器不存在某个按键时，单击机身
`KEY2` 跳过；长按 `KEY2` 可以提前结束并导出已有数据。

串口会实时输出：

- `LEARN_RECORD`：动作标签、按钮码、温度、模式、帧头和 12 字节数据。
- `LEARN_RAW`：该条记录对应的原始 mark/space 时序。
- `LEARN_DIFF`：与上一条有效记录相比发生变化的字节。
- `LEARN_BUTTON_MAP`：学习得到的动作到按钮码映射。
- `LEARN_FINGERPRINT`：有效帧数、平均帧头、标识和校验方式。

完成后把从 `SHXH_LEARN_DATASET_BEGIN` 到 `SHXH_LEARN_DATASET_END` 的串口内容保存下来，
即可一次性分析字段变化。板载红外接收器输出的是已经解调的包络，因此能逆向位时序和数据
布局，但不能直接测出遥控器的载波频率；载波频率需要示波器、逻辑分析仪或光电接收前端。

## SH/XH-01 / CHIGO96AC

SH/XH-01 属于志高 CHIGO/iCongo 遥控器系列。真机抓包和公开 CHIGO96AC
资料都显示约 `6200 µs` mark + `7500 µs` space 帧头，随后发送 96 位数据；数据 mark
约 `475–560 µs`，0/1 space 分别约 `525–600 µs` 和 `1600–1650 µs`。

自定义解码器位于 `include/chigo96_decoder.h` 和 `src/chigo96_decoder.cpp`。它会：

1. 合并窄毛刺，修复被短噪声切开的 mark 或 space。
2. 搜索 CHIGO96AC 帧头并按每字节 LSB-first 解析 12 字节。
3. 支持公开 ZH/LT 的六组反码校验分支。
4. 支持 StickS3 真机捕获到的 SH/XH 分支：固定标识 `A5`，最后一字节是前 11 字节的 8 位累加和。
5. 恢复板载接收器在长 space 后吞掉短 mark 时形成的合并位（约 `2700/3800/4900 µs`）。
6. 解析定时、灯光、Turbo、Hold、按键、电源、睡眠、风速、摆风、模式和温度。

已知 ZH/LT-01 同族遥控器的最后两个字节为 `2A D5`。本机 SH/XH-01 温度按键实测帧为
`00 00 00 20 00 02 00 5A 80 2A A5 CB`，下一档温度为
`00 00 00 20 00 02 00 5A 80 2B A5 CC`。其中按键 `02`、温度字节和累加校验均按预期递增；
温度减按键为 `03`。字段布局仍应继续用电源、模式、风速、摆风等按键逐项真机确认。

字段和时序参考：

- [ZHLT01Remote 开源解码器](https://github.com/adafruit/Raw-IR-decoder-for-Arduino/pull/3/files)
- [CHIGO96AC 96 位公开抓包](https://forum.arduino.cc/t/ir-signals-record-and-send-same-for-onida-ac/301512?page=2)
- [IRremoteESP8266 支持协议列表](https://github.com/crankyoldgit/IRremoteESP8266/blob/master/SupportedProtocols.md)

为避免空闲时被阳光、灯具或电气干扰触发，固件会先丢弃小于 `180 µs` 的 mark 毛刺，
然后要求一帧至少包含 10 个有效 mark，且至少一个 mark 不短于 `700 µs`。不满足条件的
捕获会被静默丢弃。这个门限面向空调及常见消费级遥控器；若目标设备使用非常特殊的短脉冲
协议，需要结合真机波形调整 `src/main.cpp` 顶部的噪声门参数。

## 供电与硬件注意事项

板载红外收发供电属于受控 `EXT_5V` 网络，本固件会调用
`M5.Power.setExtOutput(true)`。运行本固件时：

- 只允许从 USB-C 或 Hat2-Bus 的 `5V_IN` 给 StickS3 供电。
- 不得同时从 Grove 5 V 或 Hat `EXT_5V` 反向输入 5 V，否则存在短路和硬件损坏风险。
- 固件不初始化麦克风或扬声器，并保持 AW8737 扬声器功放关闭；StickS3 在功放开启时无法正常红外接收。

ESP32-S3 的 RMT RX 硬件一次最多为本项目提供 192 个 symbol（最多 384 个 mark/space
时长）。一般空调帧可以完整捕获；特别长的协议可能触发 `FULL`/截断。学习模式不会接纳
这类帧，普通模式也会静默丢弃未通过自定义校验的 `FULL` 帧，避免随机数据被通用短协议误报。

## 验证边界

PlatformIO 编译只能验证源码和依赖可以构建，不能证明具体空调品牌协议可识别，也不能
代替 StickS3 真机确认以下路径：红外供电、RMT 波形极性、LCD 方向、接收距离、长帧完整性
与协议字段准确性。真机测试时应至少用一个普通电视遥控器确认接收硬件，再用目标空调遥控器
逐个测试电源、温度、模式、风速和摆风按键。
