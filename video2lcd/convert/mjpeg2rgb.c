
/*
 * mjpeg2rgb.c —— 转换模块: 把一帧 MJPEG (一帧就是一个完整的 JPEG 文件) 用 libjpeg 解码成 LCD 能显示的 RGB
 * 上游: convert_manager.c 按格式选中本模块后, 由 thread/display_thread.c 调 Convert
 * 下游: libjpeg (jpeg_read_scanlines 逐行解码); 内存数据源用 jdatasrc-tj.c 的 jpeg_mem_src_tj
 * 输出: RGB565 或 RGB32, 写进调用方给的 ptVideoBufOut (DisplayThread 的 convert_buf, 跨帧复用)
 */

#include <convert_manager.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <jpeglib.h>

typedef struct MyErrorMgr
{
	struct jpeg_error_mgr pub;
	jmp_buf setjmp_buffer;
}T_MyErrorMgr, *PT_MyErrorMgr;

extern void jpeg_mem_src_tj(j_decompress_ptr, unsigned char *, unsigned long);

/* 判断本模块是否支持 "输入格式 -> 输出格式": 输入必须是 MJPEG, 输出是 RGB565 或 RGB32 */
static int isSupportMjpeg2Rgb(int iPixelFormatIn, int iPixelFormatOut)
{
    if (iPixelFormatIn != V4L2_PIX_FMT_MJPEG)
        return 0;
    if ((iPixelFormatOut != V4L2_PIX_FMT_RGB565) && (iPixelFormatOut != V4L2_PIX_FMT_RGB32))
    {
        return 0;
    }
    return 1;
}


/*
 * 职责: 替换 libjpeg 默认的出错处理——默认是直接 exit 整个进程, 这里改成 longjmp 回解码函数去清理
 * 调用: 由 libjpeg 在出错时回调; 落点是 Mjpeg2RgbConvert 里的 setjmp
 */
static void MyErrorExit(j_common_ptr ptCInfo)
{
    static char errStr[JMSG_LENGTH_MAX];
    
	PT_MyErrorMgr ptMyErr = (PT_MyErrorMgr)ptCInfo->err;

    (*ptCInfo->err->format_message) (ptCInfo, errStr);
    DBG_PRINTF("%s\n", errStr);

	longjmp(ptMyErr->setjmp_buffer, 1);
}

/* 把解码出的一行 RGB888 (每像素 3 字节) 转成目标 bpp (RGB565 或 RGB32); 只被 Mjpeg2RgbConvert 调用 */
static int CovertOneLine(int iWidth, int iSrcBpp, int iDstBpp, unsigned char *pudSrcDatas, unsigned char *pudDstDatas)
{
	unsigned int dwRed;
	unsigned int dwGreen;
	unsigned int dwBlue;
	unsigned int dwColor;

	unsigned short *pwDstDatas16bpp = (unsigned short *)pudDstDatas;
	unsigned int   *pwDstDatas32bpp = (unsigned int *)pudDstDatas;

	int i;
	int pos = 0;

	if (iSrcBpp != 24)
	{
		return -1;
	}

	if (iDstBpp == 24)
	{
		memcpy(pudDstDatas, pudSrcDatas, iWidth*3);
	}
	else
	{
		for (i = 0; i < iWidth; i++)
		{
			dwRed   = pudSrcDatas[pos++];
			dwGreen = pudSrcDatas[pos++];
			dwBlue  = pudSrcDatas[pos++];
			if (iDstBpp == 32)
			{
				dwColor = (dwRed << 16) | (dwGreen << 8) | dwBlue;
				*pwDstDatas32bpp = dwColor;
				pwDstDatas32bpp++;
			}
			else if (iDstBpp == 16)
			{
				/* 565 */
				dwRed   = dwRed >> 3;
				dwGreen = dwGreen >> 2;
				dwBlue  = dwBlue >> 3;
				dwColor = (dwRed << 11) | (dwGreen << 5) | (dwBlue);
				*pwDstDatas16bpp = dwColor;
				pwDstDatas16bpp++;
			}
		}
	}
	return 0;
}


/*
 * 职责: 把内存里的一帧 MJPEG 解码, 边解码边转成 LCD 格式, 写进输出缓冲
 * 调用: 只有 DisplayThread 调用 (经 video_convert->Convert)
 * 数据: 输入 ptVideoBufIn 是采集线程深拷贝的帧 (只读); 输出缓冲 ptVideoBufOut->tPixelDatas 只在第一帧 malloc,
 *       之后复用, 由 Mjpeg2RgbConvertExit 释放. 解码出错返回 -1, 不会让进程退出
 */
static int Mjpeg2RgbConvert(PT_VideoBuf ptVideoBufIn, PT_VideoBuf ptVideoBufOut)
{
	struct jpeg_decompress_struct tDInfo;
    int iRet;
    int iRowStride;
    unsigned char *aucLineBuffer = NULL;
    unsigned char *pucDest;
	T_MyErrorMgr tJerr;
    PT_PixelDatas ptPixelDatas = &ptVideoBufOut->tPixelDatas;

	/* 1. 接管出错处理: libjpeg 出错不再 exit, 而是 longjmp 到下面 setjmp 的位置 */
	tDInfo.err               = jpeg_std_error(&tJerr.pub);
	tJerr.pub.error_exit     = MyErrorExit;

	if(setjmp(tJerr.setjmp_buffer))
	{
		/* 出错后的落点: 释放行缓冲和输出缓冲, 返回 -1 */
        jpeg_destroy_decompress(&tDInfo);
        if (aucLineBuffer)
        {
            free(aucLineBuffer);
        }
        if (ptPixelDatas->aucPixelDatas)
        {
            free(ptPixelDatas->aucPixelDatas);
            ptPixelDatas->aucPixelDatas = NULL;
        }
		return -1;
	}

	jpeg_create_decompress(&tDInfo);

	/* 2. 指定数据源: 不是文件, 是采集线程深拷贝出来的内存帧 (jdatasrc-tj.c 提供) */
    jpeg_mem_src_tj (&tDInfo, ptVideoBufIn->tPixelDatas.aucPixelDatas, ptVideoBufIn->tPixelDatas.iTotalBytes);
    

    iRet = jpeg_read_header(&tDInfo, TRUE);

	/* 3. 1:1 解码, 不用 libjpeg 自带的缩放 */
    tDInfo.scale_num = tDInfo.scale_denom = 1;
    
	/* 从这里开始才知道图像的宽高 */	
	jpeg_start_decompress(&tDInfo);
    
	/* 4. 分配缓冲: libjpeg 每次只吐一行 RGB888, 所以要一个行缓冲; 输出缓冲只在第一帧 malloc */
	iRowStride = tDInfo.output_width * tDInfo.output_components;
	aucLineBuffer = malloc(iRowStride);

    if (NULL == aucLineBuffer)
    {
        jpeg_destroy_decompress(&tDInfo);
        return -1;
    }

	ptPixelDatas->iWidth  = tDInfo.output_width;
	ptPixelDatas->iHeight = tDInfo.output_height;
	ptPixelDatas->iLineBytes    = ptPixelDatas->iWidth * ptPixelDatas->iBpp / 8;
    ptPixelDatas->iTotalBytes   = ptPixelDatas->iHeight * ptPixelDatas->iLineBytes;
	if (NULL == ptPixelDatas->aucPixelDatas)
	{
	    ptPixelDatas->aucPixelDatas = malloc(ptPixelDatas->iTotalBytes);
        if (NULL == ptPixelDatas->aucPixelDatas)
        {
            free(aucLineBuffer);
            jpeg_destroy_decompress(&tDInfo);
            return -1;
        }
	}

    pucDest = ptPixelDatas->aucPixelDatas;

	/* 5. 逐行解码: 读一行 RGB888, 立刻转成目标格式写进输出缓冲 */
	while (tDInfo.output_scanline < tDInfo.output_height) 
	{
        /* 得到一行数据,里面的颜色格式为0xRR, 0xGG, 0xBB */
		(void) jpeg_read_scanlines(&tDInfo, &aucLineBuffer, 1);

		/* RGB888 -> RGB565/RGB32 */
		CovertOneLine(ptPixelDatas->iWidth, 24, ptPixelDatas->iBpp, aucLineBuffer, pucDest);
		pucDest += ptPixelDatas->iLineBytes;
	}
	
	free(aucLineBuffer);
	jpeg_finish_decompress(&tDInfo);
	jpeg_destroy_decompress(&tDInfo);

    return 0;
}



/* 释放第一帧分配的输出缓冲; DisplayThread 退出时经 video_convert->ConvertExit 调用 */
static int Mjpeg2RgbConvertExit(PT_VideoBuf ptVideoBufOut)
{
    if (ptVideoBufOut->tPixelDatas.aucPixelDatas)
    {
        free(ptVideoBufOut->tPixelDatas.aucPixelDatas);
        ptVideoBufOut->tPixelDatas.aucPixelDatas = NULL;
    }
    return 0;
}

/* 模块描述符: Mjpeg2RgbInit 把它注册进 convert_manager.c 的链表 */
static T_VideoConvert g_tMjpeg2RgbConvert = {
    .name        = "mjpeg2rgb",
    .isSupport   = isSupportMjpeg2Rgb,
    .Convert     = Mjpeg2RgbConvert,
    .ConvertExit = Mjpeg2RgbConvertExit,
};


/* 注册本模块; 由 convert_manager.c 的 VideoConvertInit 调用 */
int Mjpeg2RgbInit(void)
{
    return RegisterVideoConvert(&g_tMjpeg2RgbConvert);
}
