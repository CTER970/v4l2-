/*
 * app_owned_frame.h —— 应用自有帧: 三条线程之间传递的帧类型 (图像深拷贝 + 帧号 + 两个时间戳)
 * 生产: CaptureThread 每帧用 AppOwnedFrameCreateFromVideoBuf 创建 2 份 (thread/capture_thread.c)
 * 消费: DisplayThread / UploadThread; 中间在 T_FrameQueue 里排队 (frame_queue.h)
 * 所有权: 谁持有指针谁负责销毁——入队成功归队列, 出队归消费者; 同一帧只 Destroy 一次
 */
#ifndef _APP_OWNED_FRAME_H
#define _APP_OWNED_FRAME_H

#include <video_manager.h>

typedef struct AppOwnedFrame {
    /* 图像描述沿用 T_VideoBuf, 但 aucPixelDatas 指向本模块 malloc 的内存, 不指向驱动 mmap buffer */
    T_VideoBuf owned_video_buf;

    unsigned long frame_id;      /* 采集线程递增的帧号, 从 1 开始 */
    long long ts_ms;             /* 采集时刻的墙钟毫秒: 随上传送服务端 */
    long long mono_ts_ms;        /* 采集时刻的单调钟毫秒: 本地算端到端延迟; 0 表示未设置 */
} T_AppOwnedFrame;

/* 深拷贝出一帧新副本; 失败返回 NULL. 成功后调用者即可把驱动 buffer QBUF 归还 */
T_AppOwnedFrame *AppOwnedFrameCreateFromVideoBuf(
    const T_VideoBuf *src,
    unsigned long frame_id,
    long long ts_ms);

/* 销毁一帧; 可传 NULL; 同一帧只能销毁一次 */
void AppOwnedFrameDestroy(T_AppOwnedFrame *frame);

/* 读模块级内存统计: 累计创建 / 累计销毁 / 当前存活帧数 / 存活帧占用字节. 任一参数可传 NULL */
void AppOwnedFrameGetStats(unsigned long *alloc_count,
                           unsigned long *free_count,
                           unsigned long *alive_count,
                           unsigned long *bytes_in_use);

#endif /* _APP_OWNED_FRAME_H */
