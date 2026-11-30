/**
 * @file    led_voice.c
 * @brief   声控采样实现（音频 ADC 取 PCM → rms → 判拍）
 * @depend  system/includes.h、media/includes.h、led_voice.h、user_config.h
 *
 * 采样通路照 cpu/br25/audio_enc/audio_adc_demo.c，不建 audio_stream、不放音、不录音：
 *   audio_adc_mic_open()（同时给 MIC 前端上电）→ set_sample_rate(16k) → set_gain →
 *   set_buffs(160 点 × 2 缓冲) → add_output_handler → mic_start。
 * 只能在本模块被"音频子系统就绪之后"调用（led_voice_handle 里惰性重试），
 * 初始化阶段（late_initcall，早于 audio_enc_init）碰它会拿不到 adc_hdl。
 *
 * 缓冲区全部静态分配（不用 malloc），合计 640 字节。
 */

#include "asm/includes.h"
#include "system/includes.h"
#include "media/includes.h"
#include "audio_config.h"

#include "led_voice.h"
#include "user_config.h"
#include "ble_debug.h"

extern struct audio_adc_hdl adc_hdl;
extern struct adc_platform_data adc_data;

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ENERGY)
/** 本机 DAC 放音能量（SDK 提供，只在放音时有值） */
extern int audio_dac_energy_get(void);
#endif

/* ============================ 1. 静态状态 ============================ */

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
static struct audio_adc_output_hdl led_voice_adc_output;
static struct adc_mic_ch led_voice_mic;
/** PCM 缓冲：160 点 × 2 缓冲 */
static int16_t led_voice_adc_buffer[LED_VOICE_ADC_POINTS * LED_VOICE_ADC_BUF_NUM];

/** 本帧平方和（每点先右移 8 位，避免 int32 溢出），由回调写、节拍读 */
static volatile uint32_t led_voice_frame_energy;
/** 本帧点数，0 表示还没收到帧 */
static volatile uint16_t led_voice_frame_points;
#endif

/** 这一拍是否判到声音（读后即清） */
static volatile uint8_t led_voice_beat_flag;
/** 软件毫秒计数（每拍 +10） */
static uint32_t led_voice_elapsed_ms;
/** 长期平均的累加和与样本数 */
static uint32_t led_voice_level_sum;
static uint16_t led_voice_level_count;
/** 最后一次判到拍的时刻 */
static uint32_t led_voice_last_beat_ms;
/** 是否判定为有音乐 */
static uint8_t led_voice_music_on;
/** 当前强度 0 ~ 100 */
static uint8_t led_voice_level_percent;
/** 最近一帧的 rms 原始值 / 长期平均（只读，供现场调门限） */
static uint16_t led_voice_last_rms_value;
static uint16_t led_voice_last_avg_value;
/** 连续满足判拍条件的帧数（去抖，见 LED_VOICE_BEAT_STREAK） */
static uint8_t led_voice_beat_streak;
/** 能量增益 0 ~ LED_VOICE_ENERGY_MAX：判到拍置满，每拍按两段式衰减 */
static uint16_t led_voice_energy;
/** 连续静音的累计毫秒（达到 LED_VOICE_SILENCE_MS 就把能量清零） */
static uint16_t led_voice_silence_ms;
/** 灵敏度 0 ~ 100 */
static uint8_t led_voice_sensitivity = LED_DEFAULT_SENSITIVITY;
/** 是否已初始化 */
static uint8_t led_voice_is_inited;
#if USER_DEBUG_CONSOLE_ENABLE
/** 上一次初始化失败打日志的 (步骤, 错误码)：同一失败连续重试只打一行，避免刷爆 BLE 缓冲 */
static uint8_t led_voice_init_log_step;
static int led_voice_init_log_code;
#endif

/** 初始化失败日志里的"第几步"（顺序即调用顺序，只用于定位问题） */
#define LED_VOICE_INIT_STEP_OPEN        1u
#define LED_VOICE_INIT_STEP_SAMPLE_RATE 2u
#define LED_VOICE_INIT_STEP_GAIN        3u
#define LED_VOICE_INIT_STEP_BUFFS       4u
#define LED_VOICE_INIT_STEP_START       5u

/* ============================ 2. 工具函数 ============================ */

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
/**
 * @brief  整数平方根（逐位逼近，无浮点）
 * @param  value 被开方数
 * @return floor(sqrt(value))
 */
static uint32_t led_voice_isqrt(uint32_t value)
{
    uint32_t root = 0u;
    uint32_t bit = 1uL << 30;

    while (bit > value) {
        bit >>= 2;
    }
    while (bit != 0u) {
        if (value >= (root + bit)) {
            value -= (root + bit);
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return root;
}
#endif /* LED_VOICE_SOURCE_ADC */

/* ============================ 3. 取样 ============================ */

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)

/**
 * @brief  PCM 回调：把一帧的平方和累加出来（在音频 ADC 中断上下文执行）
 * @param  priv 未用
 * @param  data PCM 数据（s16）
 * @param  len  字节数
 * @note   只做乘加，不算除法、不打印、不阻塞；结果由 10ms 节拍取走。
 */
static void led_voice_adc_callback(void *priv, int16_t *data, int len)
{
    int32_t sum = 0;
    int points;
    int index;

    (void)priv;
    if ((data == 0) || (len <= 0)) {
        return;
    }
    points = len / 2;
    for (index = 0; index < points; index++) {
        int32_t sample = (int32_t)data[index];

        sum += (sample * sample) >> 8;
    }
    led_voice_frame_energy = (uint32_t)sum;
    led_voice_frame_points = (uint16_t)points;
}

/**
 * @brief  取本帧的 rms
 * @param  rms_out 输出 rms（0 ~ 2048；每点先 >>8，满幅正弦约 1448）
 * @return 1 有新的 PCM 帧；0 本拍还没收到帧
 */
static uint8_t led_voice_read_rms(uint32_t *rms_out)
{
    uint32_t energy = led_voice_frame_energy;
    uint32_t points = led_voice_frame_points;

    if (points == 0u) {
        return 0u;
    }
    led_voice_frame_energy = 0u;
    led_voice_frame_points = 0u;

    *rms_out = led_voice_isqrt(energy / points);
    return 1u;
}

#else /* LED_VOICE_SOURCE_ENERGY */

/**
 * @brief  取本拍的能量（本机放音能量，数值量纲与 ADC 的 rms 不同）
 * @param  rms_out 输出能量
 * @return 恒为 1（每次都是一次有效取样）
 */
static uint8_t led_voice_read_rms(uint32_t *rms_out)
{
    int energy = audio_dac_energy_get();

    *rms_out = (energy > 0) ? (uint32_t)energy : 0u;
    return 1u;
}

#endif /* LED_VOICE_SOURCE */

/* ============================ 4. 对外接口 ============================ */

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
/**
 * @brief  打一行初始化失败日志（同一 (步骤, 错误码) 连续重试只打一次）
 * @param  step     失败在第几步，取值见 LED_VOICE_INIT_STEP_xxx
 * @param  err_code 该步的原始返回值
 * @note   节拍每 10ms 重试一次，若每次都打会 100 行/秒刷爆 BLE 环形缓冲，
 *         所以只在"失败点变化"时打一行；初始化成功后清空记录。
 */
static void led_voice_init_report(uint8_t step, int err_code)
{
#if USER_DEBUG_CONSOLE_ENABLE
    if ((led_voice_init_log_step != step) || (led_voice_init_log_code != err_code)) {
        led_voice_init_log_step = step;
        led_voice_init_log_code = err_code;
        ble_debug_printf("[led] voice init fail step=%u err=%d, will retry\n",
                         (unsigned)step, err_code);
    }
#else
    (void)step;
    (void)err_code;
#endif
}

/**
 * @brief  初始化失败的收尾：按打开顺序的逆序拆掉已经开好的部分
 * @param  step             失败在第几步（仅用于日志）
 * @param  err_code         该步的原始返回值
 * @param  is_handler_added 1 = PCM 回调已经注册过（要先删回调再关通道）
 * @note   调用前 mic 一定已经 open 成功（第 1 步失败不走本函数）；
 *         SDK 没有 audio_adc_mic_stop()，close() 内部会停采样。
 *         led_voice_is_inited 保持 0，让 10ms 节拍下次继续重试。
 */
static void led_voice_init_abort(uint8_t step, int err_code, uint8_t is_handler_added)
{
    if (is_handler_added != 0u) {
        audio_adc_del_output_handler(&adc_hdl, &led_voice_adc_output);
    }
    (void)audio_adc_mic_close(&led_voice_mic);
    led_voice_init_report(step, err_code);
}

/**
 * @brief  G 版芯片 + 外部偏置 + 非省电容时的补充配置
 * @note   照抄 cpu/br25/audio_enc/audio_adc_demo.c:86-91；
 *         必须在 mic_open 之后、启动采样之前调用，只动 ANA 寄存器。
 */
static void led_voice_adc_chip_config(void)
{
    if ((JL_SYSTEM->CHIP_ID & 0xF) >= 0x6) {
        if ((adc_data.mic_bias_inside == 0u) && (adc_data.mic_capless == 0u)) {
            JL_ANA->ADA_CON0 |= BIT(5);
            SFR(JL_ANA->ADA_CON0, 6, 5, 0);
        }
    }
}
#endif /* LED_VOICE_SOURCE_ADC */

int led_voice_init(void)
{
#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
    int err;
#endif

    if (led_voice_is_inited != 0u) {
        return LED_OK;
    }

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
    /*
     * 音频子系统还没起来（audio_adc_init 未执行）时不能动 adc_hdl，
     * 返回 NOT_READY，由 led_voice_handle() 在后面的节拍里重试。
     * 顺序依据：apps/soundbox/common/init.c 先 do_late_initcall()，
     * 之后才 audio_enc_init()（内部 audio_adc_init），所以本模块
     * 在 late_initcall 阶段一定还拿不到可用的 adc_hdl。
     * 这是"等就绪"，不是失败，所以不打日志，否则每个节拍都要刷一行。
     */
    if (adc_hdl.state == 0u) {
        return LED_ERR_NOT_READY;
    }
#endif

    led_voice_beat_flag = 0u;
    led_voice_elapsed_ms = 0u;
    led_voice_level_sum = 0u;
    led_voice_level_count = 0u;
    led_voice_last_beat_ms = 0u;
    led_voice_music_on = 0u;
    led_voice_level_percent = 0u;

#if (LED_VOICE_SOURCE == LED_VOICE_SOURCE_ADC)
    led_voice_frame_energy = 0u;
    led_voice_frame_points = 0u;

    /* AUDIO_ADC_MIC_CH 与 SDK 自己的用法一致（audio_enc.c:589） */
    err = audio_adc_mic_open(&led_voice_mic, AUDIO_ADC_MIC_CH, &adc_hdl);
    if (err != 0) {
        /* 通道都没开起来：没有已开资源可收尾，只打一行日志等下次重试 */
        led_voice_init_report(LED_VOICE_INIT_STEP_OPEN, err);
        return LED_ERR_STATE;
    }

    led_voice_adc_chip_config();

    err = audio_adc_mic_set_sample_rate(&led_voice_mic, LED_VOICE_ADC_SAMPLE_RATE);
    if (err != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_SAMPLE_RATE, err, 0u);
        return LED_ERR_STATE;
    }

    err = audio_adc_mic_set_gain(&led_voice_mic, LED_VOICE_ADC_GAIN);
    if (err != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_GAIN, err, 0u);
        return LED_ERR_STATE;
    }

    /* 第四个参数单位是字节：160 点 × 2 字节 */
    err = audio_adc_mic_set_buffs(&led_voice_mic, led_voice_adc_buffer,
                                 (uint16_t)(LED_VOICE_ADC_POINTS * 2u),
                                 LED_VOICE_ADC_BUF_NUM);
    if (err != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_BUFFS, err, 0u);
        return LED_ERR_STATE;
    }

    led_voice_adc_output.handler = led_voice_adc_callback;
    led_voice_adc_output.priv = &adc_hdl;
    audio_adc_add_output_handler(&adc_hdl, &led_voice_adc_output); /* 返回 void，无返回值可查 */

    err = audio_adc_mic_start(&led_voice_mic);
    if (err != 0) {
        /* 已经注册过回调，收尾时要先删回调 */
        led_voice_init_abort(LED_VOICE_INIT_STEP_START, err, 1u);
        return LED_ERR_STATE;
    }
#endif

#if USER_DEBUG_CONSOLE_ENABLE
    /* 成功一次就把"上次失败"的记录清掉，将来真失败还能再打一行 */
    led_voice_init_log_step = 0u;
    led_voice_init_log_code = 0;
#endif
    led_voice_is_inited = 1u;
    return LED_OK;
}

void led_voice_set_sensitivity(uint8_t percent_0_100)
{
    led_voice_sensitivity =
        (percent_0_100 > 100u) ? (uint8_t)100u : percent_0_100;
}

void led_voice_handle(void)
{
    uint32_t rms = 0u;
    uint32_t average;
    uint32_t ratio;
    uint8_t level;

    /* 音频子系统可能比本模块晚就绪：没初始化成功就每拍重试一次 */
    if (led_voice_is_inited == 0u) {
        if (led_voice_init() != LED_OK) {
            return;
        }
    }

    led_voice_elapsed_ms += 10u;

    /*
     * 能量两段式衰减（快落后慢落）：必须放在所有早退之前 ——
     * ADC 停采时这段也要继续走，否则能量会一直顶在满档。
     */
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

    /*
     * 先判"没拍超时"，再去看有没有新 PCM 帧。
     * 必须放在早退之前：ADC 停采或初始化失败时 read_rms() 永远返回 0，
     * 如果超时判断在其后面就永远走不到，music_on 会一直停在 1。
     * 注意：这个标志现在只用于日志，场景轮播不再看它。
     */
    if ((led_voice_music_on != 0u) &&
        ((led_voice_elapsed_ms - led_voice_last_beat_ms) >=
         LED_VOICE_MUSIC_HOLD_MS)) {
        led_voice_music_on = 0u;
    }

    if (led_voice_read_rms(&rms) == 0u) {
        /* 没有新帧：按静音累计（ADC 停采时能量也必须能归零） */
        led_voice_silence_ms = (led_voice_silence_ms < LED_VOICE_SILENCE_MS)
                               ? (uint16_t)(led_voice_silence_ms + 10u)
                               : led_voice_silence_ms;
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
        return; /* 统计和判拍都不动（超时与衰减上面已经走过） */
    }

    /* 静音硬门：连续 LED_VOICE_SILENCE_MS 都低于门限 → 能量清零（钳位，不丢数据） */
    if (rms < LED_VOICE_SILENCE_RMS) {
        led_voice_silence_ms = (led_voice_silence_ms < LED_VOICE_SILENCE_MS)
                               ? (uint16_t)(led_voice_silence_ms + 10u)
                               : led_voice_silence_ms;
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
    } else {
        led_voice_silence_ms = 0u;
    }

    /* 强度归一化（0 ~ 100） */
    level = (uint8_t)((rms * 100u) / LED_VOICE_LEVEL_FULL_SCALE);
    led_voice_level_percent = (level > 100u) ? (uint8_t)100u : level;

    /* 长期平均：预热期内累计平均，之后转为滑动平均（不看绝对门限） */
    if (led_voice_level_count < LED_VOICE_WARMUP_COUNT) {
        led_voice_level_count++;
        led_voice_level_sum += rms;
        average = led_voice_level_sum / led_voice_level_count;
    } else {
        led_voice_level_sum -= led_voice_level_sum / LED_VOICE_WARMUP_COUNT;
        led_voice_level_sum += rms;
        average = led_voice_level_sum / LED_VOICE_WARMUP_COUNT;
    }

    /*
     * 判拍要同时满足两个条件：
     *   1) rms 不低于绝对噪声底 LED_VOICE_MIN_RMS —— 底噪的相对起伏经常超过平均值，
     *      只靠相对门限会把底噪一直判成"有音乐"；
     *   2) rms > avg × ratio —— 相对门限，负责"比平时响"。
     * ratio 由 LED_VOICE_BEAT_RATIO（1.6 倍）按灵敏度微调：
     *   灵敏度 100 → 1.00×RATIO（最好触发），0 → 1.25×RATIO（最难触发），
     *   默认 85 约 1.04×RATIO ≈ 1.66 倍。
     */
    /* 给现场调门限用：留下这一帧的原始值与长期平均 */
    led_voice_last_rms_value = (uint16_t)((rms > 0xFFFFu) ? 0xFFFFu : rms);
    led_voice_last_avg_value = (uint16_t)((average > 0xFFFFu) ? 0xFFFFu : average);

    ratio = (uint32_t)LED_VOICE_BEAT_RATIO *
            (uint32_t)(125u - (led_voice_sensitivity / 4u)) / 100u;

    if ((rms >= LED_VOICE_MIN_RMS) && (average != 0u) &&
        (((uint32_t)rms * 100u) > ((uint32_t)average * ratio))) {
        /* 去抖：连续 LED_VOICE_BEAT_STREAK 帧都满足才算真的响 */
        if (led_voice_beat_streak < LED_VOICE_BEAT_STREAK) {
            led_voice_beat_streak++;
        }
    } else {
        led_voice_beat_streak = 0u;
    }

    /*
     * 不应期：距上一拍不足 LED_VOICE_BEAT_REFRACTORY_MS 就忽略。
     * 一个鼓点的能量会持续几十毫秒，不去抖会被连判好几拍，
     * 能量一直顶在满档、画面没有"打完再落"的呼吸感。
     */
    if ((led_voice_beat_streak >= LED_VOICE_BEAT_STREAK) &&
        ((led_voice_elapsed_ms - led_voice_last_beat_ms) >=
         LED_VOICE_BEAT_REFRACTORY_MS)) {
        led_voice_beat_flag = 1u;
        led_voice_last_beat_ms = led_voice_elapsed_ms;
        led_voice_music_on = 1u; /* 上电后第一拍之前一律算"没音乐" */
        led_voice_energy = LED_VOICE_ENERGY_MAX;
    }
}

uint8_t led_voice_is_music(void)
{
    return led_voice_music_on;
}

uint8_t led_voice_level_0_100(void)
{
    return led_voice_level_percent;
}

uint16_t led_voice_last_rms(void)
{
    return led_voice_last_rms_value;
}

uint16_t led_voice_last_avg(void)
{
    return led_voice_last_avg_value;
}

uint16_t led_voice_get_energy(void)
{
    return led_voice_energy;
}

uint8_t get_sound_triggered_by_colorful_lights(void)
{
    uint8_t result = led_voice_beat_flag;

    led_voice_beat_flag = 0u;
    return result;
}
