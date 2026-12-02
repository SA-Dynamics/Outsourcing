/**
 * @file    OfflineControlParameters.c
 * @brief   脱机控制参数的 Flash 读写与拆包实现
 * @note    Flash 写入流程与 KeyParameters.c / SaveParams.c 一致:
 *          解锁 -> 清标志 -> 擦页 -> 逐半字编程 -> 上锁 -> 回读比较。
 *
 *          两个和它们不同的地方:
 *          1) 数据是**变长整包**(274 字节), 由上位机拆成 6 包逐条发来,
 *             这里先把包攒在 RAM, 收齐并校验通过才写一次 Flash;
 *          2) 本模块**不解释参数含义** —— 参数体的字段布局由上位机定义,
 *             这里只保证字节原样进出。上位机改布局只需同步版本号,
 *             固件这边一行都不用动。
 */
#include "OfflineControlParameters.h"
#include <string.h>

/* ============================ 参数体分段偏移 ================================
 * 只用来铺默认值; 读取/保存走的是整包 memcpy, 与这些偏移无关。
 * 上位机侧同样一份定义在 controlpanel.cpp 的匿名命名空间里(注释互相对照)。
 */
#define OFF_MOTION          0u      /* 9 组 x 15B = 135 */
#define OFF_BIN             135u    /* 1 组 x 15B */
#define OFF_LIGHT           150u    /* 4 路 x 4B  = 16  */
#define OFF_GATHER          166u    /* 3 个 f32    = 12 */
#define OFF_MODIFY          178u    /* 2 个 i8     = 2  */
#define OFF_GROUP1          180u    /* 8 步 x 5B   = 40 */
#define OFF_GROUP2          220u    /* 8 步 x 5B   = 40 */

#define MOTION_STRIDE       15u
#define GROUP_STEP_STRIDE   5u

/* ============================ 内部状态 ====================================== */

/* 整包 RAM 副本: 上电由 GetOfflineControlParams 填, 保存成功后就地更新 */
static uint8_t s_au8Block[OFFLINE_PARAMS_TOTAL_LEN];

/* 当前副本是否来自 Flash(false = 内置默认值) */
static bool s_bFromFlash = false;

/* 攒包状态 */
static bool     s_bAssembleActive = false;   /* 正在收一次保存 */
static uint16_t s_u16RecvLen      = 0u;      /* 已收到的整包字节数 */
static uint16_t s_u16TotalLen     = 0u;      /* 整包长度(首包头部带下来的) */
static uint8_t  s_u8NextIndex     = 1u;      /* 期望的下一个包索引 */

/*
 * Flash 半字编程的暂存区。
 * 必须是 uint16_t 数组而不是 uint8_t: 后面要按半字取数, 数组首地址必须 2 字节
 * 对齐, 否则 HAL_FLASH_Program 会按非对齐地址取数。
 * 也必须是 static: 274 字节 + 栈上其它局部变量, 1KB 的栈放不下。
 */
static uint16_t s_au16Staging[(OFFLINE_PARAMS_TOTAL_LEN + 2u + 1u) / 2u];

/* ============================ 字节打包(大端) ================================ */

static void PutU16(uint8_t *pDst, const uint16_t u16Value)
{
	pDst[0] = (uint8_t)((u16Value >> 8) & 0xFFu);
	pDst[1] = (uint8_t)(u16Value & 0xFFu);
}


static void PutI16(uint8_t *pDst, const int16_t s16Value)
{
	PutU16(pDst, (uint16_t)s16Value);
}


static void PutF32(uint8_t *pDst, const float fValue)
{
	uint32_t u32Bits = 0;

	memcpy(&u32Bits, &fValue, sizeof(u32Bits));

	pDst[0] = (uint8_t)((u32Bits >> 24) & 0xFFu);
	pDst[1] = (uint8_t)((u32Bits >> 16) & 0xFFu);
	pDst[2] = (uint8_t)((u32Bits >> 8) & 0xFFu);
	pDst[3] = (uint8_t)(u32Bits & 0xFFu);
}


static uint16_t GetU16(const uint8_t *pSrc)
{
	return (uint16_t)(((uint16_t)pSrc[0] << 8) | (uint16_t)pSrc[1]);
}


static int16_t GetI16(const uint8_t *pSrc)
{
	return (int16_t)GetU16(pSrc);
}


/* 从整包里按 IEEE754 大端取 float(与 PutF32 互为逆运算) */
static float GetF32(const uint8_t *pSrc)
{
	const uint32_t u32Bits = ((uint32_t)pSrc[0] << 24) | ((uint32_t)pSrc[1] << 16) |
							 ((uint32_t)pSrc[2] << 8) | (uint32_t)pSrc[3];
	float fValue = 0.0f;

	memcpy(&fValue, &u32Bits, sizeof(fValue));

	return fValue;
}


/* 校验和: 整包从头累加到校验字段之前, 取低 16 位 */
static uint16_t OfflineParamsCalcSum(const uint8_t *pData, const uint16_t u16Len)
{
	const uint8_t *pByte = pData;
	uint16_t u16Sum = 0u;
	uint16_t i;

	for (i = 0u; i < u16Len; i++)
	{
		u16Sum = (uint16_t)(u16Sum + pByte[i]);
	}

	return u16Sum;
}


/* ============================ 默认值 ========================================
 * 与上位机 FlexControl/DefaultConfig.ini 的出厂值完全一致。
 * 时间戳保持全 0: 上位机收到后据此提示"默认参数(下位机从未保存过)"。
 */
static void PutMotion(uint8_t *pBody, const uint16_t u16Offset,
					  const float fVoltage, const float fFrequency, const float fTimeUse,
					  const int16_t s16Angle, const uint8_t u8Keep)
{
	PutF32(&pBody[u16Offset],      fVoltage);
	PutF32(&pBody[u16Offset + 4u], fFrequency);
	PutF32(&pBody[u16Offset + 8u], fTimeUse);
	PutI16(&pBody[u16Offset + 12u], s16Angle);
	pBody[u16Offset + 14u] = u8Keep;
}


static void PutLight(uint8_t *pBody, const uint16_t u16Offset,
					 const uint8_t u8Brightness, const uint16_t u16Time, const uint8_t u8Keep)
{
	pBody[u16Offset] = u8Brightness;
	PutU16(&pBody[u16Offset + 1u], u16Time);
	pBody[u16Offset + 3u] = u8Keep;
}


static void PutGroupStep(uint8_t *pBody, const uint16_t u16Offset,
						 const int8_t s8Motion, const float fTimeUse)
{
	pBody[u16Offset] = (uint8_t)s8Motion;
	PutF32(&pBody[u16Offset + 1u], fTimeUse);
}


static void OfflineParamsLoadDefault(void)
{
	uint8_t *pBody;
	uint8_t i;

	memset(s_au8Block, 0, sizeof(s_au8Block));

	s_au8Block[0] = OFFLINE_PARAMS_MAGIC0;
	s_au8Block[1] = OFFLINE_PARAMS_MAGIC1;
	s_au8Block[2] = OFFLINE_PARAMS_VERSION;
	PutU16(&s_au8Block[3], (uint16_t)OFFLINE_PARAMS_TOTAL_LEN);
	/* [5..11] 时间戳保持 0 = 从未保存过 */

	pBody = &s_au8Block[OFFLINE_PARAMS_HEAD_LEN];

	/* 9 组运动: 电压 / 频率 / 时间 / 角度 / 保持 —— 取自 DefaultConfig.ini */
	PutMotion(pBody, OFF_MOTION + 0u * MOTION_STRIDE, 23.0f, 69.2f, 3.0f,   0, 0);   /* 上       */
	PutMotion(pBody, OFF_MOTION + 1u * MOTION_STRIDE, 23.0f, 69.6f, 3.0f,   0, 0);   /* 下       */
	PutMotion(pBody, OFF_MOTION + 2u * MOTION_STRIDE, 23.0f, 64.4f, 2.0f,   0, 0);   /* 左       */
	PutMotion(pBody, OFF_MOTION + 3u * MOTION_STRIDE, 23.0f, 65.9f, 2.0f,   0, 0);   /* 右       */
	PutMotion(pBody, OFF_MOTION + 4u * MOTION_STRIDE, 17.0f, 31.0f, 4.0f,  16, 0);   /* 聚拢     */
	PutMotion(pBody, OFF_MOTION + 5u * MOTION_STRIDE, 18.3f, 40.4f, 2.0f,   0, 0);   /* 水平居中 */
	PutMotion(pBody, OFF_MOTION + 6u * MOTION_STRIDE, 22.0f, 45.0f, 2.0f,   0, 0);   /* 垂直居中 */
	PutMotion(pBody, OFF_MOTION + 7u * MOTION_STRIDE,  8.0f, 50.2f, 0.3f,   0, 0);   /* 分散     */
	PutMotion(pBody, OFF_MOTION + 8u * MOTION_STRIDE, 16.0f, 36.0f, 1.5f,  16, 0);   /* 翻面     */

	/* 料仓: 角度字段不用, 保持 0 让字节布局与运动组一致 */
	PutMotion(pBody, OFF_BIN, 20.0f, 54.0f, 2.0f, 0, 0);

	/* 光源 A~D: 亮度 50%, 2s, 不保持 */
	for (i = 0u; i < 4u; i++)
	{
		PutLight(pBody, (uint16_t)(OFF_LIGHT + (uint16_t)i * 4u), 50u, 2u, 0u);
	}

	/* 聚拢序列: 水平段 0.8s / 垂直段 0.8s / 间隔 0.1s */
	PutF32(&pBody[OFF_GATHER],      0.8f);
	PutF32(&pBody[OFF_GATHER + 4u], 0.8f);
	PutF32(&pBody[OFF_GATHER + 8u], 0.1f);

	/* 位置修正: 水平 -2 / 垂直 -1 */
	pBody[OFF_MODIFY]      = (uint8_t)(int8_t)(-2);
	pBody[OFF_MODIFY + 1u] = (uint8_t)(int8_t)(-1);

	/* 组合运动 G1: 垂直居中1.5s / 水平居中1.5s / 分散0.6s / 停1.5s /
	 *              分散0.2s / 停0.5s / 左0.5s / 右0.5s
	 * (动作类型编号见上位机 MotionIndex: 0上 1下 2左 3右 4聚拢 5水平居中
	 *  6垂直居中 7分散 8翻面, -1 = "停止"标记) */
	PutGroupStep(pBody, OFF_GROUP1 + 0u * GROUP_STEP_STRIDE,  6, 1.5f);
	PutGroupStep(pBody, OFF_GROUP1 + 1u * GROUP_STEP_STRIDE,  5, 1.5f);
	PutGroupStep(pBody, OFF_GROUP1 + 2u * GROUP_STEP_STRIDE,  7, 0.6f);
	PutGroupStep(pBody, OFF_GROUP1 + 3u * GROUP_STEP_STRIDE, -1, 1.5f);
	PutGroupStep(pBody, OFF_GROUP1 + 4u * GROUP_STEP_STRIDE,  7, 0.2f);
	PutGroupStep(pBody, OFF_GROUP1 + 5u * GROUP_STEP_STRIDE, -1, 0.5f);
	PutGroupStep(pBody, OFF_GROUP1 + 6u * GROUP_STEP_STRIDE,  2, 0.5f);
	PutGroupStep(pBody, OFF_GROUP1 + 7u * GROUP_STEP_STRIDE,  3, 0.5f);

	/* 组合运动 G2: 上/下/左/右/停 各 0.5s, 后三步不使用但保留动作类型 */
	PutGroupStep(pBody, OFF_GROUP2 + 0u * GROUP_STEP_STRIDE,  0, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 1u * GROUP_STEP_STRIDE,  1, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 2u * GROUP_STEP_STRIDE,  2, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 3u * GROUP_STEP_STRIDE,  3, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 4u * GROUP_STEP_STRIDE, -1, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 5u * GROUP_STEP_STRIDE,  0, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 6u * GROUP_STEP_STRIDE,  0, 0.5f);
	PutGroupStep(pBody, OFF_GROUP2 + 7u * GROUP_STEP_STRIDE,  0, 0.5f);

	PutU16(&s_au8Block[OFFLINE_PARAMS_TOTAL_LEN - 2u],
		   OfflineParamsCalcSum(s_au8Block, (uint16_t)(OFFLINE_PARAMS_TOTAL_LEN - 2u)));
}


/* ============================ Flash 写入 ==================================== */

static bool OfflineParamsWriteFlash(const uint8_t *pData, const uint16_t u16Len)
{
	FLASH_EraseInitTypeDef sErase = {0};
	uint32_t u32PageError = 0;
	uint8_t *pStage = (uint8_t *)s_au16Staging;
	const uint16_t *pSrc;
	uint32_t u32Addr;
	uint16_t u16HalfNum;
	uint16_t i;
	bool bResult = false;

	if ((pData == NULL) || (u16Len == 0u) || (u16Len > (uint16_t)OFFLINE_PARAMS_TOTAL_LEN))
	{
		return false;
	}

	/* 半字编程: 长度向上取偶, 多出来的一字节补 0(先清零再拷, 填充字节确定) */
	memset(pStage, 0, sizeof(s_au16Staging));
	memcpy(pStage, pData, u16Len);
	u16HalfNum = (uint16_t)((u16Len + 1u) / 2u);

	HAL_FLASH_Unlock();

	/* 先清掉可能残留的错误标志, 否则擦除会直接返回 HAL_ERROR */
	__HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_PGERR | FLASH_FLAG_WRPERR);

	sErase.TypeErase   = FLASH_TYPEERASE_PAGES;
	sErase.PageAddress = OFFLINE_PARAMS_FLASH_ADDR;
	sErase.NbPages     = 1u;

	if (HAL_FLASHEx_Erase(&sErase, &u32PageError) == HAL_OK)
	{
		pSrc = s_au16Staging;
		u32Addr = OFFLINE_PARAMS_FLASH_ADDR;

		for (i = 0u; i < u16HalfNum; i++)
		{
			if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, u32Addr, pSrc[i]) != HAL_OK)
			{
				break;
			}
			u32Addr += 2u;
		}

		/* 编程循环完整跑完才做回读校验: 少写一个半字也算失败 */
		if (i >= u16HalfNum)
		{
			bResult = (memcmp((const void *)OFFLINE_PARAMS_FLASH_ADDR, pStage,
							  (uint32_t)u16HalfNum * 2u) == 0);
		}
	}

	HAL_FLASH_Lock();

	return bResult;
}


/* ============================ 对外接口 ====================================== */

uint16_t OfflineParamsTotalLen(void)
{
	return (uint16_t)OFFLINE_PARAMS_TOTAL_LEN;
}


bool OfflineParamsIsFromFlash(void)
{
	return s_bFromFlash;
}


bool GetOfflineControlParams(void)
{
	const uint8_t *pFlash = (const uint8_t *)OFFLINE_PARAMS_FLASH_ADDR;
	uint16_t u16Len;

	/* 第一步: 无条件铺默认值。先给默认值再读 Flash, 这样即使 Flash 是擦除态、
	 * 版本不符、校验错, RAM 副本也永远是一份完整可用的整包。 */
	OfflineParamsLoadDefault();

	s_bFromFlash = false;
	s_bAssembleActive = false;

	/* 第二步: 三项检查(魔数 + 版本 + 长度)过一遍, 再按头部长度整包读出比对校验 */
	if ((pFlash[0] != OFFLINE_PARAMS_MAGIC0) ||
		(pFlash[1] != OFFLINE_PARAMS_MAGIC1) ||
		(pFlash[2] != OFFLINE_PARAMS_VERSION))
	{
		return false;
	}

	u16Len = GetU16(&pFlash[3]);

	if (u16Len != (uint16_t)OFFLINE_PARAMS_TOTAL_LEN)
	{
		return false;
	}

	memcpy(s_au8Block, pFlash, u16Len);

	if (OfflineParamsCalcSum(s_au8Block, (uint16_t)(u16Len - 2u)) !=
		GetU16(&s_au8Block[u16Len - 2u]))
	{
		return false;
	}

	s_bFromFlash = true;

	return true;
}


OfflinePktResult OfflineParamsOnSavePacket(const uint8_t u8Index, const uint8_t *pData, const uint8_t u8Len)
{
	uint16_t u16Offset;

	if ((pData == NULL) || (u8Len == 0u) || (u8Len > (uint8_t)OFFLINE_PARAMS_PKT_PAYLOAD))
	{
		return OFFLINE_PKT_ERROR;
	}

	if (u8Index == 0u)
	{
		/* 首包: 重置攒包状态, 从包头取整包长度。
		 * 包头三个校验项在这里就先挡一次 —— 上位机把版本写错了,
		 * 没必要再白收 5 包才报错。 */
		if (u8Len < (uint8_t)OFFLINE_PARAMS_HEAD_LEN)
		{
			return OFFLINE_PKT_ERROR;
		}

		if ((pData[0] != OFFLINE_PARAMS_MAGIC0) ||
			(pData[1] != OFFLINE_PARAMS_MAGIC1) ||
			(pData[2] != OFFLINE_PARAMS_VERSION) ||
			(GetU16(&pData[3]) != (uint16_t)OFFLINE_PARAMS_TOTAL_LEN))
		{
			s_bAssembleActive = false;
			return OFFLINE_PKT_ERROR;
		}

		s_bAssembleActive = true;
		s_u16TotalLen     = (uint16_t)OFFLINE_PARAMS_TOTAL_LEN;
		s_u16RecvLen      = 0u;
		/* nextIndex 不在这里写: 下面统一按 u8Index + 1 落定, 两处都写就会
		 * 首包被加两次 —— 那是 2026-12-02 现场"第 2 包必被拒"的根因。 */
	}
	else if ((!s_bAssembleActive) || (u8Index != s_u8NextIndex))
	{
		/* 乱序/重发/上一次没发完就开始新的一次: 一律判失败, 让上位机重来。
		 * 不"尽量收下"是刻意的 —— 缺一包的参数写进 Flash 比不写更危险。 */
		s_bAssembleActive = false;
		return OFFLINE_PKT_ERROR;
	}

	u16Offset = (uint16_t)u8Index * (uint16_t)OFFLINE_PARAMS_PKT_PAYLOAD;

	if (((uint32_t)u16Offset + (uint32_t)u8Len) > (uint32_t)s_u16TotalLen)
	{
		s_bAssembleActive = false;
		return OFFLINE_PKT_ERROR;
	}

	memcpy(&s_au8Block[u16Offset], pData, u8Len);

	s_u16RecvLen = (uint16_t)(u16Offset + u8Len);
	/* 期望的下一包索引 = 本包索引 + 1。用赋值而不是 ++ :
	 * 首包分支曾经自己写过 nextIndex, 再 ++ 就跳成了 2, 于是索引 1 的包
	 * 一进来就被判"包序错"(2026-12-02 现场, 表现为保存永远失败在第 2 包)。
	 * 赋值写法只有这一处决定 nextIndex, 不会再被特例分支污染。 */
	s_u8NextIndex = (uint8_t)(u8Index + 1u);

	if (s_u16RecvLen < s_u16TotalLen)
	{
		return OFFLINE_PKT_ACCEPTED;
	}

	/* 收齐: 整包校验 -> 写 Flash -> 回读比较 */
	s_bAssembleActive = false;

	if (OfflineParamsCalcSum(s_au8Block, (uint16_t)(s_u16TotalLen - 2u)) !=
		GetU16(&s_au8Block[s_u16TotalLen - 2u]))
	{
		return OFFLINE_PKT_ERROR;
	}

	if (!OfflineParamsWriteFlash(s_au8Block, s_u16TotalLen))
	{
		return OFFLINE_PKT_ERROR;
	}

	s_bFromFlash = true;

	return OFFLINE_PKT_COMPLETED;
}


uint8_t OfflineParamsGetPacket(const uint8_t u8Index, uint8_t *pDst, const uint8_t u8MaxLen)
{
	uint16_t u16Offset;
	uint16_t u16Remain;
	uint8_t u8Len;

	if (pDst == NULL)
	{
		return 0u;
	}

	u16Offset = (uint16_t)u8Index * (uint16_t)OFFLINE_PARAMS_PKT_PAYLOAD;

	if (u16Offset >= (uint16_t)OFFLINE_PARAMS_TOTAL_LEN)
	{
		return 0u;
	}

	u16Remain = (uint16_t)((uint16_t)OFFLINE_PARAMS_TOTAL_LEN - u16Offset);
	u8Len = (u16Remain > (uint16_t)OFFLINE_PARAMS_PKT_PAYLOAD)
			? (uint8_t)OFFLINE_PARAMS_PKT_PAYLOAD
			: (uint8_t)u16Remain;

	if (u8Len > u8MaxLen)
	{
		return 0u;
	}

	memcpy(pDst, &s_au8Block[u16Offset], u8Len);

	return u8Len;
}


/* ============================ 脱机执行取值 ==================================
 * 2026-11-29 三十次(协议第 11/12/13 节)。
 *
 * 这三条只读 s_au8Block 里已经验证过的那份副本 —— 无论它来自 Flash 还是
 * 内置默认值, 都是完整的 274 字节, 所以调用方(脱机指令处理)不需要先判断
 * "有没有保存过": 没保存过就按默认参数跑, 这正是文档要的行为。
 */

/* 整包运动段的第 i 组(0 基)距参数体起始的偏移 */
#define MOTION_OFFSET(i)    ((uint16_t)(OFFLINE_PARAMS_HEAD_LEN + OFF_MOTION + (uint16_t)(i) * MOTION_STRIDE))
/* 整包光源段的第 i 路(0 基)偏移, 每路 4 字节 = 亮度 1 + 时间 2 + 保持 1 */
#define LIGHT_OFFSET(i)     ((uint16_t)(OFFLINE_PARAMS_HEAD_LEN + OFF_LIGHT + (uint16_t)(i) * 4u))

/*
 * 夹取: Flash 里的内容不可全信 —— 可能来自用户把界面填成 0, 也可能是一份
 * 校验碰巧通过的坏包。执行层对下面几个值没有任何下限保护:
 *
 *   频率: PrepareMotion 里 u16PWMCount = 1/f/62.5us。
 *         f = 0 直接除零(inf 转 uint16 是未定义行为);
 *         f < 1 算出 >16000 的值, 会溢出 uint16 变成任意数。
 *         上位机界面的频率最小值就是 0, 所以 0 是真会被存进 Flash 的。
 *   电压: 上限由 PrepareMotion 自己夹(24V), 这里只补下界。
 *
 * 用 !(x >= 1.0f) 而不是 (x < 1.0f): NaN 与任何数比较都返回 false,
 * 前一种写法才能把 NaN 一起接住(坏包里的 0x7FC00000 就是 NaN)。
 */
static void ClampMotionParam(OfflineMotionParam *pParam)
{
	if (!(pParam->fFrequency >= 1.0f))
	{
		pParam->fFrequency = 1.0f;
	}

	if (pParam->fFrequency > 200.0f)
	{
		pParam->fFrequency = 200.0f;
	}

	if (!(pParam->fVoltage >= 0.0f))
	{
		pParam->fVoltage = 0.0f;
	}

	if (pParam->fVoltage > 24.0f)
	{
		pParam->fVoltage = 24.0f;
	}

	if (!(pParam->fTimeUse >= 0.0f))
	{
		pParam->fTimeUse = 0.0f;
	}
}



bool OfflineParamsGetMotion(const uint8_t u8Index, OfflineMotionParam *pOut)
{
	uint16_t u16Offset;

	if ((pOut == NULL) || (u8Index < 1u) || (u8Index > 9u))
	{
		return false;
	}

	u16Offset = MOTION_OFFSET((uint8_t)(u8Index - 1u));

	pOut->fVoltage       = GetF32(&s_au8Block[u16Offset]);
	pOut->fFrequency     = GetF32(&s_au8Block[u16Offset + 4u]);
	pOut->fTimeUse       = GetF32(&s_au8Block[u16Offset + 8u]);
	pOut->s16AngleOffset = GetI16(&s_au8Block[u16Offset + 12u]);

	/*
	 * 调节系数: 整包只有"水平修正/垂直修正"两个全局值(对应上位机两个滑块),
	 * 不是每动作一份。规则与上位机 ControlPanel::GetModifyCoeff 一致:
	 *   水平居中(6) -> 水平修正, 垂直居中(7) -> 垂直修正, 其余 0。
	 * 这里如果按"每个动作都取同一个值"实现, 上下左右也会被修正, 动作会整体偏。
	 */
	switch (u8Index)
	{
		case 6u:
			pOut->s8ModifyCoeff = (int8_t)s_au8Block[OFFLINE_PARAMS_HEAD_LEN + OFF_MODIFY];
			break;

		case 7u:
			pOut->s8ModifyCoeff = (int8_t)s_au8Block[OFFLINE_PARAMS_HEAD_LEN + OFF_MODIFY + 1u];
			break;

		default:
			pOut->s8ModifyCoeff = 0;
			break;
	}

	ClampMotionParam(pOut);

	return true;
}


bool OfflineParamsGetBin(OfflineMotionParam *pOut)
{
	if (pOut == NULL)
	{
		return false;
	}

	pOut->fVoltage       = GetF32(&s_au8Block[OFFLINE_PARAMS_HEAD_LEN + OFF_BIN]);
	pOut->fFrequency     = GetF32(&s_au8Block[OFFLINE_PARAMS_HEAD_LEN + OFF_BIN + 4u]);
	pOut->fTimeUse       = GetF32(&s_au8Block[OFFLINE_PARAMS_HEAD_LEN + OFF_BIN + 8u]);
	pOut->s16AngleOffset = 0;		/* 料仓没有角度概念, 整包里这一格恒 0 */
	pOut->s8ModifyCoeff  = 0;

	ClampMotionParam(pOut);

	return true;
}


bool OfflineParamsGetLightBrightness(const uint8_t u8Index, uint8_t *pu8Brightness)
{
	uint8_t u8Brightness;

	if ((pu8Brightness == NULL) || (u8Index < 1u) || (u8Index > 4u))
	{
		return false;
	}

	u8Brightness = s_au8Block[LIGHT_OFFSET((uint8_t)(u8Index - 1u))];

	/* 夹到 0~100: 坏包/擦除态不能让 PWM 跑到 255 */
	if (u8Brightness > 100u)
	{
		u8Brightness = 100u;
	}

	*pu8Brightness = u8Brightness;

	return true;
}
