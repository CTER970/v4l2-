
/*
 * video_manager.c —— 视频输入管理层: 用链表登记所有视频设备模块, 对上只暴露函数指针, 不暴露具体实现
 * 上游: 设备模块自己注册 (当前只有 v4l2.c 的 V4l2Init); 对上的调用方是 main.c
 * 下游: main -> VideoDeviceInit -> 链表里第一个初始化成功的模块, 即 v4l2.c 的 V4l2InitDevice
 * 同一套"链表注册 + 函数指针"写法还有 disp_manager.c (显示) 和 convert_manager.c (格式转换)
 */

#include <config.h>
#include <video_manager.h>
#include <string.h>

static PT_VideoOpr g_ptVideoOprHead = NULL;

/* 把一个视频设备模块挂到链表尾部; 由各模块的 Init 函数调用 */
int RegisterVideoOpr(PT_VideoOpr ptVideoOpr)
{
	PT_VideoOpr ptTmp;

	if (!g_ptVideoOprHead)
	{
		g_ptVideoOprHead   = ptVideoOpr;
		ptVideoOpr->ptNext = NULL;
	}
	else
	{
		ptTmp = g_ptVideoOprHead;
		while (ptTmp->ptNext)
		{
			ptTmp = ptTmp->ptNext;
		}
		ptTmp->ptNext     = ptVideoOpr;
		ptVideoOpr->ptNext = NULL;
	}

	return 0;
}


/* 打印已注册的视频模块名; 当前没有被调用 */
void ShowVideoOpr(void)
{
	int i = 0;
	PT_VideoOpr ptTmp = g_ptVideoOprHead;

	while (ptTmp)
	{
		printf("%02d %s\n", i++, ptTmp->name);
		ptTmp = ptTmp->ptNext;
	}
}

/* 按名字查视频模块; 当前没有被调用 */
PT_VideoOpr GetVideoOpr(char *pcName)
{
	PT_VideoOpr ptTmp = g_ptVideoOprHead;
	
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
 * 职责: 让已注册的模块依次尝试初始化设备, 第一个成功的就用它
 * 调用: 只有 main.c 调用 (初始化的"视频层"一步)
 * 数据: 成功时 ptVideoDevice 被模块填好, 它的 ptOPr 指向该模块的函数表; 全部失败返回 -1
 */
int VideoDeviceInit(char *strDevName, PT_VideoDevice ptVideoDevice)
{
    int iError;
	PT_VideoOpr ptTmp = g_ptVideoOprHead;
	
    /* 当前只注册了 v4l2 一个模块; 走链表是为了以后换别的输入源时不用改 main.c */
	while (ptTmp)
	{
        iError = ptTmp->InitDevice(strDevName, ptVideoDevice);
        if (!iError)
        {
            return 0;
        }
		ptTmp = ptTmp->ptNext;
	}
    return -1;
}

/* 视频层入口: 注册当前支持的视频模块 (只有 v4l2); 由 main.c 调用 */
int VideoInit(void)
{
	int iError;

    iError = V4l2Init();

	return iError;
}


