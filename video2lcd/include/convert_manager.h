/*
 * convert_manager.h —— 格式转换层的接口: T_VideoConvert (一个转换模块的函数表)
 * 使用方: main.c 用 GetVideoConvertForFormats 选模块; display_thread.c 调它的 Convert / ConvertExit
 * 实现模块: mjpeg2rgb.c、yuv2rgb.c、rgb2rgb.c (都在 convert/), 注册顺序见 convert_manager.c 的 VideoConvertInit
 */
#ifndef _CONVERT_MANAGER_H
#define _CONVERT_MANAGER_H

#include <config.h>
#include <video_manager.h>
#include <linux/videodev2.h>

typedef struct VideoConvert {
    char *name;    /* 模块名: "mjpeg2rgb" / "yuv2rgb" / "rgb2rgb" */
    /* 判断该模块是否支持 input -> output 这组像素格式 */
    int (*isSupport)(int iPixelFormatIn, int iPixelFormatOut);
    /* 执行真实转换, 输入来自摄像头帧, 输出通常是 framebuffer 可显示格式 */
    int (*Convert)(PT_VideoBuf ptVideoBufIn, PT_VideoBuf ptVideoBufOut);
    /* 释放 Convert 中为输出 buffer 分配的内存 */
    int (*ConvertExit)(PT_VideoBuf ptVideoBufOut);
    struct VideoConvert *ptNext;
}T_VideoConvert, *PT_VideoConvert;

/* 按"输入格式 -> 输出格式"找转换模块, 找不到返回 NULL */
PT_VideoConvert GetVideoConvertForFormats(int iPixelFormatIn, int iPixelFormatOut);
/* 注册全部转换模块 */
int VideoConvertInit(void);

/* 三个转换模块各自的注册函数 (把模块挂进 convert_manager.c 的链表) */
int Yuv2RgbInit(void);
int Mjpeg2RgbInit(void);
int Rgb2RgbInit(void);
/* 把一个转换模块挂进链表 */
int RegisterVideoConvert(PT_VideoConvert ptVideoConvert);


#endif /* _CONVERT_MANAGER_H */
