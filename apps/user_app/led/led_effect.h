/**
 * @file    led_effect.h
 * @brief   效果表：场景号 → WS2812FX 动画函数 + 颜色池 + 速度
 * @depend  WS2812FX.H（库）、led_status.h
 *
 * 本产品只做"整条带同色"，直接复用库里的 colorful_lights_* 系列。
 * 本头也被第三方库（ws2812fx_effect.c / ws2812fx2.c）包含，两个符号必须在这里定义：
 *   LED_FULL_BRIGHTNESS                    —— 动画按满亮度运算
 *   get_sound_triggered_by_colorful_lights —— 声控拍标志（实现在 led_voice.c）
 */

#ifndef __LED_EFFECT_H__
#define __LED_EFFECT_H__

#include <stdint.h>
#include "led_status.h"
#include "WS2812FX.H"

/** 动画一律按满亮度（255）运算，真实亮度在 led_driver 输出层缩放 */
#define LED_FULL_BRIGHTNESS 255

/**
 * 场景号：三个花样循环轮播，**没有"声控专属场景"**。
 * 音乐只通过能量调制这三个花样的速度（见 led_effect_set_energy）。
 */
typedef enum {
    LED_SCENE_BREATH_RAINBOW = 0, /**< 七彩呼吸（上电默认） */
    LED_SCENE_JUMP_RAINBOW,      /**< 七彩跳变 */
    LED_SCENE_FLASH_RAINBOW,     /**< 七彩暴闪 */
    LED_SCENE_NUM
} led_scene_t;

/**
 * @brief  把某个场景应用到段 0（一颗灯 = 一个像素）
 * @param  scene_id      0 ~ LED_SCENE_NUM-1
 * @param  speed_percent 0 ~ 100；百分比越大越快（表里把 0% 映射到较大的段速度值），
 *                       但效果内部的"段速度值"是越大越慢，换算见 led_effect.c 顶部说明
 * @return LED_OK 成功；LED_ERR_PARAM 场景号非法
 * @note   会重置段运行态，动画从头开始；只能在灯效节拍里调用。
 */
int led_effect_set_scene(uint8_t scene_id, uint8_t speed_percent);

/**
 * @brief  重新应用"当前场景"（库内少数内置效果会调它来重启动画）
 * @note   名字与签名必须和库里的调用点一致（ws2812fx_effect.c:2272 / 2328），
 *         实现里向控制器取当前场景和速度，再调 led_effect_set_scene()。
 */
void led_effect_apply(void);

/**
 * @brief  用声控能量调制当前场景的速度
 * @param  energy 0 ~ LED_VOICE_ENERGY_MAX
 *
 * 能量 0 时用参数里的常态速度，满档时用该花样的最快档，中间线性插值；
 * 跳变/暴闪在能量"刚跨过阈值"的那一拍会额外压到最快档一次（当拍换色）。
 * 速度变化小于 LED_EFFECT_SPEED_STEP 时不写库。
 * @note   只能在 10ms 灯效节拍里调用。
 */
void led_effect_set_energy(uint16_t energy);

/**
 * @brief  取一次"这一拍有声音"的标志（读后即清，库内声控效果直接调用）
 * @return 1 有触发；0 无
 */
uint8_t get_sound_triggered_by_colorful_lights(void);

/* ------------------------------------------------------------------------
 * 库兼容层：流星灯（meteor）系列效果内部会读 led_state.meteor.*，
 * 本产品只有一颗三色灯、不用流星灯，也不维护那套状态；
 * 这里给一个占位对象，只为让这些"不会被调用"的效果也能编译过。
 * 以后真要加流星灯，应把它换成真正的灯具状态。
 * ---------------------------------------------------------------------- */
typedef struct {
    struct {
        volatile uint8_t mode_cycle;  /**< 动画是否跑完一轮 */
        volatile uint16_t period_cnt; /**< 周期间隔（ms） */
    } meteor;
} led_lib_state_t;

extern led_lib_state_t led_state;

#endif /* __LED_EFFECT_H__ */
