/**
 * @file    user_beacon.h
 * @brief   开机灯带信标：用蓝灯闪"第几步"来定位上电后停在哪一步
 * @depend  <stdint.h>
 *
 * 现场没有串口/BLE 时，用灯带本身当进度条：每过一个检查点闪 N 次蓝灯，
 * 上电后看到最后闪到第几下，就知道停在第几步：
 *   1 late_initcall / 2 task_create / 3 线程启动 / 4 controller init /
 *   5 driver init / 6 读参数 / 7 动画库初始化 / 8 第一次出帧
 * 每次 = 100ms 亮 + 100ms 灭，组间隔 300ms；闪完清零并把灯交还动画引擎。
 */

#ifndef __USER_BEACON_H__
#define __USER_BEACON_H__

#include <stdint.h>

/**
 * @brief  闪一组蓝灯，次数 = 步骤号
 * @param  step 步骤号（1 ~ 8）；0 = 不闪
 * @note   USER_BOOT_BEACON_ENABLE = 0 时是空函数，调用点不用加 #if。
 *         调用者会被阻塞 0.1~0.8 秒（os_time_dly 让出 CPU，不影响看门狗）。
 */
void user_boot_beacon(uint8_t step);

#endif /* __USER_BEACON_H__ */
