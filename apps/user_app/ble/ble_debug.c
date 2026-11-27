/**
 * @file    ble_debug.c
 * @brief   BLE 调试控制台：日志环形缓冲 + 50ms 分片通知 + SDK 挂接点
 * @depend  system/includes.h、ble_debug.h、ble_debug_gatt.h、led_driver.h、user_config.h
 *
 * 两层分开：本文件是日志管道（printf/puts → 1KB 环形缓冲 → 50ms 定时器 → 分片发送），
 * ble_debug_gatt.c 是协议栈一侧（属性表/ATT 回调/广播/连接事件）。依赖单向。
 * 12 脚（USBDP/PA3）经 R8 接红灯 Q1 基极，串口空闲高电平会让红灯常亮，
 * 所以常态调试走 BLE；USER_DEBUG_UART_ENABLE=1 时本模块只做 printf 转发。
 */

#include <string.h>
#include <stdarg.h>

#include "system/includes.h"
#include "system/timer.h"
#include "system/generic/printf.h"

#include "ble_debug.h"
#include "ble_debug_gatt.h"
#include "led_driver.h"
#include "user_config.h"

/** 诊断打印限频：50ms 定时器 × 20 = 1 秒一行 */
#define BLE_DEBUG_DIAG_EVERY   20u

#if USER_DEBUG_CONSOLE_ENABLE

/* ==================================================================== */
/* §1 静态状态                                                          */
/* ==================================================================== */

/** 环形缓冲（4 字节对齐，方便协议栈直接取用） */
static uint8_t ble_debug_ring[BLE_DEBUG_RING_BYTES] __attribute__((aligned(4)));
/** 写位置：只有应用任务改 */
static volatile uint16_t ble_debug_ring_head;
/** 读位置：只有搬运方改 */
static volatile uint16_t ble_debug_ring_tail;

/** printf 的格式化缓冲；本工程只有 led_app 线程打印，故用静态缓冲省栈 */
static char ble_debug_format_buffer[BLE_DEBUG_FORMAT_BYTES];

/** 发送暂存槽：协议栈会把数据拷进自己的发送缓存，双槽防覆盖 */
static uint8_t ble_debug_tx_slot[BLE_DEBUG_TX_SLOT_COUNT][BLE_DEBUG_TX_SLOT_BYTES];
static uint8_t ble_debug_tx_slot_index;

/** 搬运定时器 id，0 表示没建 */
static u16 ble_debug_timer_id;
/** 搬运进行中标志：定时器与"可以发了"事件不要同时动环形缓冲 */
static volatile uint8_t ble_debug_tx_busy;
/** 诊断打印的限频计数（每 N 次打一行） */
static uint16_t ble_debug_diag_count;
static uint16_t ble_debug_drop_count;

/* ==================================================================== */
/* §2 环形缓冲                                                          */
/* ==================================================================== */

/**
 * @brief  清空环形缓冲（未连接时丢弃用）
 * @note   与写者并发时最多丢掉半条日志，不会越界。
 */
static void ble_debug_ring_clear(void)
{
    ble_debug_ring_head = 0u;
    ble_debug_ring_tail = 0u;
}

/**
 * @brief  取缓冲里已有的字节数
 * @return 0 ~ BLE_DEBUG_RING_BYTES-1
 */
static uint16_t ble_debug_ring_used(void)
{
    uint16_t head = ble_debug_ring_head;
    uint16_t tail = ble_debug_ring_tail;

    if (head >= tail) {
        return (uint16_t)(head - tail);
    }
    return (uint16_t)(BLE_DEBUG_RING_BYTES - tail + head);
}

/**
 * @brief  从缓冲里拷一段连续数据到暂存槽（自动绕回）
 * @param  slot  目标暂存槽
 * @param  bytes 要拷的字节数
 */
static void ble_debug_ring_copy(uint8_t *slot, uint16_t bytes)
{
    uint16_t index;
    uint16_t position = ble_debug_ring_tail;

    for (index = 0u; index < bytes; index++) {
        slot[index] = ble_debug_ring[position];
        position++;
        if (position >= BLE_DEBUG_RING_BYTES) {
            position = 0u;
        }
    }
}

void ble_debug_puts(const char *text)
{
    uint16_t head;
    uint16_t length;
    uint16_t index;

    if (text == 0) {
        return;
    }
    length = (uint16_t)strlen(text);
    if (length > BLE_DEBUG_RING_BYTES) {
        length = (uint16_t)BLE_DEBUG_RING_BYTES; /* 超长直接截断 */
    }

    head = ble_debug_ring_head;
    for (index = 0u; index < length; index++) {
        uint16_t next = (uint16_t)(head + 1u);
        uint16_t tail;

        if (next >= BLE_DEBUG_RING_BYTES) {
            next = 0u;
        }
        if (next == ble_debug_ring_tail) {
            /* 满了：丢最旧的一个字节，保证新日志能进来 */
            tail = (uint16_t)(ble_debug_ring_tail + 1u);
            if (tail >= BLE_DEBUG_RING_BYTES) {
                tail = 0u;
            }
            ble_debug_ring_tail = tail;
        }
        ble_debug_ring[head] = (uint8_t)text[index];
        head = next;
        /* 先写数据再挪 head：读者看到 head 时这一字节一定已经就位 */
        ble_debug_ring_head = head;
    }
}

int ble_debug_printf(const char *fmt, ...)
{
    __builtin_va_list args;
    int length;

    if (fmt == 0) {
        return 0;
    }

    ble_debug_format_buffer[BLE_DEBUG_FORMAT_BYTES - 1u] = '\0';
    va_start(args, fmt);
    length = vsnprintf(ble_debug_format_buffer, (unsigned long)BLE_DEBUG_FORMAT_BYTES, fmt, args);
    va_end(args);
    if (length <= 0) {
        return length;
    }
    ble_debug_format_buffer[BLE_DEBUG_FORMAT_BYTES - 1u] = '\0';

#if USER_DEBUG_UART_ENABLE
    /* 通道 1：串口直出（诊断模式，和 BLE 同时开） */
    printf("%s", ble_debug_format_buffer);
#endif

#if USER_DEBUG_CONSOLE_ENABLE
    /* 通道 2：BLE 通知；没连上/没订阅就不用往环形缓冲里塞了 */
    if (ble_debug_gatt_can_notify() != 0u) {
        ble_debug_puts(ble_debug_format_buffer);
    }
#if USER_DEBUG_UART_ENABLE
    else if (ble_debug_gatt_is_connected() != 0u) {
        /* 已连接但 CCC 还是 0（没订阅）：限频提示，避免每行日志都刷一条 */
        ble_debug_drop_count++;
        if (ble_debug_drop_count >= BLE_DEBUG_DIAG_EVERY) {
            ble_debug_drop_count = 0u;
            printf("[ble] drop (not subscribed)\n");
        }
    }
#endif
#endif
    return length;
}

/* ==================================================================== */
/* §3 日志搬运                                                          */
/* ==================================================================== */

/**
 * @brief  从环形缓冲里取一包发给协议栈
 * @return 1 已交给协议栈；0 没数据 / 没订阅 / 发送缓存已满
 */
static uint8_t ble_debug_send_one_packet(void)
{
    uint16_t used = ble_debug_ring_used();
    uint16_t payload = ble_debug_gatt_payload_bytes();
    uint16_t chunk;
    uint16_t tail;
    uint8_t *slot;

    if (used == 0u) {
        return 0u;
    }
    chunk = (used > payload) ? payload : used;

    slot = ble_debug_tx_slot[ble_debug_tx_slot_index];
    ble_debug_ring_copy(slot, chunk);
    if (ble_debug_gatt_send(slot, chunk) == 0u) {
        return 0u;
    }

    ble_debug_tx_slot_index++;
    if (ble_debug_tx_slot_index >= BLE_DEBUG_TX_SLOT_COUNT) {
        ble_debug_tx_slot_index = 0u;
    }

    tail = (uint16_t)(ble_debug_ring_tail + chunk);
    if (tail >= BLE_DEBUG_RING_BYTES) {
        tail = (uint16_t)(tail - BLE_DEBUG_RING_BYTES);
    }
    ble_debug_ring_tail = tail;
    return 1u;
}

/**
 * @brief  把缓冲里的日志尽量推出去（50ms 定时器与 ATT_EVENT_CAN_SEND_NOW 共用）
 * @note   没连接 / 主机没订阅通知时整条缓冲直接丢弃，不阻塞、不占资源。
 */
static void ble_debug_tx_flush(void)
{
    uint8_t packet_count;

    if (ble_debug_tx_busy != 0u) {
        return; /* 另一个上下文正在搬，本次放弃，50ms 后自然会再来 */
    }
    if (ble_debug_gatt_can_notify() == 0u) {
        ble_debug_ring_clear();
        return;
    }

    ble_debug_tx_busy = 1u;
    for (packet_count = 0u; packet_count < BLE_DEBUG_TX_PACKETS_PER_TICK; packet_count++) {
        if (ble_debug_send_one_packet() == 0u) {
            break;
        }
    }
    ble_debug_tx_busy = 0u;
}

/**
 * @brief  50ms 定时器：周期把日志推出去，并每秒打一行发送侧状态
 */
static void ble_debug_tx_timer(void *priv)
{
    (void)priv;

#if USER_DEBUG_UART_ENABLE
    ble_debug_diag_count++;
    if (ble_debug_diag_count >= BLE_DEBUG_DIAG_EVERY) {
        ble_debug_diag_count = 0u;
        ble_debug_gatt_dump_state(); /* [ble] tx conn=.. is_on=.. ccc=.. payload=.. */
    }
#endif
    ble_debug_tx_flush();
}

/* ==================================================================== */
/* §4 开机灯带信标（上板定位用，BLE_DEBUG_BEACON_ENABLE 关掉就是空函数） */
/* ==================================================================== */

#if BLE_DEBUG_BEACON_ENABLE

/** 信标是否已经用过了（用来在组与组之间插一段静默，方便数次数） */
static uint8_t ble_debug_beacon_used;

/**
 * @brief  延时若干 tick（1 tick = 10ms），让出 CPU 给其它任务
 * @param  ticks 0 ~ 255
 */
static void ble_debug_beacon_wait(uint8_t ticks)
{
    while (ticks != 0u) {
        os_time_dly(1);
        ticks--;
    }
}

/**
 * @brief  三路占空比清零（信标收尾）
 */
static void ble_debug_beacon_clear(void)
{
    led_driver_set_duty(LED_CHANNEL_RED, 0u);
    led_driver_set_duty(LED_CHANNEL_GREEN, 0u);
    led_driver_set_duty(LED_CHANNEL_BLUE, 0u);
}

void ble_debug_beacon(uint8_t flash_count)
{
    uint8_t index;

    if (flash_count == 0u) {
        return;
    }

    /* 业务线程可能还没把 PWM 初始化完，这里先补一次 */
    (void)led_driver_init();
    /* 暂停动画输出：不暂停的话 10ms 后就被业务线程覆盖了 */
    led_driver_hold_output(1u);

    /* 组间静默：第二组开始前先黑 400ms，否则 1/2/3 次数分不清 */
    if (ble_debug_beacon_used != 0u) {
        ble_debug_beacon_wait(BLE_DEBUG_BEACON_GAP_TICKS);
    }
    ble_debug_beacon_used = 1u;

    for (index = 0u; index < flash_count; index++) {
        led_driver_set_duty(LED_CHANNEL_RED, 0u);
        led_driver_set_duty(LED_CHANNEL_GREEN, 0u);
        led_driver_set_duty(LED_CHANNEL_BLUE, (uint16_t)LED_DUTY_FULL);
        ble_debug_beacon_wait(BLE_DEBUG_BEACON_ON_TICKS);
        led_driver_set_duty(LED_CHANNEL_BLUE, 0u);
        ble_debug_beacon_wait(BLE_DEBUG_BEACON_OFF_TICKS);
    }

    /* 收尾：三路全灭，交还动画引擎 */
    ble_debug_beacon_clear();
    led_driver_hold_output(0u);
}

#else /* BLE_DEBUG_BEACON_ENABLE == 0 */

void ble_debug_beacon(uint8_t flash_count)
{
    (void)flash_count;
}

#endif /* BLE_DEBUG_BEACON_ENABLE */

/* ==================================================================== */
/* §5 对外接口                                                          */
/* ==================================================================== */

void ble_debug_init(void)
{
    /* 协议栈一侧：只建广播自愈定时器 + 复位状态；GATT 由协议栈回调 ble_profile_init() 注册 */
    ble_debug_gatt_init();
    /* 协议栈说"现在可以发了"时，抢在 50ms 周期之前把积压推出去 */
    ble_debug_gatt_set_tx_ready_cb(ble_debug_tx_flush);

    /* 日志搬运定时器：重复调用时不再重复建 */
    if (ble_debug_timer_id == 0u) {
        ble_debug_timer_id = sys_timer_add(NULL, ble_debug_tx_timer,
                                           (u32)BLE_DEBUG_TX_PERIOD_MS);
    }
}

uint8_t ble_debug_is_connected(void)
{
    return ble_debug_gatt_is_connected();
}

/* ==================================================================== */
/* §6 SDK 挂接点：bt_ble_init / bt_ble_exit / bt_ble_adv_enable         */
/* ==================================================================== */

void bt_ble_init(void)
{
    USER_BOOT_LOG("bt init");
#if USER_DEBUG_UART_ENABLE
    printf("[ble] bt_ble_init\n");
#endif

    /*
     * 只负责"广播"：设备名 + 广播参数 + 广播/扫描响应数据 + 开广播。
     * GATT（att_server_init）**不在这里注册** —— 协议栈在 BLE 控制器就绪后
     * 会回调 ble_profile_init()，那里才是注册 GATT 的正确时机。
     * 若此刻 GATT 还没就绪，adv_start() 只备料不开广播，等 ble_profile_init()
     * 或 1 秒自愈定时器补开。
     * 注意：与 USER_DEBUG_UART_ENABLE 无关，串口开着也照常初始化 BLE。
     */
    ble_debug_beacon(1u);          /* 信标 1：SDK 的 BT 初始化完成钩子被调到了 */

    ble_debug_gatt_adv_start();

    /* 日志搬运定时器 + 广播自愈定时器 */
    ble_debug_init();
}

void bt_ble_exit(void)
{
    ble_debug_gatt_adv_stop();
    ble_debug_ring_clear();
}

void bt_ble_adv_enable(u8 enable)
{
    if (enable != 0u) {
        ble_debug_gatt_adv_start();
    } else {
        ble_debug_gatt_adv_stop();
    }
}

#else /* USER_DEBUG_CONSOLE_ENABLE == 0：整个 BLE 调试模块不参与编译 */

void bt_ble_init(void)
{
    /* 调试控制台关闭：不注册 GATT、不广播，BLE 不工作 */
}

void bt_ble_exit(void)
{
    /* 调试控制台关闭：留空 */
}

void bt_ble_adv_enable(u8 enable)
{
    /* 调试控制台关闭：不广播 */
    (void)enable;
}

#endif /* USER_DEBUG_CONSOLE_ENABLE */
