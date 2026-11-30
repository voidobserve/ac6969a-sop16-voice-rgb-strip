/**
 * @file    led_controller.c
 * @brief   灯具控制器实现：状态机 + 参数 + 动画服务
 * @depend  WS2812FX.H、Adafruit_NeoPixel.H、led_driver.h、led_effect.h、
 *          led_voice.h、storage_service.h、user_beacon.h、user_config.h
 *
 * 状态机：上电七彩呼吸 → 无声每 LED_SCENE_HOLD_MS 换一个（呼吸/跳变/暴闪）→
 *         判到音乐立刻切声控律动 → 音乐停 5 秒回七彩呼吸重新轮播。
 *
 * 必须每拍调 WS2812FX_show()：库内动画函数只改像素缓冲、不置"待输出"标志，
 * 真正刷灯在 WS2812FX_service() 里；不每拍请求一帧，呼吸/跳变会停在第一帧。
 */

#include "WS2812FX.H"
#include "Adafruit_NeoPixel.H"

#include "led_controller.h"
#include "led_driver.h"
#include "led_effect.h"
#include "led_voice.h"
#include "storage_service.h"
#include "user_beacon.h"
#include "ble_debug.h"
#include "user_config.h"

/** 10ms 节拍步长 */
#define LED_CONTROLLER_TICK_MS 10u

/*
 * 存档参数的合法区间。
 * 本产品没有按键、也没有协议入口：存档里一旦落进脏值（例如亮度 0），
 * 现场没有任何手段能改回来，所以读回时必须夹到能用的范围里。
 */
/** 亮度下限：0 会让整机永久黑灯（led_driver_dim 遇 0 直接吐 0） */
#define LED_CONTROLLER_BRIGHTNESS_MIN 1u
#define LED_CONTROLLER_BRIGHTNESS_MAX 100u
/** 速度下限：0 在呼吸效果里是最慢档（约 6 秒一个循环），脏数据落成 0 时像卡死，夹到 1 */
#define LED_CONTROLLER_SPEED_MIN 1u
#define LED_CONTROLLER_SPEED_MAX 100u
/** 灵敏度下限：再低（尤其 0）就基本判不到拍，等于把声控关掉 */
#define LED_CONTROLLER_SENSITIVITY_MIN 10u
#define LED_CONTROLLER_SENSITIVITY_MAX 100u

/** 控制器上下文（唯一实例） */
static led_context_t led_context;

/** 1 = 还没出过帧（信标 8 只在第一次 10ms 节拍闪一次） */
static uint8_t led_controller_is_first_tick = 1u;

/** 上一拍的"有音乐"状态，用于只在翻转时打日志 */
static uint8_t led_controller_music_was_on;
/** 上一次打印/记录的场景号，用于 [scene] 日志 */
static uint8_t led_controller_last_scene;

/** 1 = 默认参数还没落盘（推迟到第一次 10ms 节拍再写 flash） */
static uint8_t led_controller_need_first_save;

/**
 * @brief  把参数夹到 [min_value, max_value]
 * @param  value     原始值
 * @param  min_value 下限（含）
 * @param  max_value 上限（含）
 * @return 夹好之后的值
 * @note   纯函数，无副作用。
 */
static uint8_t led_controller_clamp(uint8_t value, uint8_t min_value, uint8_t max_value)
{
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

/**
 * @brief  把从 flash 读回的参数夹到合法范围
 * @note   旧固件/脏数据写进来的值可能越界，夹一次比崩溃好；
 *         亮度 0 直接恢复成默认亮度（1% 也基本看不见，不如回默认值）。
 */
static void led_controller_sanitize_param(void)
{
    if (led_context.param.scene_id >= (uint8_t)LED_SCENE_NUM) {
        led_context.param.scene_id = (uint8_t)LED_BOOT_SCENE;
    }
    if (led_context.param.brightness == 0u) {
        led_context.param.brightness = LED_DEFAULT_BRIGHTNESS;
    }
    led_context.param.brightness =
        led_controller_clamp(led_context.param.brightness,
                             LED_CONTROLLER_BRIGHTNESS_MIN,
                             LED_CONTROLLER_BRIGHTNESS_MAX);
    led_context.param.speed = led_controller_clamp(led_context.param.speed,
                                                   LED_CONTROLLER_SPEED_MIN,
                                                   LED_CONTROLLER_SPEED_MAX);
    led_context.param.sensitivity =
        led_controller_clamp(led_context.param.sensitivity,
                             LED_CONTROLLER_SENSITIVITY_MIN,
                             LED_CONTROLLER_SENSITIVITY_MAX);
}

/**
 * @brief  恢复出厂参数（只改内存，不碰硬件、不写 flash）
 */
static void led_controller_set_default(void)
{
    led_context.param.scene_id = (uint8_t)LED_BOOT_SCENE;
    led_context.param.brightness = LED_DEFAULT_BRIGHTNESS;
    led_context.param.speed = LED_DEFAULT_SPEED;
    led_context.param.sensitivity = LED_DEFAULT_SENSITIVITY;
}

void led_controller_init(void)
{
    uint8_t need_default;
    int driver_result;

    user_boot_beacon(4u); /* 信标 4：led_controller_init() 进来了 */
    USER_BOOT_LOG("4 controller init");

    led_context.music_on = 0u;
    led_context.music_level = 0u;
    led_context.energy = 0u;
    led_context.scene_hold_ms = 0u;
    led_controller_set_default();

    /*
     * 0. 参数先读（**在 PWM 初始化之前**）：
     *    读 flash 要几毫秒，如果 PWM 已经初始化完、灯管处于某个不确定的占空比上，
     *    这几毫秒就是可见的白闪时长。先读参数、再初始化 PWM，中间不留长间隔。
     *    有存档就用存档，没有就用默认值（**先不写 flash**）。
     */
    (void)storage_service_init(&led_context.param, (uint16_t)sizeof(led_param_t));
    need_default = storage_service_load();
    USER_BOOT_LOG("6 storage load=%d", (int)need_default);
    if (need_default != 0u) {
        led_controller_set_default();
#if USER_DEBUG_UART_ENABLE
        /* 串口诊断模式：先只读不写，排除"写 flash 卡死整机"的可能 */
        USER_BOOT_LOG("storage write skipped(uart diag)");
#else
        /* 初始化阶段绝对不写 flash：late_initcall 早于 VM/flash 就绪，擦写会卡死整机。
           推迟到第一次 10ms 节拍（app_init 已跑完）再写。 */
        led_controller_need_first_save = 1u;
#endif
    } else {
        led_controller_sanitize_param();
    }
    user_boot_beacon(6u); /* 信标 6：读参数完成 */

    /* 硬性要求：上电一定从 LED_BOOT_SCENE 开始（存档只恢复亮度/速度/灵敏度）。
       否则以后谁存了场景，上电首屏就变成上次那个花样。 */
    led_context.param.scene_id = (uint8_t)LED_BOOT_SCENE;

    led_voice_set_sensitivity(led_context.param.sensitivity);
    led_driver_set_brightness(led_context.param.brightness);

    /* 1. 硬件：三路 PWM（失败与否都继续，各路细节由 led_driver 自己打日志） */
    driver_result = led_driver_init();
    USER_BOOT_LOG("5 driver init=%d", driver_result);
    user_boot_beacon(5u); /* 信标 5：三路 PWM 初始化返回了（成功/失败都闪） */

    /* 2. 声控取样源（音频 ADC）——**这里不初始化**。
     *    late_initcall 早于 app_init() 里的 audio_enc_init()，此刻音频子系统还没起来；
     *    led_voice_init() 改由第一次 led_voice_handle() 惰性调用（内部本来就带重试），
     *    这样即使音频没就绪，也只是"头一秒判不到音乐"，灯照常跑。
     */

    /* 3. 动画库：一颗灯、内存顺序 R/G/B */
    WS2812FX_init((uint16_t)LED_PIXEL_COUNT, NEO_RGB);
    /*
     * 关掉库内的亮度缩放：setBrightness(255) 存进去的是 255+1 → uint8_t 回绕成 0，
     * 而库把 0 解释为"不缩放"。亮度统一由 led_driver 在输出层做，
     * 这样动画始终按满亮度运算，改亮度不会让呼吸/渐变重跑。
     */
    Adafruit_NeoPixel_setBrightness(255);

    /* 4. 应用首个场景 */
    (void)led_effect_set_scene(led_context.param.scene_id, led_context.param.speed);

    WS2812FX_running_flag_set();
    WS2812FX_show();
    user_boot_beacon(7u); /* 信标 7：动画库初始化 + 首个场景设置完成 */
    USER_BOOT_LOG("7 fx init done");
}

void led_controller_tick_10ms(void)
{
    uint8_t scene_changed = 0u;
    uint16_t energy;

    /* 1. 取能量与音乐标志（music_on 现在只用于日志） */
    led_context.music_on = led_voice_is_music();
    led_context.music_level = led_voice_level_0_100();
    energy = led_voice_get_energy();
    led_context.energy = energy;

    /* 现场调门限用：只在状态翻转时打一行，不刷屏 */
    if (led_context.music_on != led_controller_music_was_on) {
        led_controller_music_was_on = led_context.music_on;
#if USER_DEBUG_CONSOLE_ENABLE
        /* 双通道：串口诊断开着时 ble_debug_printf 同时打串口 */
        ble_debug_printf("[led] music %s envL=%u envH=%u\n",
                         (led_context.music_on != 0u) ? "on" : "off",
                         (unsigned)led_voice_last_env_low(),
                         (unsigned)led_voice_last_env_high());
#elif USER_DEBUG_UART_ENABLE
        printf("[led] music %s envL=%u envH=%u\n",
               (led_context.music_on != 0u) ? "on" : "off",
               (unsigned)led_voice_last_env_low(),
               (unsigned)led_voice_last_env_high());
#endif
    }

    /*
     * 2. 轮播：呼吸 → 跳变 → 暴闪，每 LED_SCENE_HOLD_MS 切下一个。
     *    **与能量完全无关** —— 音乐只改速度，不切场景、不暂停轮播，
     *    所以不存在"卡在某个场景不动"的路径。
     */
    led_context.scene_hold_ms += (uint16_t)LED_CONTROLLER_TICK_MS;
    if (led_context.scene_hold_ms >= (uint16_t)LED_SCENE_HOLD_MS) {
        uint8_t next = (uint8_t)(led_context.param.scene_id + 1u);

        led_context.scene_hold_ms = 0u;
        if (next >= (uint8_t)LED_SCENE_NUM) {
            next = (uint8_t)LED_SCENE_BREATH_RAINBOW;
        }
        led_context.param.scene_id = next;
        scene_changed = 1u;
    }

    /* 3. 切了场景才重配段，避免每拍重置动画相位 */
    if (scene_changed != 0u) {
#if USER_DEBUG_CONSOLE_ENABLE
        ble_debug_printf("[scene] %u -> %u\n", (unsigned)led_controller_last_scene,
                         (unsigned)led_context.param.scene_id);
#elif USER_DEBUG_UART_ENABLE
        printf("[scene] %u -> %u\n", (unsigned)led_controller_last_scene,
               (unsigned)led_context.param.scene_id);
#endif
        led_controller_last_scene = led_context.param.scene_id;
        (void)led_effect_set_scene(led_context.param.scene_id, led_context.param.speed);
    }

    /* 4. 能量调制速度（内部有变化阈值，不会每拍都写寄存器） */
    led_effect_set_energy(energy);

    /* 5. 出一帧并跑动画服务 */
    WS2812FX_show();
    WS2812FX_service();

    if (led_controller_is_first_tick != 0u) {
        led_controller_is_first_tick = 0u;
        user_boot_beacon(8u); /* 信标 8：第一次 10ms 节拍出帧完成（整条链路通了） */
        USER_BOOT_LOG("8 first tick");
    }

    /* 首次上电补写默认参数（只在非串口诊断模式，且只写这一次） */
    if (led_controller_need_first_save != 0u) {
        led_controller_need_first_save = 0u;
        (void)storage_service_write_now();
        USER_BOOT_LOG("storage first save done");
    }
}

const led_context_t *led_controller_get(void)
{
    return &led_context;
}
