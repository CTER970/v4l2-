#ifndef _PERF_STAT_H
#define _PERF_STAT_H

#include <string.h>

/*
 * perf_stat.h —— 性能统计窗口: 保留最近 PERF_WIN (=64) 个采样, 算 avg / P95 / min / max
 * 使用方: 三个线程 (thread/ 下的 capture / display / upload) 各自持有若干 T_PerfWin, 每个环节 Push 一次耗时, 每秒 Stats 一次写进 STAT 行
 * 为什么看 P95: 只报平均值会被偶发毛刺抹平, 尾部延迟才是卡顿的来源
 * 实现: 窗口只有 64 个样本, 用插入排序就够, 不引入额外依赖
 */

#define PERF_WIN 64

typedef struct {
    int count;                   /* 窗口内当前样本数 */
    int idx;                     /* 下一次写入位置 */
    long long samples[PERF_WIN]; /* 环形样本缓冲 */
} T_PerfWin;

/* 清空窗口 */
static inline void PerfWinInit(T_PerfWin *w)
{
    w->count = 0;
    w->idx = 0;
}

/* 压入一个样本 (毫秒); 写满后覆盖最旧的 */
static inline void PerfWinPush(T_PerfWin *w, long long v)
{
    w->samples[w->idx] = v;
    w->idx = (w->idx + 1) % PERF_WIN;
    if (w->count < PERF_WIN)
        w->count++;
}

/* 一次算出 avg / p95 / min / max, 不想看的指针传 NULL. 空窗口全部输出 -1: 表示"没有样本", 免得被误读成延迟 0ms */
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
