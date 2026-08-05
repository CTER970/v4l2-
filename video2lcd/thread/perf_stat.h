#ifndef _PERF_STAT_H
#define _PERF_STAT_H

#include <string.h>

/*
 * 滑动窗口性能采样：保留最近 PERF_WIN 个样本，支持 avg / P95 / min / max。
 *
 * 用于端到端延迟、各环节耗时等"分布型"指标——只报平均值会被偶发毛刺抹平，
 * P95/min/max 才能反映尾部延迟（实时系统里卡顿的真正来源）。
 *
 * 窗口小（64），插入排序足够，避免引入复杂依赖。
 */
#define PERF_WIN 64

typedef struct {
    int count;                   /* 窗口内当前样本数 */
    int idx;                     /* 下一次写入位置 */
    long long samples[PERF_WIN]; /* 环形样本缓冲 */
} T_PerfWin;

static inline void PerfWinInit(T_PerfWin *w)
{
    w->count = 0;
    w->idx = 0;
}

static inline void PerfWinPush(T_PerfWin *w, long long v)
{
    w->samples[w->idx] = v;
    w->idx = (w->idx + 1) % PERF_WIN;
    if (w->count < PERF_WIN)
        w->count++;
}

/*
 * 一次性算出 avg / p95 / min / max。任意输出指针可为 NULL。
 * 空窗口所有输出为 -1（哨兵值，表示"本窗口无样本"，STAT 里显示 -1ms，
 * 避免把"没数据"误读成"延迟极佳的 0ms"）。
 */
static inline void PerfWinStats(const T_PerfWin *w,
                                long long *avg,
                                long long *p95,
                                long long *mn,
                                long long *mx)
{
    long long tmp[PERF_WIN];
    int i, j, k;
    long long key;
    long long sum = 0;

    if (w->count == 0)
    {
        if (avg) *avg = -1;
        if (p95) *p95 = -1;
        if (mn)  *mn = -1;
        if (mx)  *mx = -1;
        return;
    }

    for (i = 0; i < w->count; i++)
        sum += w->samples[i];
    if (avg) *avg = sum / w->count;

    /* 插入排序（窗口 <= 64，简单可靠，无外部依赖）。 */
    memcpy(tmp, w->samples, sizeof(long long) * w->count);
    for (i = 1; i < w->count; i++)
    {
        key = tmp[i];
        j = i - 1;
        while (j >= 0 && tmp[j] > key)
        {
            tmp[j + 1] = tmp[j];
            j--;
        }
        tmp[j + 1] = key;
    }

    if (mn) *mn = tmp[0];
    if (mx) *mx = tmp[w->count - 1];
    if (p95)
    {
        k = (int)((long long)w->count * 95 / 100);
        if (k >= w->count)
            k = w->count - 1;
        *p95 = tmp[k];
    }
}

#endif /* _PERF_STAT_H */
