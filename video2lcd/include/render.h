/*
 * render.h —— 软件渲染接口: 缩放 (zoom.c) 和合成 (merge.c), 只被 thread/display_thread.c 使用
 * 约定: 两个函数都不分配输出内存, 输出缓冲由调用方准备好 (缩放缓冲见 display_thread.c 的 PrepareZoomBuf)
 */

#ifndef _RENDER_H
#define _RENDER_H

#include <pic_operation.h>
#include <disp_manager.h>

/* 近邻取样缩放: 把 ptOriginPic 缩放进调用方准备好的 ptZoomPic */
int PicZoom(PT_PixelDatas ptOriginPic, PT_PixelDatas ptZoomPic);

/* 把 ptSmallPic 贴到 ptBigPic 的 (iX, iY) 处 */
int PicMerge(int iX, int iY, PT_PixelDatas ptSmallPic, PT_PixelDatas ptBigPic);


#endif /* _RENDER_H */
