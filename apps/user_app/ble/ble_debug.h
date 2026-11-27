/**
 * @file    ble_debug.h
 * @brief   BLE 调试控制台（通用模块）：把调试打印经 BLE 通知发到手机/上位机
 * @depend  <stdint.h>（不使用任何 SDK 头，方便被任意文件包含）
 *
 * 本目录（apps/user_app/ble/）自包含：整目录复制到新工程、把目录名加进
 * Makefile 的源文件收集列表即可用。所有可调参数都是下面这组宏
 * （UUID、广播字节、名字前缀、缓冲大小、分片长度）。
 *
 * 新工程最少要有三个挂接点：sys_timer_add()、att_server_*（att.h）、
 * bt_ble_init()/bt_ble_exit()/bt_ble_adv_enable()（后三个由本模块提供实现）。
 *
 * 日志流：ble_debug_printf() → 1KB 环形缓冲 → 50ms 定时器
 *         → att_server_notify（仅"已连接且主机订阅了 CCC"时）。
 *
 * 通道用行业标准 Nordic UART Service（NUS），全工程统一：
 *   服务 6E400001-… / TX 通知 6E400003-…（日志）/ RX 写 6E400002-…（控制，暂不用）
 * 广播 31 字节：Flags(3) + 128-bit 服务 UUID(18) + 厂商数据(10)；
 * 扫描响应里放名字 "DBG-" + MAC 末两字节。
 */

#ifndef __BLE_DEBUG_H__
#define __BLE_DEBUG_H__

#include <stdint.h>

/* ==================================================================== */
/* §1 通道 UUID（Nordic UART Service）                                   */
/* ==================================================================== */

/** 服务 UUID（文本形式，只用于文档/日志，协议栈里用下面的小端字节数组） */
#define BLE_DEBUG_SERVICE_UUID_TEXT   "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
/** 日志通知特征 UUID（设备→主机，相当于 TX） */
#define BLE_DEBUG_LOG_UUID_TEXT       "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"
/** 控制写特征 UUID（主机→设备，相当于 RX，本期先注册不用） */
#define BLE_DEBUG_CTRL_UUID_TEXT      "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"

/**
 * 128-bit UUID 在杰理 SDK 的属性表和广播数据里**按小端存放**：
 * 也就是把 UUID 文本按 16 个字节写下来，再整体倒序。
 * 例：6E400001-B5A3-F393-E0A9-E50E24DCCA9E
 *     文本 6e 40 00 01 b5 a3 f3 93 e0 a9 e5 00 24 dc ca 9e
 *     倒序 9e ca dc 24 00 e5 a9 e0 93 f3 a3 b5 01 00 40 6e
 */
#define BLE_DEBUG_UUID_SERVICE_LE                                             \
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,                           \
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e

#define BLE_DEBUG_UUID_LOG_LE                                                 \
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,                           \
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x40, 0x6e

#define BLE_DEBUG_UUID_CTRL_LE                                                \
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,                           \
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x40, 0x6e

/* ==================================================================== */
/* §2 广播内容                                                          */
/* ==================================================================== */

/** 设备名前缀；完整名字 = 前缀 + MAC 末两字节的十六进制（如 DBG-3F1A） */
#define BLE_DEBUG_NAME_PREFIX         "DBG-"
/** 名字缓冲字节数（含结束符），"DBG-" + 4 位十六进制 = 8 字节，留一点余量 */
#define BLE_DEBUG_NAME_BYTES          16u

/** 广播标志：bit1 通用可发现 + bit2 不支持经典蓝牙（单模 BLE） */
#define BLE_DEBUG_ADV_FLAGS           0x06u
/** 广播类型 0x00 = ADV_IND（可连接、可扫描的非定向广播） */
#define BLE_DEBUG_ADV_TYPE            0x00u
/** 广播信道 bit0/1/2 = 37/38/39 三个通道全开 */
#define BLE_DEBUG_ADV_CHANNEL         0x07u
/** 广播周期，单位 0.625ms：160 × 0.625 = 100ms */
#define BLE_DEBUG_ADV_INTERVAL        160u
/** 广播自愈检查周期（毫秒）：1 秒；未连接又发现"没在广播"就重开一次 */
#define BLE_DEBUG_ADV_CHECK_MS        1000u
/** BLE 4.0 单个广播/扫描响应包的上限（31 字节，来自蓝牙核心规范） */
#define BLE_DEBUG_ADV_PACKET_MAX      31u

/** EIR 数据类型（蓝牙核心规范 Supplement 的 AD Type） */
#define BLE_DEBUG_EIR_FLAGS           0x01u
#define BLE_DEBUG_EIR_UUID128         0x07u /* Complete list of 128-bit Service UUIDs */
#define BLE_DEBUG_EIR_LOCAL_NAME      0x09u /* Complete Local Name */
#define BLE_DEBUG_EIR_MANUFACTURER    0xFFu /* Manufacturer Specific Data */

/** 厂商自定义数据 8 字节：0xFFFF(未分配厂商) + "DBGC" + 版本 1 + 通道 1(日志控制台) */
#define BLE_DEBUG_MANUFACTURER_BYTES  8u
#define BLE_DEBUG_MANUFACTURER_DATA                                        \
    0xff, 0xff, 'D', 'B', 'G', 'C', 0x01, 0x01

/* ==================================================================== */
/* §3 日志管道                                                          */
/* ==================================================================== */

/** 环形缓冲字节数：满了丢最旧的数据（未连接时整条丢弃） */
#define BLE_DEBUG_RING_BYTES          1024u
/** 一次 printf 格式化后的最长字节数（超出截断） */
#define BLE_DEBUG_FORMAT_BYTES        256u
/** 搬运周期（毫秒）：50ms 一次，够 1 秒一条心跳用 */
#define BLE_DEBUG_TX_PERIOD_MS        50u
/** 本地 ATT MTU 上限（23 ~ 517）；23 是协议默认值，64 足够打日志 */
#define BLE_DEBUG_ATT_MTU_BYTES       64u
/** 单个通知包最大负载 = MTU - 3（ATT 头 3 字节） */
#define BLE_DEBUG_TX_SLOT_BYTES       (BLE_DEBUG_ATT_MTU_BYTES - 3u)
/** 发送暂存槽个数：协议栈会把数据拷进自己的发送缓存，2 个槽足够且能防覆盖 */
#define BLE_DEBUG_TX_SLOT_COUNT       2u
/** 一个 50ms 周期内最多连续发几包（防止定时器里待太久） */
#define BLE_DEBUG_TX_PACKETS_PER_TICK 8u
/** 未协商 MTU 时的默认值（蓝牙规范最小 23） */
#define BLE_DEBUG_ATT_MTU_DEFAULT     23u

/* ==================================================================== */
/* §3.1 开机灯带信标（上板定位用）                                       */
/* ==================================================================== */

/**
 * 1 = 打开开机灯带信标：初始化阶段用蓝灯闪几下告诉现场"代码跑到哪一步"。
 * 0 = 关闭，一行代码都不编（量产请关）。
 *
 * 闪法（100ms 亮 + 100ms 灭，组间隔 400ms）：1 次 = 进了 bt_ble_init()，
 * 2 次 = 进了 ble_profile_init()，3 次 = 已下发 ble_op_adv_enable(1)。
 * 信标期间暂停动画输出并阻塞（os_time_dly 让出 CPU），三组共约 1.8 秒；
 * 确认广播正常后请改成 0。
 */
#define BLE_DEBUG_BEACON_ENABLE       1

/** 蓝灯亮的时间：10 个 tick（1 tick = 10ms）= 100ms */
#define BLE_DEBUG_BEACON_ON_TICKS     10u
/** 蓝灯灭的时间：100ms */
#define BLE_DEBUG_BEACON_OFF_TICKS    10u
/** 组与组之间的静默：40 个 tick = 400ms，用来"数次数" */
#define BLE_DEBUG_BEACON_GAP_TICKS    40u

/** ATT 发送模块的控制块大小，协议栈固定要求 138 字节，不要改 */
#define BLE_DEBUG_ATT_CTRL_BLOCK_BYTES 138u
/** ATT 发送缓存（协议栈 outgoing 队列）字节数，够放几包即可 */
#define BLE_DEBUG_ATT_SEND_BUF_BYTES  256u

/* ==================================================================== */
/* §4 对外接口（只有这 4 个）                                            */
/* ==================================================================== */

/**
 * @brief  初始化 BLE 调试控制台：注册 GATT 服务 + 建广播 + 起搬运定时器
 * @note   由 bt_ble_init() 调用（SDK 在蓝牙初始化完成后回调），重复调用无副作用；
 *         必须在协议栈起来之后调用，不能放到 late_initcall 里。
 */
void ble_debug_init(void);

/**
 * @brief  把一段字符串塞进日志环形缓冲（不阻塞、不发送）
 * @param  text 以 '\0' 结尾的字符串；NULL 直接忽略
 * @note   缓冲满时丢最旧的字节；超过缓冲长度的字符串会被截断。
 *         可在任意任务上下文调用，只做内存拷贝。
 */
void ble_debug_puts(const char *text);

/**
 * @brief  格式化打印到 BLE 调试通道（替代 printf）
 * @param  fmt 格式串，语义同 printf
 * @return 格式化后的字节数（<=0 表示没输出）
 * @note   用 256 字节静态缓冲格式化（不占栈），因此**不能被多个任务同时调用**；
 *         本工程只有 led_app 线程打印，满足该前提。
 */
int ble_debug_printf(const char *fmt, ...);

/**
 * @brief  查询 BLE 是否已连接
 * @return 1 已连接；0 未连接（返回值与 SDK 的 u8 是同一底层类型）
 * @note   只反映链路状态，不代表对端已订阅通知（订阅状态由 CCC 决定）。
 */
uint8_t ble_debug_is_connected(void);

/**
 * @brief  开机灯带信标：蓝灯闪 flash_count 次，闪完清零并把灯交还动画引擎
 * @param  flash_count 闪几次（1/2/3）；0 = 不闪
 * @note   BLE_DEBUG_BEACON_ENABLE = 0 时是空函数（调用点不用加 #if）。
 *         每闪 100ms + 灭 100ms，组间静默 400ms；会阻塞调用者约 0.2~0.6 秒
 *         （os_time_dly 让出 CPU，不影响看门狗）。
 */
void ble_debug_beacon(uint8_t flash_count);

#endif /* __BLE_DEBUG_H__ */
