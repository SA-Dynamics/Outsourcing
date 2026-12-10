#include "Protocol.h"

/*==============================================================================
 *  Protocol.c  ——  屏(从机) 侧通信协议层实现
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  接收 / 发送缓冲区
 *
 *  【为什么放 xdata】
 *  每帧最大 135 字节，8051 的 idata 只有 128 字节，放不下。xdata 有 32KB，
 *  代价是访问走 MOVX 指令稍慢(3 个指令周期)，对帧处理来说完全够。
 *
 *  【xdata 不能在定义时赋初值】T5L 的 32KB RAM 要等 sys_init() 之后才可用，
 *  编译器生成的初始化代码会在这之前执行，写进去无效且可能跑飞。
 *  所有初值一律在 ProtocolInit() 里赋。
 *----------------------------------------------------------------------------*/
static xdata u8 s_u8RxFrame[PROTO_MAX_FRAME];
static xdata u8 s_u8TxFrame[PROTO_MAX_FRAME];

/* 接收状态机 */
static u16 s_u16RxLen;              /* 已收字节数 */
static u16 s_u16RxNeed;             /* 本帧应收的总字节数 */
static u16 s_u16RxGap;              /* 距上一个字节的毫秒数 */
static u8  s_u8RxState;             /* ProtocolRxState_e */
static u8  s_bRxFrameReady;         /* 1 = 收满一帧，等主循环校验 */
static u16 s_u16TxPos;              /* 应答帧当前写入位置 */

/* 统计 */
static u16 s_u16RxOk;
static u16 s_u16CrcErr;
static u16 s_u16Timeout;
static u8  s_u8LastErr;


/*------------------------------------------------------------------------------
 *  CRC16/Modbus
 *    多项式 0xA001（0x8005 的反射），初值 0xFFFF，无最终异或。
 *
 *  【为什么不用查表】256 项 x 2 字节 = 512 字节常量表要占代码空间，
 *  而 206MHz 下逐位算 1 个字节只要 8 次循环，整帧 135 字节不到 1100 次，
 *  耗时约 5~8us，比查表的代码体积更划算。
 *----------------------------------------------------------------------------*/
u16 ProtocolCrc16(const u8 *pBuf, u16 u16Len)
{
	u16 u16Crc = 0xFFFF;
	u8  u8I;

	while (u16Len--)
	{
		u16Crc ^= *pBuf++;

		for (u8I = 0; u8I < 8; u8I++)
		{
			if (u16Crc & 0x0001)
			{
				u16Crc = (u16Crc >> 1) ^ 0xA001;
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
 *  初始化
 *----------------------------------------------------------------------------*/
void ProtocolInit(void)
{
	s_u8RxState     = PROTO_RX_IDLE;
	s_u16RxLen      = 0;
	s_u16RxNeed     = 0;
	s_u16RxGap      = 0;
	s_bRxFrameReady = 0;
	s_u16TxPos      = 3;            /* 数据区从第 3 字节开始 */

	s_u16RxOk       = 0;
	s_u16CrcErr     = 0;
	s_u16Timeout    = 0;
	s_u8LastErr     = PROTO_ERR_NONE;
}


/*------------------------------------------------------------------------------
 *  接收一个字节（中断上下文）
 *
 *  状态机刻意写得很短：每进来一个字节只做一次比较和一次赋值。
 *  真正的 CRC 校验留到主循环，因为校验是整帧操作，不能边收边算。
 *----------------------------------------------------------------------------*/
void ProtocolRxByte(u8 u8Byte)
{
	switch (s_u8RxState)
	{
	case PROTO_RX_IDLE:
		if (u8Byte == PROTO_HEAD_REQ_0)         /* 收到 0x5A，可能是帧头 */
		{
			s_u8RxFrame[0] = u8Byte;
			s_u16RxLen  = 1;
			s_u8RxState = PROTO_RX_HEAD;
		}
		break;

	case PROTO_RX_HEAD:
		if (u8Byte == PROTO_HEAD_REQ_1)         /* 确认 0x5A 0xA5 */
		{
			s_u8RxFrame[1] = u8Byte;
			s_u16RxLen  = 2;
			s_u8RxState = PROTO_RX_LEN;
		}
		else if (u8Byte == PROTO_HEAD_REQ_0)    /* 又来了 0x5A，重新对齐 */
		{
			s_u16RxLen = 1;
		}
		else                                     /* 帧头错，回到找头状态 */
		{
			s_u8RxState = PROTO_RX_IDLE;
		}
		break;

	case PROTO_RX_LEN:
		if ((u8Byte == 0) || (u8Byte > PROTO_MAX_PAYLOAD))
		{
			s_u8LastErr = PROTO_ERR_LEN;
			s_u8RxState = PROTO_RX_IDLE;
			break;
		}
		s_u8RxFrame[2] = u8Byte;
		s_u16RxLen  = 3;
		/* 总长 = 2(头) + 1(长度) + LEN(数据) + 2(CRC) + 2(尾) */
		s_u16RxNeed = (u16)u8Byte + PROTO_OVERHEAD;
		s_u8RxState = PROTO_RX_BODY;
		break;

	case PROTO_RX_BODY:
		if (s_u16RxLen >= PROTO_MAX_FRAME)      /* 防越界，理论上不会发生 */
		{
			s_u8RxState = PROTO_RX_IDLE;
			break;
		}
		s_u8RxFrame[s_u16RxLen++] = u8Byte;

		if (s_u16RxLen >= s_u16RxNeed)
		{
			s_u8RxState     = PROTO_RX_IDLE;
			s_bRxFrameReady = 1;                /* 通知主循环取走 */
		}
		break;

	default:
		s_u8RxState = PROTO_RX_IDLE;
		break;
	}

	s_u16RxGap = 0;                             /* 只要还在收，就刷新间隔计时 */
}


/*------------------------------------------------------------------------------
 *  1ms 节拍：残帧超时保护
 *
 *  没有这一步的话，一旦线路干扰导致某一帧只到了一半，状态机会一直停在
 *  PROTO_RX_BODY 等下半个帧，把后面所有正常帧都当成"数据"吞进去，
 *  表现为通信彻底死掉、必须重启设备才能恢复。
 *----------------------------------------------------------------------------*/
void ProtocolTick1ms(void)
{
	if (s_u8RxState != PROTO_RX_IDLE)
	{
		s_u16RxGap++;

		if (s_u16RxGap > PROTO_RX_GAP_MS)
		{
			s_u8RxState  = PROTO_RX_IDLE;
			s_u16RxGap   = 0;
			s_u16Timeout++;
			s_u8LastErr  = PROTO_ERR_TIMEOUT;
		}
	}
	else
	{
		s_u16RxGap = 0;
	}
}


/*------------------------------------------------------------------------------
 *  取一帧已校验的请求帧
 *
 *  校验顺序刻意定为"先看帧尾，再算 CRC"：
 *  帧尾比对只要 2 次判断，能挡掉绝大多数噪声帧；
 *  只有帧尾对了才值得花 8us 算 CRC。
 *----------------------------------------------------------------------------*/
const u8 *ProtocolPoll(u8 *pPayloadLen)
{
	u8  u8Len;
	u16 u16CrcRx;
	u16 u16CrcCalc;

	if (!s_bRxFrameReady)
	{
		return 0;
	}
	s_bRxFrameReady = 0;                        /* 先清标志，允许中断接收下一帧 */

	u8Len = s_u8RxFrame[2];

	/* 帧尾：位于 长度+5、长度+6 */
	if ((s_u8RxFrame[(u16)u8Len + 5] != PROTO_TAIL_REQ_0) ||
	    (s_u8RxFrame[(u16)u8Len + 6] != PROTO_TAIL_REQ_1))
	{
		s_u8LastErr = PROTO_ERR_TAIL;
		return 0;
	}

	/* CRC：低字节在前，位于 长度+3、长度+4 */
	u16CrcRx   = ((u16)s_u8RxFrame[(u16)u8Len + 3])
	           | ((u16)s_u8RxFrame[(u16)u8Len + 4] << 8);
	u16CrcCalc = ProtocolCrc16(s_u8RxFrame, (u16)u8Len + 3);

	if (u16CrcRx != u16CrcCalc)
	{
		s_u8LastErr = PROTO_ERR_CRC;
		s_u16CrcErr++;
		return 0;
	}

	s_u16RxOk++;
	s_u8LastErr   = PROTO_ERR_NONE;
	*pPayloadLen  = u8Len;

	return s_u8RxFrame;
}


/*------------------------------------------------------------------------------
 *  遍历数据项
 *
 *  数据项格式 {地址H, 地址L, 长度, 数据[长度]}
 *  格式校验做全：地址不限（由上层判断合法性），但长度必须是偶数非零，
 *  且不能超出余量 —— 长度错了继续往下走会把整帧拆成乱码。
 *----------------------------------------------------------------------------*/
u8 ProtocolItemNext(const u8 *pFrame, u8 u8PayloadLen, u8 u8Pos,
                    u16 *pAddr, u8 *pBytes, const u8 **ppData, u8 *pNextPos)
{
	const u8 *pItem;
	u8  u8Left;
	u8  u8Bytes;

	if (u8Pos >= u8PayloadLen)
	{
		return 0;                               /* 数据区已结束 */
	}

	u8Left = (u8)(u8PayloadLen - u8Pos);
	if (u8Left < PROTO_ITEM_MIN)
	{
		return 0;                               /* 剩余不够一个数据项的头部 */
	}

	pItem = pFrame + 3 + u8Pos;                 /* 数据区从帧第 3 字节开始 */

	*pAddr  = ((u16)pItem[0] << 8) | (u16)pItem[1];
	u8Bytes = pItem[2];

	if ((u8Bytes == 0) ||
	    ((u8Bytes & 0x01) != 0) ||
	    (u8Bytes > (u8)(u8Left - PROTO_ITEM_MIN)))
	{
		return 0;                               /* 长度非法或越界 */
	}

	*pBytes   = u8Bytes;
	*ppData   = &pItem[3];
	*pNextPos = (u8)(u8Pos + PROTO_ITEM_MIN + u8Bytes);

	return 1;
}


/*==============================================================================
 *  应答帧组装
 *============================================================================*/

void ProtocolReplyBegin(void)
{
	s_u8TxFrame[0] = PROTO_HEAD_RSP_0;
	s_u8TxFrame[1] = PROTO_HEAD_RSP_1;
	s_u16TxPos     = 3;
}


/*------------------------------------------------------------------------------
 *  追加一个数据项
 *    u16Addr : VP 字地址（如 0x1500）
 *    pData   : 数据（高字节在前，与 VP 排列一致）
 *    u8Bytes : 字节数，必须为偶数
 *
 *  返回 0 表示拒绝，上层应当把它当作编程错误处理（不要静默忽略，
 *  否则会出现"界面上某个值永远不刷新"却查不出原因的怪现象）。
 *----------------------------------------------------------------------------*/
u8 ProtocolReplyAdd(u16 u16Addr, const u8 *pData, u8 u8Bytes)
{
	u8 u8I;

	/* 长度只要求"非 0 且不超单项上限"。
	 *
	 * 早先这里还要求 u8Bytes 必须为偶数（按 DGUS 的 16 位字对齐去想），
	 * 那是把"VP 是 16 位宽"和"帧里该带几个字节"混为一谈了 —— 两者无关。
	 * 协议的长度字段本来就是"纯数据字节数"，一个 bool 状态量带 1 字节完全合法，
	 * 带 2 字节只是白烧总线。所以放开奇偶限制，宽度由调用方按项决定。
	 *
	 * 注意：本函数返回 0 时调用方不一定会检查（DeviceHandler 就没检查），
	 * 所以这里放宽等于"少了一个静默丢项的入口"。 */
	if ((u8Bytes == 0) || (u8Bytes > PROTO_ITEM_MAX_DATA))
	{
		return 0;
	}

	/* 预留 4 字节给 CRC + 帧尾，数据区不能顶满 */
	if ((s_u16TxPos + PROTO_ITEM_MIN + u8Bytes + 4) > (PROTO_MAX_FRAME))
	{
		return 0;
	}

	s_u8TxFrame[s_u16TxPos++] = (u8)(u16Addr >> 8);
	s_u8TxFrame[s_u16TxPos++] = (u8)(u16Addr & 0x00FF);
	s_u8TxFrame[s_u16TxPos++] = u8Bytes;

	for (u8I = 0; u8I < u8Bytes; u8I++)
	{
		s_u8TxFrame[s_u16TxPos++] = pData[u8I];
	}

	return 1;
}


/*------------------------------------------------------------------------------
 *  封帧：回填长度、计算 CRC、补帧尾
 *
 *  返回整帧总字节数，可直接传给 Uart2SendBuf()。
 *----------------------------------------------------------------------------*/
u16 ProtocolReplyEnd(void)
{
	u8  u8PayloadLen;
	u16 u16Crc;

	u8PayloadLen   = (u8)(s_u16TxPos - 3);
	s_u8TxFrame[2] = u8PayloadLen;

	u16Crc = ProtocolCrc16(s_u8TxFrame, (u16)u8PayloadLen + 3);

	s_u8TxFrame[s_u16TxPos++] = (u8)(u16Crc & 0x00FF);      /* Modbus：低字节先发 */
	s_u8TxFrame[s_u16TxPos++] = (u8)(u16Crc >> 8);
	s_u8TxFrame[s_u16TxPos++] = PROTO_TAIL_RSP_0;
	s_u8TxFrame[s_u16TxPos++] = PROTO_TAIL_RSP_1;

	return s_u16TxPos;
}


u8 *ProtocolReplyBuf(void)
{
	return s_u8TxFrame;
}


/*==============================================================================
 *  诊断接口
 *============================================================================*/

u16 ProtocolGetRxOk(void)      { return s_u16RxOk; }
u16 ProtocolGetCrcErr(void)    { return s_u16CrcErr; }
u16 ProtocolGetTimeout(void)   { return s_u16Timeout; }
u8  ProtocolGetLastError(void) { return s_u8LastErr; }
