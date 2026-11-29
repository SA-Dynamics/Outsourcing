#include "FlexControl.h"
#include <string.h>
#include "SerialHandle.h"
#include "MotorControl.h"
#include "BinControl.h"
#include "LightControl.h"
#include "LinkState.h"
#include "Network.h"
#include "SaveParams.h"
#include "KeyParameters.h"
#include "OfflineControlParameters.h"
#include "Version.h"
#include "Timer.h"
#include "PowerMonitor.h"
#include "spi.h"

// 网络初始化失败后的重试间隔 ms
// 注意: 每次重试内部硬复位 W5500 会阻塞约 60ms, 电机脉冲由定时器中断驱动
// 不受影响, 但若现场对主循环实时性敏感可加大此间隔
#define NETWORK_RETRY_INTERVAL_MS	5000

/*
 * W5500 硬件绑定: SPI 句柄/CS/RST/INT 引脚只在这里出现一次,
 * Network.c 本身不认识任何具体引脚(它是可搬到其它项目的通用内核)。
 * 换 SPI 口或换板子只改这个结构体。
 */
static const NetworkHwConfig_t g_sNetworkHwCfg =
{
	.pSpi     = &hspi1,
	.pCsPort  = SPI_CS_GPIO_Port,
	.CsPin    = SPI_CS_Pin,
	.pRstPort = RSTN_GPIO_Port,
	.RstPin   = RSTN_Pin,
	.pIntPort = INTN_GPIO_Port,
	.IntPin   = INTN_Pin,
};

// 保存 IP 成功后延时复位 ms
// 留出时间让 0x10 应答帧从发送队列真正发到网上(主循环 1 个周期约 10ms),
// 复位太早会把应答截断, 上位机只能看到超时
#define SAVE_IP_REBOOT_DELAY_MS		500

// 网络初始化结果标志: false = W5500 未就绪(缺芯片/SPI 异常/版本号不符)
// 供其他模块查询(如上位机应答中上报网络状态)
bool g_bNetworkInitSuccess = false;

// 保存 IP 后的复位倒计时: 1 = 等待复位中
static uint8_t g_u8RebootPending = 0;
static uint32_t g_u32RebootTimer = 0;

// 三个指示灯均为灌电流驱动: RESET 点亮, SET 熄灭。
#define RUNNING_LED_HALF_PERIOD_MS   1000u
#define COMM_LED_ON_TIME_MS          80u
#define COMM_LED_OFF_TIME_MS         80u

static struct
{
	uint32_t u32RunningTimer;
	uint32_t u32CommTimer;
	bool bRunningOn;
	bool bCommOn;
	bool bCommPending;
} g_sStatusLed;

static void StatusLedInit(void)
{
	const uint32_t u32Now = GetCurTimerCount();

	g_sStatusLed.u32RunningTimer = u32Now;
	g_sStatusLed.u32CommTimer = u32Now - COMM_LED_OFF_TIME_MS;
	g_sStatusLed.bRunningOn = true;
	g_sStatusLed.bCommOn = false;
	g_sStatusLed.bCommPending = false;
	HAL_GPIO_WritePin(RunningLED_GPIO_Port, RunningLED_Pin, GPIO_PIN_RESET);
	HAL_GPIO_WritePin(CommLED_GPIO_Port, CommLED_Pin, GPIO_PIN_SET);
	HAL_GPIO_WritePin(MotionLED_GPIO_Port, MotionLED_Pin, GPIO_PIN_SET);
}

// 两个接收回调都由主循环调用, 不在 ISR 内操作GPIO或累计计时。
void CbSerialReceiveActivity(void)
{
	g_sStatusLed.bCommPending = true;
}

void CbNetworkReceiveActivity(void)
{
	g_sStatusLed.bCommPending = true;
}

static void StatusLedHandle(void)
{
	const uint32_t u32Now = GetCurTimerCount();
	const uint32_t u32HalfPeriods = (u32Now - g_sStatusLed.u32RunningTimer) / RUNNING_LED_HALF_PERIOD_MS;
	const bool bExecuting = MotorControlIsBusy() || BinControlIsBusy() || LightControlIsBusy();

	// 按经过的半周期更新, 不用delay/新中断; 无符号差值可跨HAL tick回绕。
	if (u32HalfPeriods != 0u)
	{
		g_sStatusLed.u32RunningTimer += u32HalfPeriods * RUNNING_LED_HALF_PERIOD_MS;
		if ((u32HalfPeriods & 1u) != 0u)
		{
			g_sStatusLed.bRunningOn = !g_sStatusLed.bRunningOn;
		}
		HAL_GPIO_WritePin(RunningLED_GPIO_Port, RunningLED_Pin,
			g_sStatusLed.bRunningOn ? GPIO_PIN_RESET : GPIO_PIN_SET);
	}

	// 接收密集时最多保留一个待闪事件, 且两次亮脉冲之间保证80ms灭灯。
	// 不在每包到来时延长亮灯时间, 避免心跳/持续流量把通信灯锁成常亮。
	if (g_sStatusLed.bCommOn)
	{
		if ((u32Now - g_sStatusLed.u32CommTimer) >= COMM_LED_ON_TIME_MS)
		{
			g_sStatusLed.bCommOn = false;
			g_sStatusLed.u32CommTimer = u32Now;
			HAL_GPIO_WritePin(CommLED_GPIO_Port, CommLED_Pin, GPIO_PIN_SET);
		}
	}
	else if (g_sStatusLed.bCommPending &&
			 (u32Now - g_sStatusLed.u32CommTimer) >= COMM_LED_OFF_TIME_MS)
	{
		g_sStatusLed.bCommPending = false;
		g_sStatusLed.bCommOn = true;
		g_sStatusLed.u32CommTimer = u32Now;
		HAL_GPIO_WritePin(CommLED_GPIO_Port, CommLED_Pin, GPIO_PIN_RESET);
	}

	// 振动盘/料仓包含排队和运动内等待; 光源保持期间(含常亮)也是执行中。
	HAL_GPIO_WritePin(MotionLED_GPIO_Port, MotionLED_Pin,
		bExecuting ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

void HeartBeatHandler(void)
{
	// 将心跳信息反馈给上位机
	SendSerialRespond(RESPOND_HEART, NULL);
}


void MotorMotionHandler(const SerialInfo *pInfo)
{
	// 将运动信息加入到运动序列
	MotorMotionParams sParams;
	sParams.eMotionIndex = (MotionIndex)pInfo->u8MotionIndex;
	sParams.fVoltage = pInfo->fMotionVoltage;
	sParams.fFrequency = pInfo->fMotionFrequency;
	sParams.fTimeUse = pInfo->fMotionTimeUse;
	sParams.s16AngleOffset = pInfo->s16AngleOffset;
	sParams.s8ModifyCoeff = pInfo->s8ModifyCoeff;
	sParams.u8InfiniteTime = pInfo->u8InfiniteTime;
	
	SendMotorInfo(&sParams);
}


// ==================== 脱机执行(0x31/0x35/0x39)的应答命令字 ====================
//
// 联机与脱机的反馈帧**格式完全一样, 只有命令字不同**:
//   运动完成 0x04 / 0x32, 料仓完成 0x08 / 0x36, 开光源 0x0C / 0x3A,
//   运动停止 0x06 / 0x34, 料仓停止 0x0A / 0x38, 关光源 0x0E / 0x3C
//
// 执行层的回调(MotorControl/BinControl/LightControl)不知道这条动作是谁下的,
// 所以由这里记住来源, 回调里按它选命令字。
//
// 限制(必须知道): "完成类"标志是**最近一次入队**语义, 不是每条动作各自携带。
// 前提是上位机"发一条等一条"(靠完成回帧做节奏, 见协议 0x32/0x36/0x3A),
// 队列深度恒为 1。若同一时刻既有联机动作排队、又插进脱机动作, 前一条完成时
// 会回错命令字 —— 这是"两块上位机同时接管同一块板"的场景, 本身就不该出现。
// 要做到完全精确必须把命令字塞进 MotorMotionParams 一路带下去, 代价是改
// 9 处 CbMotionFinish 调用点和执行层结构体; 当前场景不值得。
static uint8_t s_u8MotionFinishCmd = 0x04;	// 0x04 联机 / 0x32 脱机
static uint8_t s_u8BinFinishCmd    = 0x08;	// 0x08 联机 / 0x36 脱机
static uint8_t s_u8LightOnCmd      = 0x0C;	// 0x0C 联机 / 0x3A 脱机

// 停止类应答是即时执行的(不排队): 设置 -> 调停止 -> 回调取走 -> 复位, 不会残留
static uint8_t s_u8MotionStopCmd   = 0x06;	// 0x06 联机 / 0x34 脱机
static uint8_t s_u8BinStopCmd      = 0x0A;	// 0x0A 联机 / 0x38 脱机
static uint8_t s_u8LightOffCmd     = 0x0E;	// 0x0E 联机 / 0x3C 脱机

/*
 * 每一路光源的"关闭应答命令字"(下标 1~4 = A~D)。
 *
 * 为什么不能只用上面那个 s_u8LightOffCmd: 关灯应答有两个来源 ——
 *   1) 收到关闭指令(0x0D/0x3B)  -> 跟"这条指令是谁发的"
 *   2) 保持时间到了自动熄灭      -> 跟"这盏灯是谁开的"(没有关闭指令可跟)
 * 情况 2 发生在 LightControl 主循环里, 距开灯可能已经过了几十秒, 上面那个
 * 一次性标志早就复位了。所以每路的来源必须单独记: 开灯时就决定它熄灭时
 * 该用哪条命令字回。
 */
static uint8_t s_au8LightOffCmdOf[5] = { 0x0E, 0x0E, 0x0E, 0x0E, 0x0E };

// 关灯指令的上下文: 只有 LightControlStop() 同步回调期间为 true
static bool    s_bLightOffByCmd   = false;
static uint8_t s_u8LightOffCmdArg = 0x0E;


// 运动完成处理回调
void CbMotionFinish(const uint8_t u8Index)
{
	const uint8_t u8Cmd = s_u8MotionFinishCmd;

	// 用完复位: 下一条如果没有显式声明是脱机, 就按联机回 0x04
	s_u8MotionFinishCmd = 0x04;

	SendMotionFinishRespond(u8Cmd, u8Index);
}


void CbMotionStopFinish(void)
{
	const uint8_t u8Cmd = s_u8MotionStopCmd;

	s_u8MotionStopCmd = 0x06;

	SendMotionStopRespond(u8Cmd);
}


// 料仓运动入队处理
void BinMotionHandler(const SerialInfo *pInfo)
{
	BinMotionParams sParams;
	sParams.fVoltage = pInfo->fMotionVoltage;
	sParams.fFrequency = pInfo->fMotionFrequency;
	sParams.fTimeUse = pInfo->fMotionTimeUse;
	sParams.u8InfiniteTime = pInfo->u8InfiniteTime;

	SendBinInfo(&sParams);
}


// 料仓运动完成回调
void CbBinMotionFinish(void)
{
	// 索引固定为 1, 命令字按来源(0x08 联机 / 0x36 脱机)
	const uint8_t u8Index = 0x01;
	const uint8_t u8Cmd = s_u8BinFinishCmd;

	s_u8BinFinishCmd = 0x08;

	SendBinMotionFinishRespond(u8Cmd, u8Index);
}


// 料仓停止完成回调
void CbBinMotionStopFinish(void)
{
	const uint8_t u8Cmd = s_u8BinStopCmd;

	s_u8BinStopCmd = 0x0A;

	SendBinMotionStopRespond(u8Cmd);
}


// 光源开启入队处理
void LightOnHandler(const SerialInfo *pInfo)
{
	LightParams sParams;
	sParams.u8Index = pInfo->u8LightIndex;
	sParams.u8Brightness = pInfo->u8LightBrightness;
	// "保持"勾选 = 无限保持。下位机本来就用"保持时间 0"表示常亮,
	// 这里把标志折算成 0, 不需要给 LightControl 增加新的状态位。
	sParams.u32KeepTime = pInfo->u8InfiniteTime ? 0 : pInfo->u32LightKeepTime;

	SendLightInfo(&sParams);
}


// 光源开启完成回调: 必须在开启后 1s 内发出
void CbLightOnFinish(const uint8_t u8Index)
{
	const uint8_t u8Cmd = s_u8LightOnCmd;

	s_u8LightOnCmd = 0x0C;

	// 记下这盏灯"熄灭时该回哪条命令字": 保持时间到期自动熄灭时没有关闭指令
	// 可跟, 只能跟开灯来源(见 s_au8LightOffCmdOf 的说明)
	if ((u8Index >= 1u) && (u8Index <= 4u))
	{
		s_au8LightOffCmdOf[u8Index] = (uint8_t)((u8Cmd == 0x3Au) ? 0x3Cu : 0x0Eu);
	}

	SendLightOnRespond(u8Cmd, u8Index);
}


// 光源关闭完成回调: 必须把索引带回去(0 = 全部, 1~4 = A~D)
// 2026-11-29: 这里原来写 (void)u8Index 把索引丢了, 上位机收到不带索引的 0x0E
// 只能当"全关", 于是关一路会把四路的按钮全解锁。索引必须原样回给上位机。
// 2026-11-29 三十次: 命令字分两条路 —— 关闭指令同步触发的跟指令来源(0x0E/0x3C),
// 保持时间到期自动熄灭的跟开灯来源(每路单独记, 见 s_au8LightOffCmdOf)。
void CbLightOffFinish(const uint8_t u8Index)
{
	uint8_t u8Cmd;

	if (s_bLightOffByCmd)
	{
		u8Cmd = s_u8LightOffCmdArg;
	}
	else if ((u8Index >= 1u) && (u8Index <= 4u))
	{
		u8Cmd = s_au8LightOffCmdOf[u8Index];
	}
	else
	{
		// 关全部(索引 0)且不是指令触发: 只可能来自 LinkState 超时等内部路径,
		// 统一按联机回 0x0E
		u8Cmd = 0x0E;
	}

	SendLightOffRespond(u8Cmd, u8Index);
}


/**
 * @brief  保存上位机下发的新 IP 到 Flash, 并按结果回 0x10
 * @param  pInfo 解析结果, u8Ip[4] 为新 IP
 * @note   擦除 Flash 一页要 20~40ms, 期间 CPU 从 Flash 取指会停顿, 控制环
 *         被打断。所以先停掉振动盘/料仓/光源, 保证"停顿"发生时没有执行器
 *         在动; 保存 IP 属于配置操作, 现场本来就应该在停机状态做。
 *         成功后置复位倒计时, 由 FlexControlHandle 在应答帧发出后重启。
 */
static void SaveIpHandler(const SerialInfo *pInfo)
{
	uint8_t u8Result = 0;

	MotorControlStop();
	BinControlStop();
	LightControlStop(LIGHT_INDEX_ALL);

	if (SaveParamsSaveIp(pInfo->u8Ip) != false)
	{
		u8Result = 1;
		// 应答先入发送队列, 复位由主循环延时执行, 否则上位机收不到结果
		g_u8RebootPending = 1;
		ResetTimerCount(&g_u32RebootTimer);
	}

	SendSerialRespond(RESPOND_SAVE_IP, &u8Result);
}


/**
 * @brief  获取当前 IP, 回 0x12 + 4 字节
 * @note   返回 NetworkInit 实际写入 W5500 的值(Flash 有效时为 Flash 值,
 *         无效时为 Network.h 默认宏), 与上位机"保存IP"看到的行为一致。
 */
static void GetIpHandler(void)
{
	uint8_t u8Ip[4];

	NetworkGetIp(u8Ip);
	SendSerialRespond(RESPOND_GET_IP, u8Ip);
}


// ADC 原始值 -> 电压(V) 系数: 待实测标定, 当前为预设值
// 换算: 电压(V) = ADC均值 / 4095 * VREF(3.3) * 分压比(11)
// 上传格式为 电压x10(协议 0x14), 即 ADC * COEFF * 10; 标定后只改这个宏
#define POWER_VOLTAGE_COEFF_X10		(11.0f * 3.3f)		// = 电压(V)/ADC ×1 预设值

/**
 * @brief  获取电压, 回 0x14 + 2 字节 电压x10
 * @note   取 PowerMonitor 的均值滤波结果; 尚无有效样本时上传 0,
 *         上位机连接后 2s 才发首帧, 正常情况下窗口已填满。
 */
static void GetVoltageHandler(void)
{
	float fVoltage = 0.0f;

	(void)PowerMonitorGetVoltage(&fVoltage);

	uint16_t u16VoltX10 = (uint16_t)(fVoltage * 10.0f + 0.5f);
	SendSerialRespond(RESPOND_GET_VOLTAGE, &u16VoltX10);
}


/**
 * @brief  获取固件参数, 回 0x16 + 49 字节
 * @note   数据域 = 首字节状态 + 48 字节(12 个 float 大端)。
 *         GetKeyParams() 内部先铺默认值再读 Flash, 所以无论 Flash 有效与否,
 *         这里都能拿到一组合法参数; 状态字节只是告诉上位机"这是 Flash 里的还是默认值"。
 *         0 = 读自 Flash(有效), 1 = Flash 无效, 回的是默认值。
 */
static void GetKeyParamsHandler(void)
{
	uint8_t au8Data[1 + KEY_PARAMS_DATA_LEN];

	au8Data[0] = (GetKeyParams() != false) ? 0 : 1;
	KeyParamsPack(&g_sKeyParams, &au8Data[1]);

	SendSerialRespond(RESPOND_GET_KEY_PARAMS, au8Data);
}


/**
 * @brief  保存固件参数到 Flash, 按结果回 0x18
 * @param  pInfo 解析结果, u8KeyParams 为 48 字节裸数据(12 个 float 大端)
 * @note   1) 与保存IP 一样, 擦页期间 CPU 从 Flash 取指会停顿 20~40ms,
 *            所以先停执行器, 保证停顿发生时没有电机在动;
 *         2) 应答语义与保存IP 相反: 0x18 的 0 = 成功, 1 = 失败
 *            (协议原文如此, 两端都必须按协议来, 不要"顺手改成 1=成功")。
 */
static void SaveKeyParamsHandler(const SerialInfo *pInfo)
{
	KeyParams sParams;
	uint8_t u8Result = 1;	// 默认失败: 解包失败或写 Flash 失败都回 1

	if (KeyParamsUnpack(pInfo->u8KeyParams, &sParams) != false)
	{
		MotorControlStop();
		BinControlStop();
		LightControlStop(LIGHT_INDEX_ALL);

		if (SaveKeyParams(&sParams) != false)
		{
			u8Result = 0;
		}
	}

	SendSerialRespond(RESPOND_SAVE_KEY_PARAMS, &u8Result);
}


/**
 * @brief  获取固件版本, 回 0x1A + 3 字节(主/次/修订)
 * @note   版本号只在 Version.h 里定义一次(当前 0.1.0), 这里只做搬运 ——
 *         改版本不要在这里写字面量, 否则和 Version.h 会两处不一致。
 *         上位机连接成功后读一次, 不轮询。
 */
static void GetFirmwareVersionHandler(void)
{
	uint8_t au8Version[3];

	au8Version[0] = (uint8_t)FW_VERSION_MAJOR;
	au8Version[1] = (uint8_t)FW_VERSION_MINOR;
	au8Version[2] = (uint8_t)FW_VERSION_PATCH;

	SendSerialRespond(RESPOND_GET_FW_VERSION, au8Version);
}


/**
 * @brief  脱机参数保存包(0x51), 应答 0x52
 * @note   上位机按 52 字节/包拆成 6 包发来, 这里只负责把包交给
 *         OfflineControlParameters 攒起来; 收齐并校验通过后那边才写 Flash,
 *         所以应答语义是"这一包收下了 / 整包已落盘"两种都算成功(0)。
 *
 *         为什么第一包就停执行器: 擦页要 20~40ms, 期间 CPU 从 Flash 取指
 *         会停顿, 电机/料仓/光源的控制环会被打断。等到最后一包才停就晚了 ——
 *         那时电机可能正跑在任何一段中间。首包到达就停, 到真正写 Flash 时
 *         至少已经过了 5 个往返, 执行器早已静止。
 */
static void OfflineSaveHandler(const SerialInfo *pInfo)
{
	OfflinePktResult eResult;

	if (pInfo->u8OfflineIndex == 0u)
	{
		MotorControlStop();
		BinControlStop();
		LightControlStop(LIGHT_INDEX_ALL);
	}

	eResult = OfflineParamsOnSavePacket(pInfo->u8OfflineIndex, pInfo->u8OfflineData, pInfo->u8OfflineLen);

	/* 协议 0x52: 0 = 成功, 1 = 失败(注意与保存IP 的 1=成功 相反) */
	SendOfflineSaveRespond((eResult == OFFLINE_PKT_ERROR) ? 1u : 0u);
}


/**
 * @brief  脱机参数读取请求(0x53), 应答 0x54
 * @note   一次只读一包; 上位机按整包长度自己算需要读几包(当前 6 包)。
 *         索引越界回失败 —— 这是 0x54 "读取失败"唯一会出现的场合:
 *         RAM 副本永远是一份完整整包(Flash 无效时是内置默认值)。
 */
static void OfflineReadHandler(const SerialInfo *pInfo)
{
	uint8_t au8Data[OFFLINE_PARAMS_PKT_PAYLOAD];
	const uint8_t u8Len = OfflineParamsGetPacket(pInfo->u8OfflineIndex, au8Data, (uint8_t)sizeof(au8Data));

	if (u8Len == 0u)
	{
		SendOfflineReadRespond(1u, pInfo->u8OfflineIndex, NULL, 0u);
		return;
	}

	SendOfflineReadRespond(0u, pInfo->u8OfflineIndex, au8Data, u8Len);
}


/* ==================== 脱机执行指令(2026-11-29 三十次, 协议第 11/12/13 节) ====================
 *
 * 与联机 0x03/0x07/0x0B 的唯一区别: 帧里只有 索引 + 时间 + 无限标志,
 * 电压 / 频率 / 角度 / 调节系数 / 光源亮度全部从 Flash 参数里取(0x51 存进去的那份)。
 * 现场用途: 设备出厂后由客户上位机接管, 它只知道"往上走 2 秒", 不知道电压频率。
 *
 * 为什么不能复用 MotorMotionHandler: 那个直接从 pInfo 读电压频率, 脱机帧里
 * 根本没有这两个字段(SerialInfo 里是 0), 复用会把电机按 0Hz 驱动 —— 而
 * PrepareMotion 里 u16PWMCount = 1/f/62.5us 在 f=0 时是除零。
 */

// 停止 + 指定应答命令字。MotorControlStop 会同步调 CbMotionStopFinish,
// 回调里取走并复位; 返回后再兜底复位一次, 防止回调没跑到时标志残留。
static void StopMotionWithRespond(const uint8_t u8Cmd)
{
	s_u8MotionStopCmd = u8Cmd;
	MotorControlStop();
	s_u8MotionStopCmd = 0x06;
}


static void StopBinWithRespond(const uint8_t u8Cmd)
{
	s_u8BinStopCmd = u8Cmd;
	BinControlStop();
	s_u8BinStopCmd = 0x0A;
}


/**
 * @brief 脱机运动(0x31): 索引 1~9, 参数从 Flash 补, 时间取帧里的
 * @note  索引越界时不入队(全 0 参数会除零), 但仍回 0x32 —— 否则客户上位机
 *        "发一条等一条"的节奏会永久卡在这一条上。回完成帧的代价是"这一条
 *        动作没执行但流程继续", 比整条流程卡死好排查。
 */
static void OfflineMotionHandler(const SerialInfo *pInfo)
{
	OfflineMotionParam sOffline;
	MotorMotionParams sParams;

	memset(&sParams, 0, sizeof(sParams));

	if (OfflineParamsGetMotion(pInfo->u8MotionIndex, &sOffline) == false)
	{
		SendMotionFinishRespond(0x32, pInfo->u8MotionIndex);
		return;
	}

	sParams.eMotionIndex   = (MotionIndex)pInfo->u8MotionIndex;
	sParams.fVoltage       = sOffline.fVoltage;
	sParams.fFrequency     = sOffline.fFrequency;
	sParams.fTimeUse       = pInfo->fMotionTimeUse;		// 帧里的时间覆盖 Flash 里的默认时长
	sParams.s16AngleOffset = sOffline.s16AngleOffset;
	sParams.s8ModifyCoeff  = sOffline.s8ModifyCoeff;
	sParams.u8InfiniteTime = pInfo->u8InfiniteTime;

	// 先登记命令字再入队: 队列深度 1 时, 这条动作完成时就是它生效
	s_u8MotionFinishCmd = 0x32;
	SendMotorInfo(&sParams);
}


/**
 * @brief 脱机料仓(0x35): 索引固定 1, 参数从 Flash 补, 时间取帧里的
 */
static void OfflineBinMotionHandler(const SerialInfo *pInfo)
{
	OfflineMotionParam sOffline;
	BinMotionParams sParams;

	memset(&sParams, 0, sizeof(sParams));

	if (OfflineParamsGetBin(&sOffline) == false)
	{
		// 当前实现永远返回 true(料仓段一定存在), 保留分支是为了将来加校验时
		// 不会静默入队一条 0 参数 —— 0 频率在 BinControl 里同样是除零
		SendBinMotionFinishRespond(0x36, 0x01);
		return;
	}

	sParams.fVoltage       = sOffline.fVoltage;
	sParams.fFrequency     = sOffline.fFrequency;
	sParams.fTimeUse       = pInfo->fMotionTimeUse;
	sParams.u8InfiniteTime = pInfo->u8InfiniteTime;

	s_u8BinFinishCmd = 0x36;
	SendBinInfo(&sParams);
}


/**
 * @brief 脱机开光源(0x39): 索引 1~4, 亮度从 Flash 补, 保持时间取帧里的
 */
static void OfflineLightOnHandler(const SerialInfo *pInfo)
{
	LightParams sParams;
	uint8_t u8Brightness = 0u;

	if (OfflineParamsGetLightBrightness(pInfo->u8LightIndex, &u8Brightness) == false)
	{
		// 索引越界: 与开灯正常路径一样回一帧(亮度 0 = 不点亮), 不点亮硬件
		SendLightOnRespond(0x3A, pInfo->u8LightIndex);
		return;
	}

	sParams.u8Index      = pInfo->u8LightIndex;
	sParams.u8Brightness = u8Brightness;
	// "无限"折叠成保持时间 0(常亮), 与联机 LightOnHandler 的规则一致
	sParams.u32KeepTime  = pInfo->u8InfiniteTime ? 0u : pInfo->u32LightKeepTime;

	s_u8LightOnCmd = 0x3A;
	SendLightInfo(&sParams);
}


/**
 * @brief 关光源 + 指定应答命令字(0x0E 联机 / 0x3C 脱机)
 * @note  联机关灯也必须走这里: 不走的话 s_bLightOffByCmd 为 false, 回调会去查
 *        "这盏灯是谁开的" —— 客户上位机开的灯被联机指令关掉时会回 0x3C,
 *        联机上位机等 0x0E 会以为没关成功。
 */
static void LightOffWithRespond(const uint8_t u8Index, const uint8_t u8Cmd)
{
	s_bLightOffByCmd   = true;
	s_u8LightOffCmdArg = u8Cmd;

	LightControlStop(u8Index);

	s_bLightOffByCmd   = false;
	s_u8LightOffCmdArg = 0x0E;
}


void SerialRecvInfoHandle(void)
{
	static SerialInfo sSerialInfo;
	
	// 获取串口消息
	if (GetSerialInfo(&sSerialInfo))
	{
		switch (sSerialInfo.eInfo)
		{
			case INFO_HEART:
				SetNormal(true);
				// 心跳喂狗: 仅在收到心跳时才认为"连接正常"
				LinkStateOnHeartBeat();
				// 发送心跳给上位机
				HeartBeatHandler();
				break;
			
			case INFO_MOTION:
				MotorMotionHandler(&sSerialInfo);
				break;
			
			case INFO_STOP_MOTION:
				MotorControlStop();
				break;

			case INFO_BIN_MOTION:
				BinMotionHandler(&sSerialInfo);
				break;

			case INFO_STOP_BIN_MOTION:
				BinControlStop();
				break;

			case INFO_LIGHT_ON:
				LightOnHandler(&sSerialInfo);
				break;

			case INFO_LIGHT_OFF:
				// u8LightIndex = 0 关闭全部; 1/2/3/4 只关 A/B/C/D
				// 联机关灯固定回 0x0E(脱机 0x3B 才回 0x3C)
				LightOffWithRespond(sSerialInfo.u8LightIndex, 0x0E);
				break;

			case INFO_SAVE_IP:
				SaveIpHandler(&sSerialInfo);
				break;

			case INFO_GET_IP:
				GetIpHandler();
				break;

			case INFO_GET_VOLTAGE:
				GetVoltageHandler();
				break;

			case INFO_GET_KEY_PARAMS:
				GetKeyParamsHandler();
				break;

			case INFO_SAVE_KEY_PARAMS:
				SaveKeyParamsHandler(&sSerialInfo);
				break;

			case INFO_GET_FW_VERSION:
				GetFirmwareVersionHandler();
				break;

			case INFO_OFFLINE_SAVE:
				OfflineSaveHandler(&sSerialInfo);
				break;

			case INFO_OFFLINE_READ:
				OfflineReadHandler(&sSerialInfo);
				break;

			// ---- 脱机执行(协议第 11/12/13 节): 参数取 Flash, 时间取帧 ----
			case INFO_OFFLINE_MOTION:
				OfflineMotionHandler(&sSerialInfo);
				break;

			case INFO_OFFLINE_STOP_MOTION:
				StopMotionWithRespond(0x34);
				break;

			case INFO_OFFLINE_BIN_MOTION:
				OfflineBinMotionHandler(&sSerialInfo);
				break;

			case INFO_OFFLINE_STOP_BIN:
				StopBinWithRespond(0x38);
				break;

			case INFO_OFFLINE_LIGHT_ON:
				OfflineLightOnHandler(&sSerialInfo);
				break;

			case INFO_OFFLINE_LIGHT_OFF:
				LightOffWithRespond(sSerialInfo.u8LightIndex, 0x3C);
				break;

			default:
				break;
		}
	}
}


// 网络帧泵: 把 TCP 收到的完整帧送进与串口相同的 SerialInfo 解析队列,
// 后续分发完全复用 SerialRecvInfoHandle, 网络与串口指令行为一致
static void NetworkRecvInfoHandle(void)
{
	uint8_t u8Frame[NETWORK_FRAME_DATA_LEN];
	uint8_t u8Len;

	// 帧校验(帧头/帧尾/校验和)已在 Network.c 提取时完成, 这里只管搬运
	while (NetworkGetFrame(u8Frame, &u8Len))
	{
		SerialHandleNetworkFrame(u8Frame, u8Len);
	}
}


// 网络初始化重试: 初始化失败时按固定间隔重试, 成功后不再进入
// 场景: 上电时 W5500 未上电完成/网线未插/晶振未起振等导致首次复位校验失败
static void NetworkRetryHandle(void)
{
	static uint32_t s_u32RetryTimer;

	// 已初始化成功, 无需重试
	if (g_bNetworkInitSuccess)
	{
		return;
	}

	if (GetTimerTickDelta(s_u32RetryTimer, GetCurTimerCount()) < NETWORK_RETRY_INTERVAL_MS)
	{
		return;
	}
	ResetTimerCount(&s_u32RetryTimer);

	// NetworkInit 内部会清空全部状态, 重复调用安全
	g_bNetworkInitSuccess = NetworkInit(&g_sNetworkHwCfg);
}


void FlexControlInit(void)
{
	StatusLedInit();

	// 先读 Flash 参数: NetworkInit 要用里面保存的 IP
	SaveParamsInit();

	// 相位参数也在这里读一次: 上位机连上之前电机就可能收到运动指令,
	// 不能等到第一条 0x15 才填 g_sKeyParams(未填时是 BSS 清零的全 0 相位)。
	// 只读 Flash 不写, 失败也只是回默认值, 不影响启动流程。
	GetKeyParams();

	// 脱机控制参数同理: 上电就读一次, 让 0x53 第一条读取就有东西可回。
	// Flash 无效(从未保存)时内部铺的是与 DefaultConfig.ini 一致的默认值。
	GetOfflineControlParams();

	SerialHandleInit();
	LinkStateInit();
	MotionControlInit();
	BinControlInit();
	LightControlInit();
	PowerMonitorInit();

	// 首次初始化网络, 失败不阻塞其余模块, 由 NetworkRetryHandle 定期重试
	g_bNetworkInitSuccess = NetworkInit(&g_sNetworkHwCfg);
}


void FlexControlHandle(void)
{
	// 网络初始化重试: 成功后本周期即开始收发
	NetworkRetryHandle();

	// 网络帧先入解析队列, 与串口帧汇合后统一分发
	// 未初始化成功时内部只做计时, 不访问 W5500, 不占用 SPI 总线
	if (g_bNetworkInitSuccess)
	{
		NetworkHandle();
		NetworkRecvInfoHandle();
	}

	SerialRecvInfoHandle();
	SerialDataHandle();

	// 链路状态机: 等待连接 -> 已连接 -> 心跳超时(停执行器并复位)
	// 放在接收处理之后, 保证本轮收到的心跳已经喂过计时器
	LinkStateHandle();

	MotorControl();
	BinControl();
	LightControl();

	// 电源电压采样: 状态机式启动/轮询, 每轮至多推进一步, 不阻塞
	PowerMonitorHandle();

	// 运行/通信/执行灯均在主循环刷新, 不新增中断。
	StatusLedHandle();

	// 保存 IP 成功后的延时复位: 等应答帧真的发出去再重启,
	// 否则上位机只会看到"保存无应答"。复位后 W5500 重新初始化, 新 IP 生效。
	if (g_u8RebootPending != 0u)
	{
		if (GetTimerTickDelta(g_u32RebootTimer, GetCurTimerCount()) >= SAVE_IP_REBOOT_DELAY_MS)
		{
			NVIC_SystemReset();
		}
	}
}



