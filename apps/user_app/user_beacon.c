/**
 * @file    user_beacon.c
 * @brief   开机灯带信标：直接写 PWM 占空比，不经过动画引擎
 * @depend  system/includes.h、user_beacon.h、led_driver.h、user_config.h
 *
 * 只写占空比，**绝不自己调 led_driver_init()**：现场出现过重复 timer_pwm_init +
 * request_irq 触发软复位。驱动还没初始化时 led_driver_set_duty() 本身就是空操作，
 * 所以这里等于自动跳过。
 * 灯效线程每 10ms 出一帧，会覆盖我们写的占空比，所以信标期间用
 * led_driver_hold_output(1) 把 led_driver_show() 挡掉，闪完再交还。
 */

#include "system/includes.h"

#include "user_beacon.h"
#include "led_driver.h"
#include "user_config.h"

#if USER_BOOT_BEACON_ENABLE

/** 信标是否已经用过了（用来在组与组之间插一段静默，方便数次数） */
static uint8_t user_boot_beacon_used;

/**
 * @brief  延时若干 tick（1 tick = 10ms），让出 CPU 给其它任务
 * @param  ticks 0 ~ 255
 */
static void user_boot_beacon_wait(uint8_t ticks)
{
    while (ticks != 0u) {
        os_time_dly(1);
        ticks--;
    }
}

/**
 * @brief  三路占空比清零
 */
static void user_boot_beacon_clear(void)
{
    led_driver_set_duty(LED_CHANNEL_RED, 0u);
    led_driver_set_duty(LED_CHANNEL_GREEN, 0u);
    led_driver_set_duty(LED_CHANNEL_BLUE, 0u);
}

void user_boot_beacon(uint8_t step)
{
    uint8_t index;

    if (step == 0u) {
        return;
    }

    /* 暂停动画输出，否则 10ms 后就被业务线程的帧覆盖了（驱动没就绪时这两步都是空操作） */
    led_driver_hold_output(1u);

    /* 组间静默：第二组开始前先黑 300ms，否则次数分不清 */
    if (user_boot_beacon_used != 0u) {
        user_boot_beacon_wait(USER_BOOT_BEACON_GAP_TICKS);
    }
    user_boot_beacon_used = 1u;

    for (index = 0u; index < step; index++) {
        led_driver_set_duty(LED_CHANNEL_RED, 0u);
        led_driver_set_duty(LED_CHANNEL_GREEN, 0u);
        led_driver_set_duty(LED_CHANNEL_BLUE, (uint16_t)LED_DUTY_FULL);
        user_boot_beacon_wait(USER_BOOT_BEACON_ON_TICKS);
        led_driver_set_duty(LED_CHANNEL_BLUE, 0u);
        user_boot_beacon_wait(USER_BOOT_BEACON_OFF_TICKS);
    }

    /* 收尾：三路全灭，交还动画引擎（之后业务线程会接管） */
    user_boot_beacon_clear();
    led_driver_hold_output(0u);
}

#else /* USER_BOOT_BEACON_ENABLE == 0 */

void user_boot_beacon(uint8_t step)
{
    (void)step;
}

#endif /* USER_BOOT_BEACON_ENABLE */
