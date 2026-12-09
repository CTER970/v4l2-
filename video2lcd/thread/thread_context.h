/*
 * thread_context.h —— 三个线程的启动参数: main 把设备和队列的地址填进去, 再传给 pthread_create
 * 生产者: T_CaptureContext -> CaptureThread (video_device 只有采集线程用)
 * 消费者: T_DisplayContext -> DisplayThread, T_UploadContext -> UploadThread
 * 约束: 三个结构都是 main.c 的栈变量, 线程退出前必须保持有效
 */
#ifndef _THREAD_CONTEXT_H
#define _THREAD_CONTEXT_H

#include <frame_queue.h>
#include <video_manager.h>
#include <convert_manager.h>

typedef struct CaptureContext {
    T_VideoDevice *video_device;    /* 摄像头设备: 采集线程经它的 ptOPr 调 GetFrame / PutFrame */
    T_FrameQueue *display_queue;    /* 深拷贝的显示副本推进这条队列 */
    T_FrameQueue *upload_queue;     /* 深拷贝的上传副本推进这条队列; 为 NULL 时跳过上传副本 */
} T_CaptureContext;

typedef struct DisplayContext {
    T_FrameQueue *display_queue;    /* 从这条队列取帧 */
    PT_VideoConvert video_convert;  /* 摄像头格式转 LCD 格式的模块, main 按格式选好 (convert/) */
    T_VideoBuf *frame_buf;          /* 整块 framebuffer 显存的描述 (disp_manager.c 的 GetVideoBufForDisplay) */
} T_DisplayContext;

typedef struct UploadContext {
    T_FrameQueue *upload_queue;     /* 从这条队列取帧 */
    const char *server_url;         /* 检测服务地址, HTTP POST /detect 的 URL */
} T_UploadContext;

#endif /* _THREAD_CONTEXT_H */
