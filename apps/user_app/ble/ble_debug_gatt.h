/**
 * @file    ble_debug_gatt.h
 * @brief   BLE 调试控制台的 GATT / 广播层（模块内部头，只给 ble_debug.c 用）
 * @depend  <stdint.h>、ble_debug.h
 *
 * 拆两份是为了满足"单个 .c ≤ 500 行"：本层是协议栈一侧（GATT/广播），
 * 依赖单向 ble_debug.c → ble_debug_gatt.h，反方向不调用。
 */

#ifndef __BLE_DEBUG_GATT_H__
#define __BLE_DEBUG_GATT_H__

#include <stdint.h>

#include "ble_debug.h"

/**
 * 模块内部诊断打印（只在串口诊断模式展开）：
 * 用 printf 直出，不走 BLE 通道，避免"用 BLE 日志排查 BLE"的死循环。
 */
#if USER_DEBUG_UART_ENABLE
#define BLE_DIAG(fmt, ...)   printf("[ble] " fmt "\n", ##__VA_ARGS__)
#else
#define BLE_DIAG(fmt, ...)
#endif

/**
 * @brief  注册 GATT 服务端（**由协议栈回调**，不要从应用里主动调）
 *
 * `include_lib/liba/br25/btstack.a` 里有一个**弱符号** `ble_profile_init`，
 * BLE 控制器就绪后协议栈会回调这个名字。SDK 里每个 BLE demo 都是这么做的
 * （tuya_demo.c:709 / le_trans_data.c:926 / le_smartbox_module.c:553）。
 *
 * 本函数用强符号覆盖那个弱符号，做：配对表初始化 → `att_server_init(属性表)` →
 * 注册 ATT / HCI / L2CAP 三个事件入口 → 设默认 MTU → 补开广播。
 * 幂等：重复回调直接返回。
 *
 * @note 用 `llvm-nm sdk.elf | findstr ble_profile_init` 查，应该是 `T` 而不是 `W`。
 */
void ble_profile_init(void);

/**
 * @brief  只做"广播"这部分：设备名 + 广播参数 + 广播/扫描响应数据 + 开广播
 * @note   不碰 GATT；GATT 未就绪时只把"料"备好，等 ble_profile_init() 或
 *         1 秒自愈定时器补开，并记 adv_is_on = 0。
 */
void ble_debug_gatt_adv_start(void);

/**
 * @brief  关广播
 */
void ble_debug_gatt_adv_stop(void);

/**
 * @brief  建广播自愈定时器（1 秒一次）+ 复位模块状态
 * @note   由 ble_debug_init() 调用；不含 GATT 注册、不含开广播。
 */
void ble_debug_gatt_init(void);

/**
 * @brief  现在能不能发通知
 * @return 1 已连接且主机已订阅通知；0 其它情况（此时日志应丢弃）
 */
uint8_t ble_debug_gatt_can_notify(void);

/**
 * @brief  查询链路是否已连接（不代表主机已订阅）
 * @return 1 已连接；0 未连接
 */
uint8_t ble_debug_gatt_is_connected(void);

/**
 * @brief  发送就绪回调类型
 */
typedef void (*ble_debug_tx_ready_cb_t)(void);

/**
 * @brief  注册"协议栈说现在可以发了"的回调
 * @param  callback 回调（在协议栈任务上下文执行，要短），NULL 表示不关心
 * @note   日志管道用它来抢在 50ms 周期之前把积压推出去。
 */
void ble_debug_gatt_set_tx_ready_cb(ble_debug_tx_ready_cb_t callback);

/**
 * @brief  发一包通知
 * @param  data   数据（调用后协议栈会拷走）
 * @param  length 字节数，必须 <= ble_debug_gatt_payload_bytes()
 * @return 1 已交给协议栈；0 没订阅 / 协议栈发送缓存已满（下次再试）
 */
uint8_t ble_debug_gatt_send(uint8_t *data, uint16_t length);

/**
 * @brief  当前单包可发字节数（= MTU-3，且不超过暂存槽大小；未协商时 20）
 */
uint16_t ble_debug_gatt_payload_bytes(void);

/**
 * @brief  打一行发送侧状态（连接/广播开关/CCC/payload），约 1 秒一次
 * @note   只在串口诊断模式真正输出，供现场判断"没订阅"还是"发不出去"。
 */
void ble_debug_gatt_dump_state(void);

#endif /* __BLE_DEBUG_GATT_H__ */
