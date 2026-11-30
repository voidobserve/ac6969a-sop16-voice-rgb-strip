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
#include "led_voice.h"
#include "system/includes.h"   /* timer_get_ms()：拍动作闸门 + [beat] 的 dt 调试打印 */

/** 库兼容层的占位对象（库里流星灯效果会读它的 meteor 成员） */
led_lib_state_t led_state;

/** 七彩灯颜色池：色轮上等间隔取 8 个色相 */
#define LED_EFFECT_COLOR_COUNT 8u

/** 色轮步进：256 刻度下 96 ≈ 135° */
#define LED_EFFECT_COLOR_WHEEL_STEP 96u

/**
 * 颜色池：运行时按色轮 135° 步进生成（启动时构建一次）。
 *
 * 为什么是 135°：8 步 × 135° = 1080° = 绕色轮 3 圈回到起点，
 * 既覆盖全部色相（橙/青绿/天蓝/粉这些中间色都有），
 * 又让"相邻两次切换"在色轮上永远相差 135°（视觉差异最大，不会出现
 * 紫→白、黄→橙这种"换了但看不出换"的相邻色）。
 * 生成结果（实测 RGB，见 led_effect_build_palette）：
 *   红(255,0,0) → 黄绿(0,222,33) → 紫(66,0,189) → 橙(159,96,0)
 *   → 青(0,126,129) → 粉(162,0,93) → 黄(63,192,0) → 天蓝(0,30,225)
 *
 * 数组比实际颜色多 1 个元素：库里 WS2812FX_setColors() 固定拷
 * MAX_NUM_COLORS(8) 个，越界会读到别的数据。
 * 实际生效的颜色数量由 WS2812FX_set_coloQty() 指定。
 */
static uint32_t led_effect_colors[LED_EFFECT_COLOR_COUNT + 1u];

/**
 * @brief  构建颜色池（只做一次，切场景不会重建）
 * @note   必须在第一次 led_effect_set_scene() 之前调用；WS2812FX_init 之后调用更稳妥
 *         （颜色计算本身不依赖库状态，这里放在 set_scene 里惰性执行）。
 */
static void led_effect_build_palette(void)
{
    uint8_t index;
    uint8_t pos = 0u;

    for (index = 0u; index < (uint8_t)LED_EFFECT_COLOR_COUNT; index++) {
        led_effect_colors[index] = WS2812FX_color_wheel(pos);
        pos = (uint8_t)(pos + LED_EFFECT_COLOR_WHEEL_STEP);
    }
    led_effect_colors[LED_EFFECT_COLOR_COUNT] = BLACK; /* 占位，不参与动画 */
}

/** 一个场景的动画配置 */
typedef struct {
    mode_ptr mode;         /**< 库动画函数 */
    uint16_t speed_at_0;   /**< 速度百分比 0 时的段速度 */
    uint16_t speed_at_100; /**< 速度百分比 100 时的段速度 */
    uint16_t fast_speed;   /**< 能量满档时的段速度（越小越快） */
} led_effect_desc_t;

/**
 * 场景表，顺序与 led_scene_t 一致（全是"无声也播"的花样，没有声控专属场景）
 * @note  speed_at_0 / speed_at_100 是"速度百分比 0% / 100%"的段速度，
 *        50% 时 = 两者平均（LED_DEFAULT_SPEED = 50，所以下面注释就是现场的无声音常态）：
 *   呼吸：50% → 段速度 2350 → 一次循环约 2×2350 = **4.7 秒**
 *   跳变：50% → 段速度 2000 → **每 2 秒换一个颜色**
 *   暴闪：50% → 段速度 1000 → 周期 1000ms，**亮/灭各 500ms**
 */
static const led_effect_desc_t led_effect_table[LED_SCENE_NUM] = {
    {colorful_lights_breathing, 5200u, 200u, LED_EFFECT_FAST_SPEED_BREATH}, /* 呼吸 5.4s/循环，快档 240 */
    {colorful_lights_jump,      3800u, 200u, LED_EFFECT_FAST_SPEED_JUMP},   /* 跳变 2.0s/换色，快档 120 */
    {colorful_lights_flash,     1900u, 100u, LED_EFFECT_FAST_SPEED_FLASH},  /* 暴闪 亮灭各 0.5s，快档 60 */
};

/** 上一次真正写进库的段速度；0xFFFF = 还没写过（强制第一次一定写） */
static uint16_t led_effect_applied_speed = 0xFFFFu;

/** 上一次能量，用于识别"刚跨过阈值"的那一拍 */
static uint16_t led_effect_last_energy;

/** 上一次"拍动作"（呼吸重启 / 换色）的时刻，用于限流，避免自己打断自己 */
static uint32_t led_effect_last_beat_action_ms;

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
    static uint8_t palette_ready;

    if (scene_id >= (uint8_t)LED_SCENE_NUM) {
        return LED_ERR_PARAM;
    }

    /* 颜色池只在第一次进来时构建，之后切场景只换 mode/速度 */
    if (palette_ready == 0u) {
        palette_ready = 1u;
        led_effect_build_palette();
    }

    desc = &led_effect_table[scene_id];
    speed = led_effect_speed_value(desc, speed_percent);
    if (speed < LED_EFFECT_SPEED_MIN) {
        speed = LED_EFFECT_SPEED_MIN;
    }

    /* 一颗灯 = 段 0，起止像素都是 0 */
    WS2812FX_setSegment_colorsOptions(0u, 0u, (uint16_t)(LED_PIXEL_COUNT - 1u),
                                      desc->mode, led_effect_colors,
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
    uint32_t lin;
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

    /*
     * 能量 → 速度用**平方曲线**（先开方再归一）：低能量段增长更快，
     * 观感"一有声音就明显加速"，高能量段自然趋于饱和。
     *   lin = energy² / 1000   （energy 0~1000 → lin 0~1000）
     */
    lin = ((uint32_t)energy * (uint32_t)energy) / LED_VOICE_ENERGY_MAX;
    speed = (uint16_t)((uint32_t)normal -
                       (((uint32_t)(normal - fast) * lin) / LED_VOICE_ENERGY_MAX));
    if (speed < LED_EFFECT_SPEED_MIN) {
        speed = LED_EFFECT_SPEED_MIN;
    }

    /*
     * "这一拍"：能量从低于 LED_EFFECT_BEAT_ENERGY 跨到不低于它。
     * 这一拍要做两件事：
     *   1) 速度直接压到最快档（绕过下面的差值门限，立刻生效）；
     *   2) 调库里的声控钩子，让画面**当拍**就动 ——
     *      呼吸：相位清零，从黑重新起亮（= 一次快速呼吸）；
     *      跳变/暴闪：回到亮相位并立即出帧（= 当场换色）。
     * 因为库是按 next_time 排期的，只改 speed 不会立刻生效（跳变会等满 2 秒）。
     */
    if ((energy >= LED_EFFECT_BEAT_ENERGY) &&
        (led_effect_last_energy < LED_EFFECT_BEAT_ENERGY)) {
        uint32_t now_ms = (uint32_t)timer_get_ms();
        uint32_t since_ms = now_ms - led_effect_last_beat_action_ms;

        led_effect_last_energy = energy;

        /*
         * 速度永远照常拉满 —— 这一步不受闸门限制，
         * 所以即使"动作"被限流，画面也是立刻加速的。
         */
        led_effect_applied_speed = fast;
        WS2812FX_setSpeed_seg(0u, fast);

        /*
         * 按效果分别处理（三个效果里字段语义不同，不能混用）：
         *   呼吸：counter_mode_step 是**亮度相位** → 重启一次呼吸（顺带换色）
         *   跳变/暴闪：counter_mode_step 是**颜色索引** → 前进一格
         *
         * 但两者都要限流：现场触发密度是 4 次/秒（dt 190~500ms），
         * 而呼吸一次快档要 0.5s、跳变/暴闪一帧 120ms，
         * 不限流就会"每次动作都被下一拍打断"，观感是颜色乱跳而不是跟着敲击走。
         */
        if (scene_id == (uint8_t)LED_SCENE_BREATH_RAINBOW) {
            if (since_ms >= LED_EFFECT_BEAT_MIN_RESTART_MS) {
                led_effect_last_beat_action_ms = now_ms;
                WS2812FX_breath_restart(0u);
            }
            /* 间隔不够：只加速，不重启，让它把当前这次呼吸走完 */
        } else {
            if (since_ms >= LED_EFFECT_BEAT_MIN_STEP_MS) {
                led_effect_last_beat_action_ms = now_ms;
                WS2812FX_beat_step(0u);
            }
        }

#ifdef WS2812FX_DEBUG_SEG
        {
            uint16_t st = 0u;
            uint16_t ax = 0u;
            uint16_t cn = 0u;
            uint16_t sp = 0u;
            static uint32_t last_beat_ms;
            uint32_t dt_ms = (last_beat_ms != 0u) ? (now_ms - last_beat_ms) : 0u;

            last_beat_ms = now_ms;

            WS2812FX_debug_seg(0u, &st, &ax, &cn, &sp);
            printf("[beat] scene=%u band=%s energy=%u lvlL=%u lvlH=%u envL=%u envH=%u dt=%ums\n",
                   (unsigned)scene_id,
                   led_voice_last_band_name(),
                   (unsigned)energy,
                   (unsigned)led_voice_level_low(), (unsigned)led_voice_level_high(),
                   (unsigned)led_voice_last_env_low(), (unsigned)led_voice_last_env_high(),
                   (unsigned)dt_ms);
        }
#endif
        return;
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
