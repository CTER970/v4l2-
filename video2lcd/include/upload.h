/*
 * upload.h —— 上传接口: 把一个本地文件 POST 到检测服务. 使用方是 thread/upload_thread.c 和 upload_test.c
 * 约定: 函数是同步的, 一次请求最长阻塞 10 秒; 实现在 upload/upload.c
 */
#ifndef _UPLOAD_H
#define _UPLOAD_H

/* 把文件 POST 到 url, 带上 frame_id 和采集时间戳; 响应正文写入 response_buf; 0 成功, -1 失败 */
int UploadFileToServer(const char *filename,
                       const char *url,
                       unsigned long frame_id,
                       long long capture_ts_ms,
                       char *response_buf,
                       int buf_size);

#endif /* _UPLOAD_H */
