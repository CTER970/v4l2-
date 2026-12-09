#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "app_owned_frame.h"

/*
 * app_owned_frame.c —— 应用自有帧: 把驱动 buffer 里的一帧深拷贝成归应用所有的内存, 并负责销毁
 * 上游: thread/capture_thread.c (唯一的生产者, 每帧调 Create 两次)
 * 下游: 帧经 frame_queue.c 流向 display_thread.c / upload_thread.c, 由消费者调 Destroy;
 *       队列满时被淘汰的帧由 FrameQueuePush 调 Destroy
 * 统计: 下面的四个计数只供 STAT 日志判断有没有帧泄漏, 不参与正确性逻辑
 */

static pthread_mutex_t g_stat_mutex = PTHREAD_MUTEX_INITIALIZER; /* 统计在采集/显示/上传三条线程里更新, 所以加锁 */
static unsigned long g_alloc_count = 0;   /* 累计创建次数 */
static unsigned long g_free_count = 0;    /* 累计销毁次数 */
static unsigned long g_alive_count = 0;   /* 当前存活帧数 (=alloc-free) */
static unsigned long g_bytes_in_use = 0;  /* 当前存活帧图像数据总字节 */

/*
 * 职责: 深拷贝出一帧应用自有副本——驱动 buffer 归还后数据依然有效, 才能交给别的线程
 * 调用: 只有 CaptureThread 调用, 每帧 2 次 (显示副本 + 上传副本)
 * 数据: src 只读, aucPixelDatas 指向 V4L2 mmap buffer, 字节数取自 DQBUF 的 bytesused;
 *       新帧占 2 块 malloc (帧描述 + 图像数据), 任一失败返回 NULL 且不泄漏
 */
T_AppOwnedFrame *AppOwnedFrameCreateFromVideoBuf(
    const T_VideoBuf *src,
    unsigned long frame_id,
    long long ts_ms)
{
    T_AppOwnedFrame *frame;
    unsigned char *data;
    int size;

    if (!src || !src->tPixelDatas.aucPixelDatas)
        return NULL;

    size = src->tPixelDatas.iTotalBytes;
    if (size <= 0)
        return NULL;

    frame = malloc(sizeof(*frame));
    if (!frame)
        return NULL;

    data = malloc((size_t)size);
    if (!data)
    {
        free(frame);
        return NULL;
    }

    memcpy(data, src->tPixelDatas.aucPixelDatas, (size_t)size);

    /* 整体赋值会连带拷走 src 的 mmap 地址, 下一行必须立刻换成深拷贝地址 */
    frame->owned_video_buf = *src;
    frame->owned_video_buf.tPixelDatas.aucPixelDatas = data;

    frame->frame_id = frame_id;
    frame->ts_ms = ts_ms;
    frame->mono_ts_ms = 0; /* 由采集线程在 Create 后盖戳, 0 表示未设置 */

    pthread_mutex_lock(&g_stat_mutex);
    g_alloc_count++;
    g_alive_count++;
    g_bytes_in_use += (unsigned long)size;
    pthread_mutex_unlock(&g_stat_mutex);

    return frame;
}

/*
 * 职责: 销毁一帧的两块 malloc 并更新统计; 可传 NULL
 * 调用: CaptureThread (入队失败时)、FrameQueuePush (淘汰最旧帧)、
 *       DisplayThread / UploadThread (用完后)
 */
void AppOwnedFrameDestroy(T_AppOwnedFrame *frame)
{
    unsigned long size;

    if (!frame)
        return;

    /* free 之前先记下字节数, 更新统计要用 */
    size = (unsigned long)frame->owned_video_buf.tPixelDatas.iTotalBytes;

    /* 两块内存都由 Create 申请, 都在这里释放 */
    free(frame->owned_video_buf.tPixelDatas.aucPixelDatas);

    free(frame);

    pthread_mutex_lock(&g_stat_mutex);
    g_free_count++;
    if (g_alive_count > 0)
        g_alive_count--;
    if (g_bytes_in_use >= size)
        g_bytes_in_use -= size;
    else
        g_bytes_in_use = 0;
    pthread_mutex_unlock(&g_stat_mutex);
}

/* 读内存统计供 CaptureThread 的每秒 STAT 使用; 持锁读取, 四个输出指针任一可为 NULL */
void AppOwnedFrameGetStats(unsigned long *alloc_count,
                           unsigned long *free_count,
                           unsigned long *alive_count,
                           unsigned long *bytes_in_use)
{
    pthread_mutex_lock(&g_stat_mutex);
    if (alloc_count)  *alloc_count = g_alloc_count;
    if (free_count)   *free_count = g_free_count;
    if (alive_count)  *alive_count = g_alive_count;
    if (bytes_in_use) *bytes_in_use = g_bytes_in_use;
    pthread_mutex_unlock(&g_stat_mutex);
}
