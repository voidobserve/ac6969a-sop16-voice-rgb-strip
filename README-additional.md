# README（项目补充说明）

> SDK 本身的介绍见 `README.md`；本文件只写这个产品工程自己的东西。

## 1. 这是什么

**AC6969A-SOP16**（2Mbit flash）的"音乐声控 RGB 七彩灯"固件，
灯光动画跑在第三方库 **WS2812FX + Adafruit_NeoPixel（C 移植版）** 上，
输出层是 **三路 timer PWM**（不是幻彩灯带，没有归零码）。

与同类旧工程的区别：

| | 旧工程 | 本工程 |
| --- | --- | --- |
| 动画 | 自研 light/animation 引擎 | WS2812FX 库（1 个逻辑像素） |
| 用户区目录 | `user_application/` | `apps/user_app/` |
| 交互 | app 协议 / 2.4G 遥控 / 按键 | 无交互，定时轮播 |
| 声控 | DAC 放音能量 | 音频 ADC 采 MIC 的 PCM |

## 2. 目录

```
apps/user_app/
├─ user_config.h      唯一配置入口（引脚/亮度/速度/轮播/声控/存盘/调试）
├─ user_main.c/.h     late_initcall 初始化 + 10ms 节拍
├─ led_status.h       公共错误码
├─ ble/
│   ├─ ble_debug.c/.h        BLE 调试控制台：1KB 环形缓冲 + 50ms 分片通知 + SDK 挂接点
│   └─ ble_debug_gatt.c/.h   BLE 调试控制台：NUS 属性表、ATT 回调、广播内容（模块内部头）
├─ led/
│   ├─ led_driver.c/.h      三路 PWM 出口（亮度缩放、极性、100% 特判）
│   ├─ led_controller.c/.h  控制器：参数 + 状态机（有声/无声轮播）
│   ├─ led_effect.c/.h      效果表：场景 → 库函数 + 颜色池 + 速度
│   └─ led_voice.c/.h       声控：音频 ADC 取 PCM → rms → 判拍/判有无音乐
├─ storage/
│   └─ storage_service.c/.h 参数存盘（syscfg 单条记录 + 3s 防抖）
└─ ws2812-fx-lib/           第三方动画库（只改了 4 处 hook，见下）
```

## 3. 行为

- **有音乐**：进"声控律动"，亮暗跟着节拍走，颜色按拍推进；
- **没音乐**：每 **20 秒** 换一个花样，循环 `七彩呼吸 → 七彩跳变 → 七彩暴闪`；
- **上电**：从 flash 读参数；没有存档就写一份默认值并从"七彩呼吸"开始；
- 音乐停了 5 秒才判定"没音乐"，避免间奏被误切。

## 4. 编译与烧录

- 工具链、环境搭建见 `README.md`；
- 编译（只出固件，不烧录）：

  ```bat
  .vscode\winmk.bat pre_build
  .vscode\winmk.bat cpu/br25/tools/sdk.elf
  ```

  或者直接 `make pre_build` + `make cpu/br25/tools/sdk.elf`；
- **`make all` 会在链接后再执行 `cpu/br25/tools/download.bat`，那是打包 + 烧录**，
  没有板子时不要跑，打包/烧录交给人工；
- 当前代码已用上面两条命令编译通过（**0 error**；注意编译参数带 `-w`，
  编译阶段告警是关闭的，日志里唯一一条告警来自链接器、是 SDK 自带库的）；
  镜像占用：`.text` = **196,952 B ≈ 192KB**、`.data` = **4,080 B**、`.bss` = **20,752 B**、`.data_code` = 3,964 B；
  已裁掉 TUYA 智能音箱协议栈，打包后总量约 223KB，2Mbit flash 余量约 **38KB**；
- 工具链版本与详细命令见 `.agents/编译工具链.md`；
- 烧录走 USB：板上预留的 `VBAT / DM / DP / GND` 四个焊盘；
- **调试看 BLE，不再有调试串口**（12 脚已永久做红灯 PWM）：

  | 项 | 值 |
  | --- | --- |
  | 广播名 | `DBG-` + MAC 末两字节，如 `DBG-3F1A` |
  | 服务 / 日志通知 | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` / `6E400003-…`（Nordic UART Service） |
  | 厂商数据 | `FF FF 44 42 47 43 01 01`（0xFFFF + "DBGC" + 版本 1 + 通道 1） |
  | 怎么看 | 手机 **nRF Connect** 或浏览器 + **ble_webui**：按名字/服务找到设备 → 连接 → 订阅 `6E400003-…` 的 Notify |
  | 日志内容 | 纯文本，`[led] task start` / `[led] init done, scene=.., bright=..` / 每秒 `[led] scene=.. music=.. level=.. hold=..` |
  | 方向 | **只读**：设备只发不收；控制特征 `6E400002-…` 已注册但暂时丢弃写入 |

  不订阅通知就收不到数据（固件未连接/未订阅时直接丢弃日志，不占资源）。

  排障：日志里出现 `[ble] adv restart` 说明首轮广播没开成功、1 秒自愈已补开；
  一次都没有却仍扫不到，问题在名字/过滤或工具配置。另外可用
  `llvm-nm sdk.elf | findstr ble_profile_init` 确认它是 `T`（我们提供的强符号，
  GATT 注册靠协议栈回调它）。

## 5. 常改的地方

| 想改什么 | 改哪里 |
| --- | --- |
| 引脚 | `user_config.h` §2（有编译期校验，改错会直接编不过） |
| 默认亮度/速度/灵敏度 | `user_config.h` §4 |
| 无声时每个花样停留多久 | `user_config.h` 的 `LED_SCENE_HOLD_MS` |
| 各花样的快慢 | `led/led_effect.c` 的 `led_effect_table[]`（speed_at_0 / speed_at_100） |
| 颜色池（7 色） | `led/led_effect.c` 的 `led_effect_colors[]` |
| 声控灵敏度/判据 | `user_config.h` §6 + `led/led_voice.c` |
| 调试控制台开关（BLE 广播/日志） | `apps/user_app/board_flags.h` 的 `USER_DEBUG_CONSOLE_ENABLE`（1=开、0=关，与引脚无关） |
| BLE 名字前缀 / UUID / 广播字节 / 缓冲大小 | `apps/user_app/ble/ble_debug.h` 的一组宏 |

## 6. 第三方库的改动（只有 4 处）

1. `neo_pixel.c`：函数头部换成本工程的 include；`ws2811fx` 的 BSP 四个函数
   （`ws281x_init / ws281x_show / HAL_GetTick / run_tick_per_10ms`）换成
   "把像素交给 `led_driver_show()`" 的实现；
2. `ws2812fx_effect.c`：三个 include 换成 `led_effect.h` / `led_driver.h`；
3. `ws2812fx2.c`：`led_strip_sys.h` → `led_controller.h`；
4. `adafruit_typedef.h`：`#include "cpu.h"` → `"asm/cpu.h"`（br25 的头在 asm/ 下）。

库的动画算法、数据结构、调度逻辑**一行没改**。

## 7. 已知限制

- 调试只走 BLE（NUS 服务）：**没连接或没订阅通知时日志会被直接丢弃**，上电瞬间的日志看不到；
- BLE 调试通道是**只读**的（设备只发不收），主机写控制特征 `6E400002-…` 目前被丢弃；
- 12 脚（PA3）永久做红灯 PWM，**不能再接调试串口**（串口空闲高电平会让红灯常亮并跟着数据闪）；
- 板上没有喇叭（DACR/DACL 悬空），所以 `LED_VOICE_SOURCE_ENERGY` 那套在本产品不可用；
- 声控只做"有没有声音 / 强弱"，不做频谱或节拍细分（16kHz PCM 算 rms 足够）；
- 首次上电会在初始化阶段擦写一次 flash（写默认参数），之后不再写。

## 8. 上板验收清单

按顺序做，每一步都有可判断的现象；日志都在 `ble_webui` 的「调试控制台（NUS）」里看。

| # | 做什么 | 应该看到 |
| --- | --- | --- |
| 1 | 烧录后上电，打开 `ble_webui`，扫描 | 列表里出现 `DBG-xxxx`；名字读不到时靠广播头 `FF FF 44 42 47 43` 也能扫到 |
| 2 | 点连接 | 出现 `[led] task start`、`[led] init done, scene=0, bright=100` |
| 3 | 安静房间放 30 秒 | 每秒一条 `[led] scene=.. music=0 level=0~1 hold=...`，`hold` 涨到 20000 后 `scene` 变 1（跳变）再变 2（暴闪）再回 0 |
| 4 | 放音乐 | 1 秒内 `music` 变 1、`scene` 变 3，`level` 明显抬高（≥10） |
| 5 | 停音乐后等 5 秒 | `music` 变 0、`scene` 回 0（呼吸），20 秒后再轮播 |
| 6 | 看灯的颜色 | 三色齐全（12 脚已是红灯 PWM，**不应该**有常亮的红或随日志闪的红） |
| 7 | 调声控灵敏度 | 静音时 `level` 常到 2~3 → 把 `LED_VOICE_MIN_RMS` 从 24 调到 32~48 |

异常对照：

| 现象 | 先查 |
| --- | --- |
| 扫不到设备 | 确认蓝牙任务起来了（`TCFG_USER_BLE_ENABLE=1`）；确认烧的是新固件 |
| 连上但没日志 | 没有订阅 `6E400003-…` 的 Notify（固件未订阅时直接丢日志） |
| 有日志但灯不动 | `hold` 不涨 → 线程没跑（看有没有 `task_create fail` / `sys_timer_add fail` 的降级日志） |
| 静音也在"律动" | `LED_VOICE_MIN_RMS` 太小，往大调 |