
/*
 * convert_manager.c —— 格式转换层: 用链表登记所有转换模块, 按"输入格式 -> 输出格式"帮调用方挑一个
 * 上游: 各模块自己注册 (yuv2rgb.c / mjpeg2rgb.c / rgb2rgb.c 的 Init); 对上的调用方是 main.c 和 display_thread.c
 * 下游: main 用 GetVideoConvertForFormats 选中的模块 -> DisplayThread 调它的 Convert
 * 同一套"链表注册 + 函数指针"写法: video_manager.c (采集)、disp_manager.c (显示)
 */

#include <config.h>
#include <convert_manager.h>
#include <string.h>

static PT_VideoConvert g_ptVideoConvertHead = NULL;

/* 把一个转换模块挂到链表尾部; 由各模块的 Init 函数调用 */
int RegisterVideoConvert(PT_VideoConvert ptVideoConvert)
{
	PT_VideoConvert ptTmp;

	if (!g_ptVideoConvertHead)
	{
		g_ptVideoConvertHead   = ptVideoConvert;
		ptVideoConvert->ptNext = NULL;
	}
	else
	{
		ptTmp = g_ptVideoConvertHead;
		while (ptTmp->ptNext)
		{
			ptTmp = ptTmp->ptNext;
		}
		ptTmp->ptNext     = ptVideoConvert;
		ptVideoConvert->ptNext = NULL;
	}

	return 0;
}


/* 打印已注册的转换模块名; 当前没有被调用 */
void ShowVideoConvert(void)
{
	int i = 0;
	PT_VideoConvert ptTmp = g_ptVideoConvertHead;

	while (ptTmp)
	{
		printf("%02d %s\n", i++, ptTmp->name);
		ptTmp = ptTmp->ptNext;
	}
}

/* 按名字查转换模块; 当前没有被调用 */
PT_VideoConvert GetVideoConvert(char *pcName)
{
	PT_VideoConvert ptTmp = g_ptVideoConvertHead;
	
	while (ptTmp)
	{
		if (strcmp(ptTmp->name, pcName) == 0)
		{
			return ptTmp;
		}
		ptTmp = ptTmp->ptNext;
	}
	return NULL;
}

/*
 * 职责: 按"摄像头格式 -> LCD 格式"在链表里找第一个声明支持的转换模块
 * 调用: 只有 main.c 调用 (初始化的"转换层"一步); 选中的模块经 T_DisplayContext 交给 DisplayThread
 * 数据: 输入两个 V4L2 FourCC; 找不到返回 NULL, main 会打印两种格式后退出
 */
PT_VideoConvert GetVideoConvertForFormats(int iPixelFormatIn, int iPixelFormatOut)
{
	PT_VideoConvert ptTmp = g_ptVideoConvertHead;
	
	while (ptTmp)
	{
        if (ptTmp->isSupport(iPixelFormatIn, iPixelFormatOut))
        {
            return ptTmp;
        }
		ptTmp = ptTmp->ptNext;
	}
	return NULL;
}


/* 转换层入口: 依次注册全部转换模块, 由 main.c 调用; 注册顺序决定几个模块都支持时的优先级 */
int VideoConvertInit(void)
{
	int iError;

    iError = Yuv2RgbInit();
    iError |= Mjpeg2RgbInit();
    iError |= Rgb2RgbInit();

	return iError;
}



