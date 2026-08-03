#include <sys/time.h>
#include <string.h>

#include "capture_thread.h"
#include "thread_context.h"
#include <app_owned_frame.h>
#include <config.h>
#include <frame_queue.h>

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
    int ret;
    int display_ret;
    int upload_ret;

    if (!capture_ctx || !capture_ctx->video_device || !capture_ctx->display_queue)
        return NULL;

    memset(&video_buf, 0, sizeof(video_buf));
    last_stats_ms = GetTimeMs();

    while (1)
    {
        ret = capture_ctx->video_device->ptOPr->GetFrame(
            capture_ctx->video_device, &video_buf);
        if (ret)
        {
            DBG_PRINTF("CaptureThread: GetFrame failed\n");
            FrameQueueStop(capture_ctx->display_queue);
            FrameQueueStop(capture_ctx->upload_queue);
            return NULL;
        }

        frame_id++;
        capture_frames++;
        ts_ms = GetTimeMs();

        /*
         * V4L2 的 mmap buffer 必须尽快 QBUF 归还驱动。
         * 因此先深拷贝成应用自有帧，再让显示线程异步消费。
         */
        display_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);
        upload_frame = NULL;
        if (capture_ctx->upload_queue)
            upload_frame = AppOwnedFrameCreateFromVideoBuf(&video_buf, frame_id, ts_ms);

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
            if (display_ret != FRAME_QUEUE_OK)
                AppOwnedFrameDestroy(display_frame);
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
            if (upload_ret != FRAME_QUEUE_OK)
            {
                AppOwnedFrameDestroy(upload_frame);
                if (upload_ret == FRAME_QUEUE_FULL)
                    upload_drop++;
            }
        }
        else if (capture_ctx->upload_queue)
        {
            upload_drop++;
        }

        /* 队列满说明消费者暂时落后，丢掉当前帧以保证实时性优先。 */
        if (display_ret == FRAME_QUEUE_FULL || upload_ret == FRAME_QUEUE_FULL)
        {
            if (display_ret == FRAME_QUEUE_FULL)
                display_drop++;

            now_ms = GetTimeMs();
            if (last_stats_ms >= 0 && now_ms - last_stats_ms >= 1000)
            {
                DBG_PRINTF("STAT capture: capture_fps=%lu display_drop=%lu(+%lu) upload_drop=%lu(+%lu)\n",
                           (capture_frames - last_capture_frames) * 1000 /
                               (unsigned long)(now_ms - last_stats_ms),
                           display_drop,
                           display_drop - last_display_drop,
                           upload_drop,
                           upload_drop - last_upload_drop);
                last_capture_frames = capture_frames;
                last_display_drop = display_drop;
                last_upload_drop = upload_drop;
                last_stats_ms = now_ms;
            }
            continue;
        }

        now_ms = GetTimeMs();
        if (last_stats_ms >= 0 && now_ms - last_stats_ms >= 1000)
        {
            DBG_PRINTF("STAT capture: capture_fps=%lu display_drop=%lu(+%lu) upload_drop=%lu(+%lu)\n",
                       (capture_frames - last_capture_frames) * 1000 /
                           (unsigned long)(now_ms - last_stats_ms),
                       display_drop,
                       display_drop - last_display_drop,
                       upload_drop,
                       upload_drop - last_upload_drop);
            last_capture_frames = capture_frames;
            last_display_drop = display_drop;
            last_upload_drop = upload_drop;
            last_stats_ms = now_ms;
        }

        if (display_ret != FRAME_QUEUE_OK)
            break;
    }

    FrameQueueStop(capture_ctx->display_queue);
    FrameQueueStop(capture_ctx->upload_queue);
    return NULL;
}
