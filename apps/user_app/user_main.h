/**
 * @file    user_main.h
 * @brief   用户区入口：线程 + 10ms 系统定时器
 * @depend  无（零依赖头：不 include 任何头，因为 SDK 的任务表也会 include 它）
 */

#ifndef __USER_MAIN_H__
#define __USER_MAIN_H__

/** 系统定时器周期（毫秒）：只用来推进库的时间基 */
#define USER_MAIN_TICK_MS 10u
/** 线程循环延时：os_time_dly 的单位是 tick，本 SDK 1 tick = 10ms */
#define USER_MAIN_TASK_DELAY 1u
/** 心跳打印间隔（拍）：100 × 10ms = 1 秒 */
#define USER_MAIN_LOG_TICKS 100u

/**
 * 业务线程名：必须与 apps/soundbox/common/task_table.c 里的注册名一致。
 *
 * SDK 的 task_create(func, priv, name) 是**按名字查任务表**建线程的：
 *   表里 {USER_MAIN_TASK_NAME, 3, 512, 512} 给出优先级 3、栈大小、消息队列长度；
 *   表里没有这个名字，task_create() 会直接失败。
 * 所以改名必须同时改任务表，两处不一致就会建线程失败（灯能初始化但不跑动画）。
 */
#define USER_MAIN_TASK_NAME "led_app"

/**
 * @brief  用户区初始化：PWM、声控、参数、动画库、首个场景
 * @return 0 成功
 * @note   在业务线程的开头、while 之前调用一次（不再放在 late_initcall 里，
 *         避免在系统初始化阶段做写 flash 这类重活）。
 */
int user_main_init(void);

/**
 * @brief  创建业务线程 + 10ms 系统定时器（由 late_initcall 自动调用）
 * @return 0 成功；非 0 线程创建失败
 * @note   线程失败时会降级成"10ms 定时器节拍"（时间基 + 声控 + 灯效都在定时器里跑），
 *         灯仍会动、仍会按 20 秒轮播；定时器再失败才真的停在第一帧（会打错误日志）。
 */
int user_main_start(void);

#endif /* __USER_MAIN_H__ */
