#include "frame_queue.h"

/*
 * frame_queue.c —— 帧队列的实现: 环形缓冲 + 互斥锁 + 条件变量, 把采集线程的帧转交给显示/上传线程
 * 上游: thread/capture_thread.c (FrameQueuePush)     下游: display_thread.c / upload_thread.c (FrameQueuePop)
 * 接口契约与所有权规则见 frame_queue.h; 所有函数内部都持 queue->mutex, 线程安全
 */

/* 把队列清成空状态并建好锁和条件变量; 成功返回 FRAME_QUEUE_OK */
int FrameQueueInit(T_FrameQueue *queue)
{
    int i;
    int ret;

    if (!queue)
        return FRAME_QUEUE_INVALID;

    queue->head = 0;
    queue->tail = 0;
    queue->count = 0;
    queue->max_count = 0;
    queue->full_count = 0;
    queue->stopped = 0;

    for (i = 0; i < FRAME_QUEUE_CAPACITY; i++)
        queue->items[i] = NULL;

    ret = pthread_mutex_init(&queue->mutex, NULL);
    if (ret != 0)
        return FRAME_QUEUE_INIT_FAILED;

    ret = pthread_cond_init(&queue->not_empty, NULL);
    if (ret != 0)
    {
        /* 条件变量没建成功, 把刚建好的 mutex 销毁掉, 不留半初始化状态 */
        pthread_mutex_destroy(&queue->mutex);
        return FRAME_QUEUE_INIT_FAILED;
    }

    return FRAME_QUEUE_OK;
}

/*
 * 职责: 把新帧放进队列; 队列满时淘汰最旧帧, 保证留在队列里的永远是更新的帧
 * 调用: 只有 CaptureThread 调用 (每帧对 display_queue、upload_queue 各调一次)
 * 数据: 新帧归谁按返回值划分, 见 frame_queue.h; 被淘汰的帧在本函数内销毁
 */
int FrameQueuePush(T_FrameQueue *queue, T_AppOwnedFrame *frame)
{
    T_AppOwnedFrame *dropped_frame = NULL;
    int result = FRAME_QUEUE_OK;

    if (!queue || !frame)
        return FRAME_QUEUE_INVALID;

    pthread_mutex_lock(&queue->mutex);

    if (queue->stopped)
    {
        pthread_mutex_unlock(&queue->mutex);
        return FRAME_QUEUE_STOPPED;
    }

    if (queue->count == FRAME_QUEUE_CAPACITY)
    {
        /* 队列已满: 锁内只把最旧帧从环里摘出来, 内存留到锁外再释放, 缩短临界区 */
        dropped_frame = queue->items[queue->head];
        queue->items[queue->head] = NULL;
        queue->head = (queue->head + 1) % FRAME_QUEUE_CAPACITY;
        queue->count--;
        queue->full_count++;
        result = FRAME_QUEUE_DROPPED_OLDEST;
    }

    queue->items[queue->tail] = frame;
    queue->tail = (queue->tail + 1) % FRAME_QUEUE_CAPACITY;
    queue->count++;
    if (queue->count > queue->max_count)
        queue->max_count = queue->count;

    pthread_cond_signal(&queue->not_empty);   /* 每条队列只有一个消费者, 用 signal 就够 */
    pthread_mutex_unlock(&queue->mutex);

    if (dropped_frame)
        AppOwnedFrameDestroy(dropped_frame);

    return result;
}

/*
 * 职责: 从队列取出一帧; 没有帧时阻塞等待, 直到来了新帧或队列被 Stop
 * 调用: DisplayThread / UploadThread 在各自主循环里调
 * 数据: 取出的帧归调用者; Stop 之后仍允许把剩余帧取完, 取空才返回 FRAME_QUEUE_STOPPED
 */
int FrameQueuePop(T_FrameQueue *queue, T_AppOwnedFrame **out_frame)
{
    if (!queue || !out_frame)
        return FRAME_QUEUE_INVALID;

    *out_frame = NULL;

    pthread_mutex_lock(&queue->mutex);

    /* 必须用 while: 被 cond_wait 唤醒后条件可能还不成立 (虚假唤醒), 要回去重新检查 */
    while (queue->count == 0 && !queue->stopped)
        pthread_cond_wait(&queue->not_empty, &queue->mutex);

    /* 走到这里要么有帧, 要么队列已停且已取空 */
    if (queue->count == 0)
    {
        pthread_mutex_unlock(&queue->mutex);
        return FRAME_QUEUE_STOPPED;
    }

    *out_frame = queue->items[queue->head];
    queue->items[queue->head] = NULL;
    queue->head = (queue->head + 1) % FRAME_QUEUE_CAPACITY;
    queue->count--;

    pthread_mutex_unlock(&queue->mutex);
    return FRAME_QUEUE_OK;
}

/*
 * 职责: 把队列置为停止状态, 并唤醒阻塞在 Pop 里的消费者
 * 调用: CaptureThread (出错或退出时)、main.c (采集线程返回后); 重复调用无害
 */
void FrameQueueStop(T_FrameQueue *queue)
{
    if (!queue)
        return;

    pthread_mutex_lock(&queue->mutex);

    queue->stopped = 1;

    /* 用 broadcast 把等待的消费者全部叫醒, 让它们看到 stopped */
    pthread_cond_broadcast(&queue->not_empty);

    pthread_mutex_unlock(&queue->mutex);
}

/*
 * 职责: 销毁队列里残留的帧, 再销毁条件变量和锁
 * 调用: 只有 main.c 调用, 且已在 pthread_join 三个线程之后 (或起线程失败时的回滚里)
 * 数据: 本函数不负责并发退出, 调用前必须已经 Stop 并结束所有使用该队列的线程
 */
void FrameQueueDestroy(T_FrameQueue *queue)
{
    int i;

    if (!queue)
        return;

    for (i = 0; i < FRAME_QUEUE_CAPACITY; i++)
    {
        if (queue->items[i])
        {
            AppOwnedFrameDestroy(queue->items[i]);
            queue->items[i] = NULL;
        }
    }

    pthread_cond_destroy(&queue->not_empty);
    pthread_mutex_destroy(&queue->mutex);
}

/* 三个统计 getter: 持锁读一个字段, 供三个线程的每秒 STAT 使用 */
int FrameQueueCount(T_FrameQueue *queue)
{
    int n;

    if (!queue)
        return 0;

    pthread_mutex_lock(&queue->mutex);
    n = queue->count;
    pthread_mutex_unlock(&queue->mutex);
    return n;
}

int FrameQueueMaxCount(T_FrameQueue *queue)
{
    int n;

    if (!queue)
        return 0;

    pthread_mutex_lock(&queue->mutex);
    n = queue->max_count;
    pthread_mutex_unlock(&queue->mutex);
    return n;
}

int FrameQueueFullCount(T_FrameQueue *queue)
{
    int n;

    if (!queue)
        return 0;

    pthread_mutex_lock(&queue->mutex);
    n = queue->full_count;
    pthread_mutex_unlock(&queue->mutex);
    return n;
}
