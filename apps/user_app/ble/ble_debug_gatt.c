/**
 * @file    ble_debug_gatt.c
 * @brief   BLE 调试控制台的 GATT / 广播层：属性表、ATT 回调、广播内容、协议栈事件
 * @depend  system/includes.h、btstack 系列头、ble_debug.h、ble_debug_gatt.h、user_config.h
 *
 * 只做协议栈一侧：属性表（NUS + GAP 设备名）、读写回调、连接/断连/MTU 事件、广播拼装。
 * 日志管道在 ble_debug.c，通过 ble_debug_gatt_*() 驱动本层发送。
 */

#include <string.h>

#include "system/includes.h"
#include "btstack/bluetooth.h"
#include "bt_common.h"

#include "ble_debug.h"
#include "ble_debug_gatt.h"
#include "user_config.h"

#if USER_DEBUG_CONSOLE_ENABLE

/* ==================================================================== */
/* §1 属性表                                                            */
/* ==================================================================== */

/**
 * 属性表句柄对照（改下面 ble_debug_profile_data[] 时**必须**同步核对这张表）：
 *
 *   0x0001  GAP service
 *   0x0002  char decl        (2a00 设备名)
 *   0x0003  name value
 *   0x0004  NUS service
 *   0x0005  log char decl
 *   0x0006  log value        ← notify 用这个 (BLE_DEBUG_HANDLE_LOG_VALUE)
 *   0x0007  log CCCD         ← 订阅状态看这个 (BLE_DEBUG_HANDLE_LOG_CCCD)
 *   0x0008  ctrl char decl
 *   0x0009  ctrl value
 */
#define BLE_DEBUG_HANDLE_GAP_NAME_VALUE   0x0003u
#define BLE_DEBUG_HANDLE_LOG_VALUE        0x0006u
#define BLE_DEBUG_HANDLE_LOG_CCCD         0x0007u
#define BLE_DEBUG_HANDLE_CTRL_VALUE       0x0009u

/**
 * 属性表格式（照抄 le_trans_data.h 由 gatt_inc_generator 生成的约定）：
 *   每项 = [总长度(2)] [标志(2)] [handle(2)] [类型/值]，总长度含这 6 个字节。
 * 128-bit UUID 按小端（16 字节倒序）存放，见 ble_debug.h 里的说明。
 * 结尾的 0x00,0x00 是"表结束"标记。
 */
static const uint8_t ble_debug_profile_data[] = {
    /* 0x0001 PRIMARY_SERVICE 1800（GAP：让主机能按标准方式读到设备名） */
    0x0a, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x28, 0x00, 0x18,
    /* 0x0002 CHARACTERISTIC 2a00 READ | DYNAMIC */
    0x0d, 0x00, 0x02, 0x00, 0x02, 0x00, 0x03, 0x28, 0x02, 0x03, 0x00, 0x00, 0x2a,
    /* 0x0003 VALUE 2a00：设备名（内容由读回调动态给出） */
    0x08, 0x00, 0x02, 0x01, 0x03, 0x00, 0x00, 0x2a,

    /* 0x0004 PRIMARY_SERVICE：NUS 服务（128-bit） */
    0x18, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00, 0x28, BLE_DEBUG_UUID_SERVICE_LE,
    /* 0x0005 CHARACTERISTIC：日志通知（NOTIFY，128-bit） */
    0x1b, 0x00, 0x02, 0x00, 0x05, 0x00, 0x03, 0x28, 0x10, 0x06, 0x00,
    BLE_DEBUG_UUID_LOG_LE,
    /* 0x0006 VALUE：日志通知的值（设备→主机） */
    0x16, 0x00, 0x10, 0x02, 0x06, 0x00, BLE_DEBUG_UUID_LOG_LE,
    /* 0x0007 CLIENT_CHARACTERISTIC_CONFIGURATION：主机订阅开关 */
    0x0a, 0x00, 0x0a, 0x01, 0x07, 0x00, 0x02, 0x29, 0x00, 0x00,

    /* 0x0008 CHARACTERISTIC：控制写（WRITE | WRITE_WITHOUT_RESPONSE，128-bit） */
    0x1b, 0x00, 0x02, 0x00, 0x08, 0x00, 0x03, 0x28, 0x0c, 0x09, 0x00,
    BLE_DEBUG_UUID_CTRL_LE,
    /* 0x0009 VALUE：控制的值（主机→设备，本期只收不用） */
    0x16, 0x00, 0x0c, 0x02, 0x09, 0x00, BLE_DEBUG_UUID_CTRL_LE,

    /* 表结束 */
    0x00, 0x00,
};

/* ==================================================================== */
/* §2 静态状态                                                          */
/* ==================================================================== */

/** ATT 发送模块的 RAM（协议栈接管，必须 4 字节对齐） */
#define BLE_DEBUG_ATT_RAM_BYTES                                              \
    (BLE_DEBUG_ATT_CTRL_BLOCK_BYTES + BLE_DEBUG_ATT_MTU_BYTES +              \
     BLE_DEBUG_ATT_SEND_BUF_BYTES)
static u8 ble_debug_att_ram[BLE_DEBUG_ATT_RAM_BYTES] __attribute__((aligned(4)));

/** 设备名（"DBG-" + MAC 末两字节） */
static char ble_debug_name[BLE_DEBUG_NAME_BYTES];
static uint8_t ble_debug_name_length;

/** 广播/扫描响应拼装缓冲（放静态区，别压在协议栈任务的小栈上） */
static uint8_t ble_debug_adv_buffer[BLE_DEBUG_ADV_PACKET_MAX];
static uint8_t ble_debug_rsp_buffer[BLE_DEBUG_ADV_PACKET_MAX];

/** 当前连接句柄，0 表示没连 */
static hci_con_handle_t ble_debug_con_handle;
/** 是否已连接 */
static volatile uint8_t ble_debug_connected;
/** 单包最大负载（= MTU - 3，且不超过暂存槽大小） */
static uint16_t ble_debug_payload = BLE_DEBUG_ATT_MTU_DEFAULT - 3u;
/** 状态 1：GATT（ATT 服务端）是否已注册（由 ble_profile_init() 置位） */
static uint8_t ble_debug_att_is_inited;
/** 状态 2：我们最后一次下发的广播开关是否为"开"（与上面那个状态分开记） */
static uint8_t ble_debug_adv_is_on;
/** "广播自愈"日志是否已经打过（同一个异常状态只打一条，别刷屏） */
static uint8_t ble_debug_adv_restart_logged;
/** 广播自愈定时器 id */
static u16 ble_debug_adv_timer_id;
/** 信标 3（广播指令已下发）是否已经闪过，只闪一次 */
static uint8_t ble_debug_adv_beacon_done;
/** "协议栈说现在可以发了"的回调（日志管道注册，可为 NULL） */
static ble_debug_tx_ready_cb_t ble_debug_tx_ready_cb;

/* ==================================================================== */
/* §3 广播                                                              */
/* ==================================================================== */

/**
 * @brief  往 EIR 缓冲里追加一段(长度 + 类型 + 内容)
 * @param  buffer       目标缓冲（>= BLE_DEBUG_ADV_PACKET_MAX 字节）
 * @param  offset       当前已用字节数
 * @param  type         AD Type
 * @param  value        内容
 * @param  value_length 内容字节数
 * @return 追加后的偏移；放不下时原样返回（整段丢弃，绝不越界）
 */
static uint8_t ble_debug_eir_push(uint8_t *buffer, uint8_t offset, uint8_t type,
                                  const uint8_t *value, uint8_t value_length)
{
    uint16_t needed = (uint16_t)offset + (uint16_t)value_length + 2u;

    if (needed > BLE_DEBUG_ADV_PACKET_MAX) {
        return offset;
    }
    buffer[offset] = (uint8_t)(value_length + 1u);
    buffer[offset + 1u] = type;
    if (value_length != 0u) {
        memcpy(&buffer[offset + 2u], value, value_length);
    }
    return (uint8_t)needed;
}

/**
 * @brief  拼设备名："DBG-" + MAC 末两字节的十六进制（如 DBG-3F1A）
 */
static void ble_debug_build_name(void)
{
    static const char hex_char[] = "0123456789ABCDEF";
    const char *prefix = BLE_DEBUG_NAME_PREFIX;
    uint8_t prefix_bytes = (uint8_t)(sizeof(BLE_DEBUG_NAME_PREFIX) - 1u);
    uint8_t mac[6];
    uint8_t index;

    memset(mac, 0, sizeof(mac));
    if (le_controller_get_mac(mac) != 0) {
        memset(mac, 0, sizeof(mac)); /* 取不到地址就退化成 DBG-0000 */
    }

    if ((uint16_t)prefix_bytes + 5u > BLE_DEBUG_NAME_BYTES) {
        prefix_bytes = (uint8_t)(BLE_DEBUG_NAME_BYTES - 5u);
    }
    for (index = 0u; index < prefix_bytes; index++) {
        ble_debug_name[index] = prefix[index];
    }

    /*
     * MAC 在控制器里按小端存放：mac[0] 是最低位。
     * 所以"末两字节"（显示顺序最后两个字节）依次是 mac[1]、mac[0]。
     */
    ble_debug_name[prefix_bytes] = hex_char[(mac[1] >> 4) & 0x0fu];
    ble_debug_name[prefix_bytes + 1u] = hex_char[mac[1] & 0x0fu];
    ble_debug_name[prefix_bytes + 2u] = hex_char[(mac[0] >> 4) & 0x0fu];
    ble_debug_name[prefix_bytes + 3u] = hex_char[mac[0] & 0x0fu];
    ble_debug_name[prefix_bytes + 4u] = '\0';
    ble_debug_name_length = (uint8_t)(prefix_bytes + 4u);
}

/**
 * @brief  备料：设备名 + 广播参数 + 广播/扫描响应数据（不含"开广播"动作）
 * @note   广播包：Flags + 128-bit 服务 UUID + 厂商自定义数据，正好 31 字节；
 *         设备名放扫描响应，避免 31 字节装不下。
 *         每次重开广播都重做一遍，名字里的 MAC 后两字节也就跟着刷新。
 */
static void ble_debug_adv_setup(void)
{
    static const uint8_t service_uuid[16] = {BLE_DEBUG_UUID_SERVICE_LE};
    static const uint8_t manufacturer[BLE_DEBUG_MANUFACTURER_BYTES] = {
        BLE_DEBUG_MANUFACTURER_DATA
    };
    static const uint8_t flags = BLE_DEBUG_ADV_FLAGS;
    uint8_t offset = 0u;

    ble_debug_build_name();
    ble_op_set_adv_param(BLE_DEBUG_ADV_INTERVAL, BLE_DEBUG_ADV_TYPE, BLE_DEBUG_ADV_CHANNEL);

    offset = ble_debug_eir_push(ble_debug_adv_buffer, offset, BLE_DEBUG_EIR_FLAGS,
                                &flags, 1u);
    offset = ble_debug_eir_push(ble_debug_adv_buffer, offset, BLE_DEBUG_EIR_UUID128,
                                service_uuid, 16u);
    offset = ble_debug_eir_push(ble_debug_adv_buffer, offset, BLE_DEBUG_EIR_MANUFACTURER,
                                manufacturer, BLE_DEBUG_MANUFACTURER_BYTES);
    ble_op_set_adv_data(offset, ble_debug_adv_buffer);
    BLE_DIAG("adv data len=%d", (int)offset);

    offset = 0u;
    offset = ble_debug_eir_push(ble_debug_rsp_buffer, offset, BLE_DEBUG_EIR_LOCAL_NAME,
                                (const uint8_t *)ble_debug_name, ble_debug_name_length);
    ble_op_set_rsp_data(offset, ble_debug_rsp_buffer);
    BLE_DIAG("rsp data len=%d name=%s", (int)offset, ble_debug_name);
}

void ble_debug_gatt_adv_start(void)
{
    if (ble_debug_con_handle != 0u) {
        return; /* 已连接时不能开广播 */
    }

    ble_debug_adv_setup();
    BLE_DIAG("adv param ok");

    if (ble_debug_att_is_inited == 0u) {
        /*
         * GATT 还没注册（协议栈还没回调 ble_profile_init()）：
         * 这时候开广播没有意义，先记成"没在广播"，等 ble_profile_init()
         * 或 1 秒自愈定时器再来开。
         */
        ble_debug_adv_is_on = 0u;
        BLE_DIAG("adv wait att");
        return;
    }

    BLE_DIAG("adv enable call");
    {
        int adv_ret = (int)ble_op_adv_enable(1);

        BLE_DIAG("adv enable ret=%d", adv_ret);
    }
    ble_debug_adv_is_on = 1u;

    if (ble_debug_adv_beacon_done == 0u) {
        ble_debug_adv_beacon_done = 1u;
        ble_debug_beacon(3u); /* 信标 3：广播指令已经真的下发下去了 */
    }
}

void ble_debug_gatt_adv_stop(void)
{
    ble_op_adv_enable(0);
    ble_debug_adv_is_on = 0u;
}

/**
 * @brief  广播自愈：1 秒看一次，未连接且"没在广播"就重开一次（同一状态只打一条日志）
 * @note   现场扫不到设备时，日志里能看到 "[ble] adv restart"，据此判断是
 *         广播没起来（而不是名称/过滤配置的问题）。
 */
static void ble_debug_adv_check_timer(void *priv)
{
    (void)priv;

    if (ble_debug_att_is_inited == 0u) {
        return; /* GATT 还没注册，先等 ble_profile_init() */
    }
    if (ble_debug_con_handle != 0u) {
        return; /* 已连接，广播由协议栈自己停着 */
    }
    if (ble_debug_adv_is_on != 0u) {
        return; /* 认为正在广播 */
    }

    ble_debug_gatt_adv_start();
    if (ble_debug_adv_restart_logged == 0u) {
        ble_debug_adv_restart_logged = 1u;
        BLE_DIAG("adv restart (connected=%d, is_on=%d)",
                 (int)ble_debug_connected, (int)ble_debug_adv_is_on);
    }
}

/* ==================================================================== */
/* §4 ATT 回调与协议栈事件                                              */
/* ==================================================================== */

/**
 * @brief  ATT 读回调：只服务设备名与 CCC 两处
 */
static uint16_t ble_debug_att_read_cb(uint16_t con_handle, uint16_t att_handle,
                                      uint16_t offset, uint8_t *buffer, uint16_t buffer_size)
{
    (void)con_handle;

    if (att_handle == BLE_DEBUG_HANDLE_LOG_CCCD) {
        if (buffer != 0) {
            buffer[0] = (uint8_t)att_get_ccc_config(att_handle);
            buffer[1] = 0u;
        }
        return 2u;
    }

    if (att_handle == BLE_DEBUG_HANDLE_GAP_NAME_VALUE) {
        if ((offset >= ble_debug_name_length) ||
            ((uint16_t)(offset + buffer_size) > ble_debug_name_length)) {
            return 0u;
        }
        if (buffer != 0) {
            memcpy(buffer, &ble_debug_name[offset], buffer_size);
            return buffer_size;
        }
        return ble_debug_name_length;
    }
    return 0u;
}

/**
 * @brief  ATT 写回调：主机写 CCC 就是"订阅/退订通知"
 * @note   控制特征先只收不用，返回 0 表示写成功。
 */
static int ble_debug_att_write_cb(uint16_t con_handle, uint16_t att_handle,
                                  uint16_t transaction_mode, uint16_t offset,
                                  uint8_t *buffer, uint16_t buffer_size)
{
    /* 关键诊断：能看出主机到底写了哪个句柄、值是不是 0x0001（订阅） */
    BLE_DIAG("write handle=0x%x len=%d val=0x%02x", (unsigned)att_handle, (int)buffer_size,
             (unsigned)(((buffer != 0) && (buffer_size >= 1u)) ? buffer[0] : 0u));

    if (att_handle == BLE_DEBUG_HANDLE_LOG_CCCD) {
        if ((buffer != 0) && (buffer_size >= 1u)) {
            att_set_ccc_config(att_handle, buffer[0]);
            BLE_DIAG("ccc set=0x%x readback=0x%x", (unsigned)buffer[0],
                     (unsigned)att_get_ccc_config(att_handle));
        }
        return 0;
    }
    if (att_handle == BLE_DEBUG_HANDLE_CTRL_VALUE) {
        return 0; /* 控制通道本期不实现 */
    }
    return 0;
}

/**
 * @brief  连接建立后：登记 ATT 发送模块
 */
static void ble_debug_on_connected(uint16_t con_handle)
{
    if (con_handle == 0u) {
        return;
    }
    ble_debug_con_handle = con_handle;
    ble_debug_connected = 1u;
    /* 连上以后广播已被协议栈停掉，状态记成"没在广播"，重连前允许再打一条自愈日志 */
    ble_debug_adv_is_on = 0u;
    ble_debug_adv_restart_logged = 0u;
    ble_op_att_send_init(con_handle, ble_debug_att_ram,
                         (int)BLE_DEBUG_ATT_RAM_BYTES, (int)BLE_DEBUG_ATT_MTU_BYTES);
}

/**
 * @brief  断连后：释放发送模块、复位订阅状态、重新广播
 */
static void ble_debug_on_disconnected(void)
{
    ble_debug_con_handle = 0u;
    ble_debug_connected = 0u;
    ble_op_att_send_init(0u, 0, 0, 0);
    att_ccc_config_init(); /* 重连后重新等主机订阅，避免向没订阅的主机发通知 */
    ble_debug_gatt_adv_start();
}

/**
 * @brief  按协商结果更新单包负载
 * @param  mtu_bytes 链路 MTU（含 3 字节 ATT 头）
 */
static void ble_debug_set_payload(uint16_t mtu_bytes)
{
    uint16_t payload;

    payload = (mtu_bytes > BLE_DEBUG_ATT_MTU_DEFAULT) ?
              (uint16_t)(mtu_bytes - 3u) : (uint16_t)(BLE_DEBUG_ATT_MTU_DEFAULT - 3u);
    if (payload > BLE_DEBUG_TX_SLOT_BYTES) {
        payload = (uint16_t)BLE_DEBUG_TX_SLOT_BYTES;
    }
    ble_debug_payload = payload;
    ble_op_att_set_send_mtu(payload);
}

/**
 * @brief  HCI / L2CAP / ATT 事件统一回调
 * @note   att_server、hci_event、le_l2cap 三个入口都注册到本函数，
 *         参考 le_trans_data.c 的 cbk_packet_handler 做法。
 */
static void ble_debug_packet_handler(uint8_t packet_type, uint16_t channel,
                                     uint8_t *packet, uint16_t size)
{
    uint8_t sub_event;

    (void)channel;
    (void)size;

    if (packet_type != HCI_EVENT_PACKET) {
        return;
    }

    switch (hci_event_packet_get_type(packet)) {
    case ATT_EVENT_MTU_EXCHANGE_COMPLETE:
        ble_debug_set_payload(att_event_mtu_exchange_complete_get_MTU(packet));
        break;

    case ATT_EVENT_CAN_SEND_NOW:
    case ATT_EVENT_HANDLE_VALUE_INDICATION_COMPLETE:
        /* 协议栈的发送缓存空出来了：让日志管道抢在 50ms 周期之前把积压推出去 */
        if (ble_debug_tx_ready_cb != 0) {
            ble_debug_tx_ready_cb();
        }
        break;

    case HCI_EVENT_LE_META:
        sub_event = hci_event_le_meta_get_subevent_code(packet);
        if (sub_event == HCI_SUBEVENT_LE_CONNECTION_COMPLETE) {
            uint16_t conn_handle =
                hci_subevent_le_connection_complete_get_connection_handle(packet);

            BLE_DIAG("conn handle=0x%x", (unsigned)conn_handle);
            ble_debug_on_connected(conn_handle);
        } else if (sub_event == HCI_SUBEVENT_LE_ENHANCED_CONNECTION_COMPLETE) {
            uint16_t conn_handle =
                hci_subevent_le_enhanced_connection_complete_get_connection_handle(packet);

            BLE_DIAG("conn handle=0x%x", (unsigned)conn_handle);
            ble_debug_on_connected(conn_handle);
        }
        break;

    case HCI_EVENT_DISCONNECTION_COMPLETE:
        BLE_DIAG("disconn handle=0x%x reason=0x%x",
                 (unsigned)hci_event_disconnection_complete_get_connection_handle(packet),
                 (unsigned)hci_event_disconnection_complete_get_reason(packet));
        ble_debug_on_disconnected();
        break;

    default:
        break;
    }
}

/* ==================================================================== */
/* §5 GATT 注册（协议栈回调）与广播自愈定时器                            */
/* ==================================================================== */

/*
 * 注意：这里必须**保持是一个真实的符号**（不能只被内联掉）。
 *   btstack.a 里是 `W ble_profile_init`（弱符号），协议栈在 BLE 控制器就绪后回调它；
 *   我们这份强符号被 LTO 内联进 btstack_main 的调用点后，elf 里就查不到这个符号了，
 *   既不方便确认"到底有没有被换掉"，也不方便现场定位。noinline + used 固定住它。
 *   验收：llvm-nm sdk.elf | findstr ble_profile_init  →  应该是 T。
 */
__attribute__((noinline, used))
void ble_profile_init(void)
{
    USER_BOOT_LOG("ble profile init");
    BLE_DIAG("profile_init enter");

    ble_debug_beacon(2u); /* 信标 2：协议栈回调到了 GATT 注册点 */

    if (ble_debug_att_is_inited != 0u) {
        BLE_DIAG("profile_init already");
        return; /* 幂等：协议栈重复回调直接忽略 */
    }

    /*
     * 1. GATT 角色 + MTU + 配对表 + SM
     *    ble_stack_gatt_role(0)：设成 GATT server（le_multi_common.c:267 同样的做法）。
     *    ble_sm_setup_init()：参数与 le_trans_data.c:932 一致，
     *      内部用 config_le_sm_support_enable 保护（本工程该值为 0，等于空转）。
     */
    ble_stack_gatt_role(0);
    (void)ble_vendor_set_default_att_mtu(BLE_DEBUG_ATT_MTU_BYTES);
    le_device_db_init();
    ble_sm_setup_init(IO_CAPABILITY_NO_INPUT_NO_OUTPUT, SM_AUTHREQ_BONDING, 7,
                      TCFG_BLE_SECURITY_EN);

    /* 2. GATT 服务端 + 三个事件入口 */
    BLE_DIAG("att init begin");
    att_server_init(ble_debug_profile_data, ble_debug_att_read_cb, ble_debug_att_write_cb);
    att_server_register_packet_handler(ble_debug_packet_handler);
    hci_event_callback_set(&ble_debug_packet_handler);
    le_l2cap_register_packet_handler(&ble_debug_packet_handler);
    BLE_DIAG("att init done");

    /* 3. GATT 就绪了才算"能广播"；若 bt_ble_init() 先跑过，这里补开一次 */
    ble_debug_att_is_inited = 1u;
    ble_debug_gatt_adv_start();
}

void ble_debug_gatt_init(void)
{
    if (ble_debug_adv_timer_id != 0u) {
        return; /* 已经建过自愈定时器 */
    }

    ble_debug_con_handle = 0u;
    ble_debug_connected = 0u;
    ble_debug_payload = BLE_DEBUG_ATT_MTU_DEFAULT - 3u;
    ble_debug_adv_is_on = 0u;
    ble_debug_adv_restart_logged = 0u;

    /* 广播自愈：1 秒一次，只管"没连上又没在广播"这一种情况 */
    ble_debug_adv_timer_id = sys_timer_add(NULL, ble_debug_adv_check_timer,
                                           (u32)BLE_DEBUG_ADV_CHECK_MS);
}

/* ==================================================================== */
/* §6 对外（给日志管道用）                                              */
/* ==================================================================== */

uint8_t ble_debug_gatt_can_notify(void)
{
    if ((ble_debug_connected == 0u) || (ble_debug_con_handle == 0u)) {
        return 0u;
    }
    /* CCC 非 0 = 主机已订阅通知；没订阅就别发，发了也收不到 */
    return (att_get_ccc_config(BLE_DEBUG_HANDLE_LOG_CCCD) != 0u) ? 1u : 0u;
}

uint8_t ble_debug_gatt_is_connected(void)
{
    return ble_debug_connected;
}

void ble_debug_gatt_set_tx_ready_cb(ble_debug_tx_ready_cb_t callback)
{
    ble_debug_tx_ready_cb = callback;
}

uint8_t ble_debug_gatt_send(uint8_t *data, uint16_t length)
{
    int remain = 0;
    int notify_ret;

    if ((data == 0) || (length == 0u) || (ble_debug_gatt_can_notify() == 0u)) {
        return 0u;
    }
    /* 协议栈的发送缓存有空位才发；满了就让调用方下个周期再来，绝不阻塞 */
    (void)ble_op_att_get_remain(&remain);
    if ((int)length > remain) {
        BLE_DIAG("notify skip: remain=%d len=%d", remain, (int)length);
        return 0u;
    }

    notify_ret = att_server_notify(ble_debug_con_handle, BLE_DEBUG_HANDLE_LOG_VALUE,
                                   data, length);
    if (notify_ret != 0) {
        BLE_DIAG("notify ret=%d len=%d", notify_ret, (int)length);
        return 0u;
    }
    return 1u;
}

void ble_debug_gatt_dump_state(void)
{
    BLE_DIAG("tx conn=%d is_on=%d ccc=0x%x payload=%d",
             (int)ble_debug_connected, (int)ble_debug_adv_is_on,
             (unsigned)att_get_ccc_config(BLE_DEBUG_HANDLE_LOG_CCCD),
             (int)ble_debug_payload);
}

uint16_t ble_debug_gatt_payload_bytes(void)
{
    return ble_debug_payload;
}

#endif /* USER_DEBUG_CONSOLE_ENABLE */
