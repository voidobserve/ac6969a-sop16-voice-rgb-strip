/**
 * @file    led_status.h
 * @brief   用户区公共错误码（只放返回码，不放任何业务声明）
 * @depend  <stdint.h>
 *
 * 约定（编码规范 §5）：函数返回类型统一写 int，取值用下面的枚举常量，
 * 不要用 0/1 混表"成功/失败 + 数据"。
 */

#ifndef __LED_STATUS_H__
#define __LED_STATUS_H__

typedef enum {
    LED_OK = 0,            /**< 成功 */
    LED_ERR_PARAM = -1,    /**< 参数非法 */
    LED_ERR_STATE = -2,    /**< 当前状态不允许 */
    LED_ERR_NOT_READY = -3,/**< 未初始化 */
} led_error_t;

#endif /* __LED_STATUS_H__ */
