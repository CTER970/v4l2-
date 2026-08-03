#include <stdio.h>
#include <sys/time.h>
#include <curl/curl.h>

#include "thread_context.h"
#include "upload_thread.h"

#include <app_owned_frame.h>
#include <capture.h>
#include <frame_queue.h>
#include <upload.h>

#define UPLOAD_JPEG_PATH "/tmp/video2lcd_upload.jpg"
#define UPLOAD_RESPONSE_BUF_SIZE 1024

static long long GetTimeMs(void)
{
    struct timeval tv;

    if (gettimeofday(&tv, NULL) != 0)
        return -1;

    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

void *UploadThread(void *arg)
{
    T_UploadContext *ctx = arg;
    T_AppOwnedFrame *frame;
    char response_buf[UPLOAD_RESPONSE_BUF_SIZE];
    unsigned long upload_count = 0;
    unsigned long upload_fail = 0;
    long long upload_start_ms;
    long long upload_end_ms;
    long long upload_cost_ms;
    int ret;

    if (!ctx || !ctx->upload_queue || !ctx->server_url)
        return NULL;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    {
        printf("UploadThread: curl_global_init failed\n");
        return NULL;
    }

    while (1)
    {
        frame = NULL;
        ret = FrameQueuePop(ctx->upload_queue, &frame);
        if (ret == FRAME_QUEUE_STOPPED)
            break;
        if (ret != FRAME_QUEUE_OK || !frame)
            continue;

        upload_count++;

        if (frame->owned_video_buf.iPixelFormat != V4L2_PIX_FMT_MJPEG)
        {
            upload_fail++;
            printf("UploadThread: drop frame %lu, upload requires MJPG format\n",
                   frame->frame_id);
            printf("STAT upload: upload_count=%lu upload_fail=%lu upload_cost_ms=-1\n",
                   upload_count, upload_fail);
            AppOwnedFrameDestroy(frame);
            continue;
        }

        ret = SaveFrameAsJpeg(&frame->owned_video_buf, UPLOAD_JPEG_PATH);
        if (ret)
        {
            upload_fail++;
            printf("UploadThread: SaveFrameAsJpeg failed, frame_id=%lu\n",
                   frame->frame_id);
            printf("STAT upload: upload_count=%lu upload_fail=%lu upload_cost_ms=-1\n",
                   upload_count, upload_fail);
            AppOwnedFrameDestroy(frame);
            continue;
        }

        response_buf[0] = '\0';
        upload_start_ms = GetTimeMs();
        ret = UploadFileToServer(UPLOAD_JPEG_PATH,
                                 ctx->server_url,
                                 frame->frame_id,
                                 frame->ts_ms,
                                 response_buf,
                                 sizeof(response_buf));
        upload_end_ms = GetTimeMs();
        if (upload_start_ms >= 0 && upload_end_ms >= upload_start_ms)
            upload_cost_ms = upload_end_ms - upload_start_ms;
        else
            upload_cost_ms = -1;

        if (ret)
            upload_fail++;

        printf("UploadThread: frame_id=%lu ret=%d response=%s\n",
               frame->frame_id, ret, response_buf);
        printf("STAT upload: upload_count=%lu upload_fail=%lu upload_cost_ms=%lld\n",
               upload_count, upload_fail, upload_cost_ms);

        AppOwnedFrameDestroy(frame);
    }

    curl_global_cleanup();
    return NULL;
}
