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
#define LED_PIN_RED IO_PORTA_03
/** 5 脚 PB3，绿灯经 Q2 低边开关；数值 = IO_PORTB_03 */
#define LED_PIN_GREEN IO_PORTB_03
/** 3 脚 PB5，蓝灯经 Q3 低边开关；数值 = IO_PORTB_05 */
#define LED_PIN_BLUE IO_PORTB_05

/**
 * 判拍时的动画内部打印（`[beat] scene=.. step=.. aux=.. cn=.. speed=..`）：
 * 只在串口调试打开时编译，用来确认"颜色索引到底有没有前进"。
 */
#if USER_DEBUG_UART_ENABLE
#define WS2812FX_DEBUG_SEG 1
#endif

/** 1 = 高电平点亮（板上是 NPN 低边开关，非反相）；0 = 共阳直驱，需取反 */
#define LED_ACTIVE_LEVEL 1

/**
 * 通道交换（现场线序补救，不用改硬件）：
 *   0 = R→R, G→G, B→B（默认，PCB 定义一一对应）
 *   1 = R→G, G→R, B→B（红绿互换）
 *   2 = R→R, G→B, B→G（绿蓝互换）
 *   3 = R→B, G→G, B→R（红蓝互换）
 *
 * 如果开机第一次呼吸显示的颜色不是红色（例如是绿色），多半是灯带那端
 * 线序与板子不一致，把这里改成对应的值即可，重新编译烧录即可验证。
 * 只影响输出映射，不改变动画/存储/亮度逻辑。
 */
#define LED_CHANNEL_SWAP_MODE 0u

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
#define LED_DUTY_FULL 10000u

/*
 * 亮度伽马校正（0 = 线性，1 = 约 2.0 伽马曲线）。
 * 12V 灯带在线性占空比下，50% 已经看着接近满亮，"呼吸"的下降段几乎看不出来；
 * 开了伽马之后低亮度段被拉开，明暗过渡才明显。所有花样共用这一处换算。
 */
#define LED_GAMMA_ENABLE 1

/* ==================================================================== */
/* §4 灯具参数默认值（0 ~ 100）                                          */
/* ==================================================================== */

#define LED_DEFAULT_BRIGHTNESS 100u
#define LED_DEFAULT_SPEED 50u
/**
 * 声控灵敏度：0~100，**只作为 AGC 门限的系数**（0~100，越大越灵敏）。
 * 现在判拍是"低频包络 + 噪声门 + AGC"，噪声门和 AGC 会自动适应环境，
 * 一般**不需要再调这个值**；只有现场觉得"太容易/太难触发"才动它。
 *   sensitivity 85 → 门限约 48% × AGC 峰值（默认）
 *   sensitivity 100 → 45%
 *   sensitivity 0   → 70%
 */
#define LED_DEFAULT_SENSITIVITY 85u

/* ---- 判拍核心（WLED / FastLED 思路）--------------------------------- */

/** 一阶低通系数 Q8：15/256 ≈ 0.059 ≈ 2π×150Hz/16000Hz */
#define LED_VOICE_LP_ALPHA_Q8 15u

/** 噪声门上升条件：只有 env 超过门限的 1.8 倍（×10/10）才允许慢升 */
#define LED_VOICE_FLOOR_RISE_RATIO 18u

/** AGC 峰值下限（避免除以 0 / 过度放大） */
#define LED_VOICE_AGC_MIN 50u

/*
 * Squelch：低频包络的**绝对**下限（env 量纲，非百分比）。
 * 相对门限在极安静环境会失效（floor≈0、AGC 放大底噪），这一道兜住：
 *   现场实测：安静房间 env 34~190，敲击 env 3000~12800
 *   取值 600 时，底噪完全进不来，而正常说话/敲击远高于它。
 */
#define LED_VOICE_ENV_MIN_ABS 600u

/*
 * AGC 峰值衰减除数（每 10ms 执行一次 agc -= agc / DIV）：
 *   半衰期 ≈ DIV × 6.93ms
 *     256 → 1.8s（太短：连续敲击时第三、四下 lvl 会掉到门限以下）
 *     512 → 3.5s
 *     640 → 4.4s（当前值）
 *    1024 → 7.1s（更长，但环境突然变大声时恢复慢）
 */
#define LED_VOICE_AGC_DECAY_DIV 640u

/** 门限里"AGC 峰值百分比"的基数（灵敏度会在此基础上再加 0~25%） */
#define LED_VOICE_AGC_THR_BASE 45u

/** 归一化音量低于它不算拍（挡住寂静时的抖动） */
#define LED_VOICE_BEAT_LEVEL_MIN 25u

/**
 * 中高频路的绝对下限（env 量纲）：高频噪声比低频更常见，先给 1200。
 * 现场若"拍手/响指不触发"，降到 800；若"环境噪声频繁触发高频路"，加到 1600。
 */
#define LED_VOICE_ENV_HIGH_MIN_ABS 2500u

/** 中高频路的归一化音量门限（比低频路更严一点） */
#define LED_VOICE_BEAT_LEVEL_MIN_HIGH 30u

/** 中高频路的 AGC 衰减分母（比低频路略快，避免高频拖尾） */
#define LED_VOICE_AGC_DECAY_DIV_HIGH 512u

/** 两拍之间的最小间隔（毫秒）：WLED 也是 ~80~100ms，这里取 100 */
#define LED_VOICE_BEAT_MIN_INTERVAL_MS 100u

/*
 * 单稳（迟滞）复位点：一次判拍后，包络必须跌回门限的这个百分比以下才允许再触发。
 *   100 = 不迟滞（一次敲击可能被判成 2~3 拍，灯会"敲一下闪几下"）
 *    70 = 当前值（一次声音事件 = 一拍）
 *    50 = 更保守（连击/快速鼓点可能漏判）
 */
#define LED_VOICE_REARM_PERCENT 70u

/*
 * 周期性重写 MIC 增益的间隔（毫秒）。
 * 音频子系统（AEC/蓝牙）初始化时会用自己的 mic_gain（板级日志里是 3）
 * 覆盖这里设的 10+4，导致灵敏度掉到约 1/6。每秒重写一次做兜底。
 *   0 = 关闭（不推荐）
 */
#define LED_VOICE_GAIN_REFRESH_MS 5000u

/*
 * 模拟块补丁（ADA_CON0）的补写时机：开机多少毫秒后补一次。
 * 只补一次，之后不再触碰模拟寄存器 —— 周期性写模拟寄存器可能造成采样毛刺，
 * 正好赶上敲击会漏拍，观感比"随机聋"更糟。
 * SDK（蓝牙/音频/AEC）的初始化一般在开机 1~3 秒内完成，所以取 3000。
 */
#define LED_VOICE_ANALOG_PATCH_DELAY_MS 3000u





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

/**
 * MIC 走音频 ADC 的专用输入（PA1 = U1.16，PCB 网络 MICIN）。
 * 注意：PA1 虽然也标着 AD_CH_PA1，但它是接到内部偏置网络的音频输入，
 * 用普通 AD 通道（adc_sample）读到的只是偏置，采不到交流信号（实测数值不随敲击变化），
 * 所以必须走 audio_adc_mic_* 的 PCM 通路。
 */
#define LED_VOICE_ADC_SAMPLE_RATE 16000u /* MIC 采样率（Hz） */
#define LED_VOICE_ADC_POINTS 160u        /* 每帧点数 = 16000 × 10ms / 1000 */
#define LED_VOICE_ADC_BUF_NUM 2u         /* 双缓冲 */
#define LED_VOICE_ADC_GAIN      10u           /* MIC 前置增益（实测敲 MIC 峰值约 600 的档位；20 可能超出合法范围） */

/**
 * 二次增益（现场调试用）：0 = 不额外调整；建议只试 +2 / +4。
 * 非 0 时会在基础增益之后再 `audio_adc_mic_set_gain(GAIN + EXTRA)` 一次。
 */
#define LED_VOICE_ADC_GAIN_EXTRA 4

/**
 * 连续多少拍拿不到新帧 → 判定音频 ADC 停采，重新开一次。
 * 200 拍 = 2 秒。
 */
#define LED_VOICE_ZERO_FRAMES_MAX 200u

/** 自愈重开的最大连续尝试次数（成功一次就清零），避免死循环 */
#define LED_VOICE_REOPEN_MAX_RETRY 5u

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
#define LED_VOICE_DECAY_FAST_MS 100u
#define LED_VOICE_DECAY_SLOW_MS 260u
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


#define LED_VOICE_SILENCE_MS  300u


/* ---- 能量对画面速度的调制 ------------------------------------------ */

/**
 * 各花样的"最快档"段速度（库口径：**越小越快**）。
 * 能量为 0 时用参数里的常态速度，能量满档时用这里的值，中间线性插值。
 *   呼吸：3000(0%) → 200，满档 200 ≈ 一次循环 400ms
 *   跳变：1000(0%) → 200，满档 120 = 每 120ms 换一个颜色
 *   暴闪： 400(0%) → 100，满档 60  = 亮/灭各 30ms
 */
#define LED_EFFECT_FAST_SPEED_BREATH 240u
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

/**
 * 每拍动作的最短间隔（避免"自己打断自己"）：
 *   呼吸：一次快档呼吸约 0.5 秒，重启间隔取 320ms —— 最快每 320ms 重启一次，
 *         不会出现"上一次呼吸还没走完就被下一拍打断"（现场表现为颜色乱跳）。
 *   跳变/暴闪：快档约 120ms 一帧，换色间隔取 130ms —— 既跟手又不乱。
 * 注意：**速度照常拉满**不受这个闸门限制，只有"重启/换色"这两个动作被限制。
 */
#define LED_EFFECT_BEAT_MIN_RESTART_MS 120u
#define LED_EFFECT_BEAT_MIN_STEP_MS    100u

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

#if (LED_PWM_FREQ_HZ < 100u)
#error "PWM 频率过低(br25 timer 最低约 92Hz)"
#endif

#endif /* __USER_CONFIG_H__ */
