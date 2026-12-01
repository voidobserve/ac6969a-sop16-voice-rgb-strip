/**
 * @file    board_flags.h
 * @brief   需要被"SDK 板级文件"和"用户区"同时看到的板级开关（零依赖头）
 * @depend  无（不能 include <stdint.h> 等任何头，原因见下）
 *
 * app_config.h 会被 cpu/br25/sdk_ld.c 预编译成链接脚本（clang -E -P），
 * 这里一旦 include <stdint.h>，stdint 的 #pragma 会混进 sdk.ld，
 * 链接器报 "invalid character '#' in expression"。所以本文件只放宏。
 *
 * 两个调试开关都会被 app_config.h 读到（CONFIG_DEBUG_ENABLE），
 * 只能是确定值，不按平台再分支。
 */

#ifndef __BOARD_FLAGS_H__
#define __BOARD_FLAGS_H__

/**
 * 1 = 存在调试控制台（调试信息经 BLE 通知输出，见 apps/user_app/ble/）；
 * 0 = 关闭调试控制台，BLE 调试模块整块不参与编译。
 *
 * 注意：本宏与 12 脚无关。12 脚（PA3）默认是红灯 PWM，
 *       只有把下面的 USER_DEBUG_UART_ENABLE 打开时才会被串口占用。
 */
#ifndef USER_DEBUG_CONSOLE_ENABLE
#define USER_DEBUG_CONSOLE_ENABLE 0
/*
 * ⚠ 依赖关系：本开关为 1 时必须保持板级 TCFG_APP_BT_EN = 1。
 *   BLE 调试控制台跑在蓝牙协议栈上，关掉蓝牙线程后 GATT 服务不会被注册，
 *   表现为"手机能搜到广播但连不上/没有 NUS 服务"。
 *   反之 TCFG_APP_BT_EN = 0 时请把本开关也置 0（否则白占代码空间）。
 */
#endif

/**
 * 串口诊断（临时）：1 = 12 脚（USBDP / PA3）做调试串口，速率为
 * USER_DEBUG_UART_BAUD（1500000-8-N-1），所有日志同时走串口和 BLE。
 *
 * ⚠ 打开后 12 脚被串口占用：红灯**会常亮**（串口空闲高电平把 Q1 打开），
 *   并且红灯通道会在软件上关掉（LED_RED_CHANNEL_ENABLE = 0），属于预期现象。
 *   与 USER_DEBUG_CONSOLE_ENABLE 可以同时为 1（双通道），定位完请改回 0。
 */
#ifndef USER_DEBUG_UART_ENABLE
#define USER_DEBUG_UART_ENABLE 0
#endif

/**
 * 开机/复位定位探针（临时）：1 = 保留 `[boot]` 一串诊断打印（含 `[ble]` 诊断）；0 = 全部编掉。
 *
 * 只用于 bring-up 阶段定位"上电卡在哪一步/是否软复位"。
 * 注意它**不再**连带 200ms 的 `[alive]` 心跳 —— 那条由下面的 USER_ALIVE_DIAG_ENABLE 单独控制。
 */
#ifndef USER_BOOT_DIAG_ENABLE
#define USER_BOOT_DIAG_ENABLE 0
#endif

/**
 * 200ms 存活心跳（`[alive] n t=...`）：只在排查"卡死 / 反复复位"时开，平时一定关。
 * 与 USER_BOOT_DIAG_ENABLE 拆开，避免开 `[boot]` 探针时刷一屏 `[alive]` 盖住有用信息。
 */
#ifndef USER_ALIVE_DIAG_ENABLE
#define USER_ALIVE_DIAG_ENABLE 0
#endif

/**
 * 调试串口波特率（8 数据位、无校验、1 停止位）。
 *
 * 1500000 = 杰理 SDK 板级默认值；现场那套 USB-TTL + 串口工具一直用这个速率能正常收
 * （早期为兼容普通 USB-TTL 降到过 115200，现场实测 1.5M 才通）。
 * 只有 USER_DEBUG_UART_ENABLE = 1 时才有意义。
 */
#ifndef USER_DEBUG_UART_BAUD
#define USER_DEBUG_UART_BAUD 1500000
#endif

#endif /* __BOARD_FLAGS_H__ */
