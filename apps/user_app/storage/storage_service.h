/**
 * @file    storage_service.h
 * @brief   参数存盘服务：把一段用户参数整块存进 syscfg，带版本号与防抖
 * @depend  <stdint.h>、led_status.h
 *
 * 布局：magic(1) + version(1) + payload 字节数(1) + payload(...)，
 *       三个自描述字段任一不匹配就整条判无效，调用方回默认值。
 *
 * 写盘策略：参数变化只 mark_dirty()；tick_10ms() 递减倒计时，到点返回 1，
 * 由调用方在**可阻塞上下文**调 write_now()（绝不能在 10ms 定时器里擦写 flash）。
 * 本产品没有按键/遥控/app，目前只在首次上电写一次默认值。
 */

#ifndef __STORAGE_SERVICE_H__
#define __STORAGE_SERVICE_H__

#include <stdint.h>
#include "led_status.h"

/** 支持的最大参数长度（字节）；超过 init 会返回 LED_ERR_PARAM */
#define STORAGE_SERVICE_PAYLOAD_MAX 32u

/**
 * @brief  绑定要保存的参数区
 * @param  payload       参数缓冲区（调用方保证生命周期贯穿整个运行期）
 * @param  payload_bytes 字节数，必须 <= STORAGE_SERVICE_PAYLOAD_MAX
 * @return LED_OK 成功；LED_ERR_PARAM 参数非法
 */
int storage_service_init(void *payload, uint16_t payload_bytes);

/**
 * @brief  从 flash 读一份参数到 init 时绑定的缓冲区
 * @return 1 没有可用数据（调用方应使用默认值）；0 读取成功
 * @note   只读 flash，不写；在初始化阶段调用。
 */
uint8_t storage_service_load(void);

/**
 * @brief  标记"参数变了"，重新开始倒计时
 * @note   可高频调用（每次都会重新计时），本身不写 flash。
 */
void storage_service_mark_dirty(void);

/**
 * @brief  10ms 节拍：递减存盘倒计时
 * @return 1 倒计时刚结束，调用方应在可阻塞上下文调用 write_now()；0 继续等待
 * @note   只在 10ms 定时器上下文里调用，必须保持极轻量。
 */
uint8_t storage_service_tick_10ms(void);

/**
 * @brief  立即把当前参数写进 flash
 * @return LED_OK 成功；LED_ERR_STATE 写失败；LED_ERR_NOT_READY 未 init
 * @note   会擦写 flash，耗时较长，只能在能阻塞的上下文调用。
 */
int storage_service_write_now(void);

#endif /* __STORAGE_SERVICE_H__ */
