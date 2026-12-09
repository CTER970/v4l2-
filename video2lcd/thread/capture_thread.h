/* capture_thread.h —— 采集线程入口声明; 职责与上下游见 thread/capture_thread.c */
#ifndef _CAPTURE_THREAD_H
#define _CAPTURE_THREAD_H

/* pthread 入口: arg 指向 main 的 T_CaptureContext (thread_context.h), 线程退出前必须有效 */
void *CaptureThread(void *arg);

#endif /* _CAPTURE_THREAD_H */
