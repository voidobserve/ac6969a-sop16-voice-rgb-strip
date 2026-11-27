/**
 * @file    led_effect.c
 * @brief   效果表实现：场景 → 库函数 / 颜色池 / 段速度，以及能量对速度的调制
 * @depend  led_effect.h、ws2812fx_effect.h（库）、user_config.h
 *
 * 库的速度口径不统一，只能逐条给（注意"段速度值"和"速度百分比"方向相反）：
 *   呼吸 colorful_lights_breathing：step = 2560000 / _seg->speed，越大越慢，
 *        一次循环约 2 × _seg->speed 毫秒；本表 0% → 3000、100% → 200，所以百分比越大越快
 *   跳变 colorful_lights_jump     ：_seg->speed 就是换色间隔（ms），越大越慢
 *   暴闪 colorful_lights_flash    ：_seg->speed / 2 是亮/灭时长（ms），越大越慢
 * 统一规律：百分比越大 → 段速度值越小 → 越快；单看 _seg->speed 时是越大越慢。
 *
 * 声控不再切场景：三个花样对"能量"做响应 —— 能量越高，段速度越低（越快），
 * 由 led_effect_set_energy() 在每个 10ms 节拍里线性插值并写回库。
 */

#include "led_effect.h"
#include "led_controller.h"
#include "user_config.h"
#include "ws2812fx_effect.h"

/** 库兼容层的占位对象（库里流星灯效果会读它的 meteor 成员） */
led_lib_state_t led_state;

/** 七彩灯颜色池：红/绿/蓝/黄/青/紫/白 */
#define LED_EFFECT_COLOR_COUNT 7u

/**
 * 颜色池；必须比实际颜色多 1 个元素：
 * 库里 WS2812FX_setColors() 固定拷 MAX_NUM_COLORS(8) 个，越界会读到别的数据。
 * 实际生效的颜色数量由 WS2812FX_set_coloQty() 指定。
 */
static const uint32_t led_effect_colors[LED_EFFECT_COLOR_COUNT + 1u] = {
    RED, GREEN, BLUE, YELLOW, CYAN, PURPLE, WHITE,
    BLACK, /* 占位，不参与动画 */
};

/** 一个场景的动画配置 */
typedef struct {
    mode_ptr mode;         /**< 库动画函数 */
    uint16_t speed_at_0;   /**< 速度百分比 0 时的段速度 */
    uint16_t speed_at_100; /**< 速度百分比 100 时的段速度 */
    uint16_t fast_speed;   /**< 能量满档时的段速度（越小越快） */
} led_effect_desc_t;

/** 场景表，顺序与 led_scene_t 一致（全是"无声也播"的花样，没有声控专属场景） */
static const led_effect_desc_t led_effect_table[LED_SCENE_NUM] = {
    {colorful_lights_breathing, 3000u, 200u, LED_EFFECT_FAST_SPEED_BREATH}, /* 七彩呼吸 */
    {colorful_lights_jump,      1000u, 200u, LED_EFFECT_FAST_SPEED_JUMP},   /* 七彩跳变 */
    {colorful_lights_flash,      400u, 100u, LED_EFFECT_FAST_SPEED_FLASH},  /* 七彩暴闪 */
};

/** 上一次真正写进库的段速度；0xFFFF = 还没写过（强制第一次一定写） */
static uint16_t led_effect_applied_speed = 0xFFFFu;

/** 上一次的能量，用于识别"刚跨过阈值"的那一拍 */
static uint16_t led_effect_last_energy;

/**
 * @brief  百分比线性插值出段速度
 * @param  desc 场景描述
 * @param  percent_0_100 速度百分比
 * @return 段速度（库口径）
 */
static uint16_t led_effect_speed_value(const led_effect_desc_t *desc,
                                       uint8_t percent_0_100)
{
    int32_t from = (int32_t)desc->speed_at_0;
    int32_t to = (int32_t)desc->speed_at_100;
    int32_t value;

    value = from + ((to - from) * (int32_t)percent_0_100) / 100;
    if (value < 0) {
        value = 0;
    }
    return (uint16_t)value;
}

int led_effect_set_scene(uint8_t scene_id, uint8_t speed_percent)
{
    const led_effect_desc_t *desc;
    uint16_t speed;

    if (scene_id >= (uint8_t)LED_SCENE_NUM) {
        return LED_ERR_PARAM;
    }

    desc = &led_effect_table[scene_id];
    speed = led_effect_speed_value(desc, speed_percent);
    if (speed < LED_EFFECT_SPEED_MIN) {
        speed = LED_EFFECT_SPEED_MIN;
    }

    /* 一颗灯 = 段 0，起止像素都是 0 */
    WS2812FX_setSegment_colorsOptions(0u, 0u, (uint16_t)(LED_PIXEL_COUNT - 1u),
                                      desc->mode, (uint32_t *)led_effect_colors,
                                      speed, NO_OPTIONS);
    WS2812FX_set_coloQty(0u, (uint8_t)LED_EFFECT_COLOR_COUNT);

    /* 段 0 若本来就在活动表里，上面的 addActiveSegment 不会重置运行态
       （相位、计数器会留下来），这里显式清一次，保证切场景时从头播 */
    WS2812FX_resetSegmentRuntime(0u);

    /* 换场景后速度由新的常态档重新起算：清掉记忆，让下一次调制一定写进去 */
    led_effect_applied_speed = speed;
    led_effect_last_energy = 0u;

    WS2812FX_show();
    return LED_OK;
}

void led_effect_set_energy(uint16_t energy)
{
    const led_context_t *context = led_controller_get();
    const led_effect_desc_t *desc;
    uint16_t normal;
    uint16_t fast;
    uint16_t speed;
    uint16_t delta;
    uint8_t scene_id = context->param.scene_id;

    if (scene_id >= (uint8_t)LED_SCENE_NUM) {
        return;
    }
    if (energy > LED_VOICE_ENERGY_MAX) {
        energy = LED_VOICE_ENERGY_MAX;
    }

    desc = &led_effect_table[scene_id];
    normal = led_effect_speed_value(desc, context->param.speed);
    fast = desc->fast_speed;
    if (fast > normal) {
        fast = normal; /* 保护：能量满档也不能比常态更慢 */
    }

    /* 线性插值：能量 0 → 常态速度，能量满 → 最快档（段速度值越小越快） */
    speed = (uint16_t)((uint32_t)normal -
                       (((uint32_t)(normal - fast) * energy) / LED_VOICE_ENERGY_MAX));
    if (speed < LED_EFFECT_SPEED_MIN) {
        speed = LED_EFFECT_SPEED_MIN;
    }

    /*
     * 跳变/暴闪：能量刚跨过 LED_EFFECT_BEAT_ENERGY 的那一拍，直接把速度压到最快档，
     * 保证"这一拍就换色"；下一拍按插值公式回落。
     * 呼吸不这么做（它本来就没有"切色"这个动作，硬跳会看出台阶）。
     */
    if ((scene_id != (uint8_t)LED_SCENE_BREATH_RAINBOW) &&
        (energy >= LED_EFFECT_BEAT_ENERGY) &&
        (led_effect_last_energy < LED_EFFECT_BEAT_ENERGY)) {
        speed = fast;
    }
    led_effect_last_energy = energy;

    /* 只在变化足够大时才写库：每 10ms 都写一次没有意义，还会打断效果内部计时 */
    delta = (speed > led_effect_applied_speed) ? (uint16_t)(speed - led_effect_applied_speed)
                                               : (uint16_t)(led_effect_applied_speed - speed);
    if ((led_effect_applied_speed == 0xFFFFu) || (delta >= LED_EFFECT_SPEED_STEP)) {
        led_effect_applied_speed = speed;
        WS2812FX_setSpeed_seg(0u, speed);
    }
}

void led_effect_apply(void)
{
    const led_context_t *context = led_controller_get();

    (void)led_effect_set_scene(context->param.scene_id, context->param.speed);
}
