/*
 * zoom.c —— 图片缩放 (近邻取样): display_thread.c 在画面超出屏幕时调用
 * 上游: thread/display_thread.c (它的 PrepareZoomBuf 先算好目标尺寸并分配好缓冲)
 * 说明: 只做 bpp 相同的缩放; 函数内只 malloc 一张临时的 x 映射表并用完即 free, 输出缓冲由调用方提供
 */

#include <config.h>
#include <pic_operation.h>
#include <stdlib.h>
#include <string.h>


/*
 * 职责: 把原图按近邻取样缩放到 ptZoomPic 描述的尺寸
 * 调用: 只有 DisplayThread 调用; 调用前 PrepareZoomBuf 已填好 ptZoomPic 的宽高、bpp 和缓冲区
 * 数据: 源和目标 bpp 必须相同; 目标的每个像素直接取源图里离它最近的那个像素, 不做插值
 */
int PicZoom(PT_PixelDatas ptOriginPic, PT_PixelDatas ptZoomPic)
{
    unsigned long dwDstWidth = ptZoomPic->iWidth;
    unsigned long* pdwSrcXTable;
	unsigned long x;
	unsigned long y;
	unsigned long dwSrcY;
	unsigned char *pucDest;
	unsigned char *pucSrc;
	unsigned long dwPixelBytes = ptOriginPic->iBpp/8;

    DBG_PRINTF("src:\n");
    DBG_PRINTF("%d x %d, %d bpp, data: 0x%x\n", ptOriginPic->iWidth, ptOriginPic->iHeight, ptOriginPic->iBpp, (unsigned int)ptOriginPic->aucPixelDatas);

    DBG_PRINTF("dest:\n");
    DBG_PRINTF("%d x %d, %d bpp, data: 0x%x\n", ptZoomPic->iWidth, ptZoomPic->iHeight, ptZoomPic->iBpp, (unsigned int)ptZoomPic->aucPixelDatas);

	if (ptOriginPic->iBpp != ptZoomPic->iBpp)
	{
		return -1;
	}

    pdwSrcXTable = malloc(sizeof(unsigned long) * dwDstWidth);
    if (NULL == pdwSrcXTable)
    {
        DBG_PRINTF("malloc error!\n");
        return -1;
    }

    /* 预先计算目标图像每个 x 对应的源图像 x, 避免在内层循环重复除法 */
    for (x = 0; x < dwDstWidth; x++)
    {
        pdwSrcXTable[x]=(x*ptOriginPic->iWidth/ptZoomPic->iWidth);
    }

    for (y = 0; y < ptZoomPic->iHeight; y++)
    {			
        /* 近邻缩放: 目标 y 映射到源图像中最接近的一行 */
        dwSrcY = (y * ptOriginPic->iHeight / ptZoomPic->iHeight);

		pucDest = ptZoomPic->aucPixelDatas + y*ptZoomPic->iLineBytes;
		pucSrc  = ptOriginPic->aucPixelDatas + dwSrcY*ptOriginPic->iLineBytes;
		
        for (x = 0; x <dwDstWidth; x++)
        {
			 memcpy(pucDest+x*dwPixelBytes, pucSrc+pdwSrcXTable[x]*dwPixelBytes, dwPixelBytes);
        }
    }

    free(pdwSrcXTable);
	return 0;
}
