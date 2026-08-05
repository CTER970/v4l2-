#include <stdio.h>
#include <string.h>
#include <curl/curl.h>

#include "thread_context.h"
#include "upload_thread.h"

#include <app_owned_frame.h>
#include <capture.h>
#include <frame_queue.h>
#include <monotime.h>
#include <perf_stat.h>
#include <upload.h>

#define UPLOAD_JPEG_PATH "/tmp/video2lcd_upload.jpg"
#define UPLOAD_RESPONSE_BUF_SIZE 1024

void *UploadThread(void *arg)
{
    T_UploadContext *ctx = arg;
    T_AppOwnedFrame *frame;
    char response_buf[UPLOAD_RESPONSE_BUF_SIZE];
    unsigned long win_ok = 0;       /* 本统计窗口成功上传数 */
    unsigned long win_fail = 0;     /* 本统计窗口失败数（非MJPEG/编码失败/网络失败） */
    long long last_stats_ms;
    long long now_ms;
    long long t0, t1;
    long long e2e_p95, net_p95, enc_p95;
    T_PerfWin pw_e2e, pw_net, pw_enc;
    int ret;

    if (!ctx || !ctx->upload_queue || !ctx->server_url)
        return NULL;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    {
        printf("UploadThread: curl_global_init failed\n");
        return NULL;
    }

    PerfWinInit(&pw_e2e);
    PerfWinInit(&pw_net);
    PerfWinInit(&pw_enc);
    last_stats_ms = MonoTimeMs();

    while (1)
    {
        frame = NULL;
        ret = FrameQueuePop(ctx->upload_queue, &frame);
        if (ret == FRAME_QUEUE_STOPPED)
            break;
        if (ret != FRAME_QUEUE_OK || !frame)
            continue;

        if (frame->owned_video_buf.iPixelFormat != V4L2_PIX_FMT_MJPEG)
        {
            win_fail++;
            printf("UploadThread: drop frame %lu, upload requires MJPG format\n",
                   frame->frame_id);
            AppOwnedFrameDestroy(frame);
            goto stats_tick;
        }

        /*
         * SaveFrameAsJpeg 单独计时（encode/落盘），和网络往返分开——
         * 原代码 upload_cost_ms 起点取在这之后，悄悄排除了编码耗时。
         */
        t0 = MonoTimeMs();
        ret = SaveFrameAsJpeg(&frame->owned_video_buf, UPLOAD_JPEG_PATH);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_enc, t1 - t0);
        if (ret)
        {
            win_fail++;
            printf("UploadThread: SaveFrameAsJpeg failed, frame_id=%lu\n",
                   frame->frame_id);
            AppOwnedFrameDestroy(frame);
            goto stats_tick;
        }

        response_buf[0] = '\0';
        t0 = MonoTimeMs();
        ret = UploadFileToServer(UPLOAD_JPEG_PATH,
                                 ctx->server_url,
                                 frame->frame_id,
                                 frame->ts_ms,
                                 response_buf,
                                 sizeof(response_buf));
        t1 = MonoTimeMs();
        PerfWinPush(&pw_net, t1 - t0);

        /* 端到端延迟：从采集盖戳到上传完成。 */
        if (frame->mono_ts_ms > 0)
            PerfWinPush(&pw_e2e, t1 - frame->mono_ts_ms);

        if (ret)
            win_fail++;
        else
            win_ok++;

        printf("UploadThread: frame_id=%lu ret=%d response=%s\n",
               frame->frame_id, ret, response_buf);

        AppOwnedFrameDestroy(frame);

    stats_tick:
        /*
         * 每 ~1s 聚合一行 STAT（不再每帧打印，避免刷屏淹没 capture/display）。
         * ok/fail 为本秒速率；net_p95 是纯网络+推理往返，enc_p95 是 JPEG 落盘，
         * e2e_p95 是 capture->上传完成。up_q = 当前/最大/命中满次数。
         */
        now_ms = MonoTimeMs();
        if (last_stats_ms >= 0 && now_ms - last_stats_ms >= 1000)
        {
            PerfWinStats(&pw_e2e, NULL, &e2e_p95, NULL, NULL);
            PerfWinStats(&pw_net, NULL, &net_p95, NULL, NULL);
            PerfWinStats(&pw_enc, NULL, &enc_p95, NULL, NULL);
            printf("STAT upload: ok=%lu fail=%lu e2e_p95=%lldms net_p95=%lldms enc_p95=%lldms up_q=%d/%d/%d\n",
                   win_ok, win_fail, e2e_p95, net_p95, enc_p95,
                   FrameQueueCount(ctx->upload_queue),
                   FrameQueueMaxCount(ctx->upload_queue),
                   FrameQueueFullCount(ctx->upload_queue));
            win_ok = 0;
            win_fail = 0;
            last_stats_ms = now_ms;
        }
    }

    curl_global_cleanup();
    return NULL;
}
