/*
 * disp_manager.h —— 显示层的接口: T_DispOpr (显示设备模块的函数表) 和 VideoMem 体系 (未使用)
 * 使用方: main.c (DisplayInit / SelectAndInitDefaultDispDev / GetVideoBufForDisplay), display_thread.c (FlushPixelDatasToDev),
 *       video/v4l2.c (GetDispResolution); 设备模块的实现在 display/fb.c
 */

#ifndef _DISP_MANAGER_H
#define _DISP_MANAGER_H

#include <pic_operation.h>
#include <video_manager.h>

/* 显示区域,含左上角/右下角座标; 若为图标还含图标文件名 */
typedef struct Layout {
	int iTopLeftX;
	int iTopLeftY;
	int iBotRightX;
	int iBotRightY;
	char *strIconName;
}T_Layout, *PT_Layout;


/* VideoMem 的状态: 空闲/用于预先准备显示内容/用于当前线程 */
typedef enum {
	VMS_FREE = 0,
	VMS_USED_FOR_PREPARE,
	VMS_USED_FOR_CUR,	
}E_VideoMemState;

/* VideoMem 中图片的状态: 空白/正在生成/已经生成 */
typedef enum {
	PS_BLANK = 0,
	PS_GENERATING,
	PS_GENERATED,	
}E_PicState;


typedef struct VideoMem {
	int iID;                        /* ID值,用于标识不同的页面 */
	int bDevFrameBuffer;            /* 1: 是显示设备的显存; 0: 普通缓存 */
	E_VideoMemState eVideoMemState;
	E_PicState ePicState;
	T_PixelDatas tPixelDatas;       /* 内存: 用来存储图像 */
	struct VideoMem *ptNext;        /* 链表 */
}T_VideoMem, *PT_VideoMem;

typedef struct DispOpr {
	char *name;              /* 显示模块的名字 */
	int iXres;               /* 显示设备实际 X 分辨率 */
	int iYres;               /* 显示设备实际 Y 分辨率 */
	int iBpp;                /* framebuffer 每个像素占多少 bit */
	int iLineWidth;          /* framebuffer 一行占多少字节 */
	unsigned char *pucDispMem;   /* mmap 后的显存地址 */
	int (*DeviceInit)(void);     /* 打开设备; 分辨率、bpp、显存地址填进本结构体上面几个字段 */
	int (*ShowPixel)(int iPenX, int iPenY, unsigned int dwColor);    /* 设置一个像素; 当前没有被调用 */
	int (*CleanScreen)(unsigned int dwBackColor);                    /* 清屏为某颜色; 只在初始化时调一次 */
	int (*ShowPage)(PT_PixelDatas ptPixelDatas);                         /* 把一页像素数据显示到屏幕; 每帧调一次 */
	struct DispOpr *ptNext;      /* 链表 */
}T_DispOpr, *PT_DispOpr;

/* 把一个显示设备模块挂进链表 */
int RegisterDispOpr(PT_DispOpr ptDispOpr);

/* 打印已注册的显示模块名 (未使用) */
void ShowDispOpr(void);

/* 显示层入口: 注册当前支持的显示模块 (只有 framebuffer) */
int DisplayInit(void);

/* 按名字选定默认显示设备, 初始化它并清屏 */
void SelectAndInitDefaultDispDev(char *name);

/* 返回默认显示模块 (未使用) */
PT_DispOpr GetDefaultDispDev(void);

/* 读默认显示设备的分辨率和每像素位数 */
int GetDispResolution(int *piXres, int *piYres, int *piBpp);

/* ---- 以下是 VideoMem 体系 (课程项目遗留的页面缓存), 当前没有被调用 ---- */
/* 分配 VideoMem: 为加快显示速度, 先在缓存中构造好页面数据, 显示时再复制到显存 */
int AllocVideoMem(int iNum);

/* 获得显示设备的显存, 在其上操作可直接在 LCD 上显示 */
PT_VideoMem GetDevVideoMem(void);

/* 取一块可操作的 VideoMem 存储待显示数据; bCur=1 必返回, bCur=0 仅用于性能预取 */
PT_VideoMem GetVideoMem(int iID, int bCur);

/* 释放由 GetVideoMem 获取的 VideoMem */
void PutVideoMem(PT_VideoMem ptVideoMem);

/* 把 VideoMem 中全部内存清为某颜色 */
void ClearVideoMem(PT_VideoMem ptVideoMem, unsigned int dwColor);

/* 把 VideoMem 中由 ptLayout 指定的矩形区域清为某颜色 */
void ClearVideoMemRegion(PT_VideoMem ptVideoMem, PT_Layout ptLayout, unsigned int dwColor);

/* 注册 framebuffer 模块 (实现在 display/fb.c) */
int FBInit(void);

/* 把整块 framebuffer 显存包装成 T_VideoBuf; aucPixelDatas 直接指向显存 */
int GetVideoBufForDisplay(PT_VideoBuf ptFrameBuf);
/* 把一块像素数据显示到屏幕 (每帧最后一步) */
void FlushPixelDatasToDev(PT_PixelDatas ptPixelDatas);


/* 单独打开 framebuffer 打印分辨率和 bpp; 当前没有被调用 */
int FbPrintInfo(void);
#endif /* _DISP_MANAGER_H */
