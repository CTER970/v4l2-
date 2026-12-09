
#ifndef _PIC_OPERATION_H
#define _PIC_OPERATION_H

/*
 * pic_operation.h —— 全项目通用的像素数据描述 T_PixelDatas: 摄像头帧、转换输出、framebuffer 都用它
 * 被包含于: video_manager.h (T_VideoBuf)、disp_manager.h (T_VideoMem)、render.h
 * 注意: aucPixelDatas 指向什么内存由填充者决定 (驱动 mmap buffer、malloc 内存或显存), 用之前看清来源
 */

typedef struct PixelDatas {
	int iWidth;
	int iHeight;
	int iBpp;  /* 每像素位数; 压缩格式 (MJPEG) 记 0 */
	int iLineBytes;  /* 一行占的字节数 = iWidth * iBpp / 8 */
	int iTotalBytes;  /* 整帧字节数 (压缩帧是实际字节数) */
	unsigned char *aucPixelDatas;  /* 像素数据地址 */
}T_PixelDatas, *PT_PixelDatas;


#endif /* _PIC_OPERATION_H */
