/*
 * video_manager.h —— 视频输入层的接口: T_VideoDevice (一台采集设备的状态) 和 T_VideoOpr (设备模块的函数表)
 * 使用方: main.c 和 thread/capture_thread.c 通过 ptOPr 里的函数指针调到 v4l2.c, 不直接依赖 v4l2.c
 * T_VideoBuf: 一帧的通用描述 (像素数据 + 像素格式), 采集、转换、显示三段都用它传递帧
 */
#ifndef _VIDEO_MANAGER_H
#define _VIDEO_MANAGER_H

#include <config.h>
#include <pic_operation.h>
#include <linux/videodev2.h>

#define NB_BUFFER 4  /* 最多向驱动申请的采集 buffer 个数 */

struct VideoDevice;
struct VideoOpr;
typedef struct VideoDevice T_VideoDevice, *PT_VideoDevice;
typedef struct VideoOpr T_VideoOpr, *PT_VideoOpr;

struct VideoDevice {
    /* 摄像头设备文件描述符, 来自 open("/dev/videoX") */
    int iFd;

    /* VIDIOC_S_FMT 后驱动实际采用的格式信息 */
    int iPixelFormat;
    int iWidth;
    int iHeight;

    /* V4L2 buffer 状态:
     * iVideoBufCnt      : 驱动实际分配的 buffer 数量
     * iVideoBufMaxLen   : 单个 buffer 长度, 用于 mmap/munmap
     * iVideoBufCurIndex : 最近一次 DQBUF 取出的 buffer 下标, PutFrame 时用它 QBUF 归还
     * pucVideBuf[]      : mmap 返回的用户空间地址数组, pucVideBuf[index] 才是真正帧数据地址
     */
    int iVideoBufCnt;
    int iVideoBufMaxLen;
    int iVideoBufCurIndex;
    unsigned char *pucVideBuf[NB_BUFFER];

    PT_VideoOpr ptOPr;   /* 这个设备的模块函数表, 当前总是 v4l2.c 的 g_tV4l2VideoOpr */
};

/* 一帧的通用描述: 像素数据 + 像素格式. 摄像头帧、转换输出、framebuffer 都用它 */
typedef struct VideoBuf {
    T_PixelDatas tPixelDatas;
    int iPixelFormat;
}T_VideoBuf, *PT_VideoBuf;

struct VideoOpr {
    char *name;                 /* 模块名, 当前只有 "v4l2" */
    int (*InitDevice)(char *strDevName, PT_VideoDevice ptVideoDevice);          /* 打开设备, 协商格式, 准备好 buffer */
    int (*ExitDevice)(PT_VideoDevice ptVideoDevice);                            /* 解除映射并关闭设备 */
    int (*GetFrame)(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);      /* 取一帧, 数据仍指向驱动 buffer */
    int (*GetFormat)(PT_VideoDevice ptVideoDevice);                             /* 返回协商后的实际像素格式 */
    int (*PutFrame)(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);      /* 把 GetFrame 取的 buffer 还给驱动 */
    int (*StartDevice)(PT_VideoDevice ptVideoDevice);                           /* 启动采集 (STREAMON) */
    int (*StopDevice)(PT_VideoDevice ptVideoDevice);                            /* 停止采集 (STREAMOFF) */
    struct VideoOpr *ptNext;    /* 链表 */
};


/* 让已注册的模块尝试初始化设备, 成功返回 0 */
int VideoDeviceInit(char *strDevName, PT_VideoDevice ptVideoDevice);
/* 注册 V4L2 模块 (实现在 video/v4l2.c) */
int V4l2Init(void);
/* 把一个视频模块挂进链表 */
int RegisterVideoOpr(PT_VideoOpr ptVideoOpr);
/* 注册当前支持的视频模块 */
int VideoInit(void);

/* --query 模式: 打印设备能力, 不启动采集 */
int V4l2PrintQuery(const char *dev_name);


#endif /* _VIDEO_MANAGER_H */
