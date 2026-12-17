#include "screen_protocol.h"

/*==============================================================================
 *  screen_protocol.c  ——  串口屏通信协议：编解码（主机侧）
 *============================================================================*/

/*------------------------------------------------------------------------------
 *  CRC16/Modbus
 *
 *  与屏侧同一份算法，逐位计算不查表：
 *  一帧最大 135 字节，逐位算在 84MHz 下不到 10us，没有必要为了速度
 *  引入 512 字节的常量表。而且两边用同一份代码逻辑，联调时不会出现
 *  "一边对一边错"的诡异现象。
 *----------------------------------------------------------------------------*/
uint16_t ScreenProtocolCrc16(const uint8_t *pBuf, uint16_t u16Len)
{
    uint16_t u16Crc = 0xFFFFU;
    uint8_t  u8Bit;

    while (u16Len--)
    {
        u16Crc ^= (uint16_t)(*pBuf++);

        for (u8Bit = 0; u8Bit < 8U; u8Bit++)
        {
            if ((u16Crc & 0x0001U) != 0U)
            {
                u16Crc = (uint16_t)((u16Crc >> 1) ^ 0xA001U);
            }
            else
            {
                u16Crc >>= 1;
            }
        }
    }

    return u16Crc;
}


/*------------------------------------------------------------------------------
 *  校验并解析应答帧
 *
 *  参数 u16FrameLen 是"本次真正收到的字节数"，不是缓冲区容量。
 *  DMA 空闲中断给出的长度会包含帧后的杂散字节（如果有），
 *  因此这里只按帧内 LEN 字段来定位 CRC 和帧尾，不依赖 u16FrameLen，
 *  只在最后做一次越界检查。
 *----------------------------------------------------------------------------*/
uint8_t ScreenProtocolParseReply(const uint8_t *pFrame,
                                 uint16_t u16FrameLen,
                                 ScreenPayload_t *pOut)
{
    uint8_t  u8PayloadLen;
    uint16_t u16CrcRx;
    uint16_t u16CrcCalc;

    if ((pFrame == 0) || (pOut == 0))
    {
        return 0U;
    }

    /* ---- 1. 最短长度检查：头2 + 长度1 + CRC2 + 尾2 = 7 ---- */
    if (u16FrameLen < SP_OVERHEAD)
    {
        return 0U;
    }

    /* ---- 2. 帧头 ---- */
    if ((pFrame[0] != SP_HEAD_RSP_0) || (pFrame[1] != SP_HEAD_RSP_1))
    {
        return 0U;
    }

    /* ---- 3. 长度 ---- */
    u8PayloadLen = pFrame[2];
    if ((u8PayloadLen == 0U) || (u8PayloadLen > SP_MAX_PAYLOAD))
    {
        return 0U;
    }

    /* 实际收到的字节数必须够一帧 */
    if (u16FrameLen < (uint16_t)(u8PayloadLen + SP_OVERHEAD))
    {
        return 0U;
    }

    /* ---- 4. 帧尾（便宜判断，先做） ---- */
    if ((pFrame[(uint16_t)u8PayloadLen + 5U] != SP_TAIL_RSP_0) ||
        (pFrame[(uint16_t)u8PayloadLen + 6U] != SP_TAIL_RSP_1))
    {
        return 0U;
    }

    /* ---- 5. CRC ---- */
    u16CrcRx   = (uint16_t)pFrame[(uint16_t)u8PayloadLen + 3U]
               | (uint16_t)((uint16_t)pFrame[(uint16_t)u8PayloadLen + 4U] << 8);
    u16CrcCalc = ScreenProtocolCrc16(pFrame, (uint16_t)u8PayloadLen + 3U);

    if (u16CrcRx != u16CrcCalc)
    {
        return 0U;
    }

    pOut->pPayload     = &pFrame[3];
    pOut->u8PayloadLen = u8PayloadLen;

    return 1U;
}


/*------------------------------------------------------------------------------
 *  遍历数据项
 *----------------------------------------------------------------------------*/
uint8_t ScreenItemNext(const uint8_t *pPayload,
                       uint8_t u8PayloadLen,
                       uint8_t u8Pos,
                       uint8_t *pId,
                       uint8_t *pBytes,
                       const uint8_t **ppData,
                       uint8_t *pNextPos)
{
    const uint8_t *pItem;
    uint8_t  u8Left;
    uint8_t  u8Bytes;

    if ((pPayload == 0) || (u8Pos >= u8PayloadLen))
    {
        return 0U;
    }

    u8Left = (uint8_t)(u8PayloadLen - u8Pos);
    if (u8Left < SP_ITEM_MIN)
    {
        return 0U;
    }

    pItem = &pPayload[u8Pos];

    *pId    = pItem[0];
    u8Bytes = pItem[1];

    if ((u8Bytes == 0U) ||
        (u8Bytes > SP_ITEM_MAX_DATA) ||
        (u8Bytes > (uint8_t)(u8Left - SP_ITEM_MIN)))
    {
        return 0U;
    }

    *pBytes   = u8Bytes;
    *ppData   = &pItem[2];
    *pNextPos = (uint8_t)(u8Pos + SP_ITEM_MIN + u8Bytes);

    return 1U;
}


/*==============================================================================
 *  组帧
 *============================================================================*/

void ScreenWriterBegin(ScreenWriter_t *pWriter, uint8_t *pBuf, uint16_t u16Size)
{
    pWriter->pBuf      = pBuf;
    pWriter->u16Size   = u16Size;
    pWriter->u16Pos    = 3U;            /* 数据区从第 3 字节开始 */
    pWriter->bOverflow = 0U;

    if (u16Size >= SP_OVERHEAD)
    {
        pBuf[0] = SP_HEAD_REQ_0;
        pBuf[1] = SP_HEAD_REQ_1;
    }
    else
    {
        pWriter->bOverflow = 1U;
    }
}


uint8_t ScreenWriterAddItem(ScreenWriter_t *pWriter,
                            uint8_t u8Id,
                            const uint8_t *pData,
                            uint8_t u8Bytes)
{
    uint8_t u8I;

    if ((pWriter->bOverflow != 0U) || (pData == 0))
    {
        return 0U;
    }

    if ((u8Bytes == 0U) || (u8Bytes > SP_ITEM_MAX_DATA))
    {
        pWriter->bOverflow = 1U;
        return 0U;
    }

    /* 预留 4 字节给 CRC + 帧尾，整帧不超过 SP_MAX_FRAME(128) */
    if ((uint16_t)(pWriter->u16Pos + SP_ITEM_MIN + u8Bytes + 4U) > SP_MAX_FRAME)
    {
        pWriter->bOverflow = 1U;
        return 0U;
    }

    pWriter->pBuf[pWriter->u16Pos++] = u8Id;
    pWriter->pBuf[pWriter->u16Pos++] = u8Bytes;

    for (u8I = 0U; u8I < u8Bytes; u8I++)
    {
        pWriter->pBuf[pWriter->u16Pos++] = pData[u8I];
    }

    return 1U;
}


uint16_t ScreenWriterEnd(ScreenWriter_t *pWriter)
{
    uint8_t  u8PayloadLen;
    uint16_t u16Crc;

    if (pWriter->bOverflow != 0U)
    {
        return 0U;
    }

    u8PayloadLen = (uint8_t)(pWriter->u16Pos - 3U);
    pWriter->pBuf[2] = u8PayloadLen;

    u16Crc = ScreenProtocolCrc16(pWriter->pBuf, (uint16_t)u8PayloadLen + 3U);

    pWriter->pBuf[pWriter->u16Pos++] = (uint8_t)(u16Crc & 0x00FFU);
    pWriter->pBuf[pWriter->u16Pos++] = (uint8_t)(u16Crc >> 8);
    pWriter->pBuf[pWriter->u16Pos++] = SP_TAIL_REQ_0;
    pWriter->pBuf[pWriter->u16Pos++] = SP_TAIL_REQ_1;

    return pWriter->u16Pos;
}
