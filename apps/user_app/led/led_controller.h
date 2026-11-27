/**
 * @file    led_controller.h
 * @brief   灯具控制器：参数、状态机（有声律动 / 无声 20s 轮播）、10ms 节拍
 * @depend  <stdint.h>、led_status.h
 *
 * 参数的唯一权威来源：亮度/速度/灵敏度/当前场景都放这里，效果层只读不管，
 * 存盘层直接按字节拷贝这块结构。
 * 本头也被第三方库（ws2812fx2.c）包含，库里直接读宏 LED_SEG_METEOR，不能删。
 */

#ifndef __LED_CONTROLLER_H__
#define __LED_CONTROLLER_H__

#include <stdint.h>
#include "led_status.h"

/**
 * 库里"流星灯段号"的哨兵值，唯一的读点在 ws2812fx2.c:132：
 *     (_triggered_by_colorful_lights && seg_no < LED_SEG_METEOR)
 *
 * 本产品只有一颗三色灯（段 0），定义成 0xFF 会让 seg_no < 0xFF 对段 0 恒为真，
 * 即"万一有人置了七彩声控触发标志，段 0 会立即重画"。
 * 但要注意：WS2812FX_triggered_by_colorful_lights() 全工程没有调用者 ——
 * 声控拍标志是 ws2812fx_effect.c 里的声控效果函数自己通过
 * get_sound_triggered_by_colorful_lights() 取用的，不存在"声控强制刷帧"这条路径。
 * 本宏只是库的编译依赖（不定义就链接不过），不要据此判断工程里有触发逻辑。
 */
#define LED_SEG_METEOR 0xFFu

/** 可存的运行参数（整块写 flash） */
typedef struct {
    uint8_t scene_id;    /**< led_scene_t：当前场景 */
    uint8_t brightness;  /**< 0 ~ 100 */
    uint8_t speed;       /**< 0 ~ 100 */
    uint8_t sensitivity; /**< 0 ~ 100 声控灵敏度 */
} led_param_t;

/** 控制器运行上下文 */
typedef struct {
    led_param_t param;    /**< 参数（唯一权威来源） */
    uint8_t music_on;     /**< 1 = 当前判定有音乐（只用于日志，不驱动场景） */
    uint8_t music_level;  /**< 0 ~ 100 音乐强度（只读参考） */
    uint16_t energy;      /**< 声控能量 0 ~ LED_VOICE_ENERGY_MAX，调制画面速度 */
    uint16_t scene_hold_ms; /**< 轮播计时（与能量无关，20 秒必切） */
} led_context_t;

/**
 * @brief  整机灯效初始化：驱动 → 声控 → 读闪存 → 动画库 → 应用首个场景
 * @note   只调一次，必须在 10ms 节拍启动前完成。
 */
void led_controller_init(void);

/**
 * @brief  10ms 节拍：更新音乐状态 → 状态机切场景 → 出一帧 → 跑库的动画服务
 * @note   正常情况下只在 user_main 的 led_app 线程里调用；
 *         task_create 失败时改由 10ms 系统定时器调用（降级节拍），两种情况都只有一个调用者。
 */
void led_controller_tick_10ms(void);

/**
 * @brief  取控制器上下文（只读用途：调试、以后接协议上报）
 * @return 指向内部上下文的指针，永不为空
 */
const led_context_t *led_controller_get(void);

#endif /* __LED_CONTROLLER_H__ */
