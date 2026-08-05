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
 * ts_ms 用墙钟(gettimeofday)上送服务端做关联，保留原语义；
 * 统计窗口和延迟一律用 MonoTimeMs(CLOCK_MONOTONIC)，不受 NTP 跳变影响。
 */
static long long GetTimeMs(void)
{
    struct timeval tv;

    if (gettimeofday(&tv, NULL) != 0)
        return -1;

    /* 这里使用毫秒时间戳，既能给显示/上传链路计算延迟，也便于日志人工排查。 */
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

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
        t0 = MonoTimeMs();
        ret = capture_ctx->video_device->ptOPr->GetFrame(
            capture_ctx->video_device, &video_buf);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_getframe, t1 - t0);
        if (ret)
        {
            DBG_PRINTF("CaptureThread: GetFrame failed\n");
            FrameQueueStop(capture_ctx->display_queue);
            FrameQueueStop(capture_ctx->upload_queue);
            return NULL;
        }

        frame_id++;
        capture_frames++;
        ts_ms = GetTimeMs();     /* 墙钟，上送服务端 */
        mono_ts = MonoTimeMs();  /* 单调，本地延迟基准 */

        bytes_sum += (unsigned long)video_buf.tPixelDatas.iTotalBytes;
        bytes_cnt++;

        /*
         * V4L2 的 mmap buffer 必须尽快 QBUF 归还驱动。
         * 因此先深拷贝成应用自有帧，再让显示/上传线程异步消费。
         */
        t0 = MonoTimeMs();
        display_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);
        upload_frame = NULL;
        if (capture_ctx->upload_queue)
            upload_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_deepcopy, t1 - t0);

        /* 两份独立副本盖同一个单调采集时刻，供消费端算端到端延迟。 */
        if (display_frame)
            display_frame->mono_ts_ms = mono_ts;
        if (upload_frame)
            upload_frame->mono_ts_ms = mono_ts;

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

        display_ret = FRAME_QUEUE_OK;
        if (display_frame)
        {
            display_ret = FrameQueuePush(capture_ctx->display_queue, display_frame);
            if (display_ret == FRAME_QUEUE_DROPPED_OLDEST)
            {
                /* 新帧已入队，队列内部释放了最旧帧；这里只累计丢帧。 */
                display_drop++;
            }
            else if (display_ret != FRAME_QUEUE_OK)
            {
                /* 入队失败，新帧所有权仍属于采集线程。 */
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
                /* 新帧已入队，队列内部释放了最旧帧。 */
                upload_drop++;
            }
            else if (upload_ret != FRAME_QUEUE_OK)
            {
                /* 入队失败，新帧所有权仍属于采集线程。 */
                AppOwnedFrameDestroy(upload_frame);
            }
        }
        else if (capture_ctx->upload_queue)
        {
            upload_drop++;
        }

        /*
         * 每 ~1s 输出一行 capture 统计。STAT 用 printf（不走 DBG_PRINTF），
         * 保证 Release 构建下也可见。队列深度经 getter 持锁读取，安全。
         * disp_q/up_q 格式 = 当前深度/历史最大/满时淘汰最旧帧次数。
         */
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

        /* DROPPED_OLDEST 仍是入队成功；只有负值表示显示队列不可继续。 */
        if (display_ret < 0)
            break;
    }

    FrameQueueStop(capture_ctx->display_queue);
    FrameQueueStop(capture_ctx->upload_queue);
    return NULL;
}
