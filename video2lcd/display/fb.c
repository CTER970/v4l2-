/*
 * fb.c —— framebuffer 显示设备模块: 把 /dev/fb0 的显存 mmap 进来, 提供初始化、清屏、刷屏
 * 上游: disp_manager.c 经函数表 g_tFBOpr 调用 (SelectAndInitDefaultDispDev 调 FBDeviceInit, FlushPixelDatasToDev 调 FBShowPage)
 * 数据: g_pucFBMem 就是整块显存, 写它屏幕就变; disp_manager.c 的 GetVideoBufForDisplay 把它交给显示线程直接写
 */

#include <config.h>
#include <disp_manager.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <string.h>

static int FBDeviceInit(void);
static int FBShowPixel(int iX, int iY, unsigned int dwColor);
static int FBCleanScreen(unsigned int dwBackColor);
static int FBShowPage(PT_PixelDatas ptPixelDatas);


static int g_fd;

static struct fb_var_screeninfo g_tFBVar;
static struct fb_fix_screeninfo g_tFBFix;			
static unsigned char *g_pucFBMem;
static unsigned int g_dwScreenSize;

static unsigned int g_dwLineWidth;
static unsigned int g_dwPixelWidth;

/* framebuffer 模块的函数表: FBInit 把它注册进 disp_manager.c; iXres / iYres / pucDispMem 等字段由 FBDeviceInit 填 */
static T_DispOpr g_tFBOpr = {
	.name        = "fb",
	.DeviceInit  = FBDeviceInit,
	.ShowPixel   = FBShowPixel,
	.CleanScreen = FBCleanScreen,
	.ShowPage    = FBShowPage,
};

/*
 * 职责: 打开 /dev/fb0, 读出屏幕参数, 把显存 mmap 进来, 再把分辨率、bpp、显存地址填进函数表
 * 调用: 只有 SelectAndInitDefaultDispDev (disp_manager.c) 调用, 即 main 初始化的"显示层"一步
 * 数据: 填的是 g_tFBOpr 的 iXres / iYres / iBpp / iLineWidth / pucDispMem, disp_manager.c 靠它们工作
 */
static int FBDeviceInit(void)
{
	int ret;
	
	g_fd = open(FB_DEVICE_NAME, O_RDWR);
	if (0 > g_fd)
	{
		DBG_PRINTF("can't open %s\n", FB_DEVICE_NAME);
	}

	ret = ioctl(g_fd, FBIOGET_VSCREENINFO, &g_tFBVar);
	if (ret < 0)
	{
		DBG_PRINTF("can't get fb's var\n");
		return -1;
	}

	ret = ioctl(g_fd, FBIOGET_FSCREENINFO, &g_tFBFix);
	if (ret < 0)
	{
		DBG_PRINTF("can't get fb's fix\n");
		return -1;
	}
	
	g_dwScreenSize = g_tFBVar.xres * g_tFBVar.yres * g_tFBVar.bits_per_pixel / 8;
	g_pucFBMem = (unsigned char *)mmap(NULL , g_dwScreenSize, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, 0);
	/* 已知缺陷: mmap 失败返回的是 MAP_FAILED (-1), 这个"小于 0"的判断拦不住失败 */
	if (0 > g_pucFBMem)	
	{
		DBG_PRINTF("can't mmap\n");
		return -1;
	}

	g_tFBOpr.iXres       = g_tFBVar.xres;
	g_tFBOpr.iYres       = g_tFBVar.yres;
	g_tFBOpr.iBpp        = g_tFBVar.bits_per_pixel;
	g_tFBOpr.iLineWidth  = g_tFBVar.xres * g_tFBOpr.iBpp / 8;
	g_tFBOpr.pucDispMem  = g_pucFBMem;

	g_dwLineWidth  = g_tFBVar.xres * g_tFBVar.bits_per_pixel / 8;
	g_dwPixelWidth = g_tFBVar.bits_per_pixel / 8;
	
	return 0;
}


/* 设置 (iX, iY) 处一个像素的颜色, dwColor 为 0x00RRGGBB; 挂在函数表里, 当前没有被调用 */
static int FBShowPixel(int iX, int iY, unsigned int dwColor)
{
	unsigned char *pucFB;
	unsigned short *pwFB16bpp;
	unsigned int *pdwFB32bpp;
	unsigned short wColor16bpp; /* 565 */
	int iRed;
	int iGreen;
	int iBlue;

	if ((iX >= g_tFBVar.xres) || (iY >= g_tFBVar.yres))
	{
		DBG_PRINTF("out of region\n");
		return -1;
	}

	/* 根据二维坐标计算 framebuffer 中的一维字节地址 */
	pucFB      = g_pucFBMem + g_dwLineWidth * iY + g_dwPixelWidth * iX;
	pwFB16bpp  = (unsigned short *)pucFB;
	pdwFB32bpp = (unsigned int *)pucFB;
	
	switch (g_tFBVar.bits_per_pixel)
	{
		case 8:
		{
			*pucFB = (unsigned char)dwColor;
			break;
		}
		case 16:
		{
			/* 从dwBackColor中取出红绿蓝三原色,
			 * 构造为16Bpp的颜色
			 */
			iRed   = (dwColor >> (16+3)) & 0x1f;
			iGreen = (dwColor >> (8+2)) & 0x3f;
			iBlue  = (dwColor >> 3) & 0x1f;
			wColor16bpp = (iRed << 11) | (iGreen << 5) | iBlue;
			*pwFB16bpp	= wColor16bpp;
			break;
		}
		case 32:
		{
			*pdwFB32bpp = dwColor;
			break;
		}
		default :
		{
			DBG_PRINTF("can't support %d bpp\n", g_tFBVar.bits_per_pixel);
			return -1;
		}
	}

	return 0;
}

/*
 * 职责: 把一页像素数据显示到屏幕: 源不是显存时 memcpy 进显存, 源已经是显存就什么都不做
 * 调用: 只有 FlushPixelDatasToDev (disp_manager.c) 调用, 即 DisplayThread 每帧的最后一步
 * 数据: 本项目里 DisplayThread 用 PicMerge 直接写显存, 传进来的指针就是显存地址, 所以总走"跳过"分支
 */
static int FBShowPage(PT_PixelDatas ptPixelDatas)
{
    if (g_tFBOpr.pucDispMem != ptPixelDatas->aucPixelDatas)
    {
    	memcpy(g_tFBOpr.pucDispMem, ptPixelDatas->aucPixelDatas, ptPixelDatas->iTotalBytes);
    }
	return 0;
}

/* 用 dwBackColor 清屏; 由 SelectAndInitDefaultDispDev 在初始化时调一次 */
static int FBCleanScreen(unsigned int dwBackColor)
{
	unsigned char *pucFB;
	unsigned short *pwFB16bpp;
	unsigned int *pdwFB32bpp;
	unsigned short wColor16bpp; /* 565 */
	int iRed;
	int iGreen;
	int iBlue;
	int i = 0;

	pucFB      = g_pucFBMem;
	pwFB16bpp  = (unsigned short *)pucFB;
	pdwFB32bpp = (unsigned int *)pucFB;

	switch (g_tFBVar.bits_per_pixel)
	{
		case 8:
		{
			memset(g_pucFBMem, dwBackColor, g_dwScreenSize);
			break;
		}
		case 16:
		{
			/* 从dwBackColor中取出红绿蓝三原色,
			 * 构造为16Bpp的颜色
			 */
			iRed   = (dwBackColor >> (16+3)) & 0x1f;
			iGreen = (dwBackColor >> (8+2)) & 0x3f;
			iBlue  = (dwBackColor >> 3) & 0x1f;
			wColor16bpp = (iRed << 11) | (iGreen << 5) | iBlue;
			while (i < g_dwScreenSize)
			{
				*pwFB16bpp	= wColor16bpp;
				pwFB16bpp++;
				i += 2;
			}
			break;
		}
		case 32:
		{
			while (i < g_dwScreenSize)
			{
				*pdwFB32bpp	= dwBackColor;
				pdwFB32bpp++;
				i += 4;
			}
			break;
		}
		default :
		{
			DBG_PRINTF("can't support %d bpp\n", g_tFBVar.bits_per_pixel);
			return -1;
		}
	}

	return 0;
}

/* 把 framebuffer 模块注册进 disp_manager.c; 由 DisplayInit 调用 */
int FBInit(void)
{
	return RegisterDispOpr(&g_tFBOpr);
}



/* 单独打开 framebuffer 打印分辨率和 bpp; 当前没有被调用 (--query 模式只查摄像头, 见 main.c) */
int FbPrintInfo(void)
{
int ret;
int fd_dis;
static struct fb_var_screeninfo g_tFBVar;

	fd_dis = open(FB_DEVICE_NAME, O_RDWR);
	if (0 > fd_dis)
	{
		DBG_PRINTF("can't open %s\n", FB_DEVICE_NAME);
		return -1;
	}
	

	ret = ioctl(fd_dis, FBIOGET_VSCREENINFO, &g_tFBVar);
	if (ret < 0)
	{
		DBG_PRINTF("can't get fb's var\n");
		close(fd_dis);
		return -1;
	}

	{
		DBG_PRINTF("__u32 xres is %u\n",g_tFBVar. xres);
		DBG_PRINTF("__u32 yres is %u\n",g_tFBVar. yres);
		DBG_PRINTF("__u32 bits_per_pixel is %u\n",g_tFBVar. bits_per_pixel);
		close(fd_dis);
		return 0;
	}

}
