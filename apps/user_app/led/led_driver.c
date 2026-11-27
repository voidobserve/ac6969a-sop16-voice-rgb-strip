/**
 * @file    led_driver.c
 * @brief   LED 驱动层实现：三路 timer PWM（br25）
 * @depend  system/includes.h、led_driver.h、user_config.h
 *
 * 定时器分配（改动前先看这里，全工程只有这一份）：
 *   R = PA3 → TIMER5（mcpwm.c 里 TIMER5 的第二个原生脚）
 *   G = PB3 → TIMER2 / B = PB5 → TIMER3（各自唯一原生脚）
 *   TIMER0 = SDK 的 us 级延时、TIMER1 = SDK 系统时基，两个都不能碰；TIMER4 留给 125us。
 *
 * 两个必须绕开的坑：
 *   1) timer_pwm_init() 里 PWM = PRD×duty/fre 的分母写错了（应为 10000），
 *      所以初始化一律传 duty = 0，之后只用 set_timer_pwm_duty()；
 *   2) 满占空比会关通道，100% 时直接写 PRD+1。
 *   1000Hz 时 PRD = 24MHz/(4×1000) = 6000。
 */

#include "system/includes.h"
#include "led_driver.h"
#include "user_config.h"

/* SDK 里这两个函数没有头文件声明，按 cpu/br25/mcpwm.c 的实际签名声明 */
extern int timer_pwm_init(JL_TIMER_TypeDef *timer, uint32_t frequency, uint32_t duty,
                          uint32_t port, int output_ch);
extern void set_timer_pwm_duty(JL_TIMER_TypeDef *timer, uint32_t duty);

/* 引脚编号必须与 SDK 的 IO_PORTx_xx 一致，写错在这里编译失败 */
typedef char led_driver_check_red_pin[(LED_PIN_RED == IO_PORTA_03) ? 1 : -1];
typedef char led_driver_check_green_pin[(LED_PIN_GREEN == IO_PORTB_03) ? 1 : -1];
typedef char led_driver_check_blue_pin[(LED_PIN_BLUE == IO_PORTB_05) ? 1 : -1];

/** 一路通道的硬件描述 */
typedef struct {
    JL_TIMER_TypeDef *timer;
    /** 定时器编号（只用于开机日志打印，方便现场对照） */
    uint8_t timer_no;
    uint32_t pin;
    uint16_t duty_0_10000;
    uint8_t is_enabled;
} led_driver_channel_t;

/** 通道表：顺序与 led_channel_t 一致 */
static led_driver_channel_t led_driver_channels[LED_CHANNEL_NUM] = {
    {JL_TIMER5, 5u, (uint32_t)LED_PIN_RED, 0u, 0u},
    {JL_TIMER2, 2u, (uint32_t)LED_PIN_GREEN, 0u, 0u},
    {JL_TIMER3, 3u, (uint32_t)LED_PIN_BLUE, 0u, 0u},
};

/** 当前亮度百分比（0 ~ 100），只在输出层缩放 */
static uint8_t led_driver_brightness_percent = LED_DEFAULT_BRIGHTNESS;

/** 1 = 暂停 led_driver_show() 输出（调试信标占用期间），见 led_driver_hold_output() */
static uint8_t led_driver_output_hold;

/**
 * @brief  把 0~255 的颜色分量按当前亮度缩放
 * @param  value_0_255 原始分量
 * @return 缩放后的分量（0 ~ 255）
 */
static uint8_t led_driver_dim(uint8_t value_0_255)
{
    if (led_driver_brightness_percent == 0u) {
        return 0u;
    }
    if (led_driver_brightness_percent >= 100u) {
        return value_0_255;
    }
    return (uint8_t)(((uint16_t)value_0_255 * led_driver_brightness_percent) / 100u);
}

/**
 * @brief  把 0~255 的颜色分量换算成 0~10000 的占空比
 * @param  value_0_255 分量
 * @return 占空比（已按 LED_ACTIVE_LEVEL 做极性处理）
 */
static uint16_t led_driver_byte_to_duty(uint8_t value_0_255)
{
    uint16_t duty = (uint16_t)(((uint32_t)value_0_255 * LED_DUTY_FULL) / 255u);

#if (LED_ACTIVE_LEVEL == 0)
    duty = (uint16_t)(LED_DUTY_FULL - duty); /* 共阳直驱：低电平点亮 */
#endif
    return duty;
}

int led_driver_init(void)
{
    uint8_t index;
    uint8_t enabled_count = 0u;
    int result;

    for (index = 0u; index < (uint8_t)LED_CHANNEL_NUM; index++) {
        led_driver_channels[index].duty_0_10000 = 0u;
        led_driver_channels[index].is_enabled = 0u;
    }

    led_driver_brightness_percent = LED_DEFAULT_BRIGHTNESS;

    for (index = 0u; index < (uint8_t)LED_CHANNEL_NUM; index++) {
#if (LED_RED_CHANNEL_ENABLE == 0)
        /* 保留分支：某些板子会把红灯通道让给别的功能（串口诊断时就是这一路） */
        if (index == (uint8_t)LED_CHANNEL_RED) {
            continue;
        }
#endif

        /*
         * output_ch 传 -1：三路都用 timer 的原生脚，不占输出通道。
         * 这一路失败就打印并跳过，不让整个灯效停摆（SDK 内部可能 ASSERT，
         * 但返回值非 0 时我们只放弃这一路）。
         */
        result = timer_pwm_init(led_driver_channels[index].timer, LED_PWM_FREQ_HZ, 0u,
                                led_driver_channels[index].pin, -1);
        USER_BOOT_LOG("pwm %u=%d", (unsigned)led_driver_channels[index].timer_no, result);
        if (result < 0) {
            continue;
        }
        led_driver_channels[index].is_enabled = 1u;
        enabled_count++;
        set_timer_pwm_duty(led_driver_channels[index].timer, 0u);
    }

    if (enabled_count == 0u) {
        USER_BOOT_LOG("pwm all fail");
        return LED_ERR_PARAM;
    }
    return LED_OK;
}

void led_driver_set_brightness(uint8_t percent_0_100)
{
    led_driver_brightness_percent =
        (percent_0_100 > 100u) ? (uint8_t)100u : percent_0_100;
}

void led_driver_set_duty(led_channel_t channel, uint16_t duty_0_10000)
{
    led_driver_channel_t *slot;
    uint16_t duty;

    if ((uint8_t)channel >= (uint8_t)LED_CHANNEL_NUM) {
        return;
    }
    slot = &led_driver_channels[channel];
    if (slot->is_enabled == 0u) {
        return;
    }

    duty = (duty_0_10000 > LED_DUTY_FULL) ? (uint16_t)LED_DUTY_FULL : duty_0_10000;
    slot->duty_0_10000 = duty;

    if (duty >= LED_DUTY_FULL) {
        /* 满占空比：直接写 PRD+1，避免厂商驱动把通道关掉 */
        slot->timer->PWM = slot->timer->PRD + 1u;
        return;
    }
    set_timer_pwm_duty(slot->timer, (uint32_t)duty);
}

void led_driver_hold_output(uint8_t on)
{
    led_driver_output_hold = (on != 0u) ? 1u : 0u;
}

void led_driver_show(const uint8_t *pixels, uint16_t bytes)
{
    uint8_t index;

    if (led_driver_output_hold != 0u) {
        /* 调试信标正在占用灯，动画这一帧丢弃 */
        return;
    }
    if (pixels == 0) {
        return;
    }
    if (bytes < (uint16_t)LED_CHANNEL_NUM) {
        return;
    }

    for (index = 0u; index < (uint8_t)LED_CHANNEL_NUM; index++) {
        uint8_t value = led_driver_dim(pixels[index]);

        led_driver_set_duty((led_channel_t)index, led_driver_byte_to_duty(value));
    }
}

#if LED_TICK_125US_ENABLE

/** 125us 回调（由使用方注册） */
static void (*led_driver_tick_125us_handler)(void) = 0;

___interrupt
static void led_driver_tick_125us_isr(void)
{
    JL_TIMER4->CON |= BIT(14); /* 清 pending */

    if (led_driver_tick_125us_handler != 0) {
        led_driver_tick_125us_handler();
    }
}

void led_driver_start_tick_125us(void (*on_tick)(void))
{
    led_driver_tick_125us_handler = on_tick;

    JL_TIMER4->CON = 0;
    JL_TIMER4->CON |= (0b10 << 2);   /* 时钟源：24MHz 晶振 */
    JL_TIMER4->CON |= (0b0001 << 4); /* 4 分频 → 6MHz */
    JL_TIMER4->PRD = 24000000u / (4u * 8000u); /* 750 → 125.0us */
    JL_TIMER4->CNT = 0;

    request_irq(IRQ_TIME4_IDX, 4, led_driver_tick_125us_isr, 0);
    JL_TIMER4->CON |= BIT(0); /* 启动 */
}

#endif /* LED_TICK_125US_ENABLE */
