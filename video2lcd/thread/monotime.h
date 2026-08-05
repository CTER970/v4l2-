#ifndef _MONOTIME_H
#define _MONOTIME_H

#include <time.h>

/*
 * 单调时钟毫秒，基于 CLOCK_MONOTONIC。
 *
 * 为什么不用 gettimeofday：gettimeofday 是墙钟，会被 NTP 校时/回拨影响，
 * 用它做 "now - last" 会算出接近 0 甚至巨大的错值，污染 fps 与延迟统计。
 * CLOCK_MONOTONIC 单调递增、不受系统时间调整影响，所有性能计时都用它。
 *
 * 注意：端到端延迟要求 "采集时刻" 与 "当前时刻" 用同一个时钟，所以帧里
 * 的 mono_ts_ms 也必须用 MonoTimeMs 盖戳（与上送服务端的 ts_ms 墙钟分开）。
 */
static inline long long MonoTimeMs(void)
{
    struct timespec ts = {0, 0};

    /* CLOCK_MONOTONIC 在 Linux 上几乎不会失败；失败时返回 0 由调用点兜底。 */
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

#endif /* _MONOTIME_H */
