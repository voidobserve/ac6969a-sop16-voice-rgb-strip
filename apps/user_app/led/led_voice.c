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
#include "user_config.h"
#include "ble_debug.h"

extern struct audio_adc_hdl adc_hdl;

/* ============================ 1. 状态 ============================ */

static struct audio_adc_output_hdl led_voice_adc_output;
static struct adc_mic_ch led_voice_mic;
/** PCM 缓冲：160 点 × 2 缓冲 */
static int16_t led_voice_adc_buffer[LED_VOICE_ADC_POINTS * LED_VOICE_ADC_BUF_NUM];

/** 一阶低通的状态（跨帧保持，滤波器才是连续的） */
static int32_t led_voice_lp_state;
/** 本帧的低频包络 / 中高频残差 / 宽带峰值 / 是否有新帧（回调写、节拍读） */
static volatile uint32_t led_voice_frame_env_low;
static volatile uint32_t led_voice_frame_env_high;
static volatile uint32_t led_voice_frame_peak;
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

int led_voice_init(void)
{
    int err;
    int open_ret;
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

    open_ret = audio_adc_mic_open(&led_voice_mic, AUDIO_ADC_MIC_CH, &adc_hdl);
    if (open_ret != 0) {
        USER_BOOT_LOG("voice mic open=%d", open_ret);
        led_voice_init_report(LED_VOICE_INIT_STEP_OPEN, open_ret);
        return LED_ERR_STATE;
    }

    err = audio_adc_mic_set_sample_rate(&led_voice_mic, LED_VOICE_ADC_SAMPLE_RATE);
    if (err != 0) {
        USER_BOOT_LOG("voice mic rate=%d", err);
        led_voice_init_abort(LED_VOICE_INIT_STEP_SAMPLE_RATE, err, 0u);
        return LED_ERR_STATE;
    }

    gain_ret = audio_adc_mic_set_gain(&led_voice_mic, LED_VOICE_ADC_GAIN);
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
