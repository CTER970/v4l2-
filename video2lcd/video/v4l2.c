/*
 * v4l2.c —— 摄像头采集设备: V4L2 的初始化、取帧、归还、启停 (链路最上游, 唯一和驱动打交道的地方)
 * 上游: /dev/videoX (内核的摄像头驱动)
 * 下游: 经 video_manager.c 的函数表被 thread/capture_thread.c 调用 (GetFrame / PutFrame), 被 main.c 调用 (启停和退出)
 * 数据: 驱动 buffer 用 mmap 映射进来, 取帧不做拷贝; 所以调用方必须在 PutFrame 之前把数据用完或深拷贝
 */

#include <config.h>
#include <video_manager.h>
#include <disp_manager.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

/* 本程序认得的像素格式; 数组顺序就是未指定格式时的优先级: 先 MJPEG, 再 YUYV, 最后 RGB565 */
static int g_aiSupportedFormats[] = {V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_YUYV,  V4L2_PIX_FMT_RGB565};
/* V4L2 模块的函数表 (定义在文件末尾), 由 V4l2Init 注册给 video_manager.c */
static T_VideoOpr g_tV4l2VideoOpr;

static int V4l2GetFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);
static int V4l2PutFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf);

/* 判断一个像素格式在不在 g_aiSupportedFormats 里; 当前没有被调用 */
static int isSupportThisFormat(int iPixelFormat)
{
    int i;
    for (i = 0; i < sizeof(g_aiSupportedFormats)/sizeof(g_aiSupportedFormats[0]); i++)
    {
        if (g_aiSupportedFormats[i] == iPixelFormat)
            return 1;
    }
    return 0;
}

/* 取设备的有效能力: 带 V4L2_CAP_DEVICE_CAPS 标志时优先使用 device_caps, 避免被总线能力误导 */
static unsigned int V4l2GetEffectiveCaps(const struct v4l2_capability *cap)
{
    if (cap->capabilities & V4L2_CAP_DEVICE_CAPS)
        return cap->device_caps;

    return cap->capabilities;
}

/*
 * 职责: 打开摄像头并协商格式, 向驱动申请一组 mmap buffer, 为 streaming 取帧做好准备
 * 调用: 只有 VideoDeviceInit (video_manager.c) 调用, 再往上是 main.c; 它是经函数表 InitDevice 被间接调到的
 * 数据: 进来时 ptVideoDevice 可能带着用户指定的宽高和格式 (main 的 --width / --height / --format);
 *       出去时填好 fd、实际宽高和格式、buffer 个数、每个 buffer 的 mmap 地址. 失败返回 -1
 */
static int V4l2InitDevice(char *strDevName, PT_VideoDevice ptVideoDevice)
{
    int i;
    int iFd;
    int iError;
    struct v4l2_capability tV4l2Cap;
	struct v4l2_fmtdesc tFmtDesc;
    struct v4l2_format  tV4l2Fmt;
    struct v4l2_requestbuffers tV4l2ReqBuffs;
    struct v4l2_buffer tV4l2Buf;

    int iLcdWidth;
    int iLcdHeigt;
    int iLcdBpp;

    int iReqWidth = ptVideoDevice->iWidth;
    int iReqHeight = ptVideoDevice->iHeight;
    int iReqPixelFormat = ptVideoDevice->iPixelFormat;
    unsigned int iEffectiveCaps;

    /* 1. 打开设备 */
    iFd = open(strDevName, O_RDWR);
    if (iFd < 0)
    {
        DBG_PRINTF("open %s failed: %s\n", strDevName, strerror(errno));
        return -1;
    }
    ptVideoDevice->iFd = iFd;

    /* 2. 查能力: 必须是视频采集设备, 且必须支持 streaming (mmap) 模式, 否则直接退出 */
    memset(&tV4l2Cap, 0, sizeof(struct v4l2_capability));
    iError = ioctl(iFd, VIDIOC_QUERYCAP, &tV4l2Cap);
    if (iError) {
    	DBG_PRINTF("Error opening device %s: unable to query device.\n", strDevName);
    	goto err_exit;
    }
    iEffectiveCaps = V4l2GetEffectiveCaps(&tV4l2Cap);

    if (!(iEffectiveCaps & V4L2_CAP_VIDEO_CAPTURE))
    {
    	DBG_PRINTF("%s is not a single-plane video capture device, effective_caps=0x%08x\n",
                   strDevName, iEffectiveCaps);
        goto err_exit;
    }

	if (iEffectiveCaps & V4L2_CAP_STREAMING) {
	    DBG_PRINTF("%s supports streaming i/o\n", strDevName);
	}
    else
    {
        DBG_PRINTF("%s does not support streaming i/o\n", strDevName);
        goto err_exit;
    }

	if (iEffectiveCaps & V4L2_CAP_READWRITE) {
	    DBG_PRINTF("%s supports read i/o\n", strDevName);
	}

    /* 3. 定格式: 用户指定了就用用户的; 没指定就按 g_aiSupportedFormats 的优先级, 用 ENUM_FMT 问驱动支持哪一种 */


    if (iReqPixelFormat != 0)
    {
        /* 先信任用户给的格式, 下面的 S_FMT 会让驱动确认或改成它支持的 */
        ptVideoDevice->iPixelFormat = iReqPixelFormat;
    }
    else
    {
        /* 没指定格式: 按数组顺序 (MJPEG、YUYV、RGB565) 逐个确认驱动是否支持, 用第一个支持的 */
        for (i = 0; i < sizeof(g_aiSupportedFormats)/sizeof(g_aiSupportedFormats[0]); i++)
	{
		memset(&tFmtDesc, 0, sizeof(tFmtDesc));
		tFmtDesc.index = 0;
		tFmtDesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

		while ((iError = ioctl(iFd, VIDIOC_ENUM_FMT, &tFmtDesc)) == 0)
		{
			if (tFmtDesc.pixelformat == g_aiSupportedFormats[i])
			{
				ptVideoDevice->iPixelFormat = g_aiSupportedFormats[i];
				break;
			}
			tFmtDesc.index++;
		}

		if (ptVideoDevice->iPixelFormat)
			break;
	}

    if (!ptVideoDevice->iPixelFormat)
    {
    	DBG_PRINTF("can not support the format of this device\n");
        goto err_exit;
    }
    }
	


    GetDispResolution(&iLcdWidth, &iLcdHeigt, &iLcdBpp); /* 读 LCD 分辨率, 作为没指定宽高时的缺省值 */

  
    /* 4. S_FMT 协商分辨率: 没指定宽高就用 LCD 的; 驱动可能改成它支持的值, 所以协商后要回读实际宽高和格式 */
    memset(&tV4l2Fmt, 0, sizeof(struct v4l2_format));
    tV4l2Fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    tV4l2Fmt.fmt.pix.pixelformat = ptVideoDevice->iPixelFormat;


    if (iReqWidth > 0)
    {
        tV4l2Fmt.fmt.pix.width = iReqWidth;
    }
    else
    {
        tV4l2Fmt.fmt.pix.width = iLcdWidth;
    }

    if (iReqHeight > 0)
    {
        tV4l2Fmt.fmt.pix.height = iReqHeight;
    }
    else
    {
        tV4l2Fmt.fmt.pix.height = iLcdHeigt;
    }

    /* 逐行/隔行等 field 细节交给驱动决定, 提高对不同摄像头的兼容性 */
    tV4l2Fmt.fmt.pix.field = V4L2_FIELD_ANY;


    iError = ioctl(iFd, VIDIOC_S_FMT, &tV4l2Fmt);
    if (iError)
    {
    	DBG_PRINTF("VIDIOC_S_FMT failed: %s\n", strerror(errno));
        goto err_exit;
    }

    ptVideoDevice->iWidth  = tV4l2Fmt.fmt.pix.width;
    ptVideoDevice->iHeight = tV4l2Fmt.fmt.pix.height;
    ptVideoDevice->iPixelFormat = tV4l2Fmt.fmt.pix.pixelformat;

    DBG_PRINTF("actual video format: width=%d, height=%d, pixfmt=0x%08x\n",
               ptVideoDevice->iWidth,
               ptVideoDevice->iHeight,
               ptVideoDevice->iPixelFormat);

    /* 5. REQBUFS: 向驱动申请 NB_BUFFER 个 mmap 类型的采集 buffer; 返回的 count 可能被驱动改小 */
    memset(&tV4l2ReqBuffs, 0, sizeof(struct v4l2_requestbuffers));
    tV4l2ReqBuffs.count = NB_BUFFER;
    tV4l2ReqBuffs.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    tV4l2ReqBuffs.memory = V4L2_MEMORY_MMAP;

    iError = ioctl(iFd, VIDIOC_REQBUFS, &tV4l2ReqBuffs);
    if (iError)
    {
    	DBG_PRINTF("Unable to allocate buffers.\n");
        goto err_exit;
    }

    if (tV4l2ReqBuffs.count == 0)
    {
        DBG_PRINTF("driver allocated no capture buffers\n");
        goto err_exit;
    }
    ptVideoDevice->iVideoBufCnt = tV4l2ReqBuffs.count > NB_BUFFER ?
                                  NB_BUFFER : tV4l2ReqBuffs.count;
    DBG_PRINTF("using %d of %u capture buffers\n",
               ptVideoDevice->iVideoBufCnt, tV4l2ReqBuffs.count);
    /* 6. QUERYBUF + mmap: 把每个 buffer 映射到用户空间, 地址存进 pucVideBuf[i] */
    if (iEffectiveCaps & V4L2_CAP_STREAMING)
    {
        for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++)
        {
        	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
        	tV4l2Buf.index = i;
        	tV4l2Buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        	tV4l2Buf.memory = V4L2_MEMORY_MMAP;
        	iError = ioctl(iFd, VIDIOC_QUERYBUF, &tV4l2Buf);
        	if (iError)
            {
        	    DBG_PRINTF("Unable to query buffer.\n");
        	    goto err_exit;
        	}

            ptVideoDevice->iVideoBufMaxLen = tV4l2Buf.length;
            /* mmap 到用户空间: 地址让内核挑; MAP_SHARED 表示用户态和驱动看到同一块内存, DQBUF 后直接读这里就是帧数据 */
        	ptVideoDevice->pucVideBuf[i] = mmap(0 /* start anywhere */ ,
        			  tV4l2Buf.length, PROT_READ, MAP_SHARED, iFd,
        			  tV4l2Buf.m.offset);
        	if (ptVideoDevice->pucVideBuf[i] == MAP_FAILED)
            {
        	    DBG_PRINTF("Unable to map buffer\n");
        	    goto err_exit;
        	}
        }

        /* 7. QBUF: 先把所有空 buffer 交给驱动, STREAMON 之后驱动才有空 buffer 可填 */
        for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++)
        {
        	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
        	tV4l2Buf.index = i;
        	tV4l2Buf.type  = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        	tV4l2Buf.memory = V4L2_MEMORY_MMAP;
        	iError = ioctl(iFd, VIDIOC_QBUF, &tV4l2Buf);
        	if (iError)
            {
        	    DBG_PRINTF("Unable to queue buffer.\n");
        	    goto err_exit;
        	}
        }

    }
    else if (tV4l2Cap.capabilities & V4L2_CAP_READWRITE)
    {
        /* 走不到这里: 不支持 streaming 的设备在第 2 步已经退出. 这个分支和下面的读写模式函数只是备选 */
        g_tV4l2VideoOpr.GetFrame = V4l2GetFrameForReadWrite;
        g_tV4l2VideoOpr.PutFrame = V4l2PutFrameForReadWrite;

        ptVideoDevice->iVideoBufCnt  = 1;
        /* 分配足够空间支持任意格式 */
        ptVideoDevice->iVideoBufMaxLen = ptVideoDevice->iWidth * ptVideoDevice->iHeight * 4;
        ptVideoDevice->pucVideBuf[0] = malloc(ptVideoDevice->iVideoBufMaxLen);
    }

    ptVideoDevice->ptOPr = &g_tV4l2VideoOpr;
    return 0;

err_exit:
    /* 已知缺口: 中途失败时只 close fd, 已经 mmap 的 buffer 没有 munmap */
    close(iFd);
    return -1;
}

/*
 * 职责: 解除所有 buffer 的映射并关闭设备 (退出流程的最后一步)
 * 调用: 只有 main.c 调用 (经函数表 ExitDevice), 且总是在 StopDevice 之后
 * 数据: 必须先 STREAMOFF 再进这里, 驱动才不会继续写正在被 munmap 的 buffer
 */
static int V4l2ExitDevice(PT_VideoDevice ptVideoDevice)
{
    int i;
    for (i = 0; i < ptVideoDevice->iVideoBufCnt; i++)
    {
        if (ptVideoDevice->pucVideBuf[i])
        {
            munmap(ptVideoDevice->pucVideBuf[i], ptVideoDevice->iVideoBufMaxLen);
            ptVideoDevice->pucVideBuf[i] = NULL;
        }
    }

    close(ptVideoDevice->iFd);
    return 0;
}

/*
 * 职责: 从驱动的完成队列取出一块已填好的 buffer, 包装成 T_VideoBuf 交给采集线程
 * 调用: 只有 CaptureThread 调用 (经函数表 GetFrame); 每次成功都要配一次 V4l2PutFrameForStreaming
 * 数据: 零拷贝——aucPixelDatas 直接指向 mmap buffer, 有效期只到 PutFrame 为止; MJPEG 是压缩流, iBpp 记 0
 * 退出: poll 没有超时, 会一直等; poll 或 DQBUF 失败返回 -1
 */
static int V4l2GetFrameForStreaming(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    struct pollfd tFds[1];
    int iRet;
    struct v4l2_buffer tV4l2Buf;

    tFds[0].fd     = ptVideoDevice->iFd;
    tFds[0].events = POLLIN;

    /* 阻塞等驱动把至少一块 buffer 放进完成队列 */
    iRet = poll(tFds, 1, -1);
    if (iRet <= 0)
    {
        DBG_PRINTF("poll error!\n");
        return -1;
    }

    /* DQBUF: 取出一块已填好的 buffer, index 说明是哪块 mmap buffer, bytesused 是本帧实际字节数 */
    memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
    tV4l2Buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    tV4l2Buf.memory = V4L2_MEMORY_MMAP;
    iRet = ioctl(ptVideoDevice->iFd, VIDIOC_DQBUF, &tV4l2Buf);
    if (iRet < 0)
    {
    	DBG_PRINTF("Unable to dequeue buffer.\n");
    	return -1;
    }
    if (tV4l2Buf.index >= (unsigned int)ptVideoDevice->iVideoBufCnt ||
        tV4l2Buf.index >= NB_BUFFER)
    {
        DBG_PRINTF("invalid dequeued buffer index: %u\n", tV4l2Buf.index);
        return -1;
    }
    ptVideoDevice->iVideoBufCurIndex = tV4l2Buf.index;

    /* 包装成 T_VideoBuf: 格式和宽高取设备实际值, 大小取 bytesused, 数据地址直接用 mmap 地址 */
    ptVideoBuf->iPixelFormat        = ptVideoDevice->iPixelFormat;
    ptVideoBuf->tPixelDatas.iWidth  = ptVideoDevice->iWidth;
    ptVideoBuf->tPixelDatas.iHeight = ptVideoDevice->iHeight;
    ptVideoBuf->tPixelDatas.iBpp    = (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_YUYV) ? 16 : \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_MJPEG) ? 0 :  \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_RGB565) ? 16 :  \
                                        0;
    /* MJPEG 是压缩流, 没有固定位深, iBpp 记 0 */
    ptVideoBuf->tPixelDatas.iLineBytes    = ptVideoDevice->iWidth * ptVideoBuf->tPixelDatas.iBpp / 8;
    ptVideoBuf->tPixelDatas.iTotalBytes   = tV4l2Buf.bytesused;
    ptVideoBuf->tPixelDatas.aucPixelDatas = ptVideoDevice->pucVideBuf[tV4l2Buf.index];
    return 0;
}


/*
 * 职责: 把 GetFrame 取出的那块 buffer 还给驱动 (QBUF), 驱动才能继续往里填新帧
 * 调用: 只有 CaptureThread 调用 (经函数表 PutFrame), 紧跟在深拷贝之后
 * 数据: 靠 iVideoBufCurIndex 找到要还的那块 buffer; 还回去之后 GetFrame 给出的地址就不能再用了
 */
static int V4l2PutFrameForStreaming(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    struct v4l2_buffer tV4l2Buf;
    int iError;

    if (ptVideoDevice->iVideoBufCurIndex < 0 ||
        ptVideoDevice->iVideoBufCurIndex >= ptVideoDevice->iVideoBufCnt ||
        ptVideoDevice->iVideoBufCurIndex >= NB_BUFFER)
    {
        DBG_PRINTF("invalid buffer index for queue: %d\n",
                   ptVideoDevice->iVideoBufCurIndex);
        return -1;
    }

	memset(&tV4l2Buf, 0, sizeof(struct v4l2_buffer));
	tV4l2Buf.index  = ptVideoDevice->iVideoBufCurIndex;
	tV4l2Buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	tV4l2Buf.memory = V4L2_MEMORY_MMAP;
	iError = ioctl(ptVideoDevice->iFd, VIDIOC_QBUF, &tV4l2Buf);
	if (iError)
    {
	    DBG_PRINTF("Unable to queue buffer.\n");
	    return -1;
	}
    return 0;
}

/* 读写模式的取帧: 直接 read(). 当前不可达 (见 V4l2InitDevice 第 2 步), 只作备选 */
static int V4l2GetFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    int iRet;

    iRet = read(ptVideoDevice->iFd, ptVideoDevice->pucVideBuf[0], ptVideoDevice->iVideoBufMaxLen);
    if (iRet <= 0)
    {
        return -1;
    }

    ptVideoBuf->iPixelFormat        = ptVideoDevice->iPixelFormat;
    ptVideoBuf->tPixelDatas.iWidth  = ptVideoDevice->iWidth;
    ptVideoBuf->tPixelDatas.iHeight = ptVideoDevice->iHeight;
    ptVideoBuf->tPixelDatas.iBpp    = (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_YUYV) ? 16 : \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_MJPEG) ? 0 :  \
                                        (ptVideoDevice->iPixelFormat == V4L2_PIX_FMT_RGB565)? 16 : \
                                          0;
    ptVideoBuf->tPixelDatas.iLineBytes    = ptVideoDevice->iWidth * ptVideoBuf->tPixelDatas.iBpp / 8;
    ptVideoBuf->tPixelDatas.iTotalBytes   = iRet;
    ptVideoBuf->tPixelDatas.aucPixelDatas = ptVideoDevice->pucVideBuf[0];

    return 0;
}


/* 读写模式不用归还 buffer, 空实现. 当前不可达 */
static int V4l2PutFrameForReadWrite(PT_VideoDevice ptVideoDevice, PT_VideoBuf ptVideoBuf)
{
    return 0;
}

/*
 * 职责: STREAMON, 让驱动开始采集; 驱动从空闲队列拿 buffer 填满, 再放进完成队列
 * 调用: 只有 main.c 调用 (经函数表 StartDevice), 即初始化的"启动采集"一步
 * 数据: 前提是 V4l2InitDevice 已经把空 buffer 都 QBUF 给了驱动
 */
static int V4l2StartDevice(PT_VideoDevice ptVideoDevice)
{
    int iType = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    int iError;

    iError = ioctl(ptVideoDevice->iFd, VIDIOC_STREAMON, &iType);
    if (iError)
    {
    	DBG_PRINTF("Unable to start capture.\n");
    	return -1;
    }
    return 0;
}

/*
 * 职责: STREAMOFF, 让驱动停止采集
 * 调用: 只有 main.c 调用 (经函数表 StopDevice), 且总在 V4l2ExitDevice 之前
 * 数据: 先停采集再解除映射, 驱动才不会继续写已经 munmap 的 buffer
 */
static int V4l2StopDevice(PT_VideoDevice ptVideoDevice)
{
    int iType = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    int iError;

    iError = ioctl(ptVideoDevice->iFd, VIDIOC_STREAMOFF, &iType);
    if (iError)
    {
    	DBG_PRINTF("Unable to stop capture.\n");
    	return -1;
    }
    return 0;
}

/* 返回 S_FMT 协商后的实际像素格式; main.c 用它挑转换模块 */
static int V4l2GetFormat(PT_VideoDevice ptVideoDevice)
{
    return ptVideoDevice->iPixelFormat;
}


/* 模块函数表: 默认全是 streaming (mmap) 路径的函数. 采集线程的 GetFrame / PutFrame 调用最终落到这里 */
static T_VideoOpr g_tV4l2VideoOpr = {
    .name        = "v4l2",
    .InitDevice  = V4l2InitDevice,
    .ExitDevice  = V4l2ExitDevice,
    .GetFormat   = V4l2GetFormat,
    .GetFrame    = V4l2GetFrameForStreaming,
    .PutFrame    = V4l2PutFrameForStreaming,
    .StartDevice = V4l2StartDevice,
    .StopDevice  = V4l2StopDevice,
};

/* 把 V4L2 模块函数表注册给 video_manager.c; 由 VideoInit 调用 */
int V4l2Init(void)
{
    return RegisterVideoOpr(&g_tV4l2VideoOpr);
}


/*
 * 职责: --query 模式的全部工作: 打印驱动名、设备能力、支持的像素格式, 不启动采集
 * 调用: 只有 main.c 调用 (命令行带 --query 时), 打印完进程就结束
 * 数据: 自己 open 和 close 设备, 不经过 ptVideoDevice 和函数表
 */
int V4l2PrintQuery(const char *dev_name)
{
    int fd;
    struct v4l2_capability tV4l2Cap;
    int iError;
    unsigned int iEffectiveCaps;

    fd = open(dev_name, O_RDWR);
    if (fd < 0)
    {
        DBG_PRINTF("can not open %s\n", dev_name);
        return -1;
    }
    
    memset(&tV4l2Cap, 0, sizeof(struct v4l2_capability));
    iError = ioctl(fd, VIDIOC_QUERYCAP, &tV4l2Cap);
    if (iError < 0)
     {
    	DBG_PRINTF("VIDIOC_QUERYCAP failed for %s: %s\n", dev_name, strerror(errno));
    	goto err_exit;
    }
    iEffectiveCaps = V4l2GetEffectiveCaps(&tV4l2Cap);
    printf("driver       : %s\n", tV4l2Cap.driver);
    printf("card         : %s\n", tV4l2Cap.card);
    printf("bus_info     : %s\n", tV4l2Cap.bus_info);
    printf("capabilities : 0x%08x\n", tV4l2Cap.capabilities);
    printf("device_caps  : 0x%08x\n", tV4l2Cap.device_caps);
    printf("effective    : 0x%08x\n", iEffectiveCaps);

    if (iEffectiveCaps & V4L2_CAP_VIDEO_CAPTURE)
    {
    	DBG_PRINTF("%s is  a video capture device\n", dev_name);
    }
    else if (iEffectiveCaps & V4L2_CAP_VIDEO_CAPTURE_MPLANE)
    {
        DBG_PRINTF("%s is a multi-plane video capture device (not supported by this program)\n",
                   dev_name);
    }
    else if (iEffectiveCaps & V4L2_CAP_VIDEO_OUTPUT)
    {
        DBG_PRINTF("%s is a video output device, not a capture device\n", dev_name);
    }
    else
    {
        DBG_PRINTF("%s is not a supported video capture device\n", dev_name);
    }

	if (iEffectiveCaps & V4L2_CAP_STREAMING) {
	    DBG_PRINTF("%s supports streaming i/o\n", dev_name);
	}

	if (iEffectiveCaps & V4L2_CAP_READWRITE) {
	    DBG_PRINTF("%s supports read i/o\n", dev_name);
	}

    struct v4l2_fmtdesc tFmtDesc;

		memset(&tFmtDesc, 0, sizeof(tFmtDesc));
		tFmtDesc.index = 0;
        if (iEffectiveCaps & V4L2_CAP_VIDEO_CAPTURE)
        {
		    tFmtDesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

            /* 把驱动支持的格式逐个打印出来, 方便和 --format 传的值对照 */
		    while ((iError = ioctl(fd, VIDIOC_ENUM_FMT, &tFmtDesc)) == 0)
		    {
			    printf("support format is 0x%08x\n",tFmtDesc.pixelformat);
                printf("support format description is %s\n",tFmtDesc.description);
			    tFmtDesc.index++;
            }
        }
    close(fd);
    return 0;
    err_exit:
        close(fd);
        return -1;
}
