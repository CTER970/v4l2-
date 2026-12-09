/*
 * upload.c —— 把一个本地文件用 HTTP multipart POST 发给检测服务 (libcurl)
 * 上游: thread/upload_thread.c (UploadThread) 和独立工具 upload_test.c
 * 下游: PC 上的检测服务 cloud_detection_server/ (YOLO 推理); 地址来自 main.c 的 DEFAULT_DETECT_URL
 * 说明: 只负责发文件, 不关心图像内容; 响应正文写进调用方给的缓冲区, 超出部分丢弃; 失败只通过返回值告诉上层
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <curl/curl.h>
#include "upload.h"

/* 响应正文的落脚点: 调用方给的缓冲区, 加上已写入长度和缓冲区总大小 */
typedef struct {
	char *buf;
	int written;
	int buf_size;
} T_ResponseCtx;

/* libcurl 的写回调: 服务端每回一段数据调一次, 把数据追加到缓冲区末尾 */
static size_t WriteCallback(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	size_t total = size * nmemb;
	T_ResponseCtx *ctx = (T_ResponseCtx *)userdata;

	/* 不让写入超出缓冲区, 末尾留一个字节放字符串结束符 */
	if (ctx->written + total >= ctx->buf_size)
		total = ctx->buf_size - ctx->written - 1;

	memcpy(ctx->buf + ctx->written, ptr, total);
	ctx->written += total;
	ctx->buf[ctx->written] = '\0';

	return size * nmemb;
}

/*
 * 职责: 把本地文件 POST 到 url, 同时带上帧号和采集时间戳, 把服务端响应正文存进 response_buf
 * 调用: UploadThread (每帧一次)、upload_test.c (手动联调)
 * 数据: multipart 三个字段: file (JPEG 文件)、frame_id、capture_ts_ms (可选, 只给服务端做日志和对账);
 *       HTTP 200 返回 0, 其他情况 (含 curl 报错) 返回 -1; 单次请求总超时 10 秒
 */
int UploadFileToServer(const char *filename,
                       const char *url,
                       unsigned long frame_id,
                       long long capture_ts_ms,
                       char *response_buf,
                       int buf_size)
{
	CURL *curl = NULL;
	CURLcode res;
	curl_mime *mime = NULL;
	curl_mimepart *part = NULL;
	long http_code = 0;
	T_ResponseCtx ctx;
	char frame_id_str[32];
	char ts_str[32];
	int ret = -1;

	if (!filename || !url || !response_buf || buf_size <= 0)
	{
		printf("UploadFileToServer: invalid parameter\n");
		return -1;
	}

	ctx.buf = response_buf;
	ctx.written = 0;
	ctx.buf_size = buf_size;
	memset(response_buf, 0, buf_size);

	curl = curl_easy_init();
	if (!curl)
	{
		printf("UploadFileToServer: curl_easy_init failed\n");
		return -1;
	}

	mime = curl_mime_init(curl);
	if (!mime)
	{
		printf("UploadFileToServer: curl_mime_init failed\n");
		goto cleanup;
	}

	part = curl_mime_addpart(mime);
	if (!part ||
	    curl_mime_name(part, "file") != CURLE_OK ||
	    curl_mime_filedata(part, filename) != CURLE_OK ||
	    curl_mime_type(part, "image/jpeg") != CURLE_OK)
	{
		printf("UploadFileToServer: add file field failed\n");
		goto cleanup;
	}

	/* frame_id 和 capture_ts_ms 只给服务端做日志和对账用, 不参与识别 */
	snprintf(frame_id_str, sizeof(frame_id_str), "%lu", frame_id);
	part = curl_mime_addpart(mime);
	if (!part ||
	    curl_mime_name(part, "frame_id") != CURLE_OK ||
	    curl_mime_data(part, frame_id_str, CURL_ZERO_TERMINATED) != CURLE_OK)
	{
		printf("UploadFileToServer: add frame_id field failed\n");
		goto cleanup;
	}

	if (capture_ts_ms >= 0)
	{
		snprintf(ts_str, sizeof(ts_str), "%lld", capture_ts_ms);
		part = curl_mime_addpart(mime);
		if (!part ||
		    curl_mime_name(part, "capture_ts_ms") != CURLE_OK ||
		    curl_mime_data(part, ts_str, CURL_ZERO_TERMINATED) != CURLE_OK)
		{
			printf("UploadFileToServer: add capture_ts_ms field failed\n");
			goto cleanup;
		}
	}

	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);       /* multipart POST */
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);  /* 返回数据写入 ctx */
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);                  /* 单次请求总超时 10 秒 */

	res = curl_easy_perform(curl);
	if (res != CURLE_OK)
	{
		printf("UploadFileToServer: %s\n", curl_easy_strerror(res));
		goto cleanup;
	}

	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	printf("UploadFileToServer: HTTP %ld, response: %s\n", http_code, response_buf);
	ret = (http_code == 200) ? 0 : -1;

cleanup:
	if (mime)
		curl_mime_free(mime);
	if (curl)
		curl_easy_cleanup(curl);

	return ret;
}
