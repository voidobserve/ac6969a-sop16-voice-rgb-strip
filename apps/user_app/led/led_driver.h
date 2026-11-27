/**
 * @file    led_driver.h
 * @brief   LED 驱动层：三路 timer PWM 直接驱动 RGB 灯珠
 * @depend  <stdint.h>、user_config.h、led_status.h
 *
 * 12/5/3 脚经 Q1/Q2/Q3（9014）低边开关驱动 12V 共阳灯带的 R/G/B，高电平 = 灯亮。
 * 本层只把 0~255 变成占空比（亮度缩放也在这一层做，动画一律按满亮度运算），
 * 不懂动画、不碰 WS2812FX；上层每 10ms 调一次 led_driver_show()。
 */

#ifndef __LED_DRIVER_H__
#define __LED_DRIVER_H__

#include <stdint.h>
#include "led_status.h"
#include "user_config.h"

/** 三路颜色通道，顺序即像素缓冲里的字节顺序（R、G、B） */
typedef enum {
    LED_CHANNEL_RED = 0,
    LED_CHANNEL_GREEN,
    LED_CHANNEL_BLUE,
    LED_CHANNEL_NUM
} led_channel_t;

/**
 * @brief  初始化三路 PWM（1000Hz，初始占空比 0）
 * @return LED_OK 成功；LED_ERR_PARAM 引脚/定时器映射失败
 * @note   必须在灯效节拍启动前调用一次；
 *         本工程 LED_RED_CHANNEL_ENABLE 恒为 1（12 脚不再做串口），三路都初始化。
 */
int led_driver_init(void);

/**
 * @brief  设置整灯亮度百分比
 * @param  percent_0_100 0 ~ 100，超过按 100
 * @note   只改缩放系数，下一帧 led_driver_show() 生效
 */
void led_driver_set_brightness(uint8_t percent_0_100);

/**
 * @brief  输出一帧颜色
 * @param  pixels 像素缓冲，按 R、G、B 依次排列（3 字节/像素）
 * @param  bytes  缓冲字节数，必须 >= 3
 * @note   内部做"亮度缩放 → 0~255 转 0~10000 → 极性"，
 *         占空比 100% 时写 PRD+1，绕开厂商驱动在满占空比关通道的问题。
 *         调试信标占用期间（led_driver_hold_output(1)）本函数直接返回。
 */
void led_driver_show(const uint8_t *pixels, uint16_t bytes);

/**
 * @brief  暂停/恢复"动画输出"
 * @param  on 1 = 暂停：led_driver_show() 直接返回，只有 led_driver_set_duty() 能改灯；
 *            0 = 恢复
 * @note   只给调试信标（开机闪灯定位）用：业务线程 10ms 出一帧，不暂停的话
 *         信标会在 10ms 内被动画覆盖掉。信标结束必须调 0 交还，否则灯不再动。
 */
void led_driver_hold_output(uint8_t on);

/**
 * @brief  直接写某一路的占空比（调试用）
 * @param  channel     通道
 * @param  duty_0_10000 0 ~ 10000
 */
void led_driver_set_duty(led_channel_t channel, uint16_t duty_0_10000);

#if LED_TICK_125US_ENABLE
/**
 * @brief  启动 TIMER4 的 125us 周期中断（扩展位：电机单线 / 分时驱动）
 * @param  on_tick 中断里要跑的回调，要求极短、不打印、不阻塞
 * @note   优先级取 4（不要用 6，6 级要求回调代码在 RAM）；
 *         本板 TIMER4 的原生脚 PA1 给了 MIC，所以它只能做纯中断源。
 */
void led_driver_start_tick_125us(void (*on_tick)(void));
#endif

#endif /* __LED_DRIVER_H__ */
