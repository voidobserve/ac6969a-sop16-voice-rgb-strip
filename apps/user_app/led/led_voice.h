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
 * 判据：滑窗平均 + 绝对噪声底 + 灵敏度百分比门限，
 *   同时满足下面两条才算"这一拍有声音"：
 *       rms ≥ LED_VOICE_MIN_RMS                     —— 绝对噪声底，滤掉安静房间的底噪起伏
 *       rms × 灵敏度 / 100 > 长期平均                —— 相对门限，"比平时响"
 *   灵敏度 100 最容易触发，0 永不触发。
 *   绝对门限只作用于判拍；平均值统计和 5 秒超时不受影响。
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
 * @brief  最近一帧的 rms 原始值（0 ~ 2048 量级）
 * @note   只读，给现场调 LED_VOICE_MIN_RMS / 灵敏度用；没数据时保持上一次的值。
 */
uint16_t led_voice_last_rms(void);

/**
 * @brief  当前长期平均的 rms（判拍的相对门限基准）
 */
uint16_t led_voice_last_avg(void);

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
