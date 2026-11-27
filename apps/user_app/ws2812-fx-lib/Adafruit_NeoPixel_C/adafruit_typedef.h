#ifndef __ADAFRUIT_TYPEDEF_H__
#define __ADAFRUIT_TYPEDEF_H__


#include <stdint.h>
#include "asm/cpu.h" /* SDK 的 cpu.h 在 asm/ 下；本行是唯一一处针对 br25 的修改 */
#ifndef false
#define false 0
#endif

#ifndef true
#define true 1
#endif
/*
#ifndef uint8_t
#define  uint8_t unsigned char
#endif

#ifndef uint16_t
#define  uint16_t unsigned short
#endif */

#endif
