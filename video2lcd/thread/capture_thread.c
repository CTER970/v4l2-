#include <sys/time.h>
#include <stdio.h>
#include <string.h>

#include "capture_thread.h"
#include "thread_context.h"
#include <app_owned_frame.h>
#include <config.h>
#include <frame_queue.h>
#include <monotime.h>
#include <perf_stat.h>

/*
 * capture_thread.c —— 采集线程主循环: 全链路的生产者, 唯一直接接触 V4L2 驱动 buffer 的线程
 * 上游: video/v4l2.c 的 GetFrame (从驱动取一帧) / PutFrame (把 buffer 还给驱动)
 * 下游: display_queue 进 display_thread.c, upload_queue 进 upload_thread.c (都经 frame_queue.c)
 * 生命周期: 由 main.c 创建并 pthread_join; 本线程一返回, main 随即结束整个程序
 */

/*
 * 职责: 取采集时刻的墙钟毫秒, 写进帧的 ts_ms 随上传送服务端做关联
 * 调用: 只有 CaptureThread 每帧调一次; 本地的延迟统计不用它, 用 monotime.h 的 MonoTimeMs
 */
static long long GetTimeMs(void)
{
    struct timeval tv;

    if (gettimeofday(&tv, NULL) != 0)
        return -1;

    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

/*
 * 职责: 采集线程主循环——取帧、深拷贝两份、把驱动 buffer 还给驱动、分发给显示和上传队列
 * 调用: main.c 用 pthread_create 启动. 它调用 v4l2.c 的 GetFrame/PutFrame (经 ptOPr 函数表),
 *       app_owned_frame.c 的 Create/Destroy, 以及 frame_queue.c 的 Push/Stop
 * 数据: 驱动 buffer 只在"取帧到归还"之间借用, 不出本循环; 两份副本在 Push 成功时归队列,
 *       Push 失败时由本线程销毁. 另外每秒打印一行 STAT
 * 退出: GetFrame/PutFrame 失败, 或显示队列不能再入队 (display_ret < 0) 时返回
 */
void *CaptureThread(void *arg)
{
    T_CaptureContext *capture_ctx = arg;
    T_VideoBuf video_buf;
    T_AppOwnedFrame *upload_frame;
    T_AppOwnedFrame *display_frame;
    unsigned long frame_id = 0;
    unsigned long capture_frames = 0;
    unsigned long last_capture_frames = 0;
    unsigned long display_drop = 0;
    unsigned long last_display_drop = 0;
    unsigned long upload_drop = 0;
    unsigned long last_upload_drop = 0;
    long long last_stats_ms;
    long long now_ms;
    long long ts_ms;
    long long mono_ts;
    long long t0, t1;
    long long gf_p95, dc_p95, bytes_avg;
    unsigned long bytes_sum = 0;
    unsigned long bytes_cnt = 0;
    unsigned long alive_count = 0;
    unsigned long bytes_in_use = 0;
    T_PerfWin pw_getframe, pw_deepcopy;
    int ret;
    int display_ret;
    int upload_ret;

    if (!capture_ctx || !capture_ctx->video_device || !capture_ctx->display_queue)
        return NULL;

    memset(&video_buf, 0, sizeof(video_buf));
    PerfWinInit(&pw_getframe);
    PerfWinInit(&pw_deepcopy);
    last_stats_ms = MonoTimeMs();

    while (1)
    {
        /* 1. 取帧: 阻塞在 poll 上, 直到驱动交出一帧 (v4l2.c 的 V4l2GetFrameForStreaming) */
        t0 = MonoTimeMs();
        ret = capture_ctx->video_device->ptOPr->GetFrame(
            capture_ctx->video_device, &video_buf);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_getframe, t1 - t0);
        if (ret)
        {
            DBG_PRINTF("CaptureThread: GetFrame failed\n");
            /* 本线程出错也要唤醒并结束另外两条线程 */
            FrameQueueStop(capture_ctx->display_queue);
            FrameQueueStop(capture_ctx->upload_queue);
            return NULL;
        }

        /* 2. 盖戳: 帧号递增; 两个时间戳分工不同 */
        frame_id++;
        capture_frames++;
        ts_ms = GetTimeMs();     /* 墙钟, 上送服务端 */
        mono_ts = MonoTimeMs();  /* 单调钟, 本地延迟基准 */

        bytes_sum += (unsigned long)video_buf.tPixelDatas.iTotalBytes;
        bytes_cnt++;

        /* 3. 深拷贝两份: 驱动 buffer 必须尽快归还, 所以先拷贝再 QBUF */
        t0 = MonoTimeMs();
        display_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);
        upload_frame = NULL;
        if (capture_ctx->upload_queue)
            upload_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_deepcopy, t1 - t0);

        /* 两份副本共用同一个采集时刻 */
        if (display_frame)
            display_frame->mono_ts_ms = mono_ts;
        if (upload_frame)
            upload_frame->mono_ts_ms = mono_ts;

        /* 4. 归还驱动 buffer (QBUF): 这一步之后 video_buf 里的 mmap 地址不能再访问 */
        ret = capture_ctx->video_device->ptOPr->PutFrame(
            capture_ctx->video_device, &video_buf);
        if (ret)
        {
            AppOwnedFrameDestroy(display_frame);
            AppOwnedFrameDestroy(upload_frame);
            FrameQueueStop(capture_ctx->display_queue);
            FrameQueueStop(capture_ctx->upload_queue);
            return NULL;
        }

        /* 5. 分发: 显示副本、上传副本各进各的队列 */
        display_ret = FRAME_QUEUE_OK;
        if (display_frame)
        {
            display_ret = FrameQueuePush(capture_ctx->display_queue, display_frame);
            if (display_ret == FRAME_QUEUE_DROPPED_OLDEST)
            {
                /* 新帧已入队, 队列内部释放了最旧帧; 这里只累计丢帧 */
                display_drop++;
            }
            else if (display_ret != FRAME_QUEUE_OK)
            {
                /* 入队失败, 新帧所有权仍属于采集线程 */
                AppOwnedFrameDestroy(display_frame);
            }
        }
        else
        {
            display_drop++;
            DBG_PRINTF("CaptureThread: drop display frame %lu, deep copy failed\n",
                       frame_id);
        }

        upload_ret = FRAME_QUEUE_OK;
        if (upload_frame && capture_ctx->upload_queue)
        {
            upload_ret = FrameQueuePush(capture_ctx->upload_queue, upload_frame);
            if (upload_ret == FRAME_QUEUE_DROPPED_OLDEST)
            {
                /* 新帧已入队, 队列内部释放了最旧帧 */
                upload_drop++;
            }
            else if (upload_ret != FRAME_QUEUE_OK)
            {
                /* 入队失败, 新帧所有权仍属于采集线程 */
                AppOwnedFrameDestroy(upload_frame);
            }
        }
        else if (capture_ctx->upload_queue)
        {
            upload_drop++;   /* 深拷贝失败的帧也算一次上传丢帧 */
        }

        /* 6. 每秒一行 STAT. 用 printf 而不是 DBG_PRINTF, 关掉调试打印后仍然可见.
         * disp_q / up_q = 当前深度/历史最大/满队淘汰次数; drop 后面的 (+n) 是本秒增量 */
        now_ms = MonoTimeMs();
        if (last_stats_ms >= 0 && now_ms - last_stats_ms >= 1000)
        {
            PerfWinStats(&pw_getframe, NULL, &gf_p95, NULL, NULL);
            PerfWinStats(&pw_deepcopy, NULL, &dc_p95, NULL, NULL);
            bytes_avg = (bytes_cnt > 0) ? (long long)(bytes_sum / bytes_cnt) : 0;
            AppOwnedFrameGetStats(NULL, NULL, &alive_count, &bytes_in_use);

            printf("STAT capture: capture_fps=%lu getframe_p95=%lldms dcopy_p95=%lldms bytes_avg=%lld disp_q=%d/%d/%d up_q=%d/%d/%d display_drop=%lu(+%lu) upload_drop=%lu(+%lu) alive=%lu mem_kb=%lu\n",
                   (capture_frames - last_capture_frames) * 1000 /
                       (unsigned long)(now_ms - last_stats_ms),
                   gf_p95, dc_p95, bytes_avg,
                   FrameQueueCount(capture_ctx->display_queue),
                   FrameQueueMaxCount(capture_ctx->display_queue),
                   FrameQueueFullCount(capture_ctx->display_queue),
                   FrameQueueCount(capture_ctx->upload_queue),
                   FrameQueueMaxCount(capture_ctx->upload_queue),
                   FrameQueueFullCount(capture_ctx->upload_queue),
                   display_drop, display_drop - last_display_drop,
                   upload_drop, upload_drop - last_upload_drop,
                   alive_count, bytes_in_use / 1024);

            last_capture_frames = capture_frames;
            last_display_drop = display_drop;
            last_upload_drop = upload_drop;
            bytes_sum = 0;
            bytes_cnt = 0;
            last_stats_ms = now_ms;
        }

        /* DROPPED_OLDEST 仍是入队成功; 只有负值表示显示队列不可继续 */
        if (display_ret < 0)
            break;
    }

    FrameQueueStop(capture_ctx->display_queue);
    FrameQueueStop(capture_ctx->upload_queue);
    return NULL;
}
