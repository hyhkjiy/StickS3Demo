# StickS3 Moku 电子宠物

当前固件在 M5Stack StickS3 上运行 Moku 动画，并使用板载 BMI270、MEMS
麦克风和两个按键驱动状态。动画素材与桌面仿真器共用同一个生成流程，运行时不调用
AI 生成动画帧。

原来的无 Server 讯飞语音助手已保存在
`backup/pre-moku-carousel-20260717/`，当前宠物固件不连接 Wi-Fi，也不读取云端密钥。

## 状态与外设

| 输入或条件 | 状态 |
| --- | --- |
| 空闲 | `IDLE` |
| KEY2 单击 | `HAPPY` |
| KEY1 按住或检测到连续人声 | `LISTENING` |
| 检测到连续键盘式瞬态声 | `WORKING` |
| BMI270 检测到猛烈摇晃 | `ANGRY → DIZZY → IDLE` |
| 30 秒无声音和运动 | `SLEEPY → SLEEPING` |
| 睡眠中检测到声音、移动或按键 | `WAKING → IDLE` |
| KEY2 长按 | 手动进入睡眠流程 |

麦克风分类目前使用 RMS、峰均比、过零率和连续帧数进行启发式判断。阈值集中在
`src/main.cpp` 顶部，必须使用实际 StickS3、键盘和摆放环境校准。它不是通用声音
识别模型，电视人声、敲桌子等声音可能造成误判。

睡眠是保持麦克风和 IMU 运行的“宠物睡眠”，不会进入 ESP32 深度睡眠。进入睡眠后
只降低屏幕亮度，以便设备仍可被声音或移动唤醒。

## 生成动画素材

源设计位于 `assets/design/moku-screen-states-v1.png`。运行：

```sh
python3 tools/prepare_moku_assets.py
```

脚本会生成：

- `assets/moku/screens/*.png`：九张 `135 × 240` 状态图。
- `assets/moku/spritesheet.png`：桌面仿真使用的 6 列 × 9 行精灵图。
- `assets/moku/pet.json`：动画帧数、FPS、循环和后续状态。
- `include/moku_images.h`、`src/moku_images.cpp`：相同 54 帧的固件内嵌数据。

素材生成需要 Python 3 和 Pillow。浏览器仿真器本身没有第三方依赖。

## 电脑仿真

```sh
python3 -m http.server 8765 --bind 127.0.0.1
```

浏览器打开：

```text
http://127.0.0.1:8765/simulator/
```

可点击状态按钮、按 `1–9`、输入普通字符触发 `WORKING`，或按住空格模拟
`LISTENING`。

## 编译和烧录

```sh
pio run -e m5stack-sticks3
pio run -e m5stack-sticks3 -t upload
pio device monitor -b 115200
```

串口每两秒输出麦克风特征：

```text
Audio rms=... noise=... crest=... zcr=... mic=ok imu=ok
```

校准时分别记录安静环境、正常讲话、单键敲击和连续打字的数值，再调整：

- `kMinimumActiveRms`
- `kNoiseMultiplier`
- `kKeyboardCrestThreshold`
- `kKeyboardRiseMultiplier`
- `kKeyboardHitsRequired`
- `kShakeAccelerationG`
- `kShakeGyroDps`

## 验证边界

编译通过只能验证代码和资源可以链接，不能验证 LCD 实际刷新速度、PNG 解码帧率、
麦克风分类准确率、BMI270 阈值、轴向、功耗或电池续航。以上路径均需在 StickS3
真机上测试和校准。
