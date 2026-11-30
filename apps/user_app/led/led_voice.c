/**
 * @file    led_voice.c
 * @brief   声控取样（音频 ADC / PCM → RMS）与判拍（相对百分比 + EMA）
 * @depend  asm/includes.h、system/includes.h、media/includes.h、audio_config.h、
 *          led_voice.h、user_config.h、ble_debug.h
 *
 * 取样：audio_adc_mic_open()（同时给 MIC 前端上电）→ set_sample_rate(16k) →
 *       set_gain → set_buffs(160 点 × 2 缓冲) → add_output_handler → mic_start。
 *       U1.16/PA1 是音频 ADC 的专用 MIC 输入（走内部偏置网络），
 *       普通 AD 通道采不到交流信号（实测读到的只是偏置），所以必须走这条路。
 *
 * 判据（相对百分比 + EMA，参考工程 AV6000C 的思路，没有绝对门限）：
 *   avg = 长期平均 rms（升 1/8、降 1/64，自愈式跟踪底噪）
 *   p   = (rms - avg) * 100 / rms      仅当 rms > avg 时为正
 *   p ≥ beat_percent（灵敏度映射 30% ~ 6%）→ 判一拍
 *   energy = p × LED_VOICE_ENERGY_PER_PERCENT（上限满档），随后两段式衰减。
 *
 * rms 口径：每点先右移 8 位再平方求和，取值 0 ~ 2048
 *           （静音实测 14~67，敲 MIC 实测到 660）。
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

/* ============================ 1. 静态状态 ============================ */

static struct audio_adc_output_hdl led_voice_adc_output;
static struct adc_mic_ch led_voice_mic;
/** PCM 缓冲：160 点 × 2 缓冲 */
static int16_t led_voice_adc_buffer[LED_VOICE_ADC_POINTS * LED_VOICE_ADC_BUF_NUM];

/** 本帧平方和（每点先右移 8 位，避免 int32 溢出），由回调写、节拍读 */
static volatile uint32_t led_voice_frame_energy;
/** 本帧点数，0 表示还没收到帧 */
static volatile uint16_t led_voice_frame_points;

/** 这一拍是否判到声音（读后即清） */
static volatile uint8_t led_voice_beat_flag;
/** 软件毫秒计数（每拍 +10） */
static uint32_t led_voice_elapsed_ms;
/** 长期平均 rms（标准 EMA，快攻慢放，只用于显示/门限参考） */
static uint32_t led_voice_avg_rms;
/**
 * 慢速平均 rms：上升 /32（约 300ms）、下降 /64（约 600ms），**判拍用这个**。
 * 判拍用慢平均，连续快敲时第二、三下才能"跳出来"（用快平均会被它自己拉平而漏判）。
 */
static uint32_t led_voice_avg_slow;
/** 最后一次判到拍的时刻 */
static uint32_t led_voice_last_beat_ms;
/** 是否判定为有音乐（只用于日志） */
static uint8_t led_voice_music_on;
/** 当前强度 0 ~ 100 */
static uint8_t led_voice_level_percent;
/** 最近一帧的 rms / 快平均 / 判拍用的慢平均 / 相对百分比（只读，供现场调门限） */
static uint16_t led_voice_last_rms_value;
static uint16_t led_voice_last_avg_value;
static uint16_t led_voice_last_avg_slow_value;
static uint16_t led_voice_last_percent_value;
/** 上次清零以来的最大 rms（判断"偶发尖峰被 1 秒采样点错过"） */
static uint16_t led_voice_rms_max;
/** 上次清零以来的最大相对百分比 p（心跳 p 只是采样那一瞬，看不出触发） */
static uint16_t led_voice_percent_max;
/** 连续满足判拍条件的帧数（去抖） */
static uint8_t led_voice_beat_streak;
/** 能量增益 0 ~ LED_VOICE_ENERGY_MAX */
static uint16_t led_voice_energy;
/** 连续静音的累计毫秒 */
static uint16_t led_voice_silence_ms;
/** 连续 rms == 0 的拍数（采样自愈用） */
static uint16_t led_voice_zero_frames;
/** 连续重开次数（成功一次清零） */
static uint8_t led_voice_reopen_retry;
/** 灵敏度 0 ~ 100 */
static uint8_t led_voice_sensitivity = LED_DEFAULT_SENSITIVITY;
/** 灵敏度映射出来的判拍门限（百分比） */
static uint16_t led_voice_beat_percent_cache;
/** 是否已初始化 */
static uint8_t led_voice_is_inited;

#if USER_DEBUG_CONSOLE_ENABLE
/** 上一次初始化失败打日志的 (步骤, 错误码)：同一失败连续重试只打一行 */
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

/**
 * @brief  整数平方根（逐位逼近，无浮点）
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

/**
 * @brief  把 0~100 的灵敏度映射成"相对超出百分比"门限
 * @note   只在灵敏度变化时算一次，10ms 判拍循环里只做比较。
 */
static void led_voice_update_thresholds(void)
{
    uint32_t s = (uint32_t)led_voice_sensitivity;

    /* 灵敏度 0 → 30%，100 → 6%：越大越灵敏，要求的相对超出越小 */
    led_voice_beat_percent_cache =
        (uint16_t)(LED_VOICE_BEAT_PERCENT_AT_0 -
                   (LED_VOICE_BEAT_PERCENT_AT_0 - LED_VOICE_BEAT_PERCENT_AT_100) * s / 100u);
}

/* ============================ 3. 采样 ============================ */

/**
 * @brief  PCM 回调：把一帧的平方和累加出来（在音频 ADC 中断上下文执行）
 * @note   只做乘加，不算除法、不打印、不阻塞；结果由 10ms 节拍取走。
 */
static void led_voice_adc_callback(void *priv, int16_t *data, int len)
{
    int32_t sum = 0;
    int32_t dc;
    uint32_t acc = 0;
    int points;
    int index;

    (void)priv;
    if ((data == 0) || (len <= 0)) {
        return;
    }
    points = len / 2;

#if USER_DEBUG_UART_ENABLE
    /*
     * 一次性诊断：只打前 2 帧的原始 PCM，用来判断信号到底有没有进到 ADC。
     *   全是 0                → PCM 帧没进来（采样没跑）
     *   全是 ±30000 附近      → 输入饱和（直流偏置不对）
     *   0 附近小幅抖动 ±10~50 → 信号太弱（增益/偏置问题）
     *   敲击时能到 ±1000 以上 → 采样正常，只是判拍门限问题
     */
    {
        static uint8_t dbg_pcm_cnt;

        if ((dbg_pcm_cnt < 2u) && (points >= 8)) {
            dbg_pcm_cnt++;
            printf("[voice] pcm[0..7]: %d %d %d %d %d %d %d %d\n",
                   (int)data[0], (int)data[1], (int)data[2], (int)data[3],
                   (int)data[4], (int)data[5], (int)data[6], (int)data[7]);
        }
    }
#endif

    /*
     * 1. 先求这一帧的直流偏置。
     *    现场 PCM 的波形中心在 -450 左右（MIC 偏置），如果不扣掉，
     *    直流项会一直贡献 rms ≈ 10~13，把动态范围吃掉，p 几乎永远算不出来。
     */
    for (index = 0; index < points; index++) {
        sum += (int32_t)data[index];
    }
    dc = sum / points;

    /*
     * 2. 再算交流 RMS：**不右移**，直接用原始交流幅度。
     *    交流分量本来只有几十~几千，右移 8 位等于把信息丢掉（现场 rms 只剩 11~13，
     *    稍有点噪声就淹没）。量纲因此变成"原始 ADC 幅度"，配套宏见 user_config.h。
     */
    for (index = 0; index < points; index++) {
        int32_t ac = (int32_t)data[index] - dc;

        acc += (uint32_t)((ac * ac) >> LED_VOICE_ACC_SHIFT);
    }
    led_voice_frame_energy = acc;
    led_voice_frame_points = (uint16_t)points;
}

/**
 * @brief  取本帧的 rms
 * @param  rms_out 输出**原始交流 RMS**（量纲 = ADC 幅度：静音几十，敲 MIC 几百~几千）
 * @return 1 有新的 PCM 帧；0 本拍还没收到帧
 * @note   回调里已经扣掉直流、且不再右移，所以这里直接开方即可。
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

    *rms_out = led_voice_isqrt(energy / points) << LED_VOICE_ACC_SHIFT_HALF;
    return 1u;
}

/* ============================ 4. 初始化 ============================ */

/**
 * @brief  打一行初始化失败日志（同一 (步骤, 错误码) 连续重试只打一次）
 */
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

/**
 * @brief  初始化失败的收尾：按打开顺序的逆序拆掉已经开好的部分
 */
static void led_voice_init_abort(uint8_t step, int err_code, uint8_t is_handler_added)
{
    if (is_handler_added != 0u) {
        audio_adc_del_output_handler(&adc_hdl, &led_voice_adc_output);
    }
    (void)audio_adc_mic_close(&led_voice_mic);
    led_voice_init_report(step, err_code);
}

#if 0
/**
 * @brief  G 版芯片 + 外部偏置 + 非省电容时的补充配置
 * @note   照抄 cpu/br25/audio_enc/audio_adc_demo.c:86-91。
 *
 * 现场实测：加上这段"G 版外部偏置补充配置"后，MIC 的 rms 从静音 14~67 / 敲击 660
 * 掉到长期 3~9（敲击无反应），通道能开、增益也设成功，说明信号在前级就被压掉了。
 * 判断 SFR(ADA_CON0, 6, 5, 0)（清 bit6~10）把模拟增益清掉了 —— 这几位的含义
 * 在 SDK 里没有文档。**先禁用**，等确认增益档位含义再决定是否恢复。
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
#endif /* 0：见上面的现场结论 */

int led_voice_init(void)
{
    int err;
    int open_ret;
    int gain_ret;

    if (led_voice_is_inited != 0u) {
        return LED_OK;
    }

    /*
     * 音频子系统还没起来（audio_adc_init 未执行）时不能动 adc_hdl，
     * 返回 NOT_READY，由 led_voice_handle() 在后面的节拍里重试。
     * 这是"等就绪"，不是失败，所以不打日志。
     */
    if (adc_hdl.state == 0u) {
        return LED_ERR_NOT_READY;
    }

    led_voice_beat_flag = 0u;
    led_voice_elapsed_ms = 0u;
    led_voice_avg_rms = 0u;
    led_voice_last_beat_ms = 0u;
    led_voice_music_on = 0u;
    led_voice_level_percent = 0u;
    led_voice_energy = 0u;
    led_voice_beat_streak = 0u;
    led_voice_silence_ms = 0u;
    led_voice_zero_frames = 0u;
    led_voice_rms_max = 0u;
    led_voice_percent_max = 0u;
    led_voice_frame_energy = 0u;
    led_voice_frame_points = 0u;

    /* AUDIO_ADC_MIC_CH 与 SDK 自己的用法一致（audio_enc.c:589） */
    open_ret = audio_adc_mic_open(&led_voice_mic, AUDIO_ADC_MIC_CH, &adc_hdl);
    if (open_ret != 0) {
        USER_BOOT_LOG("voice mic open=%d", open_ret);
        led_voice_init_report(LED_VOICE_INIT_STEP_OPEN, open_ret);
        return LED_ERR_STATE;
    }

    /*
     * 注意：led_voice_adc_chip_config() 已用 #if 0 禁用（现场实测它会把 MIC 前级
     * 信号压到个位数），这里不再调用。
     */

    err = audio_adc_mic_set_sample_rate(&led_voice_mic, LED_VOICE_ADC_SAMPLE_RATE);
    if (err != 0) {
        USER_BOOT_LOG("voice mic rate=%d", err);
        led_voice_init_abort(LED_VOICE_INIT_STEP_SAMPLE_RATE, err, 0u);
        return LED_ERR_STATE;
    }

    gain_ret = audio_adc_mic_set_gain(&led_voice_mic, LED_VOICE_ADC_GAIN);
#if (LED_VOICE_ADC_GAIN_EXTRA != 0)
    /*
     * 现场如果 rms 仍偏小，把 LED_VOICE_ADC_GAIN_EXTRA 改成 +2 / +4 再试一版：
     * 这里在基础增益之后再设一次，等于把增益档位往上抬。
     */
    {
        int extra_ret = audio_adc_mic_set_gain(&led_voice_mic,
                                               (uint8_t)(LED_VOICE_ADC_GAIN +
                                                         LED_VOICE_ADC_GAIN_EXTRA));

        USER_BOOT_LOG("voice mic gain_extra=%d ret=%d", (int)LED_VOICE_ADC_GAIN_EXTRA,
                      extra_ret);
    }
#endif
    /* 增益合法范围 SDK 没有文档：返回值一定打出来，避免"静默失败、完全没声控" */
    USER_BOOT_LOG("voice mic open=%d gain=%d (gain_cfg=%d)",
                  open_ret, gain_ret, (int)LED_VOICE_ADC_GAIN);
    if (gain_ret != 0) {
        led_voice_init_abort(LED_VOICE_INIT_STEP_GAIN, gain_ret, 0u);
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

    led_voice_update_thresholds();
    return LED_OK;
}

/**
 * @brief  采样自愈：关掉 MIC 通道并标记未初始化，下一拍由惰性初始化重开
 * @note   现场出现过"上电几次后越来越差"，怀疑 BT 起来后抢占音频通路导致 PCM 停采：
 *         连续 2 秒 rms 恒为 0 就重开一次；连续重开 LED_VOICE_REOPEN_MAX_RETRY 次
 *         仍救不回来就放弃（避免每 2 秒关开一次的死循环）。
 */
static void led_voice_reopen_mic(void)
{
    if (led_voice_reopen_retry >= LED_VOICE_REOPEN_MAX_RETRY) {
        return;
    }
    led_voice_reopen_retry++;

    audio_adc_del_output_handler(&adc_hdl, &led_voice_adc_output);
    (void)audio_adc_mic_close(&led_voice_mic);

    led_voice_avg_rms = 0u;
    led_voice_zero_frames = 0u;
    led_voice_is_inited = 0u; /* 下一拍 led_voice_handle() 里会重开 */
}

/* ============================ 5. 节拍 ============================ */

void led_voice_handle(void)
{
    uint32_t rms = 0u;
    uint16_t percent = 0u;
    uint8_t level;

    /* 音频子系统可能比本模块晚就绪：没初始化成功就每拍重试一次 */
    if (led_voice_is_inited == 0u) {
        if (led_voice_init() != LED_OK) {
            return;
        }
    }

    led_voice_elapsed_ms += 10u;

    /*
     * 能量两段式衰减（快落后慢落）：必须放在所有早退之前，
     * 否则采样异常时能量会一直顶在满档。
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

    /* 久未判拍就认为"没音乐"（只影响日志） */
    if ((led_voice_music_on != 0u) &&
        ((led_voice_elapsed_ms - led_voice_last_beat_ms) >= LED_VOICE_MUSIC_HOLD_MS)) {
        led_voice_music_on = 0u;
    }

    if (led_voice_read_rms(&rms) == 0u) {
        /* 没有新帧：按静音累计（ADC 停采时能量也必须能归零） */
        if (led_voice_silence_ms < LED_VOICE_SILENCE_MS) {
            led_voice_silence_ms = (uint16_t)(led_voice_silence_ms + 10u);
        }
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
        return; /* 统计和判拍都不动（超时与衰减上面已经走过） */
    }

    /* 采样自愈：连续 200 拍 rms 恒为 0 → 关掉重开一次 */
    if (rms == 0u) {
        if (led_voice_zero_frames < LED_VOICE_ZERO_FRAMES_MAX) {
            led_voice_zero_frames++;
        }
        if (led_voice_zero_frames >= LED_VOICE_ZERO_FRAMES_MAX) {
            led_voice_reopen_mic();
            return;
        }
    } else {
        led_voice_zero_frames = 0u;
    }

    /* 静音硬门：连续 LED_VOICE_SILENCE_MS 都低于地板 → 能量清零（钳位，不丢数据） */
    if (rms < LED_VOICE_SILENCE_RMS) {
        if (led_voice_silence_ms < LED_VOICE_SILENCE_MS) {
            led_voice_silence_ms = (uint16_t)(led_voice_silence_ms + 10u);
        }
        if (led_voice_silence_ms >= LED_VOICE_SILENCE_MS) {
            led_voice_energy = 0u;
        }
    } else {
        led_voice_silence_ms = 0u;
    }

    /* 强度归一化（0 ~ 100） */
    level = (uint8_t)((rms * 100u) / LED_VOICE_LEVEL_FULL_SCALE);
    led_voice_level_percent = (level > 100u) ? (uint8_t)100u : level;

    /*
     * 长期平均：标准 EMA（快攻慢放）
     *   上升按 1/8 跟进（约 80ms），下降按 1/64 回落（约 640ms），
     *   自愈式跟踪底噪，不会像 sum/N 那样因整数截断缓慢漂移。
     */
    if (led_voice_avg_rms == 0u) {
        led_voice_avg_rms = rms; /* 第一帧直接对齐，避免从 0 慢慢爬 */
    } else if (rms > led_voice_avg_rms) {
        led_voice_avg_rms += (rms - led_voice_avg_rms) / 8u;
    } else {
        led_voice_avg_rms -= (led_voice_avg_rms - rms) / 64u;
    }

    /*
     * 慢速平均（判拍专用）：上升 /32（约 300ms）、下降 /64（约 600ms）。
     * 用慢平均当门限基准，连续快敲时每一下都还能"跳出来"；
     * 若用上面那个快平均（80ms 就跟上），第二、三下只比当前平均高一点，会漏判。
     */
    if (led_voice_avg_slow == 0u) {
        led_voice_avg_slow = rms;
    } else if (rms > led_voice_avg_slow) {
        led_voice_avg_slow += (rms - led_voice_avg_slow) / 32u;
    } else {
        led_voice_avg_slow -= (led_voice_avg_slow - rms) / 64u;
    }

    /*
     * 相对百分比：p = (rms - avg_slow) * 100 / rms，只在 rms > avg_slow 时为正。
     * **门限基准用慢速平均**（见上面的 avg_slow）：连续快敲时每一下都能跳出来。
     * 另外要求 rms 不低于静音地板，防止完全无声时把底噪抖动算成大百分比。
     */
    if ((rms >= LED_VOICE_SILENCE_RMS) && (rms > led_voice_avg_slow)) {
        percent = (uint16_t)(((rms - led_voice_avg_slow) * 100u) / rms);
    }

    /* 给现场调门限用（avg = 快平均，avgslow = 判拍用的慢平均） */
    led_voice_last_rms_value = (uint16_t)((rms > 0xFFFFu) ? 0xFFFFu : rms);
    led_voice_last_avg_value =
        (uint16_t)((led_voice_avg_rms > 0xFFFFu) ? 0xFFFFu : led_voice_avg_rms);
    led_voice_last_avg_slow_value =
        (uint16_t)((led_voice_avg_slow > 0xFFFFu) ? 0xFFFFu : led_voice_avg_slow);
    led_voice_last_percent_value = percent;

    /* 记录"这一秒内的最大 rms"：敲击只有一瞬间时，光看 1 秒采样点会漏掉 */
    if (led_voice_last_rms_value > led_voice_rms_max) {
        led_voice_rms_max = led_voice_last_rms_value;
    }
    /* 同样记录"这一秒内的最大 p"：心跳里的 p 只是采样那一瞬 */
    if (percent > led_voice_percent_max) {
        led_voice_percent_max = percent;
    }

    if (percent >= led_voice_beat_percent_cache) {
        if (led_voice_beat_streak < LED_VOICE_BEAT_STREAK) {
            led_voice_beat_streak++;
        }
    } else {
        led_voice_beat_streak = 0u;
    }

    /*
     * 不应期：距上一拍不足 LED_VOICE_BEAT_REFRACTORY_MS 就忽略，
     * 一个鼓点的能量会持续几十毫秒，不去抖会被连判好几拍。
     */
    if ((led_voice_beat_streak >= LED_VOICE_BEAT_STREAK) &&
        ((led_voice_elapsed_ms - led_voice_last_beat_ms) >=
         LED_VOICE_BEAT_REFRACTORY_MS)) {
        uint32_t mapped = (uint32_t)percent * LED_VOICE_ENERGY_PER_PERCENT;

        led_voice_beat_flag = 1u;
        led_voice_last_beat_ms = led_voice_elapsed_ms;
        led_voice_music_on = 1u;
        led_voice_energy = (uint16_t)((mapped > LED_VOICE_ENERGY_MAX)
                                      ? LED_VOICE_ENERGY_MAX : mapped);
    }
}

/* ============================ 6. 对外接口 ============================ */

void led_voice_set_sensitivity(uint8_t percent_0_100)
{
    led_voice_sensitivity =
        (percent_0_100 > 100u) ? (uint8_t)100u : percent_0_100;
    led_voice_update_thresholds();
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

uint16_t led_voice_last_rms_max(void)
{
    return led_voice_rms_max;
}

void led_voice_reset_rms_max(void)
{
    led_voice_rms_max = 0u;
}

uint16_t led_voice_last_percent_max(void)
{
    return led_voice_percent_max;
}

void led_voice_reset_percent_max(void)
{
    led_voice_percent_max = 0u;
}

uint16_t led_voice_last_avg(void)
{
    return led_voice_last_avg_value;
}

uint16_t led_voice_last_avg_slow(void)
{
    return led_voice_last_avg_slow_value;
}

uint16_t led_voice_last_percent(void)
{
    return led_voice_last_percent_value;
}

uint16_t led_voice_beat_percent(void)
{
    return led_voice_beat_percent_cache;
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
