/* upload_thread.h —— 上传线程入口声明; 职责与上下游见 thread/upload_thread.c */
#ifndef _UPLOAD_THREAD_H
#define _UPLOAD_THREAD_H

/* pthread 入口: arg 指向 main 的 T_UploadContext (thread_context.h), 线程退出前必须有效 */
void *UploadThread(void *arg);

#endif /* _UPLOAD_THREAD_H */
