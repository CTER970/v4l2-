#ifndef _FRAME_QUEUE_H
#define _FRAME_QUEUE_H

#include <pthread.h>
#include <app_owned_frame.h>

#define FRAME_QUEUE_CAPACITY 2

typedef enum FrameQueueResult {
    FRAME_QUEUE_OK = 0,
    /* 新帧已入队，但队列为其淘汰了一帧最旧待处理帧。 */
    FRAME_QUEUE_DROPPED_OLDEST = 1,
    /* 保留给可能使用“满时拒绝”策略的调用方；当前 Push 不再返回该值。 */
    FRAME_QUEUE_FULL = -1,
    FRAME_QUEUE_STOPPED = -2,
    FRAME_QUEUE_INVALID = -3,
    FRAME_QUEUE_INIT_FAILED = -4
} E_FrameQueueResult;

typedef struct FrameQueue {
    T_AppOwnedFrame *items[FRAME_QUEUE_CAPACITY];

    int head;   /* 下一次 pop 的位置 */
    int tail;   /* 下一次 push 的位置 */
    int count;  /* 当前保存的帧数 */

    int max_count;  /* 历史最大深度（高水位），背压/积压的最直接证据 */
    int full_count; /* Push 命中满并淘汰最旧帧的次数 */

    int stopped;

    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
} T_FrameQueue;

int FrameQueueInit(T_FrameQueue *queue);

/*
 * 非阻塞入队：
 * - FRAME_QUEUE_OK / FRAME_QUEUE_DROPPED_OLDEST：新 frame 所有权已转移给队列；
 * - 负值：新 frame 未入队，仍由调用者负责销毁。
 * 队列满时淘汰并释放最旧待处理帧，再保留当前新帧。
 */
int FrameQueuePush(
    T_FrameQueue *queue,
    T_AppOwnedFrame *frame);

/* 成功出队后，帧所有权转移给调用者。队列为空时阻塞，Stop 后返回。 */
int FrameQueuePop(
    T_FrameQueue *queue,
    T_AppOwnedFrame **out_frame);

void FrameQueueStop(T_FrameQueue *queue);

/* 必须在所有使用队列的线程退出后调用。函数会释放队列中残留的帧。 */
void FrameQueueDestroy(T_FrameQueue *queue);

/* 以下 getter 均持锁读取，供统计/日志安全调用。 */
int FrameQueueCount(T_FrameQueue *queue);     /* 当前深度 */
int FrameQueueMaxCount(T_FrameQueue *queue);  /* 历史最大深度（高水位） */
int FrameQueueFullCount(T_FrameQueue *queue); /* 命中满并淘汰最旧帧次数 */

#endif /* _FRAME_QUEUE_H */
