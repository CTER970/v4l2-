/*
 * capture.c —— 落盘: 把一帧的原始字节原样写进文件. 只被 thread/upload_thread.c 调用
 * 注意: 函数名叫 SaveFrameAsJpeg, 但不做任何编码——只有 MJPG 帧写出来的才是合法 JPEG 文件
 */

#include <stdio.h>
#include "capture.h"

/*
 * 职责: 把 ptVideoBuf 里的原始字节一个不改地写进 strFilePath
 * 调用: 只有 UploadThread 调用 (每帧一次, 都写同一个路径), 写完再交给 upload.c 发送
 * 数据: 写入字节数不等于 iTotalBytes, 或关闭文件失败, 都返回 -1
 */
int SaveFrameAsJpeg(PT_VideoBuf ptVideoBuf, const char *strFilePath)
{
    FILE *fp;
    size_t expected_bytes;
    size_t written_bytes;

    if (!ptVideoBuf || !ptVideoBuf->tPixelDatas.aucPixelDatas || !strFilePath ||
        ptVideoBuf->tPixelDatas.iTotalBytes <= 0)
    {
        printf("SaveFrameAsJpeg: invalid parameter\n");
        return -1;
    }

    fp = fopen(strFilePath, "wb");
    if (!fp)
    {
        printf("SaveFrameAsJpeg: can not open %s\n", strFilePath);
        return -1;
    }

    expected_bytes = (size_t)ptVideoBuf->tPixelDatas.iTotalBytes;
    written_bytes = fwrite(ptVideoBuf->tPixelDatas.aucPixelDatas, 1,
                           expected_bytes, fp);
    if (written_bytes != expected_bytes)
    {
        printf("SaveFrameAsJpeg: short write, expected %lu bytes, wrote %lu bytes\n",
               (unsigned long)expected_bytes, (unsigned long)written_bytes);
        fclose(fp);
        return -1;
    }

    if (fclose(fp) != 0)
    {
        printf("SaveFrameAsJpeg: close %s failed\n", strFilePath);
        return -1;
    }

    printf("SaveFrameAsJpeg: saved %d bytes to %s\n",
           ptVideoBuf->tPixelDatas.iTotalBytes, strFilePath);
    return 0;
}
