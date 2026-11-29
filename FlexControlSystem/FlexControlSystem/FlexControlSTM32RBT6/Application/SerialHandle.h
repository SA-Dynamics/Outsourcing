#ifndef IMU_H
#define IMU_H


#include "main.h"
#include "KeyParameters.h"
#include "OfflineControlParameters.h"

#define UART_RECV_DATA_BUFFER_SIZE 		256
/*
 * 串口发送帧缓冲长度(单帧上限)。
 * 2026-11-23 由 32 放大到 64: "获取固件参数"的应答 0x16 数据域就有 49 字节,
 * 整帧 = 2(帧头) + 1(cmd) + 1(len) + 49 + 2(校验) + 2(帧尾) = 57 字节,
 * 32 字节的缓冲装不下 —— 会被 memcpy 截断/踩坏相邻队列项。
 * 以后再有任何长数据指令, 先回头看这里和 SaveRespondFrame 里的 RESPOND_FRAME_MAX_SIZE。
 */
#define UART_SEND_DATA_LEN 				64
#define UART_SEND_BUFFER_SIZE			16
#define SERIAL_INFO_BUFFER_SIZE			16


typedef enum
{
	INFO_NONE = 0,
	INFO_HEART,
	INFO_MOTION,
	INFO_STOP_MOTION,
	INFO_BIN_MOTION,
	INFO_STOP_BIN_MOTION,
	INFO_LIGHT_ON,
	INFO_LIGHT_OFF,
	INFO_SAVE_IP,			// 保存 IP 到 Flash(上位机下发新 IP, 下位机重启后生效)
	INFO_GET_IP,			// 获取当前 IP(无数据, 应答 0x12 带 4 字节 IP)
	INFO_GET_VOLTAGE,		// 获取电压(无数据, 应答 0x14 带 2 字节 电压x10)
	INFO_GET_KEY_PARAMS,	// 获取固件参数(无数据, 应答 0x16 带 1 状态 + 48 字节 float)
	INFO_SAVE_KEY_PARAMS,	// 保存固件参数(数据 49 字节: 标志 + 48 字节 float, 应答 0x18)
	INFO_GET_FW_VERSION,	// 获取固件版本(无数据, 应答 0x1A 带 3 字节: 主/次/修订)
	INFO_OFFLINE_SAVE,		// 脱机参数保存包(0x51): 数据域 = 索引 1B + 载荷 <=52B
	INFO_OFFLINE_READ,		// 脱机参数读取请求(0x53): 数据域 = 索引 1B

	/*
	 * 以下 6 条是"脱机执行"指令(2026-11-29 三十次, 协议第 11/12/13 节)。
	 *
	 * 与联机指令(0x03/0x07/0x0B)的唯一区别: 帧里只带 索引 + 时间 + 无限标志,
	 * 电压 / 频率 / 角度 / 调节系数 / 光源亮度全部由下位机从 Flash 参数里取
	 * (即 0x51 保存、0x53 读回的那份整包)。用不同命令字区分, 是因为现场可能
	 * 由客户上位机接管, 它只知道自己要"上/下/左/右 + 走多久 + 是否一直走",
	 * 不知道也不该知道电压频率这些已经调好的值。
	 */
	INFO_OFFLINE_MOTION,		// 脱机运动(0x31): 索引 1B + 时间 4B(sx10) + 无限 1B
	INFO_OFFLINE_STOP_MOTION,	// 脱机停止运动(0x33): 无数据
	INFO_OFFLINE_BIN_MOTION,	// 脱机料仓(0x35): 索引 1B + 时间 4B + 无限 1B
	INFO_OFFLINE_STOP_BIN,		// 脱机停止料仓(0x37): 无数据
	INFO_OFFLINE_LIGHT_ON,		// 脱机开光源(0x39): 索引 1B + 保持时间 4B + 无限 1B
	INFO_OFFLINE_LIGHT_OFF,		// 脱机关光源(0x3B): 索引 1B(0=全部)
}InfoType;

typedef enum
{
	RESPOND_NONE = 0,
	RESPOND_HEART,
	RESPOND_MOTION_FINISH,
	RESPOND_MOTION_STOP,
	RESPOND_BIN_MOTION_FINISH,
	RESPOND_BIN_MOTION_STOP,
	RESPOND_LIGHT_ON,
	RESPOND_LIGHT_OFF,
	RESPOND_SAVE_IP,		// 参数为 uint8_t*: 1=保存成功, 0=失败
	RESPOND_GET_IP,			// 参数为 uint8_t[4]: 当前运行的 IP
	RESPOND_GET_VOLTAGE,	// 参数为 uint16_t*: 电压x10(如 241 = 24.1V)
	RESPOND_GET_KEY_PARAMS,	// 参数为 uint8_t[49]: 首字节状态 + 48 字节 float 裸数据
	RESPOND_SAVE_KEY_PARAMS,// 参数为 uint8_t*: 0=保存成功, 1=失败(与保存IP 相反)
	RESPOND_GET_FW_VERSION,	// 参数为 uint8_t[3]: major / minor / patch
}RespondType;



typedef struct
{
	InfoType eInfo;
	uint8_t u8MotionIndex;
	float fMotionVoltage;
	float fMotionFrequency;
	float fMotionTimeUse;
	int16_t s16AngleOffset;
	int8_t s8ModifyCoeff;
	// 数据域末尾追加的 1 字节(2026-11-22 协议扩展):
	// 1 = 无限时间动作(一直动作, 直到收到停止指令), 0 = 按 fMotionTimeUse 计时
	uint8_t u8InfiniteTime;
	// 光源参数
	uint8_t u8LightIndex;			// 1=A, 2=B, 3=C, 4=D; 0仅用于关闭全部
	uint8_t u8LightBrightness;		// 0~100
	uint32_t u32LightKeepTime;		// 保持时间, 单位 100ms(协议中为秒数x10), 4 字节/上限 9999s
	// 保存IP参数(0x0F): 4 字节新 IP
	uint8_t u8Ip[4];
	// 保存固件参数(0x17): 数据域除首字节标志外的 48 字节(12 个 float 大端),
	// 这里只做"搬运", 由 FlexControl 调 KeyParamsUnpack 解释, 通信层不依赖业务结构体
	uint8_t u8KeyParams[KEY_PARAMS_DATA_LEN];
	// 脱机参数(0x51/0x53): 包索引 + 载荷。载荷最多 OFFLINE_PARAMS_PKT_PAYLOAD(52) 字节,
	// 同样是"只搬运不解释" —— 哪个字节是电压由上位机定义, 固件只负责攒包和落盘
	uint8_t u8OfflineIndex;							// 包索引(0 基)
	uint8_t u8OfflineLen;							// 载荷长度(0x51 时 1~52; 0x53 时不用)
	uint8_t u8OfflineData[OFFLINE_PARAMS_PKT_PAYLOAD];
}SerialInfo;

extern void CbUartIdleHandler(UART_HandleTypeDef *huart);

void SerialHandleInit(void);
void SendSerialRespond(const RespondType eType, void *pParams);

/*
 * 应答命令字可变的 6 个发送函数(2026-11-29 三十次, 协议第 11/12/13 节)。
 *
 * 联机与脱机的反馈帧格式完全一样、只有命令字不同:
 *   完成:  0x04(联机) / 0x32(脱机)      —— 索引 + 0x01
 *   停止:  0x06(联机) / 0x34(脱机)      —— 无数据
 *   料仓完成: 0x08 / 0x36                —— 索引 + 0x01
 *   料仓停止: 0x0A / 0x38                —— 无数据
 *   开光源:  0x0C / 0x3A                 —— 索引
 *   关光源:  0x0E / 0x3C                 —— 索引
 *
 * 所以不新增 RespondType 枚举(那会让同名语义分裂成两份, 回调里还得判断),
 * 而是把命令字当参数传进来 —— 由 FlexControl 按"这条动作是联机还是脱机下的"
 * 决定, 命令字只有一个来源。
 */
void SendMotionFinishRespond(const uint8_t u8Cmd, const uint8_t u8Index);
void SendMotionStopRespond(const uint8_t u8Cmd);
void SendBinMotionFinishRespond(const uint8_t u8Cmd, const uint8_t u8Index);
void SendBinMotionStopRespond(const uint8_t u8Cmd);
void SendLightOnRespond(const uint8_t u8Cmd, const uint8_t u8Index);
void SendLightOffRespond(const uint8_t u8Cmd, const uint8_t u8Index);

// 脱机参数应答(2026-11-29 二十九次): 这两条不经过 SendSerialRespond,
// 因为 0x54 的数据域是**变长**的(结果 + 索引 + 0~52 字节载荷),
// RespondType 那套"类型 -> 固定长度"的映射表达不了。
// 0x52: 数据域 1 字节, 0=保存成功 1=保存失败(整包收齐并回读校验通过才算成功)
void SendOfflineSaveRespond(const uint8_t u8Status);
// 0x54: u8Status 0=读取成功, 非 0=失败(此时只回 1 字节, 不带索引/载荷)
void SendOfflineReadRespond(const uint8_t u8Status, const uint8_t u8Index,
							const uint8_t *pData, const uint8_t u8Len);
bool GetSerialInfo(SerialInfo *pInfo);
void SerialDataHandle(void);
// 主循环观察到 UART 新数据时调用, weak 实现由应用层覆盖, 不在中断内操作LED。
void CbSerialReceiveActivity(void);

// 网络帧解析入口: 帧布局与串口一致, 不含帧头帧尾: [cmd][len][data...][chkH][chkL]
// 校验已由网络层(Network.c)完成, 这里只做命令解析, 结果进与串口相同的
// SerialInfo 队列, 由 FlexControl 统一分发
void SerialHandleNetworkFrame(const uint8_t *pFrame, const uint8_t u8Len);

#endif
