#ifndef SCREEN_PROTOCOL_H
#define SCREEN_PROTOCOL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*==============================================================================
 *  screen_protocol.h  ——  串口屏通信协议：编解码（主机侧）
 *
 *  【必须与屏侧保持逐字节一致】
 *  屏侧对应文件：ScreenFirmware/Application/Protocol.h
 *  任何一边改了帧格式、CRC 范围、字节序，另一边必须同步改。
 *
 *------------------------------------------------------------------------------
 *  【帧格式】（2026-12-16 精简协议）
 *  主机 -> 屏（请求）：
 *      0x5A 0xA5 | LEN | {ID 1B, 长度 1B, 数据 nB}... | CRC_L CRC_H | 0xA5 0x5A
 *  屏 -> 主机（应答）：
 *      0xA5 0x5A | LEN | {ID 1B, 长度 1B, 数据 nB}... | CRC_L CRC_H | 0x5A 0xA5
 *
 *  LEN = 数据区字节数（不含帧头/长度/CRC/帧尾），整帧 <= 128 字节
 *        -> LEN <= 121。
 *  ID  = 串口帧地址（1 字节），不是 VP 地址。
 *  长度 = 数据字节数，1~8，不要求偶数。
 *  2 字节数据高字节在前。
 *
 *  CRC16/Modbus，计算范围 = 帧头 2B + LEN 1B + 数据区，不含 CRC 与帧尾。
 *  发送时低字节在前。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  帧结构常量
 *----------------------------------------------------------------------------*/
#define SP_HEAD_REQ_0           0x5AU
#define SP_HEAD_REQ_1           0xA5U
#define SP_TAIL_REQ_0           0xA5U
#define SP_TAIL_REQ_1           0x5AU

#define SP_HEAD_RSP_0           0xA5U
#define SP_HEAD_RSP_1           0x5AU
#define SP_TAIL_RSP_0           0x5AU
#define SP_TAIL_RSP_1           0xA5U

#define SP_MAX_FRAME            128U
#define SP_OVERHEAD             7U
#define SP_MAX_PAYLOAD          (SP_MAX_FRAME - SP_OVERHEAD)   /* 121 */
#define SP_ITEM_MIN             2U
#define SP_ITEM_MAX_DATA        8U


/*------------------------------------------------------------------------------
 *  解析结果
 *----------------------------------------------------------------------------*/
typedef struct
{
    const uint8_t *pPayload;        /* 数据区首字节 */
    uint8_t        u8PayloadLen;    /* 数据区字节数 */
} ScreenPayload_t;


/*------------------------------------------------------------------------------
 *  组帧器（写请求帧用）
 *----------------------------------------------------------------------------*/
typedef struct
{
    uint8_t  *pBuf;
    uint16_t  u16Pos;
    uint16_t  u16Size;
    uint8_t   bOverflow;
} ScreenWriter_t;


/*------------------------------------------------------------------------------
 *  CRC16/Modbus（初值 0xFFFF，多项式 0xA001）
 *----------------------------------------------------------------------------*/
uint16_t ScreenProtocolCrc16(const uint8_t *pBuf, uint16_t u16Len);


/*------------------------------------------------------------------------------
 *  校验并解析一帧应答
 *  返回 1 表示校验通过，pOut 指向数据区；0 表示不合法。
 *----------------------------------------------------------------------------*/
uint8_t ScreenProtocolParseReply(const uint8_t *pFrame,
                                 uint16_t u16FrameLen,
                                 ScreenPayload_t *pOut);


/*------------------------------------------------------------------------------
 *  遍历数据区中的一个数据项
 *  u8Pos 首次传 0，之后传 pNextPos。
 *  返回 1 = 取到一项；0 = 结束或格式错误。
 *----------------------------------------------------------------------------*/
uint8_t ScreenItemNext(const uint8_t *pPayload,
                       uint8_t u8PayloadLen,
                       uint8_t u8Pos,
                       uint8_t *pId,
                       uint8_t *pBytes,
                       const uint8_t **ppData,
                       uint8_t *pNextPos);


/*------------------------------------------------------------------------------
 *  组帧
 *----------------------------------------------------------------------------*/
void     ScreenWriterBegin(ScreenWriter_t *pWriter, uint8_t *pBuf, uint16_t u16Size);
uint8_t  ScreenWriterAddItem(ScreenWriter_t *pWriter,
                             uint8_t u8Id,
                             const uint8_t *pData,
                             uint8_t u8Bytes);
uint16_t ScreenWriterEnd(ScreenWriter_t *pWriter);

#ifdef __cplusplus
}
#endif

#endif /* SCREEN_PROTOCOL_H */
