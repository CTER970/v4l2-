/*
 * config.h —— 全局编译配置: 调试打印宏和 framebuffer 设备名. 几乎所有 .c 都直接或间接包含它
 */
#ifndef _CONFIG_H
#define _CONFIG_H

#include <stdio.h>

/* 调试打印开关: 注释掉下面第二行、打开第一行, 就关掉全部 DBG_PRINTF (每秒的 STAT 行用的是 printf, 不受影响) */
//#define DBG_PRINTF(...)
#define DBG_PRINTF printf

#define FB_DEVICE_NAME "/dev/fb0"   /* framebuffer 设备节点, 只被 display/fb.c 使用 */

#endif /* _CONFIG_H */
