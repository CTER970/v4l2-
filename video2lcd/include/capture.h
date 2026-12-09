/*
 * capture.h —— 落盘接口声明, 实现在 capture/capture.c
 * 注意: 仓库里有两份同名的 capture.h, 声明相同: 这一份被 thread/upload_thread.c 包含,
 *       capture/ 那一份被 capture/capture.c 包含
 */
#ifndef _CAPTURE_H
#define _CAPTURE_H

#include <video_manager.h>

/* 把 ptVideoBuf 中的原始字节写入文件, 不做图像编码; 0 成功, -1 失败 */
int SaveFrameAsJpeg(PT_VideoBuf ptVideoBuf, const char *strFilePath);

#endif /* _CAPTURE_H */
