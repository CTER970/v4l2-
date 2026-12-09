/*
 * main.c —— 程序入口与总装配: 初始化各层、建两条队列、起三个线程, 负责失败回滚与退出清理
 *
 * 全链路总图 (全项目只在这里画一次, 其他文件头只写自己的位置):
 *
 *   摄像头 -> V4L2 驱动的 mmap buffer (video/v4l2.c)
 *         -> CaptureThread  thread/capture_thread.c
 *              取一帧, 深拷贝 2 份, 立刻把驱动 buffer 还回去
 *              |-- display_queue --> DisplayThread  thread/display_thread.c
 *              |                   格式转换 -> (画面超出屏幕才缩放) -> 居中写入 framebuffer -> LCD
 *              |                   (convert/ 负责转换与缩放, display/ 负责 framebuffer)
 *              `-- upload_queue  --> UploadThread  thread/upload_thread.c
 *                                  只收 MJPG: 落盘 -> HTTP POST /detect -> PC 上的 YOLO 服务
 *                                  (capture/capture.c 落盘, upload/upload.c 发送)
 *
 *   帧的类型与创建销毁: app_owned/app_owned_frame.c     队列: app_owned/frame_queue/frame_queue.c
 *   三个线程的上下文: thread/thread_context.h (都由 main 填好后传入)
 *
 * 用法: ./video2lcd /dev/video0
 *       ./video2lcd --query /dev/video0
 *       ./video2lcd --device /dev/videoX --width W --height H --format YUYV|MJPG
 */
#include <stdlib.h>
#include <stdio.h>
#include <config.h>
#include <disp_manager.h>
#include <video_manager.h>
#include <convert_manager.h>
#include <string.h>
#include <limits.h>

#include <pthread.h>
#include <frame_queue.h>
#include <thread_context.h>
#include <capture_thread.h>
#include <display_thread.h>
#include <upload_thread.h>

#define DEFAULT_DETECT_URL "http://192.168.250.1:8080/detect"

typedef enum RunMode {
    /* 默认实时采集显示流程 */
    MODE_NORMAL = 0,
    /* 查询摄像头和 framebuffer 信息后退出 */
    MODE_QUERY,
    /* 用户显式指定 device/width/height/format 后运行 */
    MODE_CONFIG_RUN
} E_RunMode;

typedef struct VideoConfig {
    /* 用户请求的摄像头参数; pixel_format 是 V4L2 FourCC, format_name 只用于显示 */
    char dev_name[128];
    int width;
    int height;
    char format_name[16];
    int pixel_format;
} T_VideoConfig;

typedef struct VideoAppConfig {
    /* mode 决定 main.c 走查询、默认显示还是配置运行流程 */
    enum RunMode mode;
   T_VideoConfig videoconfig;
} T_VideoAppConfig;

void InitAppConfig(T_VideoAppConfig *videoappconfig)
{
    memset(videoappconfig, 0, sizeof(*videoappconfig));
    videoappconfig->mode = MODE_NORMAL;
}

/* 把 V4L2 像素格式整数拆成 4 字符 FourCC (0x56595559 即 "YUYV"), 只用于 main 的错误打印 */
static void PixelFormatToFourcc(int pixel_format, char fourcc[5])
{
    fourcc[0] = pixel_format & 0xff;
    fourcc[1] = (pixel_format >> 8) & 0xff;
    fourcc[2] = (pixel_format >> 16) & 0xff;
    fourcc[3] = (pixel_format >> 24) & 0xff;
    fourcc[4] = '\0';
}

/*
 * 职责: 解析命令行, 填好 T_VideoAppConfig; 参数非法时打印提示并返回 -1
 * 调用: 只有 main 调用
 * 数据: 只带一个设备名 (/dev/videoX) 为 MODE_NORMAL; 带 --query 为 MODE_QUERY (打印后退出);
 *       --device / --width / --height / --format 四项齐全为 MODE_CONFIG_RUN, 否则报错
 */
int ParseArgs(int argc, char **argv, T_VideoAppConfig *videoappconfig)
{
    int i = 1;
    long value;
    char *endptr;

    if (argc < 2)
    {
        printf("Usage: /dev/video0\n");
        printf("--query /dev/video0\n");
        printf("--device /dev/videoX --width W --height H --format FMT\n");
        printf("Supported formats: YUYV, MJPG\n");
        return -1;
    }

    if (argc == 2 && strncmp(argv[1], "/dev/video", strlen("/dev/video")) == 0)
    {
        videoappconfig->mode = MODE_NORMAL;
        snprintf(videoappconfig->videoconfig.dev_name,
                 sizeof(videoappconfig->videoconfig.dev_name), "%s", argv[1]);
        return 0;
    }

    while (i < argc)
    {
        if (strcmp(argv[i], "--query") == 0)
        {
            if (i + 1 >= argc)
            {
                printf("missing argument for --query\n");
                return -1;
            }
            videoappconfig->mode = MODE_QUERY;
            snprintf(videoappconfig->videoconfig.dev_name,
                     sizeof(videoappconfig->videoconfig.dev_name), "%s", argv[i + 1]);
            i += 2;
        }
        else if (strcmp(argv[i], "--device") == 0)
        {
            if (i + 1 >= argc)
            {
                printf("missing argument for --device\n");
                return -1;
            }
            videoappconfig->mode = MODE_CONFIG_RUN;
            snprintf(videoappconfig->videoconfig.dev_name,
                     sizeof(videoappconfig->videoconfig.dev_name), "%s", argv[i + 1]);
            i += 2;
        }
        else if (strcmp(argv[i], "--width") == 0 ||
                 strcmp(argv[i], "--height") == 0)
        {
            int is_width = strcmp(argv[i], "--width") == 0;

            if (i + 1 >= argc)
            {
                printf("missing argument for %s\n", argv[i]);
                return -1;
            }
            value = strtol(argv[i + 1], &endptr, 10);
            if (*argv[i + 1] == '\0' || *endptr != '\0' ||
                value <= 0 || value > INT_MAX)
            {
                printf("invalid %s: %s\n", is_width ? "width" : "height", argv[i + 1]);
                return -1;
            }
            if (is_width)
                videoappconfig->videoconfig.width = (int)value;
            else
                videoappconfig->videoconfig.height = (int)value;
            i += 2;
        }
        else if (strcmp(argv[i], "--format") == 0)
        {
            if (i + 1 >= argc)
            {
                printf("missing argument for --format\n");
                return -1;
            }
            if (strcmp(argv[i + 1], "YUYV") == 0)
            {
                snprintf(videoappconfig->videoconfig.format_name,
                         sizeof(videoappconfig->videoconfig.format_name), "%s", "YUYV");
                videoappconfig->videoconfig.pixel_format = V4L2_PIX_FMT_YUYV;
            }
            else if (strcmp(argv[i + 1], "MJPG") == 0)
            {
                snprintf(videoappconfig->videoconfig.format_name,
                         sizeof(videoappconfig->videoconfig.format_name), "%s", "MJPG");
                videoappconfig->videoconfig.pixel_format = V4L2_PIX_FMT_MJPEG;
            }
            else
            {
                printf("unsupported format: %s\n", argv[i + 1]);
                return -1;
            }
            i += 2;
        }
        else
        {
            printf("unknown argument: %s\n", argv[i]);
            return -1;
        }
    }

    if (videoappconfig->mode == MODE_CONFIG_RUN &&
        (!videoappconfig->videoconfig.dev_name[0] ||
         videoappconfig->videoconfig.width <= 0 ||
         videoappconfig->videoconfig.height <= 0 ||
         videoappconfig->videoconfig.pixel_format == 0))
    {
        printf("incomplete config: require --device --width --height --format\n");
        return -1;
    }

    return videoappconfig->videoconfig.dev_name[0] ? 0 : -1;
}

void PrintAppConfig(T_VideoAppConfig *videoappconfig)
{
    const char *mode_name = "UNKNOWN";

    if (videoappconfig->mode == MODE_NORMAL)
    {
        mode_name = "NORMAL";
    }
    else if (videoappconfig->mode == MODE_QUERY)
    {
        mode_name = "QUERY";
    }
    else if (videoappconfig->mode == MODE_CONFIG_RUN)
    {
        mode_name = "CONFIG_RUN";
    }

    printf("Run Mode : %s\n", mode_name);
    printf("Device   : %s\n", videoappconfig->videoconfig.dev_name);
    printf("Width    : %d\n", videoappconfig->videoconfig.width);
    printf("Height   : %d\n", videoappconfig->videoconfig.height);
    printf("Format   : %s\n", videoappconfig->videoconfig.format_name);
    printf("PixFmt   : 0x%08x\n", videoappconfig->videoconfig.pixel_format);
}

/*
 * 职责: 按序初始化显示、视频、转换三层, 建两条队列, 起三个线程, 等采集线程结束后反向清理
 * 调用: 进程入口. 它调用的各层入口按顺序标在下面的步骤编号里
 * 数据: tVideoDevice (摄像头)、tFrameBuf (framebuffer)、两条队列都是 main 的栈变量,
 *       经三个 context (thread_context.h) 交给线程, 所以线程退出前 main 不能返回
 */
int main(int argc, char **argv)
{
    int iError;
    T_VideoDevice tVideoDevice;
    PT_VideoConvert ptVideoConvert;
    int iPixelFormatOfVideo;
    int iPixelFormatOfDisp;
    T_VideoBuf tFrameBuf;
    T_FrameQueue display_queue;
    T_FrameQueue upload_queue;
    T_CaptureContext capture_ctx;
    T_DisplayContext display_ctx;
    T_UploadContext upload_ctx;
    pthread_t capture_tid;
    pthread_t display_tid;
    pthread_t upload_tid;
    T_VideoAppConfig tVideoAppConfig;

    memset(&tVideoDevice, 0, sizeof(tVideoDevice));
    memset(&display_queue, 0, sizeof(display_queue));
    memset(&upload_queue, 0, sizeof(upload_queue));
    memset(&capture_ctx, 0, sizeof(capture_ctx));
    memset(&display_ctx, 0, sizeof(display_ctx));
    memset(&upload_ctx, 0, sizeof(upload_ctx));

    InitAppConfig(&tVideoAppConfig);
    if (ParseArgs(argc, argv, &tVideoAppConfig) != 0)
        return -1;

    /* 1. 查询模式: 只打印摄像头能力, 不启动采集 */
    if (tVideoAppConfig.mode == MODE_QUERY)
    {
        return V4l2PrintQuery(tVideoAppConfig.videoconfig.dev_name);
    }

    /* 2. 配置模式: 把命令行给的分辨率和格式预填进设备结构, 后面 V4l2InitDevice 会优先采用 */
    if (tVideoAppConfig.mode == MODE_CONFIG_RUN)
    {
        PrintAppConfig(&tVideoAppConfig);
        tVideoDevice.iWidth = tVideoAppConfig.videoconfig.width;
        tVideoDevice.iHeight = tVideoAppConfig.videoconfig.height;
        tVideoDevice.iPixelFormat = tVideoAppConfig.videoconfig.pixel_format;
    }

    /* 3. 显示层: 注册并初始化 framebuffer; 之后 tFrameBuf 就代表整块显存 */
    DisplayInit();
    SelectAndInitDefaultDispDev("fb");
    GetVideoBufForDisplay(&tFrameBuf);
    iPixelFormatOfDisp = tFrameBuf.iPixelFormat;

    /* 4. 视频层: 打开摄像头, 由 V4l2InitDevice (video/v4l2.c) 协商格式并 mmap 驱动 buffer */
    VideoInit();
    iError = VideoDeviceInit(tVideoAppConfig.videoconfig.dev_name, &tVideoDevice);
    if (iError)
    {
        DBG_PRINTF("VideoDeviceInit for %s error!\n",
                   tVideoAppConfig.videoconfig.dev_name);
        return -1;
    }

    iPixelFormatOfVideo = tVideoDevice.ptOPr->GetFormat(&tVideoDevice);

    /* 5. 转换层: 按 "摄像头格式 -> LCD 格式" 挑一个转换模块 (mjpeg2rgb / yuv2rgb / rgb2rgb) */
    VideoConvertInit();
    ptVideoConvert = GetVideoConvertForFormats(iPixelFormatOfVideo,
                                               iPixelFormatOfDisp);
    if (!ptVideoConvert)
    {
        char acVideoFormat[5];
        char acDispFormat[5];

        PixelFormatToFourcc(iPixelFormatOfVideo, acVideoFormat);
        PixelFormatToFourcc(iPixelFormatOfDisp, acDispFormat);
        DBG_PRINTF("can not support this format convert: video=0x%08x(%s), disp=0x%08x(%s)\n",
                   iPixelFormatOfVideo, acVideoFormat,
                   iPixelFormatOfDisp, acDispFormat);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    /* 6. 启动采集 (STREAMON) */
    iError = tVideoDevice.ptOPr->StartDevice(&tVideoDevice);
    if (iError)
    {
        DBG_PRINTF("StartDevice for %s error!\n",
                   tVideoAppConfig.videoconfig.dev_name);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    /* 7. 两条队列: 显示、上传各一条 (容量 2, 满时淘汰最旧帧, 见 frame_queue.h) */
    iError = FrameQueueInit(&display_queue);
    if (iError != FRAME_QUEUE_OK)
    {
        DBG_PRINTF("FrameQueueInit failed, ret=%d\n", iError);
        tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    iError = FrameQueueInit(&upload_queue);
    if (iError != FRAME_QUEUE_OK)
    {
        DBG_PRINTF("FrameQueueInit failed, ret=%d\n", iError);
        FrameQueueDestroy(&display_queue);
        tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    /* 8. 上下文: 把设备和队列交给各线程 (结构定义见 thread/thread_context.h) */
    capture_ctx.video_device = &tVideoDevice;
    capture_ctx.display_queue = &display_queue;

    display_ctx.display_queue = &display_queue;
    display_ctx.video_convert = ptVideoConvert;
    display_ctx.frame_buf = &tFrameBuf;

    capture_ctx.upload_queue = &upload_queue;

    upload_ctx.upload_queue = &upload_queue;
    upload_ctx.server_url = DEFAULT_DETECT_URL;

    /* 9. 起线程: 先起消费者 (显示、上传), 再起生产者 (采集).
     *     任一步失败, 就把已经建好的资源按与创建相反的顺序回滚掉 */
    iError = pthread_create(&display_tid, NULL, DisplayThread, &display_ctx);
    if (iError)
    {
        DBG_PRINTF("pthread_create DisplayThread failed, ret=%d\n", iError);
        FrameQueueDestroy(&upload_queue);
        FrameQueueDestroy(&display_queue);
        tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    iError = pthread_create(&upload_tid, NULL, UploadThread, &upload_ctx);
    if (iError)
    {
        DBG_PRINTF("pthread_create UploadThread failed, ret=%d\n", iError);
        FrameQueueStop(&display_queue);
        FrameQueueStop(&upload_queue);
        pthread_join(display_tid, NULL);
        FrameQueueDestroy(&upload_queue);
        FrameQueueDestroy(&display_queue);
        tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    iError = pthread_create(&capture_tid, NULL, CaptureThread, &capture_ctx);
    if (iError)
    {
        DBG_PRINTF("pthread_create CaptureThread failed, ret=%d\n", iError);
        FrameQueueStop(&display_queue);
        FrameQueueStop(&upload_queue);
        pthread_join(display_tid, NULL);
        pthread_join(upload_tid, NULL);
        FrameQueueDestroy(&upload_queue);
        FrameQueueDestroy(&display_queue);
        tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
        tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);
        return -1;
    }

    /* 10. 退出: 平时一直阻塞在这里, 直到 CaptureThread 返回 (出错, 或显示队列已停用).
     *      当前没有注册 SIGINT 处理, Ctrl+C 走系统默认动作直接结束进程 */
    pthread_join(capture_tid, NULL);
    FrameQueueStop(&display_queue);
    FrameQueueStop(&upload_queue);
    pthread_join(display_tid, NULL);
    pthread_join(upload_tid, NULL);

    /* 11. 反向清理: 销毁队列 -> 停止采集 (STREAMOFF) -> munmap 并关闭设备 */
    FrameQueueDestroy(&upload_queue);
    FrameQueueDestroy(&display_queue);
    tVideoDevice.ptOPr->StopDevice(&tVideoDevice);
    tVideoDevice.ptOPr->ExitDevice(&tVideoDevice);

    return 0;
}
