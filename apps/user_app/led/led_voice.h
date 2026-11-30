/**
 * @file    led_voice.h
 * @brief   声控判拍：双频段（低频 + 中高频残差）+ 噪声门 + AGC（WLED/FastLED 思路）
 * @depend  <stdint.h>、led_status.h
 *
 * 取样：音频 ADC 采 MIC（PA1/U1.16 的专用 MIC 输入）→ 160 点 PCM/10ms。
 * 判据（不再用全频段 RMS：RMS 会被噪声拖着走，平均一直在"追噪声"）：
 *   1) 一次遍历算两路：env_low = |低通(ac)|（≈150Hz）、env_high = |ac - 低通(ac)|
 *      —— 低频抓敲击/鼓点，中高频抓响指/拍手/金属碰撞；
 *   2) 两路各自独立的噪声门 floor（带迟滞，防"噪声追逐"）与 AGC 峰值；
 *   3) 任一路 env ≥ max(floor×2, agc×灵敏系数, 绝对下限) 且 lvl ≥ 门限、
 *      距上一拍 ≥100ms → 判一拍；
 *      能量 energy = max(lvl_low, lvl_high) × 10（上限 1000），之后两段式衰减。
 * 本头也被第三方库（ws2812fx_effect.c / ws2812fx2.c）包含，两个符号必须在这里定义：
 *   LED_FULL_BRIGHTNESS                    —— 动画按满亮度运算
 *   get_sound_triggered_by_colorful_lights —— 声控拍标志（实现在 led_voice.c）
 */

#ifndef __LED_VOICE_H__
#define __LED_VOICE_H__

#include <stdint.h>
#include "led_status.h"

/**
 * @brief  初始化（惰性调用；音频子系统没起来时返回 NOT_READY，由节拍重试）
 */
int led_voice_init(void);

/**
 * @brief  10ms 节拍：取一帧双频段包络 → 更新噪声门/AGC → 判拍 → 更新能量
 */
void led_voice_handle(void);

/**
 * @brief  设置灵敏度（只影响"AGC 峰值的多少比例算一拍"，0~100，越大越灵敏）
 */
void led_voice_set_sensitivity(uint8_t percent_0_100);

/** @brief 当前是否判定为"有音乐"（仅日志用） */
uint8_t led_voice_is_music(void);

/** @brief 归一化音量 0 ~ 100（取两路较大者） */
uint8_t led_voice_level_0_100(void);

/** @brief 低频路 / 中高频路各自的归一化音量 0 ~ 100 */
uint8_t led_voice_level_low(void);
uint8_t led_voice_level_high(void);

/**
 * @brief  能量增益 0 ~ LED_VOICE_ENERGY_MAX（判一拍置位，之后两段式衰减）
 * @note   这是"音乐 → 画面速度"的唯一通道：灯效层只读它调制速度，不切场景。
 */
uint16_t led_voice_get_energy(void);

/** @brief 最近一次判拍由哪一路触发：0 = 低频，1 = 中高频（仅日志用） */
uint8_t led_voice_last_band(void);

/** 最近一拍由哪个频段触发："low" / "high" / "both"（只用于日志） */
const char *led_voice_last_band_name(void);

/** @brief 最近一拍的各路数值（只读，供日志） */
uint32_t led_voice_last_env_low(void);
uint32_t led_voice_last_env_high(void);
uint32_t led_voice_last_peak(void);
uint32_t led_voice_last_floor_low(void);
uint32_t led_voice_last_floor_high(void);
uint32_t led_voice_last_agc_low(void);
uint32_t led_voice_last_agc_high(void);

/**
 * @brief  取一次"这一拍有声音"的标志（读后即清）
 * @note   库里七彩灯声控效果（colorful_lights_sound_*）直接调用本函数，名字不要改。
 */
uint8_t get_sound_triggered_by_colorful_lights(void);

#endif /* __LED_VOICE_H__ */
