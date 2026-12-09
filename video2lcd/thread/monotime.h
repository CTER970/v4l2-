#ifndef _MONOTIME_H
#define _MONOTIME_H

#include <time.h>

/*
 * monotime.h —— 单调时钟毫秒 (CLOCK_MONOTONIC). 三个线程的所有计时都用它, 它没有状态, 谁都能调
 * 为什么不用 gettimeofday: 那是墙钟, 会被 NTP 校时或回拨影响, 拿它算 "now - last" 会得到接近 0 甚至错值
 * 约定: 端到端延迟必须用同一个时钟, 所以帧上的 mono_ts_ms 也由采集线程用 MonoTimeMs 盖戳 (app_owned_frame.h);
 *       上送服务端的 ts_ms 才用墙钟 (capture_thread.c 的 GetTimeMs)
 */

/* 返回单调钟毫秒 */
static inline long long MonoTimeMs(void)
{
    struct timespec ts = {0, 0};

    /* clock_gettime 失败时返回 0, 由调用处兜底 */
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#endif /* _MONOTIME_H */
