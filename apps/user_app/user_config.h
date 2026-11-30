/**
 * @file    user_config.h
 * @brief   用户区唯一配置入口：板级引脚、亮度/速度、轮播节奏、声控参数、调试开关
 * @depend  <stdint.h>、board_flags.h
 *
 * 只放"开关与参数"，不 include 任何 SDK 头；引脚用的是板级编号（与 SDK 的
 * IO_PORTx_xx 同值），led_driver.c 里有编译期校验，写错直接编译失败。
 */

#ifndef __USER_CONFIG_H__
#define __USER_CONFIG_H__

#include <stdint.h>

/* ==================================================================== */
/* §1 调试控制台（走 BLE，与引脚无关）                                   */
/* ==================================================================== */

/*
 * USER_DEBUG_CONSOLE_ENABLE 定义在 board_flags.h（零依赖头）：
 * SDK 的 app_config.h 也要看这个宏，所以不能只在 user_config.h 里定义。
 * 改调试开关请改 board_flags.h。
 *
 * 语义：1 = 存在调试控制台（日志经 BLE 通知输出）；
 *       0 = 关闭，BLE 调试模块整块不参与编译，固件不广播。
 * 它不再牵涉引脚——12 脚已经永久让给红灯 PWM，调试串口永久关闭。
 */
#include "board_flags.h"

/**
 * 开机进度打印（现场定位"卡在第几步"用）：由 USER_BOOT_DIAG_ENABLE 统一开关，
 * 为 0 时展开成空语句，所有调用点不用加 #if。
 */
#if USER_BOOT_DIAG_ENABLE
#define USER_BOOT_LOG(fmt, ...) printf("[boot] " fmt "\n", ##__VA_ARGS__)
#else
#define USER_BOOT_LOG(fmt, ...)
#endif

/* ==================================================================== */
/* §1.1 开机灯带信标（上板定位用）                                       */
/* ==================================================================== */

/**
 * 1 = 打开开机灯带信标：蓝灯闪 N 次 = 走到第 N 步（步骤表见 user_beacon.h），
 *     最后看到闪到第 N 下就说明停在第 N 步（不再有 = 卡在 N+1）。
 * 0 = 关闭，一行代码都不编，调用点不用改。
 * 默认 0：现场出现过"信标自己调 led_driver_init() 造成重复 timer_pwm_init/request_irq
 * 并疑似引发软复位"，确认之前先关掉。
 */
#define USER_BOOT_BEACON_ENABLE 0

/** 蓝灯亮的时间：10 个 tick（1 tick = 10ms）= 100ms */
#define USER_BOOT_BEACON_ON_TICKS 10u
/** 蓝灯灭的时间：100ms */
#define USER_BOOT_BEACON_OFF_TICKS 10u
/** 组与组之间的静默：30 个 tick = 300ms，用来"数次数" */
#define USER_BOOT_BEACON_GAP_TICKS 30u

/* ==================================================================== */
/* §2 板级引脚                                                          */
/* ==================================================================== */

/** 12 脚 USBDP / PA2 / PA3，红灯经 Q1 低边开关；数值 = IO_PORTA_03 */
#define LED_PIN_RED 3u
/** 5 脚 PB3，绿灯经 Q2 低边开关；数值 = IO_PORTB_03 */
#define LED_PIN_GREEN 19u
/** 3 脚 PB5，蓝灯经 Q3 低边开关；数值 = IO_PORTB_05 */
#define LED_PIN_BLUE 21u

/** 1 = 高电平点亮（板上是 NPN 低边开关，非反相）；0 = 共阳直驱，需取反 */
#define LED_ACTIVE_LEVEL 1

/**
 * 红灯通道是否参与输出。
 *   串口调试关闭（USER_DEBUG_UART_ENABLE = 0，量产）→ 1：12 脚回归红灯 PWM，三色完整；
 *   串口调试打开 → 0：12 脚被串口 TX 占用，关掉红灯避免软件和串口抢同一根线。
 */
#if USER_DEBUG_UART_ENABLE
#define LED_RED_CHANNEL_ENABLE 0u
#else
#define LED_RED_CHANNEL_ENABLE 1u
#endif

/** 逻辑像素数：一颗三色灯 = 1 个像素，ws2812 库按这个建缓冲 */
#define LED_PIXEL_COUNT 1u

/* ==================================================================== */
/* §3 PWM                                                               */
/* ==================================================================== */

#define LED_PWM_FREQ_HZ 1000u /* 三路 timer PWM 频率 */
#define LED_DUTY_FULL 10000u  /* 占空比满量程：0 ~ 10000 = 0 ~ 100% */

/* ==================================================================== */
/* §4 灯具参数默认值（0 ~ 100）                                          */
/* ==================================================================== */

#define LED_DEFAULT_BRIGHTNESS 100u
#define LED_DEFAULT_SPEED 50u
#define LED_DEFAULT_SENSITIVITY 85u

/* ==================================================================== */
/* §5 场景轮播                                                          */
/* ==================================================================== */

/** 没有音乐时，每个花样停留多久（毫秒） */
#define LED_SCENE_HOLD_MS 20000u
/** 上电默认场景：0 = 七彩呼吸 */
#define LED_BOOT_SCENE 0u

/* ==================================================================== */
/* §6 声控                                                              */
/* ==================================================================== */

#define LED_VOICE_SOURCE_ADC 1    /* 音频 ADC 采 MIC 的 PCM → 算能量（本产品用这个） */
#define LED_VOICE_SOURCE_ENERGY 2 /* 本机 DAC 放音能量：本产品不放音，不可用 */

/** 取样源；两者只能选一个，实现见 led_voice.c */
#define LED_VOICE_SOURCE LED_VOICE_SOURCE_ADC

#define LED_VOICE_ADC_SAMPLE_RATE 16000u /* MIC 采样率（Hz） */
#define LED_VOICE_ADC_POINTS 160u        /* 每帧点数 = 16000 × 10ms / 1000 */
#define LED_VOICE_ADC_BUF_NUM 2u         /* 双缓冲 */
#define LED_VOICE_ADC_GAIN 10u           /* MIC 前置增益 */

/**
 * 能量归一化：rms 达到该值时算 100% 强度。
 *
 * rms 口径见 led_voice.c：每个采样先右移 8 位再平方求和，所以数值上限是 2048，
 * 但满幅正弦（32767 峰）的 rms 只有 ≈ 1448（方波才接近 2048）。
 * 取 1024 的意思是"较强音乐就打满 100%"，不需要真的等到削顶。
 */
#define LED_VOICE_LEVEL_FULL_SCALE 1024u

/**
 * 判拍的绝对噪声底（rms）：低于它一律不算拍（只作用于"判拍"，不影响平均值统计）。
 *
 * 为什么需要：原来只有"rms × 灵敏度 / 100 > 长期平均"这一个相对门限，
 * 安静房间里本底噪声的自然起伏就足以超过平均值的 17%（灵敏度 85 时），
 * 于是 music_on 永远是 1、5 秒超时永不触发、20 秒轮播永远不跑。
 *
 * 怎么调（看 BLE 日志的 `[led] scene=.. music=.. level=..` 那一行）：
 *   - 静音时 level 应稳定在 0 ~ 1（对应 rms < 20，低于本门限，不会误判成拍）；
 *   - 正常音乐 level 一般在 10 以上（rms ≥ 100），本门限不会挡住它；
 *   - 静音时 level 常跳到 2 ~ 3（底噪偏大）→ 调大到 32 ~ 48；
 *   - 音量很小的音乐判不到拍 → 调小到 16 ~ 20，但别低于 8，否则底噪会回来。
 *
 * 注意：绝对门限只加在判拍条件里；平均值统计和"没音乐"的 5 秒超时逻辑
 * 完全不看它（否则超时时间会被底噪改变）。
 */
#define LED_VOICE_MIN_RMS 120u

/**
 * 判拍的相对门限：要求 rms > avg × (本宏/100)。
 *
 * 现场实测（办公室/房间环境，不安静）：底噪 rms 15~67、avg 30~100 波动很大，
 * 而敲 MIC / 放音乐是 600+。原来用 `rms*85/100 > avg`（≈1.18 倍）+ 门限 24，
 * 底噪一抖就判拍，music 永远不归零、20 秒轮播不跑。
 * 现在取 1.6 倍：底噪的相对起伏够不到，真实响声远高于它。
 */
#define LED_VOICE_BEAT_RATIO 160u

/**
 * 去抖：连续多少帧满足判拍条件才算"有音乐"（1 帧 = 10ms）。
 * 单帧尖峰（开关灯、碰桌子）不再续命 5 秒；真实响声/音乐持续远超 20ms。
 */
#define LED_VOICE_BEAT_STREAK 2u

/** 预热多少个 10ms 采样后才开始判拍（200 = 2s） */
#define LED_VOICE_WARMUP_COUNT 200u

/**
 * 多久没有判到拍就认为"没音乐"（毫秒）。
 * @note 只用于日志（[led] music on/off）与兼容接口，**不再驱动场景切换**：
 *       现在音乐只调制三个花样的速度，20 秒轮播始终继续。
 */
#define LED_VOICE_MUSIC_HOLD_MS 5000u

/* ---- 能量增益（音乐 → 画面速度的唯一通道） -------------------------- */

/** 能量满档值；判到一拍就置满，之后按下方的两段式衰减回落 */
#define LED_VOICE_ENERGY_MAX 1000u

/**
 * 两段式衰减（快落后慢落，像打击乐的余音）：
 *   1000 → KNEE(400)：每 10ms 减 FAST_STEP，约 LED_VOICE_DECAY_FAST_MS；
 *   400  → 0        ：每 10ms 减 SLOW_STEP，约 LED_VOICE_DECAY_SLOW_MS。
 * 参考工程是"每拍升 1、每 4 帧降 1"的连续电平跟随，单段线性回落听感上会"糊成一片"，
 * 这里前段快速离峰、后段拖尾，视觉上更接近"打一下、亮一下、然后慢慢收"。
 */
#define LED_VOICE_DECAY_FAST_MS 260u
#define LED_VOICE_DECAY_SLOW_MS 900u
#define LED_VOICE_DECAY_KNEE    400u

/**
 * 预计算的每 10ms 步长（写成常量，10ms 节拍里不做除法）：
 *   快段：(1000-400)*10/260 = 23 → 600/23 ≈ 26 拍 ≈ 260ms
 *   慢段：400*10/900      = 4  → 400/4  = 100 拍 ≈ 1000ms
 * 整段 1000 → 0 实测约 1.26 秒，但前 260ms 就掉到 40%，听感明显更"跟手"。
 */
#define LED_VOICE_DECAY_FAST_STEP \
    ((LED_VOICE_ENERGY_MAX - LED_VOICE_DECAY_KNEE) * 10u / LED_VOICE_DECAY_FAST_MS)
#define LED_VOICE_DECAY_SLOW_STEP \
    (LED_VOICE_DECAY_KNEE * 10u / LED_VOICE_DECAY_SLOW_MS)

/**
 * 静音硬门（参考工程的做法，但我们**钳位**而不是丢弃）：
 * 连续 LED_VOICE_SILENCE_MS 内每帧 rms 都低于 LED_VOICE_SILENCE_RMS，
 * 直接把能量清零 —— 环境底噪（实测 15~67）不会让灯一直亮着。
 * 不丢弃数据：下一帧 rms 一旦超过 40，静音计数立刻清零，判拍照常工作。
 */
#define LED_VOICE_SILENCE_RMS 40u
#define LED_VOICE_SILENCE_MS  300u

/**
 * 不应期（毫秒）：距上一拍不足这么久时忽略新拍。
 * 一个鼓点的能量会持续几十毫秒，不去抖会被判成好几拍、能量一直顶在满档。
 */
#define LED_VOICE_BEAT_REFRACTORY_MS 60u

/* ---- 能量对画面速度的调制 ------------------------------------------ */

/**
 * 各花样的"最快档"段速度（库口径：**越小越快**）。
 * 能量为 0 时用参数里的常态速度，能量满档时用这里的值，中间线性插值。
 *   呼吸：3000(0%) → 200，满档 200 ≈ 一次循环 400ms
 *   跳变：1000(0%) → 200，满档 120 = 每 120ms 换一个颜色
 *   暴闪： 400(0%) → 100，满档 60  = 亮/灭各 30ms
 */
#define LED_EFFECT_FAST_SPEED_BREATH 200u
#define LED_EFFECT_FAST_SPEED_JUMP   120u
#define LED_EFFECT_FAST_SPEED_FLASH  60u

/**
 * 段速度下限：库的 SPEED_MIN 是 2/10，这里留更大余量，
 * 避免某些效果里 2560000/speed 这类运算出异常或观感突变。
 */
#define LED_EFFECT_SPEED_MIN 20u

/** 速度变化超过该值才写库（每 10ms 写一次寄存器没有必要） */
#define LED_EFFECT_SPEED_STEP 8u

/**
 * "这一拍"的能量阈值：能量从低于它跨到不低于它的那一拍，
 * 跳变/暴闪会额外把速度压到最快档一次，保证"当拍就换色"。
 */
#define LED_EFFECT_BEAT_ENERGY 200u

/* ==================================================================== */
/* §7 存盘                                                              */
/* ==================================================================== */

/** syscfg 用户区编号（CFG_USER_DEFINE_BEGIN = 1，取 1 号） */
#define LED_STORAGE_CFG_ID 1u

/** 参数变化后延时多久落盘（毫秒），避免频繁擦写 */
#define LED_STORAGE_DELAY_SAVE_MS 3000u

/* ==================================================================== */
/* §8 125us 扩展位（以后接电机单线 / 分时驱动用）                        */
/* ==================================================================== */

/**
 * 1 = 启动 TIMER4 的 125us 周期中断（IRQ_TIME4_IDX）。
 * TIMER4 的原生脚是 PA1（本板给 MIC 用），所以它天生不能做 PWM，
 * 做纯中断源不占引脚；默认 0，需要时打开并在 led_driver 里接回调。
 */
#define LED_TICK_125US_ENABLE 0

/* ==================================================================== */
/* §9 非法组合拦截                                                      */
/* ==================================================================== */

#if (LED_PIXEL_COUNT == 0u)
#error "LED_PIXEL_COUNT 至少为 1"
#endif

#if (LED_VOICE_SOURCE != LED_VOICE_SOURCE_ADC) &&                                \
    (LED_VOICE_SOURCE != LED_VOICE_SOURCE_ENERGY)
#error "LED_VOICE_SOURCE 只能取 LED_VOICE_SOURCE_ADC 或 LED_VOICE_SOURCE_ENERGY"
#endif

#if (LED_PWM_FREQ_HZ < 100u)
#error "PWM 频率过低（br25 timer 最低约 92Hz）"
#endif

#endif /* __USER_CONFIG_H__ */
