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

/*
 * upload_thread.c —— 上传线程主循环: 把 MJPG 帧送到 PC 上的检测服务 (消费 upload_queue)
 * 上游: upload_queue <- thread/capture_thread.c
 * 下游: capture/capture.c (落盘)、upload/upload.c (HTTP POST); 服务端是 cloud_detection_server/ (YOLO 推理)
 * 生命周期: 由 main.c 创建并 join; upload_queue 被 Stop 且取空后退出
 */

#define UPLOAD_JPEG_PATH "/tmp/video2lcd_upload.jpg"   /* 每帧都覆盖写这同一个文件, 只作上传前的中转 */
#define UPLOAD_RESPONSE_BUF_SIZE 1024

/*
 * 职责: 上传线程主循环——取帧、校验 MJPG、落盘、POST 给检测服务, 然后释放这一帧
 * 调用: main.c 用 pthread_create 启动. 它调 capture.c 的 SaveFrameAsJpeg、upload.c 的 UploadFileToServer
 * 数据: 帧来自 upload_queue, 用完由本线程 AppOwnedFrameDestroy; 只处理 MJPG (落盘不编码, 其他格式写出来不是合法 JPEG).
 *       上传是全链路最慢的一环 (网络往返加服务端推理), 消费不过来时旧帧在队列里被淘汰. 每秒打印一行 STAT
 * 退出: Pop 返回 FRAME_QUEUE_STOPPED 时退出; 单帧失败 (格式不对 / 落盘失败 / 网络失败) 只丢这一帧
 */
void *UploadThread(void *arg)
{
    T_UploadContext *ctx = arg;
    T_AppOwnedFrame *frame;
    char response_buf[UPLOAD_RESPONSE_BUF_SIZE];
    unsigned long win_ok = 0;       /* 本秒成功上传数 */
    unsigned long win_fail = 0;     /* 本秒失败数 (非 MJPG / 落盘失败 / 网络失败) */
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
        /* 1. 取帧 */
        frame = NULL;
        ret = FrameQueuePop(ctx->upload_queue, &frame);
        if (ret == FRAME_QUEUE_STOPPED)
            break;
        if (ret != FRAME_QUEUE_OK || !frame)
            continue;

        /* 2. 校验格式: 服务端按 JPEG 解码, 只有 MJPG 帧落盘后才是合法 JPEG */
        if (frame->owned_video_buf.iPixelFormat != V4L2_PIX_FMT_MJPEG)
        {
            win_fail++;
            printf("UploadThread: drop frame %lu, upload requires MJPG format\n",
                   frame->frame_id);
            AppOwnedFrameDestroy(frame);
            goto stats_tick;
        }

        /* 3. 落盘: 只是把原始字节写进文件, 没有编码 (STAT 里的 enc_p95 量的就是这一步), 单独计时 */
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

        /* 4. 上传: multipart POST 带 file / frame_id / capture_ts_ms 三个字段, 单次请求超时 10 秒 (upload.c) */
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

        /* 端到端延迟: 从采集盖戳 (mono_ts_ms) 算到上传结束 */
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
        /* 5. 每秒一行 STAT: ok / fail 是本秒的次数; net_p95 是网络加推理往返, enc_p95 是落盘, e2e_p95 是采集到上传结束;
         * up_q = 当前深度/历史最大/满队次数 */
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
