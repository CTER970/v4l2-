#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "app_owned_frame.h"

/*
 * 模块级内存统计：Create 在采集线程，Destroy 在显示/上传线程，跨线程更新，
 * 用一把静态互斥锁保护。锁用 PTHREAD_MUTEX_INITIALIZER 静态初始化，随进程
 * 生命周期存在，无需 init/destroy。统计仅供监控/日志，不参与正确性逻辑。
 */
static pthread_mutex_t g_stat_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_alloc_count = 0;   /* 累计创建次数 */
static unsigned long g_free_count = 0;    /* 累计销毁次数 */
static unsigned long g_alive_count = 0;   /* 当前存活帧数（=alloc-free） */
static unsigned long g_bytes_in_use = 0;  /* 当前存活帧图像数据总字节 */

T_AppOwnedFrame *AppOwnedFrameCreateFromVideoBuf(
    const T_VideoBuf *src,
    unsigned long frame_id,
    long long ts_ms)
{
    T_AppOwnedFrame *frame;
    unsigned char *data;
    int size;

    /* src 必须描述一帧有效图像，数据地址不能为空。 */
    if (!src || !src->tPixelDatas.aucPixelDatas)
        return NULL;

    /* iTotalBytes 来自 V4L2 DQBUF 返回的 bytesused。 */
    size = src->tPixelDatas.iTotalBytes;
    if (size <= 0)
        return NULL;

    /* 第一块内存用于保存帧描述、帧编号和采集时间戳。 */
    frame = malloc(sizeof(*frame));
    if (!frame)
        return NULL;

    /* 第二块内存用于保存真正的图像数据，大小只取当前帧有效字节数。 */
    data = malloc((size_t)size);
    if (!data)
    {
        /* 图像内存申请失败时，释放已经申请的外层结构体。 */
        free(frame);
        return NULL;
    }

    /* 必须在采集线程执行 QBUF 之前完成深拷贝。 */
    memcpy(data, src->tPixelDatas.aucPixelDatas, (size_t)size);

    /*
     * 结构体赋值会复制宽、高、格式、大小等所有图像描述字段，
     * 同时也会浅拷贝 src 中的 mmap 地址。所以下一行必须立即把
     * 数据指针替换为刚才 malloc 并完成深拷贝的应用内存地址。
     */
    frame->owned_video_buf = *src;
    frame->owned_video_buf.tPixelDatas.aucPixelDatas = data;

    /* 保存随帧传递的业务信息，不需要转换成字符串。 */
    frame->frame_id = frame_id;
    frame->ts_ms = ts_ms;
    frame->mono_ts_ms = 0; /* 由采集线程在 Create 后盖戳，0 表示未设置 */

    pthread_mutex_lock(&g_stat_mutex);
    g_alloc_count++;
    g_alive_count++;
    g_bytes_in_use += (unsigned long)size;
    pthread_mutex_unlock(&g_stat_mutex);

    return frame;
}

void AppOwnedFrameDestroy(T_AppOwnedFrame *frame)
{
    unsigned long size;

    if (!frame)
        return;

    /* 先记录本帧字节数，再释放，用于更新统计。 */
    size = (unsigned long)frame->owned_video_buf.tPixelDatas.iTotalBytes;

    /* owned_video_buf 的数据指针由本模块申请，因此由本模块释放。 */
    free(frame->owned_video_buf.tPixelDatas.aucPixelDatas);

    /* 图像数据释放后，再释放包含描述信息的外层帧结构体。 */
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
