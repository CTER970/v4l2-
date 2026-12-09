/*
 * display_thread.c —— 显示线程主循环: 把摄像头帧变成 LCD 画面 (消费 display_queue)
 * 上游: display_queue <- thread/capture_thread.c
 * 下游: convert/ (格式转换, 经 video_convert 函数表); zoom.c / merge.c (缩放与合成, 缓冲由本文件的 PrepareZoomBuf 准备);
 *       display/ (FlushPixelDatasToDev 刷到 framebuffer)
 * 生命周期: 由 main.c 创建并 join; display_queue 被 Stop 且取空后退出, 退出前释放转换输出缓冲和缩放缓冲
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "display_thread.h"
#include "thread_context.h"

#include <app_owned_frame.h>
#include <config.h>
#include <disp_manager.h>
#include <frame_queue.h>
#include <monotime.h>
#include <perf_stat.h>
#include <render.h>

/*
 * 职责: 按 LCD 大小和原图宽高比算出缩放后的尺寸, 并准备好缩放输出缓冲
 * 调用: 只有 DisplayThread 调用, 且只在画面超出屏幕时调
 * 数据: src_buf 是待缩放的帧, frame_buf 是 LCD; 结果的尺寸和缓冲写进 zoom_buf.
 *       缓冲归 DisplayThread (退出时 free), 只在需要的尺寸变大时重新 malloc, 变小时复用, 避免每帧分配释放
 */
static int PrepareZoomBuf(PT_VideoBuf zoom_buf,
                          PT_VideoBuf src_buf,
                          PT_VideoBuf frame_buf)
{
    float ratio;
    int lcd_width;
    int lcd_height;
    int old_total_bytes;

    if (!zoom_buf || !src_buf || !frame_buf)
        return -1;

    lcd_width = frame_buf->tPixelDatas.iWidth;
    lcd_height = frame_buf->tPixelDatas.iHeight;

    if (src_buf->tPixelDatas.iWidth <= 0 ||
        src_buf->tPixelDatas.iHeight <= 0 ||
        src_buf->tPixelDatas.iBpp <= 0)
    {
        return -1;
    }

    ratio = (float)src_buf->tPixelDatas.iHeight /
            (float)src_buf->tPixelDatas.iWidth;

    old_total_bytes = zoom_buf->tPixelDatas.iTotalBytes;

    /* 按原图宽高比缩放到 LCD 以内, 避免直接拉伸导致画面变形 */
    zoom_buf->iPixelFormat = frame_buf->iPixelFormat;
    zoom_buf->tPixelDatas.iWidth = lcd_width;
    zoom_buf->tPixelDatas.iHeight = (int)(lcd_width * ratio);
    if (zoom_buf->tPixelDatas.iHeight > lcd_height)
    {
        zoom_buf->tPixelDatas.iWidth = (int)(lcd_height / ratio);
        zoom_buf->tPixelDatas.iHeight = lcd_height;
    }

    zoom_buf->tPixelDatas.iBpp = frame_buf->tPixelDatas.iBpp;
    zoom_buf->tPixelDatas.iLineBytes =
        zoom_buf->tPixelDatas.iWidth * zoom_buf->tPixelDatas.iBpp / 8;
    zoom_buf->tPixelDatas.iTotalBytes =
        zoom_buf->tPixelDatas.iLineBytes * zoom_buf->tPixelDatas.iHeight;

    if (zoom_buf->tPixelDatas.iTotalBytes <= 0)
        return -1;

    if (zoom_buf->tPixelDatas.aucPixelDatas &&
        old_total_bytes < zoom_buf->tPixelDatas.iTotalBytes)
    {
        free(zoom_buf->tPixelDatas.aucPixelDatas);
        zoom_buf->tPixelDatas.aucPixelDatas = NULL;
    }

    if (!zoom_buf->tPixelDatas.aucPixelDatas)
    {
        zoom_buf->tPixelDatas.aucPixelDatas =
            malloc((size_t)zoom_buf->tPixelDatas.iTotalBytes);
        if (!zoom_buf->tPixelDatas.aucPixelDatas)
            return -1;
    }

    return 0;
}

/*
 * 职责: 显示线程主循环——取帧、格式转换、(超屏才)缩放、居中合成、刷屏, 然后释放这一帧
 * 调用: main.c 用 pthread_create 启动. 它调 video_convert->Convert (convert/ 的转换模块)、zoom.c 的 PicZoom、
 *       merge.c 的 PicMerge、disp_manager.c 的 FlushPixelDatasToDev
 * 数据: 帧来自 display_queue, 用完由本线程 AppOwnedFrameDestroy; convert_buf 的像素缓冲和 zoom_buf 的缓冲都归本线程, 跨帧复用.
 *       每秒打印一行 STAT
 * 退出: Pop 返回 FRAME_QUEUE_STOPPED 时退出; 单帧处理失败只丢这一帧, 不退出
 */
void *DisplayThread(void *arg)
{
    T_DisplayContext *ctx = arg;
    T_AppOwnedFrame *frame;
    PT_VideoBuf cur_buf;
    T_VideoBuf convert_buf;
    T_VideoBuf zoom_buf;
    unsigned long display_frames = 0;
    unsigned long last_display_frames = 0;
    long long last_stats_ms;
    long long now_ms;
    long long t0, t1;
    long long e2e_p95, conv_p95, zoom_p95, merge_p95, flush_p95;
    T_PerfWin pw_e2e, pw_convert, pw_zoom, pw_merge, pw_flush;
    int ret;
    int top_left_x;
    int top_left_y;

    if (!ctx || !ctx->display_queue || !ctx->frame_buf)
        return NULL;

    memset(&convert_buf, 0, sizeof(convert_buf));
    memset(&zoom_buf, 0, sizeof(zoom_buf));
    PerfWinInit(&pw_e2e);
    PerfWinInit(&pw_convert);
    PerfWinInit(&pw_zoom);
    PerfWinInit(&pw_merge);
    PerfWinInit(&pw_flush);
    last_stats_ms = MonoTimeMs();

    convert_buf.iPixelFormat = ctx->frame_buf->iPixelFormat;
    convert_buf.tPixelDatas.iBpp = ctx->frame_buf->tPixelDatas.iBpp;

    while (1)
    {
        /* 1. 取帧: 队列空时阻塞; 队列停用并取空后跳出循环 */
        frame = NULL;
        ret = FrameQueuePop(ctx->display_queue, &frame);
        if (ret == FRAME_QUEUE_STOPPED)
            break;
        if (ret != FRAME_QUEUE_OK)
        {
            DBG_PRINTF("DisplayThread: FrameQueuePop failed, ret=%d\n", ret);
            break;
        }
        if (!frame)
            continue;

        cur_buf = &frame->owned_video_buf;

        if (cur_buf->iPixelFormat != ctx->frame_buf->iPixelFormat)
        {
            /* 2. 格式转换: 摄像头格式和 framebuffer 不同时才转, 结果放进复用的 convert_buf */
            if (!ctx->video_convert)
            {
                DBG_PRINTF("DisplayThread: missing video converter, frame_id=%lu\n",
                           frame->frame_id);
                AppOwnedFrameDestroy(frame);
                continue;
            }

            t0 = MonoTimeMs();
            ret = ctx->video_convert->Convert(cur_buf, &convert_buf);
            t1 = MonoTimeMs();
            PerfWinPush(&pw_convert, t1 - t0);
            if (ret)
            {
                DBG_PRINTF("DisplayThread: Convert %s failed, ret=%d, frame_id=%lu\n",
                           ctx->video_convert->name, ret, frame->frame_id);
                AppOwnedFrameDestroy(frame);
                continue;
            }
            cur_buf = &convert_buf;
        }

        /* 3. 缩放: 画面超出屏幕才缩放, 结果放进复用的 zoom_buf */
        if (cur_buf->tPixelDatas.iWidth > ctx->frame_buf->tPixelDatas.iWidth ||
            cur_buf->tPixelDatas.iHeight > ctx->frame_buf->tPixelDatas.iHeight)
        {
            t0 = MonoTimeMs();
            ret = PrepareZoomBuf(&zoom_buf, cur_buf, ctx->frame_buf);
            if (ret)
            {
                DBG_PRINTF("DisplayThread: PrepareZoomBuf failed, frame_id=%lu\n",
                           frame->frame_id);
                AppOwnedFrameDestroy(frame);
                continue;
            }

            ret = PicZoom(&cur_buf->tPixelDatas, &zoom_buf.tPixelDatas);
            t1 = MonoTimeMs();
            PerfWinPush(&pw_zoom, t1 - t0);
            if (ret)
            {
                DBG_PRINTF("DisplayThread: PicZoom failed, ret=%d, frame_id=%lu\n",
                           ret, frame->frame_id);
                AppOwnedFrameDestroy(frame);
                continue;
            }
            cur_buf = &zoom_buf;
        }

        top_left_x =
            (ctx->frame_buf->tPixelDatas.iWidth - cur_buf->tPixelDatas.iWidth) / 2;
        top_left_y =
            (ctx->frame_buf->tPixelDatas.iHeight - cur_buf->tPixelDatas.iHeight) / 2;

        /* 4. 居中合成: 算出左上角坐标, 把当前帧逐行拷进 framebuffer (merge.c 的 PicMerge), 画面直接写进显存 */
        t0 = MonoTimeMs();
        ret = PicMerge(top_left_x, top_left_y,
                       &cur_buf->tPixelDatas,
                       &ctx->frame_buf->tPixelDatas);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_merge, t1 - t0);
        if (ret)
        {
            DBG_PRINTF("DisplayThread: PicMerge failed, ret=%d, frame_id=%lu\n",
                       ret, frame->frame_id);
            AppOwnedFrameDestroy(frame);
            continue;
        }

        t0 = MonoTimeMs();
        /* 5. 刷屏: 画面已经在显存里, 这一步实际不会发生拷贝 (见 fb.c 的 FBShowPage) */
        FlushPixelDatasToDev(&ctx->frame_buf->tPixelDatas);
        t1 = MonoTimeMs();
        PerfWinPush(&pw_flush, t1 - t0);

        display_frames++;

        /* 端到端延迟: 从采集盖戳 (mono_ts_ms) 算到刷屏结束 */
        if (frame->mono_ts_ms > 0)
            PerfWinPush(&pw_e2e, t1 - frame->mono_ts_ms);

        /* 6. 每秒一行 STAT */
        now_ms = MonoTimeMs();
        if (last_stats_ms >= 0 && now_ms - last_stats_ms >= 1000)
        {
            PerfWinStats(&pw_e2e, NULL, &e2e_p95, NULL, NULL);
            PerfWinStats(&pw_convert, NULL, &conv_p95, NULL, NULL);
            PerfWinStats(&pw_zoom, NULL, &zoom_p95, NULL, NULL);
            PerfWinStats(&pw_merge, NULL, &merge_p95, NULL, NULL);
            PerfWinStats(&pw_flush, NULL, &flush_p95, NULL, NULL);
            printf("STAT display: display_fps=%lu e2e_p95=%lldms convert_p95=%lldms zoom_p95=%lldms merge_p95=%lldms flush_p95=%lldms disp_q=%d/%d/%d\n",
                   (display_frames - last_display_frames) * 1000 /
                       (unsigned long)(now_ms - last_stats_ms),
                   e2e_p95, conv_p95, zoom_p95, merge_p95, flush_p95,
                   FrameQueueCount(ctx->display_queue),
                   FrameQueueMaxCount(ctx->display_queue),
                   FrameQueueFullCount(ctx->display_queue));
            last_display_frames = display_frames;
            last_stats_ms = now_ms;
        }

        AppOwnedFrameDestroy(frame);
    }

    if (ctx->video_convert && ctx->video_convert->ConvertExit)
        ctx->video_convert->ConvertExit(&convert_buf);

    free(zoom_buf.tPixelDatas.aucPixelDatas);
    zoom_buf.tPixelDatas.aucPixelDatas = NULL;

    return NULL;
}
