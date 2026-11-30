/**
 * @file    led_voice.h
 * @brief   声控采样：从 MIC 拿 PCM，算能量、判"有没有音乐 / 有没有拍"
 * @depend  <stdint.h>、led_status.h
 *
 * 16 脚 PA1 是 U1 的 MIC 输入（LADC），板上 MIC 由 VDDIO 经 R2 外部偏置、
 * C7 隔直后进 PA1，所以只有音频 ADC 打开时 PA1 才有共模工作点，
 * 不能用 SAR ADC 去读（读到的是浮空电平）。
 *
 * 取样源二选一（user_config.h 的 LED_VOICE_SOURCE）：
 *   ADC    音频 ADC 采 MIC → 160 点 PCM → 本模块算 rms（本产品用这个）
 *   ENERGY audio_dac_energy_get()（本机放音能量，本产品不放音，不可用）
 *
 * 判据（参考工程 AV6000C 的"相对百分比"，没有绝对门限）：
 *   p = (rms - 长期平均) * 100 / rms      仅当 rms > 平均时为正
 *   p ≥ beat_percent（由灵敏度映射，默认灵敏度 85 → 10%）→ 这一拍有声音
 *   另外保留一个很低的静音地板 LED_VOICE_SILENCE_RMS（40）以及
 *   LED_VOICE_BEAT_REFRACTORY_MS（60ms）不应期、LED_VOICE_BEAT_STREAK 去抖。
 *   判到拍时能量 = p × LED_VOICE_ENERGY_PER_PERCENT（上限满档），越响越亮越快。
 */

#ifndef __LED_VOICE_H__
#define __LED_VOICE_H__

#include <stdint.h>
#include "led_status.h"

/**
 * @brief  初始化取样源（ADC 方式会打开 MIC 通道并启动采样）
 * @return LED_OK 成功；LED_ERR_NOT_READY 音频子系统还没就绪；
 *         LED_ERR_STATE 某一步失败（open / sample_rate / gain / set_buffs / start）
 * @note   必须在 10ms 节拍启动前至少调用一次。
 *         音频子系统（audio_adc_init）在 late_initcall 之后才初始化，
 *         所以这里允许失败：led_voice_handle() 每拍会重试，直到成功为止。
 *         任一步失败都会按逆序收尾（删回调 → 关通道）并保持"未初始化"，
 *         同时经 BLE 打一行带步骤号和 SDK 错误码的日志。
 */
int led_voice_init(void);

/**
 * @brief  10ms 节拍：取一次能量、更新统计、判拍、判有无音乐
 * @note   只在 user_main 的 led_app 线程里调用；降级模式下由 10ms 系统定时器调用，
 *         两种情况都只有一个调用者。
 */
void led_voice_handle(void);

/**
 * @brief  设置声控灵敏度
 * @param  percent_0_100 0 ~ 100，越大越容易触发
 */
void led_voice_set_sensitivity(uint8_t percent_0_100);

/**
 * @brief  当前是否判定为"有音乐"
 * @return 1 有音乐；0 无音乐（静音超过 LED_VOICE_MUSIC_HOLD_MS）
 */
uint8_t led_voice_is_music(void);

/**
 * @brief  当前音乐强度
 * @return 0 ~ 100（rms 归一到 LED_VOICE_LEVEL_FULL_SCALE）
 */
uint8_t led_voice_level_0_100(void);

/**
 * @brief  最近一帧的 rms 原始值（0 ~ 2048 量纲；静音 14~67，敲 MIC 约 660）
 * @note   只读，给现场调灵敏度用；没数据时保持上一次的值。
 */
uint16_t led_voice_last_rms(void);

/**
 * @brief  上次清零以来的最大 rms（用来发现"1 秒采样点错过的偶发尖峰"）
 */
uint16_t led_voice_last_rms_max(void);

/**
 * @brief  清零"最大 rms"（通常由心跳日志打完一行后调用，实现"每秒一个窗口"）
 */
void led_voice_reset_rms_max(void);

/**
 * @brief  上次清零以来的最大相对百分比 p（心跳里的 p 只是采样那一瞬）
 */
uint16_t led_voice_last_percent_max(void);

/**
 * @brief  清零"最大 p"（与 rmsmax 同步，每秒一个窗口）
 */
void led_voice_reset_percent_max(void);

/**
 * @brief  当前生效的判拍门限（相对超出百分比，由灵敏度映射而来）
 */
uint16_t led_voice_beat_percent(void);

/**
 * @brief  最近一帧的相对超出百分比 p = (rms-avg)*100/rms
 */
uint16_t led_voice_last_percent(void);

/**
 * @brief  当前长期平均的 rms（快平均，约 80ms 上升 / 640ms 回落；仅显示用）
 */
uint16_t led_voice_last_avg(void);

/**
 * @brief  判拍用的慢速平均 rms（约 300ms 上升 / 600ms 回落）
 * @note   判拍门限基准用的是这个，连续快敲时每一下都能跳出来。
 */
uint16_t led_voice_last_avg_slow(void);

/**
 * @brief  能量增益 0 ~ LED_VOICE_ENERGY_MAX
 * @note   判到一拍置满，之后每 10ms 线性衰减（约 LED_VOICE_DECAY_MS 归零）。
 *         这是"音乐 → 画面速度"的唯一通道：灯效层只读它来调制速度，
 *         不再根据"有没有音乐"切场景。
 */
uint16_t led_voice_get_energy(void);

/**
 * @brief  取一次"这一拍有声音"的标志（读后即清）
 * @return 1 有触发；0 无
 * @note   库里七彩灯声控效果（colorful_lights_sound_*）直接调用本函数，
 *         所以函数名沿用库的约定，不要改名。
 */
uint8_t get_sound_triggered_by_colorful_lights(void);
#endif /* __LED_VOICE_H__ */
