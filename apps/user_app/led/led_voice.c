/**
 * @file    led_voice.c
 * @brief   声控判拍：双频段（低频 + 中高频残差）+ 噪声门 + AGC（WLED/FastLED 思路）
 * @depend  asm/includes.h、system/includes.h、media/includes.h、audio_config.h、
 *          led_voice.h、user_config.h、ble_debug.h
 *
 * 采样：audio_adc_mic_open() → set_sample_rate(16k) → set_gain → set_buffs(160 点 × 2)
 *       → add_output_handler → mic_start。U1.16/PA1 是音频 ADC 专用 MIC 输入，
 *       普通 AD 通道只读到偏置，采不到交流信号。
 *
 * 为什么要双频段：低频（≈150Hz 低通）能抓住敲击/鼓点/音乐低频，但响指、拍手、
 * 金属碰撞的能量几乎都在中高频，只看低频会漏判。这里一次遍历同时算两路：
 *   env_low  = |低通(ac)|         —— 低频包络
 *   env_high = |ac - 低通(ac)|    —— 中高频残差包络
 * 两路各自独立的噪声门（带迟滞）与 AGC，判拍取"或"，任一路达标即算一拍。
 *
 * 判据（不用全频段 RMS：RMS 会被噪声拖着走，平均一直在"追噪声"）：
 *   1) 噪声门 floor 带迟滞（持续 200ms 超过 1.8 倍才慢升，下降极慢）防"噪声追逐"；
 *   2) AGC 峰值做归一化音量 lvl（0~100），不用每台机器手调增益；
 *   3) env ≥ max(floor×2, agc×灵敏系数, 绝对下限) 且 lvl ≥ 门限 且距上拍 ≥100ms；
 *      能量 energy = max(lvl_low, lvl_high) × 10（上限 1000），之后两段式衰减回落。
 */

#include "asm/includes.h"
#include "system/includes.h"
#include "media/includes.h"
#include "audio_config.h"

#include "led_voice.h"
#include "app_main.h"
#include "syscfg_id.h"   /* CFG_MIC_TYPE_ID / CFG_MC_BIAS 等 VM 键 */   /* app_var.aec_mic_gain：堵住 SDK 覆盖 MIC 增益 */
#include "user_config.h"
#include "ble_debug.h"

extern struct audio_adc_hdl adc_hdl;
extern struct adc_platform_data adc_data;

/* ============================ 1. 状态 ============================ */

static struct audio_adc_output_hdl led_voice_adc_output;
static struct adc_mic_ch led_voice_mic;
/** PCM 缓冲：160 点 × 2 缓冲 */
static int16_t led_voice_adc_buffer[LED_VOICE_ADC_POINTS * LED_VOICE_ADC_BUF_NUM];

/** 一阶低通的状态（跨帧保持，滤波器才是连续的） */
static int32_t led_voice_lp_state;
/** 本帧的低频包络 / 中高频残差 / 宽带峰值 / 直流均值 / 是否有新帧（回调写、节拍读） */
static volatile uint32_t led_voice_frame_env_low;
static volatile uint32_t led_voice_frame_env_high;
static volatile uint32_t led_voice_frame_peak;
static volatile int32_t led_voice_frame_dc;
static volatile uint8_t led_voice_frame_ready;

/** 低频路的噪声门与持续计时 */
static uint32_t led_voice_floor_low;
static uint32_t led_voice_floor_low_hold_ms;
/** 中高频路的噪声门与持续计时（与低频完全独立） */
static uint32_t led_voice_floor_high;
static uint32_t led_voice_floor_high_hold_ms;
/** 两路各自的 AGC 峰值 */
static uint32_t led_voice_agc_low;
static uint32_t led_voice_agc_high;

/** 软件毫秒计数（每拍 +10） */
static uint32_t led_voice_elapsed_ms;
/** 最后一次判到拍的时刻 */
static uint32_t led_voice_last_beat_ms;
/** 是否判定为有音乐（只用于日志） */
static uint8_t led_voice_music_on;
/** 这一拍是否判到声音（读后即清） */
static volatile uint8_t led_voice_beat_flag;
/** 能量增益 0 ~ LED_VOICE_ENERGY_MAX */
static uint16_t led_voice_energy;
/** 连续"没有超过门限"的累计毫秒（静音钳位用） */
static uint16_t led_voice_silence_ms;
/** 连续没有新帧的拍数（采样自愈用） */
static uint16_t led_voice_zero_frames;
/** 连续重开次数（成功一次清零） */
static uint8_t led_voice_reopen_retry;
/** 灵敏度 0 ~ 100（只作为 agc_thr 的系数） */
static uint8_t led_voice_sensitivity = LED_DEFAULT_SENSITIVITY;
/** 是否已初始化 */
static uint8_t led_voice_is_inited;

/** 最近一拍的各路数值（只读，供日志） */
static uint32_t led_voice_last_env_low_value;
static uint32_t led_voice_last_env_high_value;
static uint32_t led_voice_last_peak_value;
static uint32_t led_voice_last_floor_low_value;
static uint32_t led_voice_last_floor_high_value;
static uint32_t led_voice_last_agc_low_value;
static uint32_t led_voice_last_agc_high_value;
static uint8_t led_voice_lvl_low;
static uint8_t led_voice_lvl_high;
static uint8_t led_voice_level_percent;
/** 最近一次判拍由哪一路触发：0 = 低频，1 = 中高频（只用于日志） */
static uint8_t led_voice_band_last;
/**
 * 单稳（迟滞）武装标志：1 = 允许触发。
 * 一次判拍后清零，必须等包络跌回门限的 LED_VOICE_REARM_PERCENT% 以下才重新置 1；
 * 否则一次敲击的包络抖动会被拆成 2~3 拍，灯看上去"敲一下闪几下"。
 */
/*
 * 开机状态快照。
 * 为什么要有它：本板没有复位键，且"先接 12V 再插 USB"时串口根本抓不到开机打印，
 * 所以开机期间不再 printf，而是把每一步的返回值记到这里，由主循环在 ~2 秒后
 * 统一打印一次 —— 这样无论怎么上电，都能看到开机过程。
 */
#if USER_DEBUG_UART_ENABLE
typedef struct {
    int open_ret;
    int rate_ret;
    int gain_ret;
    int extra_ret;
    int buffs_ret;
    int start_ret;
    int ldo_ret;
    uint8_t adc_state;
    uint8_t chip_id;
    uint8_t bias_inside;
    uint8_t capless;
    uint8_t ldo_isel;
    uint8_t ldo_vsel;
    uint8_t open_count;     /* 第几次 open（重开会累加） */
    /* 音频相关 VM 键（0xFF = 该键不存在，即还没被写过） */
    int vm_mic_type_ret;
    uint8_t vm_mic_type;
    uint8_t vm_mic_pullup;
    uint8_t vm_mic_ldo;
    uint8_t vm_mc_bias;
    uint8_t vm_ldo_vsel;
    uint8_t vm_aec_mic_gain;
    uint8_t vm_aec_dac_gain;
    uint8_t vm_usb_mic_gain;
    uint8_t vm_sys_vol;
    uint8_t vm_music_vol;
    uint8_t vm_usage;
} led_voice_boot_log_t;

led_voice_boot_log_t led_voice_boot_log;

/* 宏开关关闭时，所有记录点被编译成空语句，不占 RAM 也不占 flash */
#define LED_VOICE_BOOTLOG_SET(field, value)  (led_voice_boot_log.field = (value))
#else
#define LED_VOICE_BOOTLOG_SET(field, value)  ((void)0)
#endif

/** 上次重写 MIC 增益的时刻（音频子系统会覆盖增益，见 led_voice_handle） */
/** AGC 长期上不去 = 增益被覆盖，累计到这个时长就整段重开 ADC */
static uint32_t led_voice_gain_refresh_ms;
/** 模拟块补丁的"第二次机会"是否已补过（只补一次，绝不周期性写模拟寄存器） */
static uint8_t led_voice_analog_patch_done;
static uint8_t led_voice_armed_low = 1u;
static uint8_t led_voice_armed_high = 1u;

#if USER_DEBUG_CONSOLE_ENABLE
static uint8_t led_voice_init_log_step;
static int led_voice_init_log_code;
#endif

#define LED_VOICE_INIT_STEP_OPEN        1u
#define LED_VOICE_INIT_STEP_SAMPLE_RATE 2u
#define LED_VOICE_INIT_STEP_GAIN        3u
#define LED_VOICE_INIT_STEP_BUFFS       4u
#define LED_VOICE_INIT_STEP_START       5u

/* ============================ 2. 采样 ============================ */

/**
 * @brief  PCM 回调：去直流 → 一次遍历同时算低频包络、中高频残差、宽带峰值
 * @note   在音频 ADC 中断上下文执行，只做加减乘，不打印、不阻塞。
 */
static void led_voice_adc_callback(void *priv, int16_t *data, int len)
{
    int32_t sum = 0;
    int32_t dc;
    int32_t env_low = 0;
    int32_t env_high = 0;
    int32_t peak = 0;
    int points;
    int index;

    (void)priv;
    if ((data == 0) || (len <= 0)) {
        return;
    }
    points = len / 2;
    if (points <= 0) {
        return;
    }

    /* 1. 直流偏置（现场波形中心在 -450 左右） */
    for (index = 0; index < points; index++) {
        sum += (int32_t)data[index];
    }
    dc = sum / points;

    /* 2. 去直流后一次遍历算三路 */
    for (index = 0; index < points; index++) {
        int32_t ac = (int32_t)data[index] - dc;
        int32_t abs_ac = (ac < 0) ? -ac : ac;
        int32_t abs_low;
        int32_t high;

        if (abs_ac > peak) {
            peak = abs_ac;
        }

        /* alpha = 15/256 ≈ 0.059 ≈ 2π×150/16000；+128 做四舍五入，
           否则小幅值下 (ac-lp)*15>>8 长期为 0，滤波器会"卡住" */
        led_voice_lp_state +=
            (((ac - led_voice_lp_state) * (int32_t)LED_VOICE_LP_ALPHA_Q8) + 128) >> 8;

        /* 低频包络：低通后的幅度（鼓点、敲击、音乐低频都在这） */
        abs_low = (led_voice_lp_state < 0) ? -led_voice_lp_state : led_voice_lp_state;
        if (abs_low > env_low) {
            env_low = abs_low;
        }

        /* 中高频包络：原始减低通 = 高频残差（响指、拍手、金属碰撞） */
        high = ac - led_voice_lp_state;
        if (high < 0) {
            high = -high;
        }
        if (high > env_high) {
            env_high = high;
        }
    }

    led_voice_frame_env_low = (uint32_t)env_low;
    led_voice_frame_env_high = (uint32_t)env_high;
    led_voice_frame_peak = (uint32_t)peak;
    led_voice_frame_dc = dc;
    led_voice_frame_ready = 1u;
}

/* ============================ 3. 包络跟踪工具 ============================ */

/**
 * @brief  噪声门跟踪（带迟滞，防"噪声追逐"）
 * @note   只有 env 持续 200ms 超过门限的 1.8 倍才允许门限往上挪一点（很慢）；
 *         下降也极慢（每拍 /512），免得门限掉进静音区后噪声立刻触发。
 */
static void led_voice_floor_track(uint32_t *floor_level, uint32_t *hold_ms, uint32_t env)
{
    if (env > *floor_level) {
        if (env > (*floor_level * LED_VOICE_FLOOR_RISE_RATIO / 10u)) {
            if (*hold_ms < 200u) {
                *hold_ms += 10u;
            }
            if (*hold_ms >= 200u) {
                *floor_level += (env - *floor_level) / 32u;
                *hold_ms = 0u;
            }
        } else {
            *hold_ms = 0u;
        }
    } else {
        *floor_level -= *floor_level / 512u;
        *hold_ms = 0u;
    }
}

/**
 * @brief  AGC 峰值跟踪：瞬时跟上、缓慢衰减
 */
static void led_voice_agc_track(uint32_t *agc_peak, uint32_t env, uint32_t decay_div)
{
    if (env > *agc_peak) {
        *agc_peak = env;
    } else {
        *agc_peak -= *agc_peak / decay_div;
    }
    if (*agc_peak < LED_VOICE_AGC_MIN) {
        *agc_peak = LED_VOICE_AGC_MIN;
    }
}

/**
 * @brief  归一化音量 0 ~ 100
 */
static uint32_t led_voice_level_of(uint32_t env, uint32_t agc_peak)
{
    uint32_t level = (env * 100u) / agc_peak;

    return (level > 100u) ? 100u : level;
}

/* ============================ 4. 初始化 ============================ */

static void led_voice_init_report(uint8_t step, int err_code)
{
    USER_BOOT_LOG("voice init fail step=%u err=%d", (unsigned)step, err_code);
#if USER_DEBUG_CONSOLE_ENABLE
    if ((led_voice_init_log_step != step) || (led_voice_init_log_code != err_code)) {
        led_voice_init_log_step = step;
        led_voice_init_log_code = err_code;
        ble_debug_printf("[led] voice init fail step=%u err=%d, will retry\n",
                         (unsigned)step, err_code);
    }
#endif
}

static void led_voice_init_abort(uint8_t step, int err_code, uint8_t is_handler_added)
{
    if (is_handler_added != 0u) {
        audio_adc_del_output_handler(&adc_hdl, &led_voice_adc_output);
    }
    (void)audio_adc_mic_close(&led_voice_mic);
    led_voice_init_report(step, err_code);
}

/**
 * @brief  MIC 模拟前端补丁（外部偏置 + 电容隔直模式）
 *
 * 照抄 SDK 官方 demo `cpu/br25/audio_enc/audio_adc_demo.c` 的 audio_adc_open_demo()：
 * CHIP_ID 低 4 位 >= 0x6 的芯片，用"板上 R2 外部偏置 + C7 隔直"这一组合时，
 * 必须置 ADA_CON0 的 BIT(5) 并把 [10:6] 清零，否则 MIC 输入没有正常工作点。
 *
 * 为什么需要**周期性**重调：这段寄存器属于模拟块，谁最后写谁说了算。
 * 实测同一份固件、同样的返回值（全为 0），有的开机 peak 1500、有的只有 250，
 * 差别就在 SDK 后续初始化有没有把这几位覆盖掉。所以这里做成可重复调用，
 * 由 led_voice_handle() 每秒重写一次（和增益重写同一个节拍）。
 */
static void led_voice_mic_analog_patch(void)
{
    extern struct adc_platform_data adc_data;

    if ((JL_SYSTEM->CHIP_ID & 0xF) >= 0x6) {
        if ((!adc_data.mic_bias_inside) && (!adc_data.mic_capless)) {
            JL_ANA->ADA_CON0 |= BIT(5);
            SFR(JL_ANA->ADA_CON0, 6, 5, 0);
        }
    }
}

int led_voice_init(void)
{
    int err;
    int open_ret;
    int ldo_ret;
    int gain_ret;

    if (led_voice_is_inited != 0u) {
        return LED_OK;
    }

    /* 音频子系统还没起来（audio_adc_init 未执行）：等下一拍再试 */
    if (adc_hdl.state == 0u) {
        return LED_ERR_NOT_READY;
    }

    led_voice_beat_flag = 0u;
    led_voice_elapsed_ms = 0u;
    led_voice_last_beat_ms = 0u;
    led_voice_music_on = 0u;
    led_voice_level_percent = 0u;
    led_voice_energy = 0u;
    led_voice_silence_ms = 0u;
    led_voice_zero_frames = 0u;
    led_voice_frame_env_low = 0u;
    led_voice_frame_env_high = 0u;
    led_voice_frame_peak = 0u;
    led_voice_frame_ready = 0u;
    led_voice_lp_state = 0;
    led_voice_floor_low = 0u;
    led_voice_floor_low_hold_ms = 0u;
    led_voice_floor_high = 0u;
    led_voice_floor_high_hold_ms = 0u;
    led_voice_agc_low = 0u;
    led_voice_agc_high = 0u;
    led_voice_lvl_low = 0u;
    led_voice_lvl_high = 0u;
    led_voice_band_last = 0u;
    led_voice_armed_low = 1u;
    led_voice_armed_high = 1u;

    /*
     * 这里**不再**显式调用 audio_mic_ldo_en(1, &adc_data)。
     *
     * 依据：杰理官方《关于 AC696N SDK 对 E、G 版和之后的版本芯片兼容说明》
     * 第 3 条明确写着：在 G 版及之后的芯片上，**单独打开 MIC LDO 电源**会
     * 导致 PA2（内部 MIC_BIAS 输出脚）被上拉到 MIC LDO（2.7V）。
     * MIC 偏置被抬高后，驻极体内部的 JFET 进入饱和 —— 输出只剩一个恒定直流，
     * 交流几乎为零；表现就是"dc 正常、peak 只有底噪、加大增益完全无效"，
     * 与现场实测完全一致（见日志里 peak 200~300 vs 正常 1000~5000）。
     *
     * MIC 的供电由 audio_adc_mic_open() 内部按 adc_data 的配置打开即可，
     * 不需要（也不能）在外部单独再开一次。
     */
    extern struct adc_platform_data adc_data;
    LED_VOICE_BOOTLOG_SET(ldo_ret, -2);   /* -2 = 未调用 audio_mic_ldo_en */

#if USER_DEBUG_UART_ENABLE
    /*
     * 启动时抓一次"音频相关 VM 键"的实际内容，用于对比
     *   ① 擦除 VM 后第一次启动（正常）  ② 第二次启动（聋）
     * 找出到底是哪个键把 MIC 弄聋的。
     * ret < 0 表示该键不存在（即"还没被写过"）。
     */
    {
        extern APP_VAR app_var;
        uint8_t vm_buf[8];
        int vm_ret;

        vm_ret = syscfg_read(CFG_MIC_TYPE_ID, vm_buf, 3);
        led_voice_boot_log.vm_mic_type_ret = vm_ret;
        led_voice_boot_log.vm_mic_type     = (vm_ret > 0) ? vm_buf[0] : 0xFFu;
        led_voice_boot_log.vm_mic_pullup   = (vm_ret > 0) ? vm_buf[1] : 0xFFu;
        led_voice_boot_log.vm_mic_ldo      = (vm_ret > 0) ? vm_buf[2] : 0xFFu;

        vm_ret = syscfg_read(CFG_MC_BIAS, vm_buf, 1);
        led_voice_boot_log.vm_mc_bias = (vm_ret > 0) ? vm_buf[0] : 0xFFu;

        vm_ret = syscfg_read(CFG_MIC_LDO_VSEL, vm_buf, 1);
        led_voice_boot_log.vm_ldo_vsel = (vm_ret > 0) ? vm_buf[0] : 0xFFu;

        vm_ret = syscfg_read(CFG_SYS_VOL, vm_buf, 1);
        led_voice_boot_log.vm_sys_vol = (vm_ret > 0) ? vm_buf[0] : 0xFFu;

        vm_ret = syscfg_read(CFG_MUSIC_VOL, vm_buf, 1);
        led_voice_boot_log.vm_music_vol = (vm_ret > 0) ? vm_buf[0] : 0xFFu;

        led_voice_boot_log.vm_usage = vm_get_usage_percent();

        led_voice_boot_log.vm_aec_mic_gain = app_var.aec_mic_gain;
        led_voice_boot_log.vm_aec_dac_gain = app_var.aec_dac_gain;
        led_voice_boot_log.vm_usb_mic_gain = (uint8_t)app_var.usb_mic_gain;
    }
#endif

    /*
     * 强制写回板级 MIC 配置 —— 这是"擦 flash 后第一次正常、之后每次聋"的根因。
     *
     * user_cfg_new.c 里会执行：
     *     syscfg_read(CFG_MIC_TYPE_ID, &mic_type, ...);
     *     adc_data.mic_capless  = mic_type.type;
     *     adc_data.mic_bias_res = mic_type.pull_up;    ← 覆盖板级值
     *     adc_data.mic_ldo_vsel = mic_type.ldo_lev;    ← 覆盖板级值
     * 擦除 flash 后第一次上电读失败 → 保留板级值（16 / 2.7V）→ MIC 正常；
     * 之后每次上电读到配置工具写进去的值 → 偏置档位被改掉 → MIC 输出塌到
     * 只剩底噪（peak 150~400，正常 900~1700），而且 close/open 救不回来
     * （每次 open 用的都是同一套被改坏的参数）。
     *
     * 所以这里在 open 之前无条件写回，让 MIC 的模拟配置与实际电路一致，
     * 不受 VM 内容影响。数值与 board_ac696x_demo.c 的 adc_data 保持一致。
     */
    adc_data.mic_bias_inside = 0;                       /* 板上 R2 外部偏置 */
    adc_data.mic_capless     = 0;                       /* C7 隔直耦合 */
    adc_data.mic_bias_res    = 16;                      /* 内部上拉档位（2.4K） */
    adc_data.mic_ldo_vsel    = 2;                       /* MIC LDO 2.7V */
    adc_data.mic_ldo_isel    = TCFG_AUDIO_ADC_LDO_SEL;  /* 电流档 */
    adc_data.mic_channel     = TCFG_AUDIO_ADC_MIC_CHA;  /* 通道 */

    open_ret = audio_adc_mic_open(&led_voice_mic, AUDIO_ADC_MIC_CH, &adc_hdl);
    LED_VOICE_BOOTLOG_SET(open_ret, open_ret);
    LED_VOICE_BOOTLOG_SET(open_count, led_voice_boot_log.open_count + 1u);
    LED_VOICE_BOOTLOG_SET(adc_state, adc_hdl.state);
    LED_VOICE_BOOTLOG_SET(chip_id, (uint8_t)(JL_SYSTEM->CHIP_ID & 0xF));
    LED_VOICE_BOOTLOG_SET(bias_inside, adc_data.mic_bias_inside);
    LED_VOICE_BOOTLOG_SET(capless, adc_data.mic_capless);
    LED_VOICE_BOOTLOG_SET(ldo_isel, adc_data.mic_ldo_isel);
    LED_VOICE_BOOTLOG_SET(ldo_vsel, adc_data.mic_ldo_vsel);
    if (open_ret != 0) {
        USER_BOOT_LOG("voice mic open=%d", open_ret);
        led_voice_init_report(LED_VOICE_INIT_STEP_OPEN, open_ret);
        return LED_ERR_STATE;
    }

    led_voice_mic_analog_patch();   /* 模拟前端工作点补丁（见函数注释） */


    err = audio_adc_mic_set_sample_rate(&led_voice_mic, LED_VOICE_ADC_SAMPLE_RATE);
    LED_VOICE_BOOTLOG_SET(rate_ret, err);
    if (err != 0) {
        USER_BOOT_LOG("voice mic rate=%d", err);
        led_voice_init_abort(LED_VOICE_INIT_STEP_SAMPLE_RATE, err, 0u);
        return LED_ERR_STATE;
    }

    gain_ret = audio_adc_mic_set_gain(&led_voice_mic, LED_VOICE_ADC_GAIN);
    LED_VOICE_BOOTLOG_SET(gain_ret, gain_ret);
#if (LED_VOICE_ADC_GAIN_EXTRA != 0)
    {
        int extra_ret = audio_adc_mic_set_gain(&led_voice_mic,
                                               (uint8_t)(LED_VOICE_ADC_GAIN +
                                                         LED_VOICE_ADC_GAIN_EXTRA));

        USER_BOOT_LOG("voice mic gain_extra=%d ret=%d", (int)LED_VOICE_ADC_GAIN_EXTRA,
                      extra_ret);
    }
#endif
    USER_BOOT_LOG("voice mic open=%d gain=%d (gain_cfg=%d)",
                  open_ret, gain_ret, (int)LED_VOICE_ADC_GAIN);

    /*
     * 把 SDK 自己的 AEC 增益也改成我们的值。
     * bt_emitter.c 在蓝牙对讲/通话路径初始化时会执行
     *     audio_adc_mic_set_gain(&dec->mic_ch, app_var.aec_mic_gain)
     * 而 app_var.aec_mic_gain 默认是 3（读不到 AEC 配置时写死 3）。
     * 它改的是同一个 ADC 通道，会把这里的 10+4 覆盖成 3，灵敏度直接掉 5~6 倍，
     * 表现为"刚开机正常、跑一会儿就聋了"。改这里等于从源头堵住。
     */
    app_var.aec_mic_gain = (u8)(LED_VOICE_ADC_GAIN + LED_VOICE_ADC_GAIN_EXTRA);
#if USER_DEBUG_UART_ENABLE
    /*
     * 上电打印一次供电/偏置相关配置，便于判断"接 12V 后 MIC 塌掉"是不是配置问题。
     *   bias_inside=1 → 用芯片内部 MIC 偏置（PA2）；=0 → 板上 R2 从 VDDIO 取偏置
     *   capless=1     → 省隔直电容模式（内部偏置参与，量程/偏置都和隔直模式不同）
     *   ldo_isel / ldo_vsel → MIC LDO 的电流档 / 电压档（2.3/2.5/2.7/3.0V）
     */
    printf("[voice] cfg gain=%d extra=%d bias_inside=%d capless=%d ldo_isel=%d ldo_vsel=%d bias_res=%d\n",
           (int)LED_VOICE_ADC_GAIN, (int)LED_VOICE_ADC_GAIN_EXTRA,
           (int)adc_data.mic_bias_inside, (int)adc_data.mic_capless,
           (int)adc_data.mic_ldo_isel, (int)adc_data.mic_ldo_vsel,
           (int)adc_data.mic_bias_res);
#endif
    if (gain_ret != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_GAIN, gain_ret, 0u);
        return LED_ERR_STATE;
    }

    err = audio_adc_mic_set_buffs(&led_voice_mic, led_voice_adc_buffer,
                                  (uint16_t)(LED_VOICE_ADC_POINTS * 2u),
                                  LED_VOICE_ADC_BUF_NUM);
    if (err != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_BUFFS, err, 0u);
        return LED_ERR_STATE;
    }

    led_voice_adc_output.handler = led_voice_adc_callback;
    led_voice_adc_output.priv = &adc_hdl;
    audio_adc_add_output_handler(&adc_hdl, &led_voice_adc_output);

    err = audio_adc_mic_start(&led_voice_mic);
    LED_VOICE_BOOTLOG_SET(start_ret, err);
    if (err != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_START, err, 1u);
        return LED_ERR_STATE;
    }

#if USER_DEBUG_CONSOLE_ENABLE
    led_voice_init_log_step = 0u;
    led_voice_init_log_code = 0;
#endif
    led_voice_is_inited = 1u;
    led_voice_reopen_retry = 0u;
    return LED_OK;
}

/**
 * @brief  采样自愈：关掉 MIC 通道并标记未初始化，下一拍由惰性初始化重开
 */
static void led_voice_reopen_mic(void)
{
    if (led_voice_reopen_retry >= LED_VOICE_REOPEN_MAX_RETRY) {
        return;
    }
    led_voice_reopen_retry++;

    audio_adc_del_output_handler(&adc_hdl, &led_voice_adc_output);
    (void)audio_adc_mic_close(&led_voice_mic);

    led_voice_zero_frames = 0u;
    led_voice_is_inited = 0u;
}

/**
 * @brief  最后一级补救：整块音频 ADC 重新初始化
 *
 * 现象依据（现场实测）：只有"擦除 flash + VM 后第一次下载"声控才正常，
 * 之后每次上电都不正常 —— 说明坏的不是通道本身，而是**初始化时用到的那套
 * 参数**（持久化在 VM 里的音频/ADC 配置）。因此单纯 close + open（用的还是
 * 同一套坏参数）救不回来，必须让 audio_adc_init() 按板级 adc_data 把整个
 * 模拟块重新配置一遍。
 *
 * 风险：会重置整个音频子系统的 ADC 部分。本产品不放音、不用通话，
 * 所以只在"确认失聪且普通重开无效"时才走这条路。
 */
/* ============================ 5. 节拍 ============================ */

void led_voice_handle(void)
{
    uint32_t env_low;
    uint32_t env_high;
    uint32_t thr_low;
    uint32_t thr_high;
    uint32_t coef;
    uint32_t best;

    if (led_voice_is_inited == 0u) {
        if (led_voice_init() != LED_OK) {
            return;
        }
    }

    led_voice_elapsed_ms += 10u;

    /*
     * 开机快照：开机 2 秒后打印一次，保证此时串口一定已经连上
     * （本板没复位键，"先接 12V 再插 USB"时开机打印必然丢失）。
     * 重开通道会刷新 open_count，此时再打一次，便于观察自愈是否发生。
     */
#if USER_DEBUG_UART_ENABLE
    {
        static uint8_t bootlog_printed;
        static uint8_t bootlog_last_open_count;
        if ((bootlog_printed < 6u) &&
            ((led_voice_boot_log.open_count != bootlog_last_open_count) ||
             (led_voice_elapsed_ms >= (2000u + (uint32_t)bootlog_printed * 10000u)))) {
            {
                bootlog_printed++;
                bootlog_last_open_count = led_voice_boot_log.open_count;
                printf("[bootlog] open=%d ldo=%d rate=%d gain=%d extra=%d buffs=%d start=%d\r\n"
                       "          adc_state=%d chip=%d bias=%d cap=%d lisel=%d lvsel=%d opens=%d\r\n",
                       led_voice_boot_log.open_ret, led_voice_boot_log.ldo_ret,
                       led_voice_boot_log.rate_ret, led_voice_boot_log.gain_ret,
                       led_voice_boot_log.extra_ret, led_voice_boot_log.buffs_ret,
                       led_voice_boot_log.start_ret,
                       (int)led_voice_boot_log.adc_state, (int)led_voice_boot_log.chip_id,
                       (int)led_voice_boot_log.bias_inside, (int)led_voice_boot_log.capless,
                       (int)led_voice_boot_log.ldo_isel, (int)led_voice_boot_log.ldo_vsel,
                       (int)led_voice_boot_log.open_count);
                printf("[bootlog] vm mic_type=%02X/%02X/%02X(ret=%d) mc_bias=%02X ldo=%02X aec=%d/%d usbmic=%d sysvol=%02X musvol=%02X use=%u%%\r\n",
                       (unsigned)led_voice_boot_log.vm_mic_type,
                       (unsigned)led_voice_boot_log.vm_mic_pullup,
                       (unsigned)led_voice_boot_log.vm_mic_ldo,
                       led_voice_boot_log.vm_mic_type_ret,
                       (unsigned)led_voice_boot_log.vm_mc_bias,
                       (unsigned)led_voice_boot_log.vm_ldo_vsel,
                       (int)led_voice_boot_log.vm_aec_mic_gain,
                       (int)led_voice_boot_log.vm_aec_dac_gain,
                       (int)led_voice_boot_log.vm_usb_mic_gain,
                       (unsigned)led_voice_boot_log.vm_sys_vol,
                       (unsigned)led_voice_boot_log.vm_music_vol,
                       (unsigned)led_voice_boot_log.vm_usage);
            }
        }
    }
#endif

    /*
     * 低频兜底：每 LED_VOICE_GAIN_REFRESH_MS 重写一次 MIC 增益。
     * set_gain 只改增益寄存器、不打断采样，所以周期性写是安全的；
     * 但它也没必要每秒写，5 秒一次足够（覆盖 SDK 在蓝牙初始化时改增益的情况）。
     * 注意：**模拟块寄存器（ADA_CON0）绝对不能周期性写** —— 写模拟寄存器可能
     * 产生采样毛刺，正好赶上敲击就会漏掉那一拍，观感比"随机聋"更糟。
     * 那一处改成"开机 3 秒补一次"，见下面的 late patch。
     */
    if ((led_voice_elapsed_ms - led_voice_gain_refresh_ms) >= LED_VOICE_GAIN_REFRESH_MS) {
        led_voice_gain_refresh_ms = led_voice_elapsed_ms;
#if (LED_VOICE_ADC_GAIN_EXTRA != 0)
        (void)audio_adc_mic_set_gain(&led_voice_mic,
                                     LED_VOICE_ADC_GAIN + LED_VOICE_ADC_GAIN_EXTRA);
#else
        (void)audio_adc_mic_set_gain(&led_voice_mic, LED_VOICE_ADC_GAIN);
#endif
    }

    /*
     * 模拟前端补丁的"第二次机会"：开机 LED_VOICE_ANALOG_PATCH_DELAY_MS 时补一次。
     * SDK（蓝牙/音频/AEC）的初始化一般在开机 1~3 秒内跑完，若它把 led_voice_init()
     * 里设的 ADA_CON0 位覆盖掉，这一次补回来。**只补这一次**，之后不再触碰模拟寄存器。
     */
    if ((led_voice_analog_patch_done == 0u) &&
        (led_voice_elapsed_ms >= LED_VOICE_ANALOG_PATCH_DELAY_MS)) {
        led_voice_analog_patch_done = 1u;
        led_voice_mic_analog_patch();
    }

    /* 能量两段式衰减：放在所有早退之前，否则采样异常时能量会一直顶在满档 */
    if (led_voice_energy > LED_VOICE_DECAY_KNEE) {
        if (led_voice_energy > (LED_VOICE_DECAY_KNEE + LED_VOICE_DECAY_FAST_STEP)) {
            led_voice_energy -= LED_VOICE_DECAY_FAST_STEP;
        } else {
            led_voice_energy = LED_VOICE_DECAY_KNEE;
        }
    } else if (led_voice_energy > LED_VOICE_DECAY_SLOW_STEP) {
        led_voice_energy -= LED_VOICE_DECAY_SLOW_STEP;
    } else {
        led_voice_energy = 0u;
    }

    /* 久未判拍就认为"没音乐"（只影响日志） */
    if ((led_voice_music_on != 0u) &&
        ((led_voice_elapsed_ms - led_voice_last_beat_ms) >= LED_VOICE_MUSIC_HOLD_MS)) {
        led_voice_music_on = 0u;
    }

    if (led_voice_frame_ready == 0u) {
        /* 没有新帧：按静音累计（ADC 停采时能量也必须能归零） */
        if (led_voice_silence_ms < LED_VOICE_SILENCE_MS) {
            led_voice_silence_ms = (uint16_t)(led_voice_silence_ms + 10u);
        }
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
        if (led_voice_zero_frames < LED_VOICE_ZERO_FRAMES_MAX) {
            led_voice_zero_frames++;
        }
        if (led_voice_zero_frames >= LED_VOICE_ZERO_FRAMES_MAX) {
            led_voice_reopen_mic();
        }
        return;
    }
    led_voice_frame_ready = 0u;
    led_voice_zero_frames = 0u;

    env_low = led_voice_frame_env_low;
    env_high = led_voice_frame_env_high;

    /* 两路各自独立的噪声门（带迟滞）与 AGC */
    led_voice_floor_track(&led_voice_floor_low, &led_voice_floor_low_hold_ms, env_low);
    led_voice_floor_track(&led_voice_floor_high, &led_voice_floor_high_hold_ms, env_high);
    led_voice_agc_track(&led_voice_agc_low, env_low, LED_VOICE_AGC_DECAY_DIV);
    led_voice_agc_track(&led_voice_agc_high, env_high, LED_VOICE_AGC_DECAY_DIV_HIGH);

    led_voice_lvl_low = (uint8_t)led_voice_level_of(env_low, led_voice_agc_low);
    led_voice_lvl_high = (uint8_t)led_voice_level_of(env_high, led_voice_agc_high);
    led_voice_level_percent = (led_voice_lvl_low > led_voice_lvl_high)
                              ? led_voice_lvl_low : led_voice_lvl_high;

    /* 灵敏度只影响"AGC 峰值的多少比例算一拍"：85 → 45 + 15/4 ≈ 48% */
    coef = LED_VOICE_AGC_THR_BASE + ((100u - (uint32_t)led_voice_sensitivity) / 4u);

    /* 低频路门限 */
    thr_low = led_voice_floor_low * 2u;
    if ((led_voice_agc_low * coef / 100u) > thr_low) {
        thr_low = led_voice_agc_low * coef / 100u;
    }
    if (thr_low < LED_VOICE_ENV_MIN_ABS) {
        thr_low = LED_VOICE_ENV_MIN_ABS;
    }

    /* 中高频路门限 */
    uint8_t hit_low;
    uint8_t hit_high;

    thr_high = led_voice_floor_high * 2u;
    if ((led_voice_agc_high * coef / 100u) > thr_high) {
        thr_high = led_voice_agc_high * coef / 100u;
    }
    if (thr_high < LED_VOICE_ENV_HIGH_MIN_ABS) {
        thr_high = LED_VOICE_ENV_HIGH_MIN_ABS;
    }

    hit_low  = ((env_low  >= thr_low)  && (led_voice_lvl_low  >= LED_VOICE_BEAT_LEVEL_MIN));
    hit_high = ((env_high >= thr_high) && (led_voice_lvl_high >= LED_VOICE_BEAT_LEVEL_MIN_HIGH));

    /*
     * 单稳（迟滞）：一次触发后必须先"跌回门限的 70% 以下"才重新武装。
     * 没有这一步时，一次敲击的包络会在门限附近抖几下，被拆成 2~3 次判拍，
     * 灯就变成"敲一下闪三下"，观感完全不同步。
     */
    if (env_low < (thr_low * LED_VOICE_REARM_PERCENT / 100u)) {
        led_voice_armed_low = 1u;
    }
    if (env_high < (thr_high * LED_VOICE_REARM_PERCENT / 100u)) {
        led_voice_armed_high = 1u;
    }
    hit_low  = hit_low  && (led_voice_armed_low  != 0u);
    hit_high = hit_high && (led_voice_armed_high != 0u);

    if (hit_low || hit_high) {
        if ((led_voice_elapsed_ms - led_voice_last_beat_ms) >= LED_VOICE_BEAT_MIN_INTERVAL_MS) {
            /* 两路都达标时报较大的那个音量；band 只用于日志 */
            best = (led_voice_lvl_low >= led_voice_lvl_high)
                   ? led_voice_lvl_low : led_voice_lvl_high;

            /*
             * band 标签（只用于日志）：
             *   0 = 仅低频达标（鼓点、敲桌子）
             *   1 = 仅中高频达标（响指、拍手、镲片）
             *   2 = 两路同时达标（绝大多数音乐和敲击都会落在这里）
             * 之前的实现固定优先报 low，导致"高频到底有没有触发"看不出来。
             */
            led_voice_band_last = (hit_low && hit_high) ? 2u : (hit_high ? 1u : 0u);
            led_voice_armed_low = 0u;
            led_voice_armed_high = 0u;
            led_voice_last_beat_ms = led_voice_elapsed_ms;
            led_voice_beat_flag = 1u;
            led_voice_music_on = 1u;
            led_voice_silence_ms = 0u;

            if ((best * 10u) > LED_VOICE_ENERGY_MAX) {
                led_voice_energy = LED_VOICE_ENERGY_MAX;
            } else {
                led_voice_energy = (uint16_t)(best * 10u);
            }
        }
    } else if (led_voice_level_percent < LED_VOICE_BEAT_LEVEL_MIN) {
        /* 明显安静：累计到 300ms 就把能量清零（钳位，不丢数据） */
        if (led_voice_silence_ms < LED_VOICE_SILENCE_MS) {
            led_voice_silence_ms = (uint16_t)(led_voice_silence_ms + 10u);
        }
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
    }

    /* 给日志用 */
    led_voice_last_env_low_value = env_low;
    led_voice_last_env_high_value = env_high;
    led_voice_last_peak_value = led_voice_frame_peak;
    led_voice_last_floor_low_value = led_voice_floor_low;
    led_voice_last_floor_high_value = led_voice_floor_high;
    led_voice_last_agc_low_value = led_voice_agc_low;
    led_voice_last_agc_high_value = led_voice_agc_high;

#if USER_DEBUG_UART_ENABLE
    /*
     * 每 2 秒一条"MIC 前端体检"：
     *   dc    本帧直流均值 → 正常在 0 附近；若接近 ±3000 以上，说明输入被偏置顶到饱和
     *   peak  本帧宽带峰值 → 敲击应有几千；只有几十说明 MIC 根本没输出
     *   envL/envH + floor + agc → 看低频/中高频两路各自的量级是否正常
     */
    {
        static uint16_t diag_ms;

        diag_ms += 10u;
        if (diag_ms >= 2000u) {
            diag_ms = 0u;
            /*
             * 注意：atomic_read 是宏，展开后可能带逗号 —— 直接写进 printf 参数
             * 会让后面所有参数整体错位（之前 ch 打出 18884 就是这个原因）。
             * 所以先落到局部变量，并按 u8 显式转型，再统一打印。
             */
            int adc_ref = (int)atomic_read(&adc_hdl.ref);
            uint8_t adc_ch = (uint8_t)adc_hdl.channel;
            uint8_t adc_in = (uint8_t)adc_hdl.input;
            uint8_t adc_st = (uint8_t)adc_hdl.state;

            printf("[voice] vddio=%u dc=%d peak=%u envL=%u envH=%u floorL=%u floorH=%u agcL=%u agcH=%u ada0=%08X ada1=%08X\n",
                   (unsigned)GET_VDDIOM_VOL(),
                   (int)led_voice_frame_dc,
                   (unsigned)led_voice_last_peak_value,
                   (unsigned)led_voice_last_env_low_value,
                   (unsigned)led_voice_last_env_high_value,
                   (unsigned)led_voice_last_floor_low_value,
                   (unsigned)led_voice_last_floor_high_value,
                   (unsigned)led_voice_last_agc_low_value,
                   (unsigned)led_voice_last_agc_high_value,
                   (unsigned)JL_ANA->ADA_CON0, (unsigned)JL_ANA->ADA_CON1);
        }
    }
#endif
}

/* ============================ 6. 对外接口 ============================ */

void led_voice_set_sensitivity(uint8_t percent_0_100)
{
    led_voice_sensitivity =
        (percent_0_100 > 100u) ? (uint8_t)100u : percent_0_100;
}

uint8_t led_voice_is_music(void)
{
    return led_voice_music_on;
}

uint8_t led_voice_level_0_100(void)
{
    return led_voice_level_percent;
}

uint8_t led_voice_level_low(void)
{
    return led_voice_lvl_low;
}

uint8_t led_voice_level_high(void)
{
    return led_voice_lvl_high;
}

uint16_t led_voice_get_energy(void)
{
    return led_voice_energy;
}

uint8_t led_voice_last_band(void)
{
    return led_voice_band_last;
}

const char *led_voice_last_band_name(void)
{
    switch (led_voice_band_last) {
    case 1u:  return "high";
    case 2u:  return "both";
    default:  return "low";
    }
}

uint32_t led_voice_last_env_low(void)
{
    return led_voice_last_env_low_value;
}

uint32_t led_voice_last_env_high(void)
{
    return led_voice_last_env_high_value;
}

uint32_t led_voice_last_peak(void)
{
    return led_voice_last_peak_value;
}

uint32_t led_voice_last_floor_low(void)
{
    return led_voice_last_floor_low_value;
}

uint32_t led_voice_last_floor_high(void)
{
    return led_voice_last_floor_high_value;
}

uint32_t led_voice_last_agc_low(void)
{
    return led_voice_last_agc_low_value;
}

uint32_t led_voice_last_agc_high(void)
{
    return led_voice_last_agc_high_value;
}

uint8_t get_sound_triggered_by_colorful_lights(void)
{
    uint8_t result = led_voice_beat_flag;

    led_voice_beat_flag = 0u;
    return result;
}
