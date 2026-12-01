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
| 交互 | app 协议 / 2.4G 遥控 / 按键 | 无交互，三个花样每 20 秒无条件轮播 |
| 声控 | DAC 放音能量 | 音频 ADC 采 MIC 的 PCM → 低频 / 中高频双包络判拍 |
| 声控作用 | 切到"声控场景" | **不切场景**，只用能量调制当前花样的速度 + 每拍动作 |

## 2. 目录

```
apps/user_app/
├─ board_flags.h      调试/定位开关（出货全部为 0，见 §4）
├─ user_config.h      唯一配置入口（引脚/亮度/速度/轮播/声控/存盘/调试）
├─ user_main.c/.h     app_main 里启动业务线程 + 10ms 系统定时器
├─ user_beacon.c/.h   上电"N 次蓝灯"信标（默认关）
├─ led_status.h       公共错误码
├─ ble/                BLE 调试控制台（可选；出货关闭时只剩 3 个空 bt_ble_* 挂接点）
│   ├─ ble_debug.c/.h        BLE 调试控制台：1KB 环形缓冲 + 50ms 分片通知 + SDK 挂接点
│   └─ ble_debug_gatt.c/.h   BLE 调试控制台：NUS 属性表、ATT 回调、广播内容（模块内部头）
├─ led/
│   ├─ led_driver.c/.h      三路 PWM 出口（亮度缩放、伽马、极性、100% 特判、输出使能门控）
│   ├─ led_controller.c/.h  控制器：参数 + 20 秒轮播 + 10ms 节拍
│   ├─ led_effect.c/.h      3 个花样 + 8 色色轮 + 能量→速度（含每拍动作）
│   └─ led_voice.c/.h       声控：音频 ADC 取 PCM → 双频段包络 → 噪声门/AGC 判拍
├─ storage/
│   └─ storage_service.c/.h 参数存盘（syscfg 单条记录 + 3s 防抖）
└─ ws2812-fx-lib/           第三方动画库（只换 include + 加 4 个钩子，见 §6）
```

## 3. 行为

**一句话**：声音只"踩油门"，不"换台"；轮播自己每 20 秒换一个花样，
重音时给当前花样打一个亮点。

- **上电**：从 flash 读参数；没有存档就补写一份默认值（第一次 10ms 节拍），并固定从"七彩呼吸"开始；
- **每次上电都会强制校准 DAC**（`app_audio_output_init()`）：这步会顺带把共享的音频模拟块配好，
  是 MIC 声控每次上电都正常的前提；本机无喇叭，只多花几十毫秒（见 `docs/用户区域功能与流程.md` §5.5）；
- **轮播**：三个场景 `七彩呼吸 → 七彩跳变 → 七彩暴闪`，**每 20 秒无条件切换**，
  与声音无关，不会卡在某个场景；
- **有声音/敲击**：不切场景，只把当前花样的速度按能量往上提；能量越高越快；
- **每拍动作**：能量刚跨过 `LED_EFFECT_BEAT_ENERGY`（200）时，
  呼吸做一次明亮脉冲并换色、跳变/暴闪当拍换色（有 120ms / 100ms 限流，见 `docs/用户区域功能与流程.md` §6）；
- **亮度伽马**：`LED_GAMMA_ENABLE=1`，输出层按 `value²/255` 换算，低亮度段拉开，呼吸的明暗过渡才明显；
- **声音停止**：能量按两段式衰减，速度回到常态；轮播继续走，不会因"音乐停了"重置；
- **上电白闪已处理**：`main()` 第一句直写寄存器拉低三路、`board_early_init()` 再压一次并摘掉
  PA3 的 USB PHY、PWM 初始化后先关输出、参数读取挪到 PWM 初始化之前
  （四处配合，见 `docs/用户区域功能与流程.md` §7.1）。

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
- 当前出货配置（调试全关）的镜像占用：`.text` ≈ **172,152 B**、`.data` 4,084 B、
  `.bss` 18,768 B；elf 里没有 `[bootlog]` / `[voice]` / `[beat]` /
  `[led] scene` / `[energy]` / `[boot]` 任何调试字符串；
- 调试通道**默认全部关闭**（`apps/user_app/board_flags.h`）：

  | 开关 | 出货值 | 打开后 |
  | --- | --- | --- |
  | `USER_DEBUG_CONSOLE_ENABLE` | 0 | BLE 调试控制台（NUS）；会重新链接 GATT 服务端，体积增加；关闭时只剩 3 个空 `bt_ble_*` 挂接点。打开时必须保持板级 `TCFG_APP_BT_EN = 1`（BLE 依赖蓝牙栈） |
  | `USER_DEBUG_UART_ENABLE` | 0 | 12 脚改做调试串口（`USER_DEBUG_UART_BAUD`，默认 1,500,000-8-N-1）；红灯通道自动关闭，`.text` 涨到约 **210KB** |
  | `USER_BOOT_DIAG_ENABLE` | 0 | `[boot]` 启动进度打印 |
  | `USER_ALIVE_DIAG_ENABLE` | 0 | 200ms 一条 `[alive]` 心跳 |

  调试串口的 TX 就是 12 脚（USBDP/PA3），与烧录焊盘 `DP` 同一网络；打开串口期间红灯常亮属预期。
  BLE 控制台的 UUID、广播字节和初始化时序见 `docs/用户区域功能与流程.md` §9；
- 工具链版本与详细命令见 `.agents/编译工具链.md`；
- 烧录走 USB：板上预留的 `VBAT / DM / DP / GND` 四个焊盘。

## 5. 常改的地方

| 想改什么 | 改哪里 |
| --- | --- |
| 引脚 | `user_config.h` §2（有编译期校验，改错会直接编不过） |
| 默认亮度/速度 | `user_config.h` §4 |
| 无声时每个花样停留多久 | `user_config.h` 的 `LED_SCENE_HOLD_MS`（默认 20000） |
| 上电从哪个花样开始 | `user_config.h` 的 `LED_BOOT_SCENE`（默认 0 = 呼吸） |
| 各花样的快慢 | `led/led_effect.c` 的 `led_effect_table[]`（speed_at_0 / speed_at_100） |
| 颜色池 | `led/led_effect.c`：8 色，运行时按色轮 135°（96/256）步进生成 |
| 判拍/能量参数 | `user_config.h` §4 的 `LED_VOICE_*`，或 `led/led_voice.c` |
| 通道交换（现场线序补救） | `user_config.h` 的 `LED_CHANNEL_SWAP_MODE`（0~3） |
| 上电 MIC 无声 / DAC 校准策略 | `cpu/br25/audio_common/app_audio.c` 的 `app_audio_output_init()`：保持 `if (1)` 每次强制校准（见 `docs` §5.5） |
| 调试开关 | `apps/user_app/board_flags.h` |
| BLE 名字前缀 / UUID / 广播字节 / 缓冲大小 | `apps/user_app/ble/ble_debug.h` 的一组宏 |

现场调参（按"现象 → 改哪个宏"）：

| 想改什么 | 改哪个宏 / 位置 | 现值 |
| --- | --- | --- |
| 高频（响指/拍手）太灵敏或太木 | `LED_VOICE_ENV_HIGH_MIN_ABS` | 2500 |
| 低频（鼓点/敲桌）太灵敏或太木 | `LED_VOICE_ENV_MIN_ABS` | 600 |
| 判拍太密 | `LED_VOICE_BEAT_MIN_INTERVAL_MS` | 100 |
| 拍动作太密 | `LED_EFFECT_BEAT_MIN_RESTART_MS` / `LED_EFFECT_BEAT_MIN_STEP_MS` | 120 / 100 |
| 一次敲击被判成多拍 | `LED_VOICE_REARM_PERCENT` | 70 |
| 运行中灵敏度变低 | `LED_VOICE_GAIN_REFRESH_MS` | 5000 |
| 呼吸下降段不明显 | `LED_GAMMA_ENABLE` | 1 |
| 无声时快慢 | `led_effect_table[]` 的三个 speed_at_0 | 5200 / 3800 / 1900 |
| 有声时最快档 | `LED_EFFECT_FAST_SPEED_BREATH/JUMP/FLASH` | 240 / 120 / 60 |
| 能量回落快慢 | `LED_VOICE_DECAY_FAST_MS` / `SLOW_MS` | 100 / 260 |
| 整体灵敏度（少用） | `LED_DEFAULT_SENSITIVITY` | 85 |
| MIC 增益 | `LED_VOICE_ADC_GAIN` + `LED_VOICE_ADC_GAIN_EXTRA` | 10 + 4 |

方向口诀（和 `docs/用户区域功能与流程.md` §10.1 同一套）：

| 类型 | 调大 | 调小 |
| --- | --- | --- |
| 绝对门限（`ENV_*_MIN_ABS`） | 更迟钝 | 更灵敏 |
| 间隔/限流（`*_MIN_INTERVAL_MS`、`BEAT_MIN_*`） | 更稀疏 | 更密 |
| 段速度（`speed_at_0/100`、`FAST_SPEED_*`） | 更慢 | 更快 |
| 迟滞（`REARM_PERCENT`） | 更不易连拍 | 更容易连拍 |
| 亮度伽马（`LED_GAMMA_ENABLE`） | 1 = 拉开低亮段 | 0 = 线性、低亮段更不明显 |
| MIC 增益（`ADC_GAIN`） | 更响（20 会削顶） | 更弱 |

## 6. 第三方库的改动（include 4 处 + 4 个钩子）

1. `neo_pixel.c`：函数头部换成本工程的 include；`ws2811fx` 的 BSP 四个函数
   （`ws281x_init / ws281x_show / HAL_GetTick / run_tick_per_10ms`）换成
   "把像素交给 `led_driver_show()`" 的实现；
2. `ws2812fx_effect.c`：三个 include 换成 `led_effect.h` / `led_driver.h`；
3. `ws2812fx2.c`：`led_strip_sys.h` → `led_controller.h`；
4. `adafruit_typedef.h`：`#include "cpu.h"` → `"asm/cpu.h"`（br25 的头在 asm/ 下）。

另外只**新增**了 4 个钩子（声明在 `WS2812FX.H`，实现在 `ws2812fx2.c`），
效果函数里只加了 4 行 `RECOLOR` 重载判断，算法不变：

| 钩子 | 作用 |
| --- | --- |
| `WS2812FX_beat_step(seg)` | 跳变/暴闪：颜色索引 +1、回到亮相位、立即出帧（当拍换色） |
| `WS2812FX_breath_restart(seg)` | 呼吸：颜色索引 +1、亮度相位推到峰值 255、置 `RECOLOR` 让效果当帧重载 `dest_color`（一次明亮脉冲 + 换色） |
| `WS2812FX_kick(seg)` | 只置"立即出帧"标志，不改运行态 |
| `WS2812FX_debug_seg(...)` | 只读，吐出 `counter_mode_step / aux_param / 颜色数 / 段速度`，供 `[beat]` 日志 |

另外新增了 `RECOLOR` 标志（“立即换色”标志，复用 `aux_param2` 的 BIT(5)）：呼吸效果平时走完一整轮才换色，
拍子间隔往往比一轮短；置位后效果当帧按当前 `aux_param` 重载 `dest_color`，实现"每拍换色"。

为什么必须分场景：`counter_mode_step` 在呼吸里是**亮度相位**、在跳变/暴闪里是**颜色索引**；
`aux_param` 在呼吸里是**颜色索引**、在暴闪里是**亮灭相位**，直接清零/自增会跳错。

除呼吸效果里新增的 4 行 `RECOLOR` 重载判断外，库的动画算法**没有改动**。

## 7. 已知限制

- 高频路对**静音环境**很敏感：若安静时日志出现 `band=high` 误触发，把
  `LED_VOICE_ENV_HIGH_MIN_ABS` 提到 3200；反过来响指不触发就降到 1800~2000；
- 判拍上限约 **10 拍/秒**（100ms 最小间隔）；拍动作再限流：呼吸 120ms、
  跳变/暴闪 100ms，极快的密集鼓点会被限流，不会每一拍都触发动作；
- 每次上电都会重新校准 DAC（多花几十毫秒），并更新 `CFG_DAC_TRIM_INFO`；本机无喇叭，
  无副作用，但**若以后接喇叭，需要重新评估这条"无条件校准"的修复**（原因见 `docs` §5.5 的"共用灶台/水龙头"比喻）；
- 纯人声/弦乐（低频能量少）响应偏弱，这是低频判据的固有限制；
- 本机不放音，因此**不能**像 69A2 公版那样用 `audio_dac_energy_get()`（那是取 DAC 输出能量，本机恒为 0/-1）；
- 出货固件调试通道全关，**没有任何日志可看**；要看数据必须临时打开一个通道（见 §4）；
  BLE 控制台未连接/未订阅通知时日志直接丢弃，BLE 通道只读（设备只发不收）；
- 12 脚默认做红灯 PWM，打开串口诊断时红灯会常亮且跟着数据闪；
- 首次上电会在第一次 10ms 节拍写一次用户参数（默认值），之后不再写；
  每次上电的 DAC 校准会更新 VM 里的 `CFG_DAC_TRIM_INFO`。

## 8. 上板验收清单

按顺序做，每一步都有可判断的现象。出货固件**没有日志**，先按 1~5 看灯；
需要数值时再按第 6 步临时开串口。

| # | 做什么 | 应该看到 |
| --- | --- | --- |
| 1 | 烧录后上电 | 灯从**七彩呼吸**开始，上电瞬间**不白闪**；每次上电会多花几十毫秒做 DAC 校准，属正常 |
| 2 | 静置 20 秒、再 20 秒 | 第 20 秒切"七彩跳变"（2 秒/换色），第 40 秒切"七彩暴闪"（亮/灭各 0.5 秒），第 60 秒回呼吸 |
| 3 | 敲桌子 / 拍手 / 放音乐 | 当前花样明显加速；呼吸会当拍亮一下并换色，跳变/暴闪当拍换色 |
| 4 | 停止声音等几秒 | 速度回落到常态，轮播继续，不会停在某个场景 |
| 5 | 看三色 | R/G/B 齐全（12 脚是红灯 PWM，**不应该**有常亮或随数据闪的红） |
| 6 | 需要看数值：把 `USER_DEBUG_UART_ENABLE` 改 1，12 脚接 USB-TTL（1,500,000-8-N-1） | 每秒一行 `[led] scene=.. energy=.. lvlL=.. lvlH=.. envL=.. envH=.. hold=..`，每 5 秒一行 `[energy]`；另有 `[bootlog]` / `[voice]` 前端体检行（字段见 `docs` §9.3.1）；测完改回 0 |
| 7 | 调门限 | 高频太灵敏/太木改 `LED_VOICE_ENV_HIGH_MIN_ABS`，低频改 `LED_VOICE_ENV_MIN_ABS`（见 §5 调参表） |

> **关键回归**：连续上电 3 次，每次都敲几下。曾经的问题是"擦 VM 后第一次正常、之后每次只底噪"，
> 现在三次都应正常触发；若第二次开始失灵，先确认 `app_audio.c` 的 `app_audio_output_init()`
> 是否仍是 `if (1)` 强制 DAC 校准。

异常对照：

| 现象 | 先查 |
| --- | --- |
| 灯全黑 | 12V/灯带供电；PWM 是否初始化（开串口看 `[boot] pwm N=`）；线程是否起来（`[led] task start`） |
| 敲击毫无反应 | `.mic_bias_inside` 应为 **0**；串口看 `[voice] peak` 是否 1000+；确认 `app_audio.c` 强制 DAC 校准 |
| 第二次上电开始 MIC 只底噪 | `[voice] peak` 150~400 → 检查 `app_audio_output_init()` 是否每次走 `audio_dac_do_trim()`（见 docs §5.5） |
| 静音自己"律动" | `LED_VOICE_ENV_HIGH_MIN_ABS` 调到 3200，或 `LED_VOICE_ENV_MIN_ABS` 往上调 |
| 一次敲击闪好几下 | `LED_VOICE_REARM_PERCENT`（70）别调太高；拍动作限流 `LED_EFFECT_BEAT_MIN_RESTART_MS`（120） |
| 扫不到 BLE | 出货配置 `USER_DEBUG_CONSOLE_ENABLE = 0` 本来就不广播；打开后再查名字/过滤，并确认 `TCFG_APP_BT_EN=1` |
| 串口没输出 | `USER_DEBUG_UART_ENABLE` 是否为 1、波特率 1,500,000、接的是 12 脚/DP 焊盘 |
