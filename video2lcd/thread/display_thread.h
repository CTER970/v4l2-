/* display_thread.h —— 显示线程入口声明; 职责与上下游见 thread/display_thread.c */
#ifndef _DISPLAY_THREAD_H
#define _DISPLAY_THREAD_H

/* pthread 入口: arg 指向 main 的 T_DisplayContext (thread_context.h), 线程退出前必须有效 */
void *DisplayThread(void *arg);

#endif /* _DISPLAY_THREAD_H */
