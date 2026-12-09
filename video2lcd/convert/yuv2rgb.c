
/*
 * yuv2rgb.c —— 转换模块: 把 YUYV (YUV422 打包格式) 转成 LCD 能显示的 RGB565 / RGB32
 * 上游: convert_manager.c 按格式选中本模块后, 由 thread/display_thread.c 调 Convert
 * 下游: color.c 的查表宏 (R_FROMYV / G_FROMYUV / B_FROMYU, 第三方 GspcaGui 代码), 查表由 initLut 预先生成; 转换思路参考 luvcview
 * 输出: 写进调用方给的 ptVideoBufOut (DisplayThread 的 convert_buf, 跨帧复用, 第一帧 malloc)
 */

#include <convert_manager.h>
#include <stdlib.h>
#include "color.h"

/* 判断本模块是否支持 "输入格式 -> 输出格式": 输入必须是 YUYV, 输出是 RGB565 或 RGB32 */
static int isSupportYuv2Rgb(int iPixelFormatIn, int iPixelFormatOut)
{
    if (iPixelFormatIn != V4L2_PIX_FMT_YUYV)
        return 0;
    if ((iPixelFormatOut != V4L2_PIX_FMT_RGB565) && (iPixelFormatOut != V4L2_PIX_FMT_RGB32))
    {
        return 0;
    }
    return 1;
}

/* YUYV -> RGB565. YUYV 每 4 字节是 (Y0 U Y1 V), 两个像素共用一组 U/V; 只被 Yuv2RgbConvert 调用 */

static unsigned int
Pyuv422torgb565(unsigned char * input_ptr, unsigned char * output_ptr, unsigned int image_width, unsigned int image_height)
{
	unsigned int i, size;
	unsigned char Y, Y1, U, V;
	unsigned char *buff = input_ptr;
	unsigned char *output_pt = output_ptr;

    unsigned int r, g, b;
    unsigned int color;

	size = image_width * image_height /2;
	for (i = size; i > 0; i--) {
		Y = buff[0] ;
		U = buff[1] ;
		Y1 = buff[2];
		V = buff[3];
		buff += 4;
		r = R_FROMYV(Y,V);
		g = G_FROMYUV(Y,U,V);
		b = B_FROMYU(Y,U);

        /* RGB565: R 取高 5 位, G 取高 6 位, B 取高 5 位 */
        r = r >> 3;
        g = g >> 2;
        b = b >> 3;
        color = (r << 11) | (g << 5) | b;
        *output_pt++ = color & 0xff;
        *output_pt++ = (color >> 8) & 0xff;

		r = R_FROMYV(Y1,V);
		g = G_FROMYUV(Y1,U,V);
		b = B_FROMYU(Y1,U);

        /* 第二个像素复用同一组 U/V, 仅亮度换成 Y1 */
        r = r >> 3;
        g = g >> 2;
        b = b >> 3;
        color = (r << 11) | (g << 5) | b;
        *output_pt++ = color & 0xff;
        *output_pt++ = (color >> 8) & 0xff;
	}

	return 0;
}

/* YUYV -> RGB32 (0x00RRGGBB); 只被 Yuv2RgbConvert 调用 */

static unsigned int
Pyuv422torgb32(unsigned char * input_ptr, unsigned char * output_ptr, unsigned int image_width, unsigned int image_height)
{
	unsigned int i, size;
	unsigned char Y, Y1, U, V;
	unsigned char *buff = input_ptr;
	unsigned int *output_pt = (unsigned int *)output_ptr;

    unsigned int r, g, b;
    unsigned int color;

	size = image_width * image_height /2;
	for (i = size; i > 0; i--) {
		Y = buff[0] ;
		U = buff[1] ;
		Y1 = buff[2];
		V = buff[3];
		buff += 4;

		r = R_FROMYV(Y,V);
		g = G_FROMYUV(Y,U,V);
		b = B_FROMYU(Y,U);
		color = (r << 16) | (g << 8) | b;
        *output_pt++ = color;

		r = R_FROMYV(Y1,V);
		g = G_FROMYUV(Y1,U,V);
		b = B_FROMYU(Y1,U);
		color = (r << 16) | (g << 8) | b;
        *output_pt++ = color;
	}

	return 0;
}

/*
 * 职责: 把一帧 YUYV 转成 RGB565 或 RGB32, 写进输出缓冲
 * 调用: 只有 DisplayThread 调用 (经 video_convert->Convert)
 * 数据: 输出哪种 RGB 由 ptVideoBufOut->iPixelFormat 决定; 输出缓冲第一帧 malloc 之后复用, 由 Yuv2RgbConvertExit 释放
 */
static int Yuv2RgbConvert(PT_VideoBuf ptVideoBufIn, PT_VideoBuf ptVideoBufOut)
{
    PT_PixelDatas ptPixelDatasIn  = &ptVideoBufIn->tPixelDatas;
    PT_PixelDatas ptPixelDatasOut = &ptVideoBufOut->tPixelDatas;

    ptPixelDatasOut->iWidth  = ptPixelDatasIn->iWidth;
    ptPixelDatasOut->iHeight = ptPixelDatasIn->iHeight;

    if (ptVideoBufOut->iPixelFormat == V4L2_PIX_FMT_RGB565)
    {
        ptPixelDatasOut->iBpp = 16;
        ptPixelDatasOut->iLineBytes  = ptPixelDatasOut->iWidth * ptPixelDatasOut->iBpp / 8;
        ptPixelDatasOut->iTotalBytes = ptPixelDatasOut->iLineBytes * ptPixelDatasOut->iHeight;

        /* 输出缓冲区复用, 仅首次 malloc */
        if (!ptPixelDatasOut->aucPixelDatas)
        {
            ptPixelDatasOut->aucPixelDatas = malloc(ptPixelDatasOut->iTotalBytes);
        }

        Pyuv422torgb565(ptPixelDatasIn->aucPixelDatas, ptPixelDatasOut->aucPixelDatas, ptPixelDatasOut->iWidth, ptPixelDatasOut->iHeight);
        return 0;
    }
    else if (ptVideoBufOut->iPixelFormat == V4L2_PIX_FMT_RGB32)
    {
        ptPixelDatasOut->iBpp = 32;
        ptPixelDatasOut->iLineBytes  = ptPixelDatasOut->iWidth * ptPixelDatasOut->iBpp / 8;
        ptPixelDatasOut->iTotalBytes = ptPixelDatasOut->iLineBytes * ptPixelDatasOut->iHeight;

        if (!ptPixelDatasOut->aucPixelDatas)
        {
            ptPixelDatasOut->aucPixelDatas = malloc(ptPixelDatasOut->iTotalBytes);
        }

        Pyuv422torgb32(ptPixelDatasIn->aucPixelDatas, ptPixelDatasOut->aucPixelDatas, ptPixelDatasOut->iWidth, ptPixelDatasOut->iHeight);
        return 0;
    }

    return -1;
}

/* 释放第一帧分配的输出缓冲; DisplayThread 退出时经 video_convert->ConvertExit 调用 */
static int Yuv2RgbConvertExit(PT_VideoBuf ptVideoBufOut)
{
    if (ptVideoBufOut->tPixelDatas.aucPixelDatas)
    {
        free(ptVideoBufOut->tPixelDatas.aucPixelDatas);
        ptVideoBufOut->tPixelDatas.aucPixelDatas = NULL;
    }
    return 0;
}

/* 模块描述符: Yuv2RgbInit 把它注册进 convert_manager.c 的链表 */
static T_VideoConvert g_tYuv2RgbConvert = {
    .name        = "yuv2rgb",
    .isSupport   = isSupportYuv2Rgb,
    .Convert     = Yuv2RgbConvert,
    .ConvertExit = Yuv2RgbConvertExit,
};

extern void initLut(void);

/* 生成 YUV 查表 (color.c 的 initLut) 并注册本模块; 由 convert_manager.c 的 VideoConvertInit 调用 */
int Yuv2RgbInit(void)
{
    initLut();
    return RegisterVideoConvert(&g_tYuv2RgbConvert);
}
