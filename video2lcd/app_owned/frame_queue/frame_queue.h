/*
 * frame_queue.h —— 帧队列: 连接采集线程与显示/上传线程的有界队列, 每条队列一个生产者、一个消费者
 * 生产者: CaptureThread (FrameQueuePush)     消费者: DisplayThread 或 UploadThread (FrameQueuePop)
 * 策略: 容量 FRAME_QUEUE_CAPACITY, 满时淘汰最旧帧、保留最新帧 (latest-wins), 生产者永不阻塞
 * 所有权: 帧在 Push 成功时归队列, Pop 成功时归消费者; Stop 之后 Push 一律失败, Pop 取完剩余帧才报 STOPPED
 */
#ifndef _FRAME_QUEUE_H
#define _FRAME_QUEUE_H

#include <pthread.h>
#include <app_owned_frame.h>

#define FRAME_QUEUE_CAPACITY 2  /* 队列槽位数 */

typedef enum FrameQueueResult {
    FRAME_QUEUE_OK = 0,
    FRAME_QUEUE_DROPPED_OLDEST = 1,  /* 新帧已入队, 但队列为此淘汰了一帧最旧帧: 仍算成功 */
    FRAME_QUEUE_FULL = -1,           /* 当前没有任何函数返回它, 留给"满时拒绝"策略 */
    FRAME_QUEUE_STOPPED = -2,        /* 队列已 Stop: Push 拒绝新帧; Pop 已取空 */
    FRAME_QUEUE_INVALID = -3,        /* 传了空指针 */
    FRAME_QUEUE_INIT_FAILED = -4     /* 锁或条件变量初始化失败 */
} E_FrameQueueResult;

typedef struct FrameQueue {
    T_AppOwnedFrame *items[FRAME_QUEUE_CAPACITY];  /* 环形缓冲的槽位, 空槽为 NULL */

    int head;   /* 下一次 pop 的位置 */
    int tail;   /* 下一次 push 的位置 */
    int count;  /* 当前保存的帧数 */

    int max_count;  /* 历史最大深度 (高水位), 反映消费端积压 */
    int full_count; /* Push 命中满并淘汰最旧帧的次数 */

    int stopped;    /* 1 表示已 Stop, 不再接受新帧 */

    pthread_mutex_t mutex;      /* 保护上面所有字段 */
    pthread_cond_t not_empty;   /* 队列由空变非空 (或被 Stop) 时唤醒消费者 */
} T_FrameQueue;

/* 初始化成空队列并建好锁和条件变量; 成功返回 FRAME_QUEUE_OK */
int FrameQueueInit(T_FrameQueue *queue);

/*
 * 非阻塞入队. 返回值决定新帧归谁:
 *   FRAME_QUEUE_OK / FRAME_QUEUE_DROPPED_OLDEST: 新帧已归队列 (后者表示淘汰了一帧最旧帧)
 *   负值: 新帧没有入队, 仍归调用者, 由调用者销毁
 */
int FrameQueuePush(
    T_FrameQueue *queue,
    T_AppOwnedFrame *frame);

/*
 * 阻塞出队. 成功返回 FRAME_QUEUE_OK, 帧归调用者;
 * 队列空时阻塞等待; 队列已 Stop 且剩余帧取完后返回 FRAME_QUEUE_STOPPED
 */
int FrameQueuePop(
    T_FrameQueue *queue,
    T_AppOwnedFrame **out_frame);

/* 标记停止并唤醒等待中的消费者; 任何线程都能调, 重复调用无害 */
void FrameQueueStop(T_FrameQueue *queue);

/* 释放队列里残留的帧, 再销毁锁和条件变量; 必须在所有使用该队列的线程退出后调用 */
void FrameQueueDestroy(T_FrameQueue *queue);

/* 下面三个统计值都是持锁读一个字段, 任何线程都能调, 只供每秒 STAT 日志使用 */
int FrameQueueCount(T_FrameQueue *queue);     /* 当前深度 */
int FrameQueueMaxCount(T_FrameQueue *queue);  /* 历史最大深度 */
int FrameQueueFullCount(T_FrameQueue *queue); /* 满队淘汰次数 */

#endif /* _FRAME_QUEUE_H */
