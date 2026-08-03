#ifndef _UPLOAD_THREAD_H
#define _UPLOAD_THREAD_H

/* pthread 入口: arg 必须指向在线程退出前持续有效的 T_UploadContext。 */
void *UploadThread(void *arg);

#endif /* _UPLOAD_THREAD_H */
