/**
 * @file    user_main.c
 * @brief   用户区入口：一个业务线程 + 一个 10ms 系统定时器
 * @depend  WS2812FX.H、system/includes.h、user_main.h、led_controller.h、
 *          led_voice.h、user_beacon.h、ble_debug.h、user_config.h
 *
 * 正常分工：定时器只喂库的 millis()，线程每 10ms 跑"声控 + 灯效"。
 * 降级路径：task_create 失败就把三件事都塞进 10ms 定时器；sys_timer_add 失败
 * 就由线程自己喂时间基（两条都失败才会停在第一帧，此时会打日志）。
 * 写 flash 只在线程里发生，不在定时器/中断上下文里做。
 */

#include "WS2812FX.H"
#include "system/includes.h"
#include "asm/gpio.h"

#include "user_main.h"
#include "user_config.h"
#include "user_beacon.h"
#include "led_controller.h"
#include "led_voice.h"
#include "ble_debug.h"

/*
 * 业务日志输出通道：
 *   开了 BLE 调试控制台 → 走 ble_debug_printf（手机/上位机可见）
 *   只开串口调试         → 走 printf（现场用串口看 peak/avg/p，调灵敏度用）
 *   两个都关             → 整段日志不编译，不占 flash
 */
#if USER_DEBUG_CONSOLE_ENABLE
#define USER_LED_LOG(...)   ble_debug_printf(__VA_ARGS__)
#elif USER_DEBUG_UART_ENABLE
#define USER_LED_LOG(...)   printf(__VA_ARGS__)
#endif

/**
 * 1 = 10ms 系统定时器没建起来，改由业务线程自己喂库的时间基（降级路径）。
 * user_main_start() 里先建线程、后建定时器，所以这个标志可能在线程已经跑起来之后才写，
 * 用 volatile 保证线程每拍都重新读一次（LTO 下也不被提到循环外）。
 */
static volatile uint8_t user_main_is_tick_in_thread;

/**
 * @brief  10ms 系统定时器回调：只推进动画库的 millis()
 * @param  priv 未用
 * @note   运行在 SDK 软件定时器任务上下文，必须极轻量。
 */
static void user_main_tick_10ms(void *priv)
{
    (void)priv;

    run_tick_per_10ms();
}

/**
 * @brief  降级节拍（只在 task_create 失败时使用）
 * @param  priv 未用
 * @note   把正常路径上"定时器喂时间基 + 线程跑声控/灯效"合并成一个 10ms 定时器回调。
 *         这样即使一条线程都建不起来，灯也会动、也会按 LED_SCENE_HOLD_MS 轮播，
 *         而不是停在第一帧的全黑状态；代价是音频回调与刷灯挤在同一个上下文里。
 */
static void user_main_degraded_tick_10ms(void *priv)
{
    (void)priv;

    run_tick_per_10ms();
    led_voice_handle();
    led_controller_tick_10ms();
}

/**
 * @brief  业务线程：初始化一次，然后 10ms 跑一次声控 + 灯效
 * @param  priv 未用
 */
static void user_main_task(void *priv)
{
#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
    uint16_t log_tick = 0u;
    /** 5 秒窗口内的最大能量（[energy] 行用） */
    uint16_t energy_max_window = 0u;
    /** 距上一次 [energy] 已经过了几秒 */
    uint8_t energy_log_sec = 0u;
#endif

    (void)priv;

    user_boot_beacon(3u); /* 信标 3：业务线程跑起来了 */
    USER_BOOT_LOG("3 thread start");

#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
    USER_LED_LOG("\n[led] task start\n");
#endif

    /* 初始化放在线程开头、while 之前 */
    user_main_init();

    while (1) {
        os_time_dly(USER_MAIN_TASK_DELAY);

        if (user_main_is_tick_in_thread != 0u) {
            /* 系统定时器没建起来：线程本来就是 10ms 一拍，自己喂库的时间基 */
            run_tick_per_10ms();
        }

        led_voice_handle();
        led_controller_tick_10ms();

#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
        /* 每拍记录能量峰值，给"每 5 秒一行"的 [energy] 用 */
        {
            const led_context_t *ctx_tick = led_controller_get();

            if (ctx_tick->energy > energy_max_window) {
                energy_max_window = ctx_tick->energy;
            }
        }

        /* 每秒打一条：场景 / 能量 / 原始 rms / 长期平均 / 门限 / 轮播计时 */
        log_tick++;
        if (log_tick >= (uint16_t)USER_MAIN_LOG_TICKS) {
            const led_context_t *context = led_controller_get();

            log_tick = 0u;
            USER_LED_LOG("[led] scene=%u energy=%u lvlL=%u lvlH=%u envL=%u envH=%u "
                         "floorL=%u floorH=%u agcL=%u agcH=%u hold=%u\n",
                             (unsigned)context->param.scene_id,
                             (unsigned)context->energy,
                             (unsigned)led_voice_level_low(),
                             (unsigned)led_voice_level_high(),
                             (unsigned)led_voice_last_env_low(),
                             (unsigned)led_voice_last_env_high(),
                             (unsigned)led_voice_last_floor_low(),
                             (unsigned)led_voice_last_floor_high(),
                             (unsigned)led_voice_last_agc_low(),
                             (unsigned)led_voice_last_agc_high(),
                             (unsigned)context->scene_hold_ms);

            /* 每 5 秒再打一行能量采样（不刷屏），便于看"触发密度" */
            energy_log_sec++;
            if (energy_log_sec >= 5u) {
                energy_log_sec = 0u;
                USER_LED_LOG("[energy] now=%u (最近5秒最大 %u)\n",
                             (unsigned)context->energy, (unsigned)energy_max_window);
                energy_max_window = 0u;
            }
        }
#endif
    }
}

int user_main_init(void)
{
    led_controller_init();

#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
    USER_LED_LOG("[led] init done, scene=%u, bright=%u\n",
                     (unsigned)led_controller_get()->param.scene_id,
                     (unsigned)led_controller_get()->param.brightness);
#endif
    return 0;
}

/**
 * @brief  最早的一条打印（early_initcall）：证明固件跑到了应用初始化
 * @return 0
 * @note   用 printf 直出、不经环形缓冲。此时串口是否已经初始化还没保证，
 *         所以"有没有这一行"本身就是结论：连它都没有 = 固件没跑到应用初始化，
 *         问题在镜像/启动流程，不在这份用户代码里。
 */
static int user_main_early_print(void)
{
#if USER_BOOT_DIAG_ENABLE
    printf("\n[boot] -1 early initcall\n");
#endif
    return 0;
}

early_initcall(user_main_early_print);

/* ==================================================================== */
/* 上电白闪抑制                                                         */
/* ==================================================================== */

/**
 * @brief  把一路 LED 驱动脚立刻拉成"数字输出、低电平、无上下拉"
 * @param  pin IO_PORTx_xx
 * @note   三个 NPN 低边开关的基极接在 MCU 上，MCU 复位后引脚默认是高阻/上拉，
 *         基极被拉高 → 三路同时导通，直到 led_driver_init() 才被拉低，表现为上电白闪。
 */
static void led_pin_force_low(uint32_t pin)
{
    /*
     * 顺序很重要：先退回模拟/高阻，再写锁存 0，最后才切输出。
     * 若先切输出再写 0，而锁存器里残留 1，切输出那一刻引脚会驱动高电平，
     * 三极管被打开一下（几条指令的时间也够看见白闪）。
     */
    gpio_set_die(pin, 0);        /* 高阻 */
    gpio_set_pull_up(pin, 0);
    gpio_set_pull_down(pin, 0);
    gpio_write(pin, 0);          /* 先写锁存 = 0 */
    gpio_set_direction(pin, GPIO_OUT);
    gpio_set_die(pin, 1);        /* 交回数字功能 */
}

/**
 * @brief  上电最早的一次"三路 LED 脚拉低"（直接写寄存器，供 main() 第一条语句调用）
 *
 * 为什么不能用 gpio_* 封装：这个函数在 `main()` 的第一条语句被调用，此时
 * `setup_arch()` 还没跑，GPIO 驱动/时钟都没初始化。JL 的端口寄存器是常开的
 * （`ls_base` 是编译期常量 0x1e0000），可以安全直写。
 *
 * 寄存器语义（与 SDK 的 IO_DEBUG_0 一致）：
 *   DIR 位 = 0 → 输出；= 1 → 输入
 *   先把 OUT 写 0、再切输出，避免切换瞬间输出高电平把 NPN 打开。
 *
 * @note 引脚：PA3 = U1.12 (R-SW)、PB3 = U1.5 (G-SW)、PB5 = U1.3 (B-SW)
 */
void led_pins_force_low_raw(void)
{
    /* PA3 = R-SW */
    JL_PORTA->DIE |= BIT(3);
    JL_PORTA->PU  &= ~BIT(3);
    JL_PORTA->PD  &= ~BIT(3);
    JL_PORTA->OUT &= ~BIT(3);
    JL_PORTA->DIR &= ~BIT(3);

    /* PB3 = G-SW */
    JL_PORTB->DIE |= BIT(3);
    JL_PORTB->PU  &= ~BIT(3);
    JL_PORTB->PD  &= ~BIT(3);
    JL_PORTB->OUT &= ~BIT(3);
    JL_PORTB->DIR &= ~BIT(3);

    /* PB5 = B-SW */
    JL_PORTB->DIE |= BIT(5);
    JL_PORTB->PU  &= ~BIT(5);
    JL_PORTB->PD  &= ~BIT(5);
    JL_PORTB->OUT &= ~BIT(5);
    JL_PORTB->DIR &= ~BIT(5);
}

/**
 * @brief  SDK 提供的应用层"最早的可移植 C 入口"（`main()` 里 setup_arch() 之后调用）
 *
 * 这里再做一次同样的拉低（用 gpio_* 封装），覆盖 setup_arch() 里可能重新配置过
 * 这几个脚的情况；比 led_driver_init() 里的 timer_pwm_init() 早得多。
 */
void board_early_init(void)
{
    /*
     * 红灯用 PA3，而 PA3 就是 USBDP：SDK 在复位后可能把 USB 控制器接到这组脚上
     * （DP 内部上拉），那样即使我们把 PA3 配成输出低，PHY 也会把基极拉高 → 红灯亮。
     * usb_iomode(1) = 把这两脚从 USB 控制器上摘下来（见 usb_config.c 的
     * usb_phy_suspend()：它也是先 usb_iomode(1) 再用 GPIO 手动拉 DP）。
     * 本产品不用 USB，直接摘掉。
     */
    usb_iomode(1);

    led_pin_force_low((uint32_t)LED_PIN_RED);
    led_pin_force_low((uint32_t)LED_PIN_GREEN);
    led_pin_force_low((uint32_t)LED_PIN_BLUE);
}

/** 1 = 已经启动过（app_main() 与 late_initcall 两条入口只让第一次生效） */
static u8 user_main_started;

/** 1 = 本模块已经初始化过调试串口（只允许初始化一次，重复调会卡死在 uart_init） */
static u8 user_uart_inited;

#if USER_ALIVE_DIAG_ENABLE
/**
 * @brief  200ms 心跳：区分"系统活着但被反复复位"和"卡死在某一处"
 * @note   由 USER_ALIVE_DIAG_ENABLE 单独控制（与 [boot] 探针拆开），平时不注册。
 */
static void user_alive_tick(void *priv)
{
    static u16 alive_count;

    (void)priv;

    alive_count++;
    /* 带上时刻（ms），既证明调度在跑，也能看出两次打印的真实间隔 */
    printf("[alive] %u t=%u\n", (unsigned)alive_count, (unsigned)timer_get_ms());
}
#endif

int user_main_start(void)
{
    int err;
    uint16_t timer_id;
    extern void debug_uart_init(const struct uart_platform_data *data);

    /* 幂等提前：app_main() 钩子第二次进来时线程/定时器都已经建好，什么都不用做 */
    if (user_main_started != 0u) {
        USER_BOOT_LOG("already started");
        return 0;
    }
    user_main_started = 1u;

    /*
     * 串口只初始化一次：setup_arch() 里已经初始化过一次，再调 debug_uart_init()
     * 会在 uart_init() 里死等一个不会再来的空闲状态（现场实测：第二次调用后
     * 连 "0 uart ready" 都打不出来，整机停在那里）。
     * data = NULL 表示用板级 uart0_data（12 脚 USBDP、USER_DEBUG_UART_BAUD）。
     */
    if (user_uart_inited == 0u) {
        user_uart_inited = 1u;
        USER_BOOT_LOG("0a uart init begin");
        debug_uart_init(NULL);
    }
#if USER_BOOT_DIAG_ENABLE
    printf("\n[boot] 0 uart ready\n");
#endif

    user_boot_beacon(1u); /* 信标 1：user_main_start() 真正开始干活 */
    USER_BOOT_LOG("1 start");


    err = task_create(user_main_task, NULL, USER_MAIN_TASK_NAME);
    if (err != OS_NO_ERR) {
        /*
         * 线程没建起来（任务表满或名字冲突，正常情况下不会发生）：
         * 降级成"纯定时器节拍"—— 把时间基、声控、灯效三件事都放进 10ms 系统定时器里，
         * 灯才会真的动、才会按 20 秒轮播。
         * 注意：只调 user_main_init() 是没用的，WS2812FX_show() 只置标志，
         *       真正刷灯在 WS2812FX_service()（只在节拍里调用），结果会全黑。
         */
        USER_BOOT_LOG("2 task_create=%d", err);
        user_boot_beacon(2u); /* 信标 2：走了降级路径（task_create 失败） */
        user_main_init();
#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
        USER_LED_LOG("[led] task_create fail 0x%x, degraded to 10ms timer tick\n",
                         (unsigned)err);
#endif
        timer_id = sys_timer_add(NULL, user_main_degraded_tick_10ms, USER_MAIN_TICK_MS);
        USER_BOOT_LOG("9 timer=%d", (int)timer_id);
        if (timer_id == 0u) {
#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
            USER_LED_LOG("[led] degraded timer add fail, led frozen\n");
#endif
        }
        return -1;
    }

    USER_BOOT_LOG("2 task_create=%d", err);
    user_boot_beacon(2u); /* 信标 2：task_create 成功 */

    /*
     * 正常分工：这个定时器只推进库的 millis()，业务节奏在 led_app 线程里。
     * sys_timer_add() 返回 0 表示建定时器失败；此时不能让时间基停住
     * （动画会永远停在第一帧），改由线程每拍自己调 run_tick_per_10ms()。
     */
    timer_id = sys_timer_add(NULL, user_main_tick_10ms, USER_MAIN_TICK_MS);
    USER_BOOT_LOG("9 timer=%d", (int)timer_id);

#if USER_ALIVE_DIAG_ENABLE
    /* 心跳：每 200ms 一行 [alive] N；返回 0 = 定时器池满/用法问题，必须打出来 */
    {
        u16 alive_id = sys_timer_add(NULL, user_alive_tick, 200);

        USER_BOOT_LOG("alive timer=%d", (int)alive_id);
    }
#endif
    if (timer_id == 0u) {
        user_main_is_tick_in_thread = 1u;
#if (USER_DEBUG_CONSOLE_ENABLE || USER_DEBUG_UART_ENABLE)
        USER_LED_LOG("[led] sys_timer_add fail, tick moved into thread\n");
#endif
    }
    return 0;
}

/**
 * @brief  late_initcall 兜底入口（正常不会走到：app_main() 里已经显式启动过）
 * @return 0
 * @note   留着是为了"万一 app_main 的钩子被裁掉/时序变了"还能起来；
 *         user_main_start() 内部幂等，不会重复建线程。
 */
static int user_main_late_start(void)
{
    USER_BOOT_LOG("1b late_initcall fallback");
    return user_main_start();
}

late_initcall(user_main_late_start);
