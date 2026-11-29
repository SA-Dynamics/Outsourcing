#include "SerialHandle.h"
#include "usart.h"
#include "Network.h"
#include <string.h>
#include "Timer.h"


#define HEART_BEAT_RESPOND_SIZE			8
#define MOTION_FINISH_RESPOND_SIZE		10

typedef struct
{
	struct
	{
		uint8_t u8RecvBuffer[UART_RECV_DATA_BUFFER_SIZE];
		uint16_t u16WriteIndex;
		uint16_t u16ReadIndex;
		uint16_t u16DataIndex;
		volatile bool bRecvFinish;		// IDLE ISR 写入, 主循环读取
		volatile bool bRecvActivity;	// 现有DMA半满/全满回调记录活动, 不直接操作LED
		uint16_t u16ActivityIndex;	// 主循环上次观察到的DMA写入位置
		uint8_t u8FSMStep;
		
		DMA_HandleTypeDef *hdma;
	}sRecv;	
	
	struct
	{
		struct
		{
			uint8_t u8SendData[UART_SEND_DATA_LEN];
			uint8_t u8Len;
		}sBuffer[UART_SEND_BUFFER_SIZE];
		uint16_t u16WriteIndex;
		uint16_t u16ReadIndex;
		uint16_t u16BufferLen;
		bool bSendFinish;
		uint8_t u8FSMStep;
		
		DMA_HandleTypeDef *hdma;
	}sSend;	

	UART_HandleTypeDef *huart;	
}SerialDataType;

// 串口通信实例
SerialDataType g_sSerial1Data;

// 存放处理过后的数据, 所有通信方式共享
struct
{
	uint8_t u8WriteIndex;
	uint8_t u8ReadIndex;
	uint8_t u8BufferLen;
	SerialInfo sSerialInfoBuffer[SERIAL_INFO_BUFFER_SIZE];
}g_sParseData;


__weak void CbSerialReceiveActivity(void)
{
}

// 检测空闲中断
void CbUartIdleHandler(UART_HandleTypeDef *huart)
{
	if (huart == &huart1)
	{
		g_sSerial1Data.sRecv.bRecvFinish = true;
	}	
}


void HAL_UART_RxHalfCpltCallback(UART_HandleTypeDef *huart)
{
	if (huart == &huart1)
	{
		g_sSerial1Data.sRecv.bRecvActivity = true;
		g_sSerial1Data.sRecv.bRecvFinish = true;
	}
}

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
	if (huart == &huart1)
	{
		g_sSerial1Data.sRecv.bRecvActivity = true;
		g_sSerial1Data.sRecv.bRecvFinish = true;
	}
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
	if (huart == &huart1)
	{
		g_sSerial1Data.sSend.bSendFinish = true;
	}
}


void SerialHandleInit(void)
{	
	g_sSerial1Data.huart = &huart1;
	g_sSerial1Data.sRecv.hdma = &hdma_usart1_rx;
	g_sSerial1Data.sSend.hdma = &hdma_usart1_tx;
	__HAL_UART_ENABLE_IT(&huart1, UART_IT_IDLE);
	HAL_UART_Receive_DMA(&huart1, g_sSerial1Data.sRecv.u8RecvBuffer, sizeof(g_sSerial1Data.sRecv.u8RecvBuffer));
}


// 获取解析后的数据, 供外部调用
bool GetSerialInfo(SerialInfo *pInfo)
{
	bool bRet = false;
	
	if (g_sParseData.u8BufferLen)
	{
		memcpy(pInfo, &g_sParseData.sSerialInfoBuffer[g_sParseData.u8ReadIndex], sizeof(SerialInfo));
		g_sParseData.u8ReadIndex = (g_sParseData.u8ReadIndex + 1) % SERIAL_INFO_BUFFER_SIZE;
		
		g_sParseData.u8BufferLen--;
		bRet = true;
	}
	
	return bRet;
}


// 将解析数据存放在buffer中
static void SendRecvParseInfoToBuffer(const SerialInfo *pInfo)
{
	if (g_sParseData.u8BufferLen < SERIAL_INFO_BUFFER_SIZE)
	{
		memcpy(&g_sParseData.sSerialInfoBuffer[g_sParseData.u8WriteIndex], pInfo, sizeof(SerialInfo));
		g_sParseData.u8WriteIndex = (g_sParseData.u8WriteIndex + 1) % SERIAL_INFO_BUFFER_SIZE;
		g_sParseData.u8BufferLen++;
	}
}


// 解析运动指令
// 数据域(2026-11-25): 索引1B + 电压2B + 频率2B + 时间4B + 角度偏移2B + 修正系数2B + 无限时间标志1B
static void ParseMotionData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	pInfoWrite->u8MotionIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];
	
	pInfoWrite->fMotionVoltage = (float)((uint16_t)(pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 3) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 4) % UART_RECV_DATA_BUFFER_SIZE]) / 10.0f;
	pInfoWrite->fMotionFrequency = (float)((uint16_t)(pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 5) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 6) % UART_RECV_DATA_BUFFER_SIZE]) / 10.0f;

	// 时间域 4 字节大端(2026-11-25 由 2 字节扩展, 上限 9999s -> 99990):
	// 每字节先转 uint32_t 再移位, 否则 uint8 提升成 int 后左移 24 位会溢出符号位(UB)
	pInfoWrite->fMotionTimeUse = (float)(((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 7) % UART_RECV_DATA_BUFFER_SIZE] << 24) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 8) % UART_RECV_DATA_BUFFER_SIZE] << 16) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 9) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 10) % UART_RECV_DATA_BUFFER_SIZE])) / 10.0f;
	
	pInfoWrite->s16AngleOffset = (int16_t)((uint16_t)(pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 11) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 12) % UART_RECV_DATA_BUFFER_SIZE]);
		
	pInfoWrite->s8ModifyCoeff = (int16_t)((uint16_t)(pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 13) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 14) % UART_RECV_DATA_BUFFER_SIZE]);

	// 数据域末尾的"无限时间"标志(2026-11-22 扩展): 1=无限, 0=按时间。
	// 振动盘(0x03)数据域 14 字节、料仓(0x07)10 字节, 两者都追加在最后,
	// 所以按长度域定位而不是写死下标: 标志位置 = 命令字 + 1(长度字节) + 数据长度
	{
		const uint8_t u8DataLen = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE];

		if (u8DataLen >= 1)
		{
			pInfoWrite->u8InfiniteTime = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1 + u8DataLen) % UART_RECV_DATA_BUFFER_SIZE];
		}
	}
}



// 解析光源开启指令(2026-11-25): 索引1B + 亮度1B + 保持时间4B(单位100ms) + 无限保持标志1B
static void ParseLightData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	pInfoWrite->u8LightIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];

	pInfoWrite->u8LightBrightness = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 3) % UART_RECV_DATA_BUFFER_SIZE];

	// 保持时间 4 字节大端(上限 9999s -> 99990): 每字节先转 uint32_t 再移位
	pInfoWrite->u32LightKeepTime = ((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 4) % UART_RECV_DATA_BUFFER_SIZE] << 24) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 5) % UART_RECV_DATA_BUFFER_SIZE] << 16) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 6) % UART_RECV_DATA_BUFFER_SIZE] << 8) | 
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 7) % UART_RECV_DATA_BUFFER_SIZE]);

	// 数据域末尾的"无限保持"标志(2026-11-22 扩展): 1=常亮, 0=按保持时间
	{
		const uint8_t u8DataLen = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE];

		if (u8DataLen >= 1)
		{
			pInfoWrite->u8InfiniteTime = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1 + u8DataLen) % UART_RECV_DATA_BUFFER_SIZE];
		}
	}
}



// 脱机运动 / 脱机料仓(0x31 / 0x35): 数据域 = 索引 1B + 时间 4B(sx10) + 无限标志 1B
//
// 与联机 0x03/0x07 的布局不同(那个是 索引+电压2+频率2+时间4+角度2+系数2+无限1),
// 所以不能复用 ParseMotionData: 帧短了 8 字节, 按联机布局读会把帧尾的校验字节
// 当成时间的一部分。电压/频率/角度/系数不在帧里, 执行时由 FlexControl 从
// Flash 参数补齐(OfflineParamsGetMotion / OfflineParamsGetBin)。
static void ParseOfflineMotionData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	const uint16_t u16Base = pSerial->sRecv.u16DataIndex;

	pInfoWrite->u8MotionIndex =
		pSerial->sRecv.u8RecvBuffer[(u16Base + 2) % UART_RECV_DATA_BUFFER_SIZE];

	// 时间 4 字节大端, 单位 0.1s; 每字节先转 uint32_t 再移位(同 ParseMotionData)
	pInfoWrite->fMotionTimeUse = (float)(((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 3) % UART_RECV_DATA_BUFFER_SIZE] << 24) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 4) % UART_RECV_DATA_BUFFER_SIZE] << 16) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 5) % UART_RECV_DATA_BUFFER_SIZE] << 8) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 6) % UART_RECV_DATA_BUFFER_SIZE])) / 10.0f;

	pInfoWrite->u8InfiniteTime =
		pSerial->sRecv.u8RecvBuffer[(u16Base + 7) % UART_RECV_DATA_BUFFER_SIZE];
}


// 脱机开光源(0x39): 数据域 = 索引 1B + 保持时间 4B(sx10) + 无限标志 1B
// 亮度不在帧里 —— 从 Flash 参数取(OfflineParamsGetLightBrightness)。
static void ParseOfflineLightData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	const uint16_t u16Base = pSerial->sRecv.u16DataIndex;

	pInfoWrite->u8LightIndex =
		pSerial->sRecv.u8RecvBuffer[(u16Base + 2) % UART_RECV_DATA_BUFFER_SIZE];

	pInfoWrite->u32LightKeepTime = ((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 3) % UART_RECV_DATA_BUFFER_SIZE] << 24) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 4) % UART_RECV_DATA_BUFFER_SIZE] << 16) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 5) % UART_RECV_DATA_BUFFER_SIZE] << 8) |
								((uint32_t)pSerial->sRecv.u8RecvBuffer[(u16Base + 6) % UART_RECV_DATA_BUFFER_SIZE]);

	pInfoWrite->u8InfiniteTime =
		pSerial->sRecv.u8RecvBuffer[(u16Base + 7) % UART_RECV_DATA_BUFFER_SIZE];
}



// 解析保存IP指令: 数据域 = 4 字节 IP(按顺序 IP0~IP3)
static void ParseIpData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	for (uint8_t i = 0; i < 4; i++)
	{
		pInfoWrite->u8Ip[i] = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2 + i) % UART_RECV_DATA_BUFFER_SIZE];
	}
}



// 解析保存固件参数指令(0x17): 数据域 = 标志 1 字节 + 48 字节(12 个 float 大端)
// 标志字节(协议固定 1)只用于语义区分, 这里不保存; 48 字节原样搬运,
// 解释成 12 个 float 由 FlexControl 调 KeyParamsUnpack 完成
static void ParseSerialKeyParamsData(SerialInfo *pInfoWrite, SerialDataType *pSerial)
{
	for (uint8_t i = 0; i < KEY_PARAMS_DATA_LEN; i++)
	{
		pInfoWrite->u8KeyParams[i] =
			pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 3 + i) % UART_RECV_DATA_BUFFER_SIZE];
	}
}



void ParseUartData(SerialDataType *pSerial)
{
	SerialInfo sInfo;
	uint16_t u16CheckSum = 0;

	memset(&sInfo, 0, sizeof(sInfo));

	// 判断帧类型
	switch (pSerial->sRecv.u8RecvBuffer[pSerial->sRecv.u16DataIndex])
	{
		case 0x01:
			sInfo.eInfo = INFO_HEART;
			break;

		case 0x03:
			sInfo.eInfo = INFO_MOTION;
			ParseMotionData(&sInfo, pSerial);
			break;

		case 0x05:
			sInfo.eInfo = INFO_STOP_MOTION;
			break;

		// 料仓指令数据域布局与振动盘一致(索引+电压+频率+时间), 解析函数复用
		case 0x07:
			sInfo.eInfo = INFO_BIN_MOTION;
			ParseMotionData(&sInfo, pSerial);
			break;

		case 0x09:
			sInfo.eInfo = INFO_STOP_BIN_MOTION;
			break;

		case 0x0B:
			sInfo.eInfo = INFO_LIGHT_ON;
			ParseLightData(&sInfo, pSerial);
			break;

		case 0x0D:
			sInfo.eInfo = INFO_LIGHT_OFF;
			// 协议 N=0 为关闭全部; 兼容扩展: N>=1 时首字节为光源索引, 只关指定路
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] >= 1)
			{
				sInfo.u8LightIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];
			}
			break;

		// 保存IP: 数据域固定 4 字节; 长度不符直接丢弃, 避免按错位的数据写 Flash
		case 0x0F:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 4)
			{
				return;
			}
			sInfo.eInfo = INFO_SAVE_IP;
			ParseIpData(&sInfo, pSerial);
			break;

		// 获取IP: 数据域 1 字节(固定 0x01), 本机无需使用其内容
		case 0x11:
			sInfo.eInfo = INFO_GET_IP;
			break;

		// 获取电压: 数据域 1 字节(固定 0x01), 应答 0x14 带 2 字节 电压x10
		case 0x13:
			sInfo.eInfo = INFO_GET_VOLTAGE;
			break;

		// 获取固件参数: 数据域 1 字节(固定 0x01), 应答 0x16 带 1 状态 + 48 字节 float
		case 0x15:
			sInfo.eInfo = INFO_GET_KEY_PARAMS;
			break;

		// 获取固件版本: 数据域 1 字节(固定 0x01), 应答 0x1A 带 3 字节(主/次/修订)
		case 0x19:
			sInfo.eInfo = INFO_GET_FW_VERSION;
			break;

		// 保存固件参数: 数据域固定 49 字节(标志 1 + 12 个 float), 长度不符直接丢弃,
		// 否则按错位的数据写 Flash 会把相位参数写成垃圾值
		case 0x17:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] !=
				(uint8_t)(1 + KEY_PARAMS_DATA_LEN))
			{
				return;
			}
			sInfo.eInfo = INFO_SAVE_KEY_PARAMS;
			ParseSerialKeyParamsData(&sInfo, pSerial);
			break;

		// 脱机参数保存包(2026-11-29 二十九次, 协议第 14 节):
		// 数据域 = 包索引 1B + 载荷(1~52B)。长度不符直接丢弃 —— 少了索引就
		// 没法定位这一包该放在整包的哪个位置, 收下只会把参数搅乱。
		case 0x51:
		{
			const uint8_t u8OfflineLen = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE];
			uint8_t i;

			if ((u8OfflineLen < 2u) || (u8OfflineLen > (uint8_t)(1u + OFFLINE_PARAMS_PKT_PAYLOAD)))
			{
				return;
			}

			sInfo.eInfo = INFO_OFFLINE_SAVE;
			sInfo.u8OfflineIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];
			sInfo.u8OfflineLen = (uint8_t)(u8OfflineLen - 1u);

			for (i = 0u; i < sInfo.u8OfflineLen; i++)
			{
				sInfo.u8OfflineData[i] = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 3u + i) % UART_RECV_DATA_BUFFER_SIZE];
			}
			break;
		}

		// 脱机参数读取请求(协议第 15 节): 数据域 1 字节 = 包索引
		case 0x53:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 1u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_READ;
			sInfo.u8OfflineIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];
			break;

		// ================= 脱机执行指令(2026-11-29 三十次, 协议第 11/12/13 节) =================
		// 全部按"字节数必须精确相等"校验: 脱机帧比联机短, 少收/多收一个字节就会
		// 把时间读成 x10 的错位值(比如 3.0s 变成 30s), 现场表现是"动作时长完全不对",
		// 而且不报错 —— 这种"看起来正常但参数是错的"比直接丢弃难查得多。

		// 脱机运动: 索引 1B + 时间 4B(sx10) + 无限 1B
		case 0x31:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_MOTION;
			ParseOfflineMotionData(&sInfo, pSerial);
			break;

		// 脱机停止运动: 无数据
		case 0x33:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 0u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_STOP_MOTION;
			break;

		// 脱机料仓: 布局与脱机运动相同(索引固定 1, 但仍按帧里的值走)
		case 0x35:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_BIN_MOTION;
			ParseOfflineMotionData(&sInfo, pSerial);
			break;

		// 脱机停止料仓: 无数据
		case 0x37:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 0u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_STOP_BIN;
			break;

		// 脱机开光源: 索引 1B + 保持时间 4B(sx10) + 无限 1B
		case 0x39:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_LIGHT_ON;
			ParseOfflineLightData(&sInfo, pSerial);
			break;

		// 脱机关光源: 索引 1B(0=全部, 1~4=A~D), 长度必须为 1
		case 0x3B:
			if (pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE] != 1u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_LIGHT_OFF;
			sInfo.u8LightIndex = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2) % UART_RECV_DATA_BUFFER_SIZE];
			break;

		default:
			return;
	}
	
	uint8_t u8DataSize = pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 1) % UART_RECV_DATA_BUFFER_SIZE];
	
	// 校验数据
	for (uint8_t i = 0; i < u8DataSize + 2; i++)
	{
		u16CheckSum += pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + i) % UART_RECV_DATA_BUFFER_SIZE];
	}
	u16CheckSum = ~u16CheckSum + 1;
	
	if ((u16CheckSum >> 8) == pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2 + u8DataSize) % UART_RECV_DATA_BUFFER_SIZE] &&
		(u16CheckSum & 0xFF) == pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16DataIndex + 2 + u8DataSize + 1) % UART_RECV_DATA_BUFFER_SIZE])
	{
		SendRecvParseInfoToBuffer(&sInfo);
	}	
}


/*
 * 2026-11-23 新增: 判断 readIndex 处这一帧是否已经"整帧收齐"。
 *
 * 背景: 接收状态机原来是"找到帧头 -> 逐字节扫描找帧尾 AA 55"的写法。
 * 帧短(≤十几字节)时一帧总是一次到齐, 没问题; 但 0x17(保存固件参数)是 57 字节,
 * USB 转 485 适配器通常按 64 字节分包, 很容易被 DMA/IDLE 切成两段到达:
 * 前半段扫到数据边界时状态机放弃, 而 readIndex 已经前进到帧中间,
 * 后半段到达后从帧中间找不到 0x55 AA, 整帧被逐字节丢弃 -> 下位机不回 0x18,
 * 上位机表现就是"保存超时"(0x15 只有 9 字节, 永远一包发完, 所以不超时)。
 *
 * 修法: 进入扫描前先按长度域算出整帧长度(数据域长度 + 8), 没收齐就原样等,
 * readIndex 保持在帧头不动, 下一批数据到了重新判断 —— 切几段都不丢。
 */
static bool UartRecvFrameReady(SerialDataType *pSerial, uint16_t *pu16FrameLen)
{
	uint16_t u16Avail;
	uint16_t u16Len;

	if (pu16FrameLen != NULL)
	{
		*pu16FrameLen = 0u;		/* 0 = 长度未知, 调用方退回"扫描帧尾"的老路径 */
	}

	if (pSerial->sRecv.u16WriteIndex >= pSerial->sRecv.u16ReadIndex)
	{
		u16Avail = (uint16_t)(pSerial->sRecv.u16WriteIndex - pSerial->sRecv.u16ReadIndex);
	}
	else
	{
		u16Avail = (uint16_t)(UART_RECV_DATA_BUFFER_SIZE - pSerial->sRecv.u16ReadIndex + pSerial->sRecv.u16WriteIndex);
	}

	/* 连"命令字 + 长度字节"都还没到, 只能等 */
	if (u16Avail < 4u)
	{
		return false;
	}

	/* 长度字节位置 = 帧头 + 0x55 + 0xAA + 命令字 之后 */
	u16Len = (uint16_t)pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16ReadIndex + 3) % UART_RECV_DATA_BUFFER_SIZE] + 8u;

	/*
	 * 长度域异常(超过半个缓冲; 当前协议最长帧 57 字节): 当作假帧头处理,
	 * 直接判"已就绪"交给调用方去扫帧尾 —— 扫不到自然丢一字节重新找头,
	 * 避免在这里死等一个永远凑不齐的字节数。
	 * 此时不输出长度(*pu16FrameLen 保持 0), 调用方走兜底路径。
	 */
	if (u16Len > (UART_RECV_DATA_BUFFER_SIZE / 2u))
	{
		return true;
	}

	if (u16Avail < u16Len)
	{
		return false;
	}

	if (pu16FrameLen != NULL)
	{
		*pu16FrameLen = u16Len;
	}

	return true;
}


static void UartRecvBufferHandler(SerialDataType *pSerial)
{
    enum
    {
		CHECK_FRAME_RECV = 0,
        UPDATE_WRITE_INDEX,
        FIND_FRAME_HEAD,
        FIND_FRAME_TAIL,
        PARSE_DATA,
    };
    static uint16_t u16FrameLen = 0;	/* 当前帧整帧长度, 由 FIND_FRAME_HEAD 算好后交给 PARSE_DATA */

    switch (pSerial->sRecv.u8FSMStep)
    {
		case CHECK_FRAME_RECV:
            // 首先判断接收完成标志
			if (pSerial->sRecv.bRecvFinish)
			{
				pSerial->sRecv.u8FSMStep = UPDATE_WRITE_INDEX;
				pSerial->sRecv.bRecvFinish = false;
			}
			break;

        case UPDATE_WRITE_INDEX:
			// 计算写索引在buffer中的位置
            pSerial->sRecv.u16WriteIndex = 
                (uint16_t)((UART_RECV_DATA_BUFFER_SIZE - __HAL_DMA_GET_COUNTER(pSerial->sRecv.hdma)) % UART_RECV_DATA_BUFFER_SIZE);
            
			// 计算接收了多少个数据
			uint16_t u16Diff = (pSerial->sRecv.u16WriteIndex >= pSerial->sRecv.u16ReadIndex) ? 
				(pSerial->sRecv.u16WriteIndex - pSerial->sRecv.u16ReadIndex) : 
				(UART_RECV_DATA_BUFFER_SIZE - pSerial->sRecv.u16ReadIndex + pSerial->sRecv.u16WriteIndex);
            
			// 判断是否需要查找帧头
			if (pSerial->sRecv.u16WriteIndex != pSerial->sRecv.u16ReadIndex && u16Diff >= 8)
            {
                pSerial->sRecv.u8FSMStep = FIND_FRAME_HEAD;
            }
            else
            {
                pSerial->sRecv.u8FSMStep = CHECK_FRAME_RECV;
            }
            break;
		
        case FIND_FRAME_HEAD:
            // 判断帧头
            if (0x55 == pSerial->sRecv.u8RecvBuffer[pSerial->sRecv.u16ReadIndex] && 
				0xAA == pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16ReadIndex + 1) % UART_RECV_DATA_BUFFER_SIZE])
            {                
                /* 2026-11-23: 整帧没收齐就退回等数据, readIndex 保持在帧头不动。
                 * 否则长帧被切成两段时, 扫描会在数据边界放弃并把帧头位置丢掉,
                 * 后半段到达后从帧中间找不到 0x55 AA, 整帧被丢弃(见 UartRecvFrameReady 注释)。 */
                if (UartRecvFrameReady(pSerial, &u16FrameLen) != true)
                {
                    pSerial->sRecv.u8FSMStep = UPDATE_WRITE_INDEX;
                    break;
                }

                /*
                 * 整帧已收齐且长度已知: 直接进解析, 不再逐字节扫描帧尾。
                 * 扫描帧尾会被数据域里巧合出现的 AA 55 提前截断 —— 0x17 的 48 字节
                 * 是任意 float 数据(用户填什么就是什么), 出现该组合是现实的,
                 * 一旦截断, readIndex 就会停在帧中间, 后续帧全部错位。
                 * 长度未知(假帧头)时才退回老路径。
                 */
                pSerial->sRecv.u8FSMStep = (u16FrameLen != 0u) ? PARSE_DATA : FIND_FRAME_TAIL;
				
				// 获取数据所在位置
				pSerial->sRecv.u16DataIndex = (pSerial->sRecv.u16ReadIndex + 2) % UART_RECV_DATA_BUFFER_SIZE;
            }
            else
            {
                // 如果没有找到帧头, 就重新等待接收
                if (pSerial->sRecv.u16WriteIndex == pSerial->sRecv.u16ReadIndex)
                {
                    pSerial->sRecv.u8FSMStep = CHECK_FRAME_RECV;
                    break;
                }
				
				// 没有找到帧头的情况下, 把读索引前移, 为下一轮查找帧头
				pSerial->sRecv.u16ReadIndex = (pSerial->sRecv.u16ReadIndex + 1) % UART_RECV_DATA_BUFFER_SIZE;
            }
            break;

        case FIND_FRAME_TAIL:
            if (0xAA == pSerial->sRecv.u8RecvBuffer[pSerial->sRecv.u16ReadIndex] && 
				0x55 == pSerial->sRecv.u8RecvBuffer[(pSerial->sRecv.u16ReadIndex + 1) % UART_RECV_DATA_BUFFER_SIZE])
            {
				// 找到了帧尾, 去校验数据
				pSerial->sRecv.u8FSMStep = PARSE_DATA;
            }
            else
            {
				// 如果没有找到帧尾, 就重新等待接收
                if (pSerial->sRecv.u16WriteIndex == pSerial->sRecv.u16ReadIndex)
                {
                    pSerial->sRecv.u8FSMStep = CHECK_FRAME_RECV;
                    break;
                }
				
				// 没有找到帧尾的情况下, 把读索引前移, 为下一轮查找帧尾
				pSerial->sRecv.u16ReadIndex = (pSerial->sRecv.u16ReadIndex + 1) % UART_RECV_DATA_BUFFER_SIZE;
            }
            break;

        case PARSE_DATA:
            // 解析数据
            ParseUartData(pSerial);			
		
			// 把读索引更新到下一帧的开头位置
            if (u16FrameLen != 0u)
            {
                // 长度已知: 直接跳过整帧, 不受数据域内容影响
                pSerial->sRecv.u16ReadIndex = (uint16_t)((pSerial->sRecv.u16ReadIndex + u16FrameLen) % UART_RECV_DATA_BUFFER_SIZE);
                u16FrameLen = 0u;
            }
            else
            {
                // 兜底: 走扫描帧尾路径时 readIndex 停在帧尾 AA 上, 前进 2 字节即下一帧开头
                pSerial->sRecv.u16ReadIndex = (pSerial->sRecv.u16ReadIndex + 2) % UART_RECV_DATA_BUFFER_SIZE;
            }

            if (pSerial->sRecv.u16ReadIndex == pSerial->sRecv.u16WriteIndex)
            {
                // 当前接收到的数据已经读完
                pSerial->sRecv.u8FSMStep = CHECK_FRAME_RECV;
            }
            else
            {
                // 查找下一个帧头
                pSerial->sRecv.u8FSMStep = FIND_FRAME_HEAD;
            }           
            break;
    }
}


// 获取要发送的数据
static bool GetSendByteArray(uint8_t *pData, uint8_t *pLen)
{
	bool bRet = false;
	
	if (g_sSerial1Data.sSend.u16BufferLen)
	{
		memcpy(pData, g_sSerial1Data.sSend.sBuffer[g_sSerial1Data.sSend.u16ReadIndex].u8SendData, 
			g_sSerial1Data.sSend.sBuffer[g_sSerial1Data.sSend.u16ReadIndex].u8Len);
		
		*pLen = g_sSerial1Data.sSend.sBuffer[g_sSerial1Data.sSend.u16ReadIndex].u8Len;
		g_sSerial1Data.sSend.u16ReadIndex = (g_sSerial1Data.sSend.u16ReadIndex + 1) % UART_SEND_BUFFER_SIZE;
		
		g_sSerial1Data.sSend.u16BufferLen--;
		bRet = true;
	}
	
	return bRet;
}


// 将发送数据存放在buffer中
static void SaveSendByteArray(const uint8_t *pData, const uint8_t u8Len)
{
	// 双路输出: TCP 已连接时同一帧应答同时发往网络与串口
	// (心跳/完成反馈帧都很小, NETWORK_SEND_QUEUE_SIZE=8 足够; 网络层
	//  发送缓冲不足时 NetworkSendData 返回 false, 帧不丢失只延后)
	if (NetworkIsConnected())
	{
		(void)NetworkSendData(pData, u8Len);
	}

	if (g_sSerial1Data.sSend.u16BufferLen < UART_SEND_BUFFER_SIZE)
	{
		memcpy(g_sSerial1Data.sSend.sBuffer[g_sSerial1Data.sSend.u16WriteIndex].u8SendData, pData, u8Len);
		g_sSerial1Data.sSend.sBuffer[g_sSerial1Data.sSend.u16WriteIndex].u8Len = u8Len;
		g_sSerial1Data.sSend.u16WriteIndex = (g_sSerial1Data.sSend.u16WriteIndex + 1) % UART_SEND_BUFFER_SIZE;
		g_sSerial1Data.sSend.u16BufferLen++;
	}
}


static void SendHeartBeat(void)
{
	uint8_t u8Buffer[HEART_BEAT_RESPOND_SIZE] = {0};
	
	u8Buffer[0] = 0x55;
	u8Buffer[1] = 0xAA;
	u8Buffer[2] = 0x02;
	u8Buffer[3] = 0x00;
	u8Buffer[4] = 0xFF;
	u8Buffer[5] = 0xFE;
	u8Buffer[6] = 0xAA;
	u8Buffer[7] = 0x55;
	
	SaveSendByteArray(u8Buffer, HEART_BEAT_RESPOND_SIZE);
}


// 运动完成反馈: 0x04(联机) / 0x32(脱机), 数据 = 索引 + 0x01
// 手写缓冲区而不是走 SaveRespondFrame: 0x04 是历史最长寿的一帧, 现场有按
// MOTION_FINISH_RESPOND_SIZE 对齐的抓包脚本, 保持字节布局不变更稳妥。
void SendMotionFinishRespond(const uint8_t u8Cmd, const uint8_t u8Index)
{
	uint8_t u8Buffer[MOTION_FINISH_RESPOND_SIZE] = {0};

	u8Buffer[0] = 0x55;
	u8Buffer[1] = 0xAA;
	u8Buffer[2] = u8Cmd;
	u8Buffer[3] = 0x02;
	u8Buffer[4] = u8Index;
	u8Buffer[5] = 0x01;

	uint16_t u16CheckSum = 0;
	// 校验数据
	for (uint8_t i = 0; i < u8Buffer[3] + 2; i++)
	{
		u16CheckSum += u8Buffer[2 + i];
	}
	u16CheckSum = ~u16CheckSum + 1;

	u8Buffer[6] = u16CheckSum >> 8;
	u8Buffer[7] = u16CheckSum & 0xFF;

	u8Buffer[8] = 0xAA;
	u8Buffer[9] = 0x55;

	SaveSendByteArray(u8Buffer, MOTION_FINISH_RESPOND_SIZE);
}


// 通用应答组帧: 55 AA | cmd | len | data | 校验高 | 校验低 | AA 55
// 校验 = cmd 起累加取反加一, 与上位机 AddCheckSum 规则一致
// 2026-11-23 由 16 放大到 64: 0x16(获取固件参数)数据域 49 字节, 整帧 57 字节,
// 16 字节的栈缓冲会直接溢出; 这个宏必须 >= 8 + 最长的数据域
#define RESPOND_FRAME_MAX_SIZE		64
static void SaveRespondFrame(const uint8_t u8Cmd, const uint8_t *pData, const uint8_t u8DataLen)
{
	uint8_t u8Buffer[RESPOND_FRAME_MAX_SIZE] = {0};
	uint16_t u16CheckSum = 0;

	u8Buffer[0] = 0x55;
	u8Buffer[1] = 0xAA;
	u8Buffer[2] = u8Cmd;
	u8Buffer[3] = u8DataLen;

	if (pData != NULL && u8DataLen > 0)
	{
		memcpy(&u8Buffer[4], pData, u8DataLen);
	}

	for (uint8_t i = 0; i < u8DataLen + 2; i++)
	{
		u16CheckSum += u8Buffer[2 + i];
	}
	u16CheckSum = ~u16CheckSum + 1;

	u8Buffer[4 + u8DataLen] = u16CheckSum >> 8;
	u8Buffer[5 + u8DataLen] = u16CheckSum & 0xFF;

	u8Buffer[6 + u8DataLen] = 0xAA;
	u8Buffer[7 + u8DataLen] = 0x55;

	SaveSendByteArray(u8Buffer, 8 + u8DataLen);
}


// 运动停止反馈: 0x06(联机) / 0x34(脱机), 无数据
void SendMotionStopRespond(const uint8_t u8Cmd)
{
	SaveRespondFrame(u8Cmd, NULL, 0);
}


// 料仓运动完成反馈: 0x08(联机) / 0x36(脱机), 数据 = 索引 + 0x01
// 命令字由调用方给: 联机入队时传 0x08, 脱机(0x35)入队时传 0x36
void SendBinMotionFinishRespond(const uint8_t u8Cmd, const uint8_t u8Index)
{
	uint8_t u8Data[2] = {u8Index, 0x01};
	SaveRespondFrame(u8Cmd, u8Data, 2);
}


// 料仓停止反馈: 0x0A(联机) / 0x38(脱机), 无数据
void SendBinMotionStopRespond(const uint8_t u8Cmd)
{
	SaveRespondFrame(u8Cmd, NULL, 0);
}


// 光源开启反馈: 0x0C(联机) / 0x3A(脱机), 数据 = 光源索引
void SendLightOnRespond(const uint8_t u8Cmd, const uint8_t u8Index)
{
	SaveRespondFrame(u8Cmd, &u8Index, 1);
}


// 光源关闭反馈: 0x0E(联机) / 0x3C(脱机), 数据 = 光源索引(0 = 全部, 1~4 = A~D)
// 2026-11-29: 协议改为必带索引。原来回"长度 0"的帧上位机只能按"全关"处理,
// 关 A 会把 B/C/D 的按钮一起解锁(灯其实还亮着), 现场表现像"统一关闭"。
void SendLightOffRespond(const uint8_t u8Cmd, const uint8_t u8Index)
{
	SaveRespondFrame(u8Cmd, &u8Index, 1);
}


// 脱机参数保存应答: 0x52, 数据域 1 字节(0 = 成功, 1 = 失败)
// 只有"收齐 + 整包校验通过 + 写 Flash 回读一致"才回 0
void SendOfflineSaveRespond(const uint8_t u8Status)
{
	SaveRespondFrame(0x52, &u8Status, 1);
}


// 脱机参数读取应答: 0x54
//   成功: 数据域 = [0][包索引][载荷 0~52 字节]
//   失败: 数据域 = [非 0](索引越界), 不带索引和载荷
// 整帧最长 8 + 2 + 52 = 62 字节, 在 UART_SEND_DATA_LEN(64) 之内
void SendOfflineReadRespond(const uint8_t u8Status, const uint8_t u8Index,
							const uint8_t *pData, const uint8_t u8Len)
{
	uint8_t au8Data[2u + OFFLINE_PARAMS_PKT_PAYLOAD];
	uint8_t u8CopyLen = u8Len;
	uint8_t u8Total = 1u;

	au8Data[0] = u8Status;

	if ((u8Status == 0u) && (pData != NULL) && (u8Len > 0u))
	{
		if (u8CopyLen > (uint8_t)OFFLINE_PARAMS_PKT_PAYLOAD)
		{
			u8CopyLen = (uint8_t)OFFLINE_PARAMS_PKT_PAYLOAD;
		}

		au8Data[1] = u8Index;
		memcpy(&au8Data[2], pData, u8CopyLen);
		u8Total = (uint8_t)(2u + u8CopyLen);
	}

	SaveRespondFrame(0x54, au8Data, u8Total);
}


// 发送上位机数据的响应
// 注意: 这里只处理"命令字固定"的应答。联机/脱机共用、只有命令字不同的 6 个
// 应答(0x04/0x06/0x08/0x0A/0x0C/0x0E 与 0x32/0x34/0x36/0x38/0x3A/0x3C) 由
// FlexControl 直接调 SendXxxRespond(u8Cmd, ...), 因为命令字取决于"这条动作是
// 谁下的", 通信层不该替业务层做这个判断。
void SendSerialRespond(const RespondType eType, void *pParams)
{
	switch (eType)
	{
		case RESPOND_HEART:
			SendHeartBeat();
			break;

		case RESPOND_MOTION_FINISH:
			SendMotionFinishRespond(0x04, *(uint8_t *)pParams);
			break;

		case RESPOND_MOTION_STOP:
			// 停止反馈: 0x06, 无数据
			SendMotionStopRespond(0x06);
			break;

		case RESPOND_BIN_MOTION_FINISH:
			SendBinMotionFinishRespond(0x08, *(uint8_t *)pParams);
			break;

		case RESPOND_BIN_MOTION_STOP:
			SendBinMotionStopRespond(0x0A);
			break;

		case RESPOND_LIGHT_ON:
			SendLightOnRespond(0x0C, *(uint8_t *)pParams);
			break;

		case RESPOND_LIGHT_OFF:
			SendLightOffRespond(0x0E, *(uint8_t *)pParams);
			break;

		case RESPOND_SAVE_IP:
			// 保存IP反馈: 0x10, 数据域 1 字节(1=保存成功, 0=保存失败)
			SaveRespondFrame(0x10, (const uint8_t *)pParams, 1);
			break;

		case RESPOND_GET_IP:
			// 获取IP反馈: 0x12, 数据域 4 字节 IP
			SaveRespondFrame(0x12, (const uint8_t *)pParams, 4);
			break;

		case RESPOND_GET_VOLTAGE:
		{
			// 获取电压反馈: 0x14, 数据域 2 字节 电压x10(大端)
			const uint16_t u16VoltX10 = *(const uint16_t *)pParams;
			const uint8_t au8Volt[2] = { (uint8_t)(u16VoltX10 >> 8), (uint8_t)(u16VoltX10 & 0xFFu) };
			SaveRespondFrame(0x14, au8Volt, 2);
			break;
		}

		case RESPOND_GET_KEY_PARAMS:
			// 获取固件参数反馈: 0x16, 数据域 49 字节
			// (首字节 = 0 表示来自 Flash / 非 0 表示 Flash 无效回的是默认值, 后 48 字节为 12 个 float)
			SaveRespondFrame(0x16, (const uint8_t *)pParams, (uint8_t)(1 + KEY_PARAMS_DATA_LEN));
			break;

		case RESPOND_SAVE_KEY_PARAMS:
			// 保存固件参数反馈: 0x18, 数据域 1 字节(0=保存成功, 1=保存失败)
			SaveRespondFrame(0x18, (const uint8_t *)pParams, 1);
			break;

		case RESPOND_GET_FW_VERSION:
			// 获取固件版本反馈: 0x1A, 数据域 3 字节(主版本/次版本/修订)
			SaveRespondFrame(0x1A, (const uint8_t *)pParams, 3);
			break;

		default:
			break;
	}
}


void SendSerialByteArray(SerialDataType *pSerial)
{
    enum
    {
        WRITE_SERIAL_FUNC = 0,
		WAIT_TRANSMIT_SUCCESS,
		WAIT_TIME,
    };
    
    static uint32_t u32WaitTimer = 0;
    static uint8_t u8SendData[UART_SEND_DATA_LEN] = {0};
	static uint8_t u8Len = 0;

    switch (pSerial->sSend.u8FSMStep)
    {
        case WRITE_SERIAL_FUNC:
			if (GetSendByteArray(u8SendData, &u8Len))
			{
				// 发送数据
				HAL_UART_Transmit_DMA(pSerial->huart, u8SendData, u8Len);
				ResetTimerCount(&u32WaitTimer);
				pSerial->sSend.u8FSMStep = WAIT_TRANSMIT_SUCCESS;
			}
            break;
		
		case WAIT_TRANSMIT_SUCCESS:
            // 等待发送完成
			if (pSerial->sSend.bSendFinish)
			{
				ResetTimerCount(&u32WaitTimer);
				pSerial->sSend.bSendFinish = false;
				pSerial->sSend.u8FSMStep = WAIT_TIME;
			}
			else
			{
				if (GetTimerTickDelta(u32WaitTimer, GetCurTimerCount()) >= 2000)
				{
					pSerial->sSend.u8FSMStep = WRITE_SERIAL_FUNC;
				}
			}
			break;

        case WAIT_TIME:
            // 等待串口屏响应
            if (GetTimerTickDelta(u32WaitTimer, GetCurTimerCount()) >= 100)
            {
				memset(u8SendData, 0, sizeof(u8SendData));
                pSerial->sSend.u8FSMStep = WRITE_SERIAL_FUNC;
            }
            break;
    }	
}



void SerialDataHandle(void)
{
	// 直接观察DMA写入活动, 不必等到IDLE才闪灯; 连续无间隙字节流也能显示。
	const uint16_t u16WriteIndex = (UART_RECV_DATA_BUFFER_SIZE -
		__HAL_DMA_GET_COUNTER(g_sSerial1Data.sRecv.hdma)) % UART_RECV_DATA_BUFFER_SIZE;
	bool bActivity = g_sSerial1Data.sRecv.bRecvActivity;
	g_sSerial1Data.sRecv.bRecvActivity = false;
	if (u16WriteIndex != g_sSerial1Data.sRecv.u16ActivityIndex)
	{
		g_sSerial1Data.sRecv.u16ActivityIndex = u16WriteIndex;
		bActivity = true;
	}
	if (bActivity)
	{
		CbSerialReceiveActivity();
	}

	UartRecvBufferHandler(&g_sSerial1Data);
	SendSerialByteArray(&g_sSerial1Data);
}


// ============================ 网络帧解析 ============================
// 说明: 串口帧在环形缓冲里可能跨末尾回卷, 必须按下标取模读取; 网络帧来自
// 队列的扁平缓冲, 天然连续。两者数据源不同, 因此运动/光源的解析各写一份
// 扁平版本, 不复用串口版本, 避免改动已验证的串口解析路径。
// 帧布局(不含帧头帧尾): pFrame[0]=cmd, [1]=len, [2..]=data, 校验已在
// Network.c 提取帧时验过, 这里不再重复校验。

// 解析网络运动指令: data = 索引1B + 电压2B + 频率2B + 时间4B + 角度偏移2B + 修正系数2B
static void ParseNetworkMotionData(SerialInfo *pInfoWrite, const uint8_t *pFrame)
{
	pInfoWrite->u8MotionIndex = pFrame[2];

	pInfoWrite->fMotionVoltage = (float)(((uint16_t)pFrame[3] << 8) | pFrame[4]) / 10.0f;
	pInfoWrite->fMotionFrequency = (float)(((uint16_t)pFrame[5] << 8) | pFrame[6]) / 10.0f;

	// 时间域 4 字节大端(2026-11-25 由 2 字节扩展)
	pInfoWrite->fMotionTimeUse = (float)(((uint32_t)pFrame[7] << 24) | ((uint32_t)pFrame[8] << 16) |
								((uint32_t)pFrame[9] << 8) | (uint32_t)pFrame[10]) / 10.0f;

	pInfoWrite->s16AngleOffset = (int16_t)(((uint16_t)pFrame[11] << 8) | pFrame[12]);

	// 与串口解析一致: 2 字节大端, 取低字节语义(协议范围 -50~50)
	pInfoWrite->s8ModifyCoeff = (int8_t)(int16_t)(((uint16_t)pFrame[13] << 8) | pFrame[14]);

	// 数据域末尾的"无限时间"标志(2026-11-22 扩展), 位置 = 1 + 数据长度
	if (pFrame[1] >= 1)
	{
		pInfoWrite->u8InfiniteTime = pFrame[1 + pFrame[1]];
	}
}

// 解析网络光源开启指令(2026-11-25): data = 索引1B + 亮度1B + 保持时间4B(单位100ms) + 标志1B
static void ParseNetworkLightData(SerialInfo *pInfoWrite, const uint8_t *pFrame)
{
	pInfoWrite->u8LightIndex = pFrame[2];
	pInfoWrite->u8LightBrightness = pFrame[3];
	pInfoWrite->u32LightKeepTime = ((uint32_t)pFrame[4] << 24) | ((uint32_t)pFrame[5] << 16) |
								((uint32_t)pFrame[6] << 8) | (uint32_t)pFrame[7];

	// 数据域末尾的"无限保持"标志(2026-11-22 扩展)
	if (pFrame[1] >= 1)
	{
		pInfoWrite->u8InfiniteTime = pFrame[1 + pFrame[1]];
	}
}


// 脱机运动 / 脱机料仓(0x31 / 0x35)网络版: 索引 1B + 时间 4B(sx10) + 无限 1B
// 与串口版逐字节一致, 只是取数方式不同(这里 pFrame 已剥掉 55 AA 帧头)
static void ParseNetworkOfflineMotionData(SerialInfo *pInfoWrite, const uint8_t *pFrame)
{
	pInfoWrite->u8MotionIndex = pFrame[2];

	pInfoWrite->fMotionTimeUse = (float)(((uint32_t)pFrame[3] << 24) | ((uint32_t)pFrame[4] << 16) |
								((uint32_t)pFrame[5] << 8) | (uint32_t)pFrame[6]) / 10.0f;

	pInfoWrite->u8InfiniteTime = pFrame[7];
}


// 脱机开光源(0x39)网络版: 索引 1B + 保持时间 4B(sx10) + 无限 1B
static void ParseNetworkOfflineLightData(SerialInfo *pInfoWrite, const uint8_t *pFrame)
{
	pInfoWrite->u8LightIndex = pFrame[2];

	pInfoWrite->u32LightKeepTime = ((uint32_t)pFrame[3] << 24) | ((uint32_t)pFrame[4] << 16) |
								((uint32_t)pFrame[5] << 8) | (uint32_t)pFrame[6];

	pInfoWrite->u8InfiniteTime = pFrame[7];
}


void SerialHandleNetworkFrame(const uint8_t *pFrame, const uint8_t u8Len)
{
	SerialInfo sInfo;

	// 最短合法帧: cmd + len + 校验2B = 4B
	if (pFrame == NULL || u8Len < 4)
	{
		return;
	}

	memset(&sInfo, 0, sizeof(sInfo));

	switch (pFrame[0])
	{
		case 0x01:
			sInfo.eInfo = INFO_HEART;
			break;

		case 0x03:
			sInfo.eInfo = INFO_MOTION;
			ParseNetworkMotionData(&sInfo, pFrame);
			break;

		case 0x05:
			sInfo.eInfo = INFO_STOP_MOTION;
			break;

		// 料仓指令数据域布局与振动盘一致, 解析复用
		case 0x07:
			sInfo.eInfo = INFO_BIN_MOTION;
			ParseNetworkMotionData(&sInfo, pFrame);
			break;

		case 0x09:
			sInfo.eInfo = INFO_STOP_BIN_MOTION;
			break;

		case 0x0B:
			sInfo.eInfo = INFO_LIGHT_ON;
			ParseNetworkLightData(&sInfo, pFrame);
			break;

		case 0x0D:
			sInfo.eInfo = INFO_LIGHT_OFF;
			// 协议 N=0 为关闭全部; 兼容扩展: N>=1 时数据首字节为光源索引
			if (pFrame[1] >= 1)
			{
				sInfo.u8LightIndex = pFrame[2];
			}
			break;

		// 保存IP: 数据域固定 4 字节, 长度不符直接丢弃
		case 0x0F:
			if (pFrame[1] != 4)
			{
				return;
			}
			sInfo.eInfo = INFO_SAVE_IP;
			sInfo.u8Ip[0] = pFrame[2];
			sInfo.u8Ip[1] = pFrame[3];
			sInfo.u8Ip[2] = pFrame[4];
			sInfo.u8Ip[3] = pFrame[5];
			break;

		// 获取IP: 数据域 1 字节(固定 0x01), 本机无需使用其内容
		case 0x11:
			sInfo.eInfo = INFO_GET_IP;
			break;

		// 获取电压: 数据域 1 字节(固定 0x01), 应答 0x14 带 2 字节 电压x10
		case 0x13:
			sInfo.eInfo = INFO_GET_VOLTAGE;
			break;

		// 获取固件参数: 数据域 1 字节(固定 0x01), 应答 0x16 带 1 状态 + 48 字节 float
		case 0x15:
			sInfo.eInfo = INFO_GET_KEY_PARAMS;
			break;

		// 获取固件版本: 数据域 1 字节(固定 0x01), 应答 0x1A 带 3 字节(主/次/修订)
		case 0x19:
			sInfo.eInfo = INFO_GET_FW_VERSION;
			break;

		// 脱机参数保存包(0x51): 数据域 = 索引 + 载荷, 长度不符直接丢弃(与串口路径一致)
		case 0x51:
			if ((pFrame[1] < 2u) || (pFrame[1] > (uint8_t)(1u + OFFLINE_PARAMS_PKT_PAYLOAD)))
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_SAVE;
			sInfo.u8OfflineIndex = pFrame[2];
			sInfo.u8OfflineLen = (uint8_t)(pFrame[1] - 1u);
			memcpy(sInfo.u8OfflineData, &pFrame[3], sInfo.u8OfflineLen);
			break;

		// 脱机参数读取请求(0x53): 数据域 1 字节 = 包索引
		case 0x53:
			if (pFrame[1] != 1u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_READ;
			sInfo.u8OfflineIndex = pFrame[2];
			break;

		// ============ 脱机执行指令(2026-11-29 三十次, 协议第 11/12/13 节) ============
		// 与串口路径完全对称, 长度也必须精确相等(理由见串口侧注释)

		case 0x31:
			if (pFrame[1] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_MOTION;
			ParseNetworkOfflineMotionData(&sInfo, pFrame);
			break;

		case 0x33:
			if (pFrame[1] != 0u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_STOP_MOTION;
			break;

		case 0x35:
			if (pFrame[1] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_BIN_MOTION;
			ParseNetworkOfflineMotionData(&sInfo, pFrame);
			break;

		case 0x37:
			if (pFrame[1] != 0u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_STOP_BIN;
			break;

		case 0x39:
			if (pFrame[1] != 6u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_LIGHT_ON;
			ParseNetworkOfflineLightData(&sInfo, pFrame);
			break;

		case 0x3B:
			if (pFrame[1] != 1u)
			{
				return;
			}
			sInfo.eInfo = INFO_OFFLINE_LIGHT_OFF;
			sInfo.u8LightIndex = pFrame[2];
			break;

		// 保存固件参数: 数据域固定 49 字节, 长度不符直接丢弃(与串口路径一致)
		case 0x17:
			if (pFrame[1] != (uint8_t)(1 + KEY_PARAMS_DATA_LEN))
			{
				return;
			}
			sInfo.eInfo = INFO_SAVE_KEY_PARAMS;
			/* pFrame[2] 是标志字节(协议固定 1), 数据从 pFrame[3] 起 */
			memcpy(sInfo.u8KeyParams, &pFrame[3], KEY_PARAMS_DATA_LEN);
			break;

		default:
			return;
	}

	SendRecvParseInfoToBuffer(&sInfo);
}
