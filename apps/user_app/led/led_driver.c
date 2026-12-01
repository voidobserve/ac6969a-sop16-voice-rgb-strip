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
#include "asm/gpio.h"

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
    /**
     * PWM 输出是否已经真正打开（CON 的 BIT(8)）。
     * timer_pwm_init() 一返回就会置 BIT(8)，此时寄存器/引脚状态若有余量就会闪；
     * 所以 init 之后立刻关掉，直到"第一次要输出非 0 占空比"才重新打开。
     */
    uint8_t output_enabled;
} led_driver_channel_t;

/** 通道表：顺序与 led_channel_t 一致（定时器 / 编号 / 引脚 / 占空比 / 使能 / 输出已开） */
static led_driver_channel_t led_driver_channels[LED_CHANNEL_NUM] = {
    {JL_TIMER5, 5u, (uint32_t)LED_PIN_RED, 0u, 0u, 0u},
    {JL_TIMER2, 2u, (uint32_t)LED_PIN_GREEN, 0u, 0u, 0u},
    {JL_TIMER3, 3u, (uint32_t)LED_PIN_BLUE, 0u, 0u, 0u},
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
    uint32_t linear = value_0_255;

#if (LED_GAMMA_ENABLE != 0)
    /*
     * 亮度做伽马校正（约 2.0）：人眼对亮度的感知不是线性的，12V 灯带在
     * 50% 占空比时看起来已经有 70% 那么亮，所以线性调光会让"呼吸"的下降段
     * 几乎看不出来 —— 只有在最底部 10% 才明显变暗。
     * 这里把占空比改成 value²/255，低亮度段拉开、高亮度段压扁，
     * 呼吸、渐变、跳变的明暗过渡都会变得可见。
     *   value=255 → 255（满亮不变）
     *   value=128 → 64 （约 25% 占空比）
     *   value= 64 → 16 （约 6% 占空比）
     */
    linear = ((uint32_t)value_0_255 * value_0_255) / 255u;
#endif

    uint16_t duty = (uint16_t)((linear * LED_DUTY_FULL) / 255u);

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
         * timer_pwm_init() 接管前，按"先高阻、写锁存 0、再切输出"的顺序把脚压到低：
         * 如果先切输出、后写 0，而输出锁存器里残留的是 1，切输出那一刻引脚就会
         * 驱动高电平把三极管打开一下（几条指令也足够看到白闪）。
         *   1) DIE=0（模拟/高阻）→ 此时锁存值怎么写都不会输出到引脚
         *   2) 关上下拉、写锁存 0
         *   3) 切输出（此刻锁存已经是 0，引脚直接是低）
         *   4) DIE=1 交回数字功能，给 timer_pwm_init() 接管
         */
        gpio_set_die(led_driver_channels[index].pin, 0);
        gpio_set_pull_up(led_driver_channels[index].pin, 0);
        gpio_set_pull_down(led_driver_channels[index].pin, 0);
        gpio_write(led_driver_channels[index].pin, 0);
        gpio_set_direction(led_driver_channels[index].pin, GPIO_OUT);
        gpio_set_die(led_driver_channels[index].pin, 1);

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

        /*
         * timer_pwm_init() 内部会把 CON.BIT(8)（PWM 输出使能）置起来，此刻引脚
         * 立刻由定时器驱动。寄存器/引脚状态的任何残留都会在这一瞬间冒出来，
         * 所以这里马上关掉输出、把占空比写 0：引脚回到普通 GPIO 低电平，
         * 直到第一次真要输出非 0 占空比时（led_driver_set_duty）才重新打开。
         */
        led_driver_channels[index].timer->CON &= ~BIT(8);
        set_timer_pwm_duty(led_driver_channels[index].timer, 0u);
        led_driver_channels[index].output_enabled = 0u;
    }

    if (enabled_count == 0u) {
        USER_BOOT_LOG("pwm all fail");
        return LED_ERR_PARAM;
    }

    /*
     * 统一兜一次黑帧：三路都初始化完之后，把所有已使能通道的占空比再压到 0，
     * 并走一遍 led_driver_show(全 0) 把"硬件状态 = 全灭"这件事定死
     * （output_enabled 仍为 0，所以这一步不会打开 PWM 输出，只是写寄存器）。
     */
    for (index = 0u; index < (uint8_t)LED_CHANNEL_NUM; index++) {
        if (led_driver_channels[index].is_enabled != 0u) {
            led_driver_channels[index].duty_0_10000 = 0u;
            set_timer_pwm_duty(led_driver_channels[index].timer, 0u);
        }
    }

    {
        static const uint8_t led_driver_black[LED_CHANNEL_NUM] = { 0u, 0u, 0u };

        led_driver_show(led_driver_black, (uint16_t)LED_CHANNEL_NUM);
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
    } else {
        set_timer_pwm_duty(slot->timer, (uint32_t)duty);
    }

    /*
     * 先写占空比、再打开输出：
     * 只有真的要输出非 0 占空比时才置 CON.BIT(8)，所以 init 阶段（全 0）三路
     * 始终是普通 GPIO 低电平，不会出现"PWM 一使能就冒一下"的毛刺。
     */
    if ((duty != 0u) && (slot->output_enabled == 0u)) {
        slot->timer->CON |= BIT(8);
        slot->output_enabled = 1u;
    }
}

void led_driver_hold_output(uint8_t on)
{
    led_driver_output_hold = (on != 0u) ? 1u : 0u;
}

/**
 * 通道交换映射：输出通道 → 取哪个颜色分量
 * 用编译期常量表，运行时零开销（LED_CHANNEL_SWAP_MODE 见 user_config.h）
 */
static const uint8_t led_driver_swap_map[LED_CHANNEL_NUM] = {
#if (LED_CHANNEL_SWAP_MODE == 1u)
    /* 红绿互换 */
    (uint8_t)LED_CHANNEL_GREEN, (uint8_t)LED_CHANNEL_RED, (uint8_t)LED_CHANNEL_BLUE,
#elif (LED_CHANNEL_SWAP_MODE == 2u)
    /* 绿蓝互换 */
    (uint8_t)LED_CHANNEL_RED, (uint8_t)LED_CHANNEL_BLUE, (uint8_t)LED_CHANNEL_GREEN,
#elif (LED_CHANNEL_SWAP_MODE == 3u)
    /* 红蓝互换 */
    (uint8_t)LED_CHANNEL_BLUE, (uint8_t)LED_CHANNEL_GREEN, (uint8_t)LED_CHANNEL_RED,
#else
    /* 不交换（默认） */
    (uint8_t)LED_CHANNEL_RED, (uint8_t)LED_CHANNEL_GREEN, (uint8_t)LED_CHANNEL_BLUE,
#endif
};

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
        uint8_t source = led_driver_swap_map[index];
        uint8_t value;

        if (source >= (uint8_t)LED_CHANNEL_NUM) {
            source = index;
        }
        value = led_driver_dim(pixels[source]);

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
