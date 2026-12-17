/**
 * @file    KeyParameters.c
 * @brief   固件参数(相位超前 / 相位偏移)的 Flash 读写与协议打包实现
 * @note    Flash 写入交给 ParamFlash(扇区3 擦除 + 其它槽位保留 + 回写),
 *          本模块只负责组包与回读比较; 校验和为字节累加。
 */
#include "KeyParameters.h"
#include <stddef.h>
#include <string.h>

/* 校验和覆盖范围: 结构体起始到 u16CheckSum 之前的所有字节 */
#define KEY_PARAMS_CHECK_LEN        ((uint16_t)offsetof(KeyParamsFlash_t, u16CheckSum))

/* 参数 RAM 副本: 上电/获取时由 GetKeyParams 填充 */
KeyParams g_sKeyParams;
bool g_bKeyParamsFromFlash = false;

/* ============================ 内部函数 ====================================== */

/**
 * @brief 计算校验和: 结构体起始累加到 u16CheckSum 之前, 取低 16 位
 * @note  与 SaveParams 相同, 只防"擦除不干净/写入中断"这类粗错, 不防篡改
 */
static uint16_t KeyParamsCalcSum(const KeyParamsFlash_t *pData)
{
	const uint8_t *pByte = (const uint8_t *)pData;
	uint16_t u16Sum = 0;
	uint16_t i;

	for (i = 0; i < KEY_PARAMS_CHECK_LEN; i++)
	{
		u16Sum = (uint16_t)(u16Sum + pByte[i]);
	}

	return u16Sum;
}


/* ============================ 对外接口 ====================================== */

bool GetKeyParams(void)
{
	KeyParamsFlash_t sFlash;

	/*
	 * 第一步: 无条件铺默认值。
	 * 顺序很重要 —— 先给默认值再去读 Flash, 这样即使 Flash 是擦除态、
	 * 版本不符、校验错, 结构体里也永远是一组"能用"的值,
	 * 上位机拿到的不会是 0 相位(0 相位下电机会抖或不出力)。
	 */
	g_sKeyParams.fUpStartPhaseLeading      = 1.375f;
	g_sKeyParams.fUpPhaseOffset            = 0.4375f;
	g_sKeyParams.fDownStartPhaseLeading    = 1.375f;
	g_sKeyParams.fDownPhaseOffset          = 0.4375f;
	g_sKeyParams.fLeftStartPhaseLeading    = 1.0f;
	g_sKeyParams.fLeftPhaseOffset          = 0.25f;
	g_sKeyParams.fRightStartPhaseLeading   = 1.0f;
	g_sKeyParams.fRightPhaseOffset         = 0.25f;
	g_sKeyParams.fHGatherStartPhaseLeading = 1.375f;
	g_sKeyParams.fHGatherPhaseOffset       = 0.5f;
	g_sKeyParams.fVGatherStartPhaseLeading = 1.375f;
	g_sKeyParams.fVGatherPhaseOffset       = 0.5f;

	/* 铺完默认值先把标志置无效: 下面任何一步失败都保持这个状态 */
	g_bKeyParamsFromFlash = false;

	/* 第二步: 读 Flash, 三项检查(标识 + 版本 + 校验)全过才覆盖默认值 */
	memcpy(&sFlash, (const void *)KEY_PARAMS_FLASH_ADDR, sizeof(sFlash));

	if ((sFlash.u32Magic != KEY_PARAMS_MAGIC) ||
		(sFlash.u16Version != KEY_PARAMS_VERSION) ||
		(sFlash.u16CheckSum != KeyParamsCalcSum(&sFlash)))
	{
		return false;
	}

	memcpy(&g_sKeyParams, &sFlash.sParams, sizeof(g_sKeyParams));

	g_bKeyParamsFromFlash = true;

	return true;
}


bool SaveKeyParams(KeyParams *pData)
{
	KeyParamsFlash_t sNew;
	KeyParamsFlash_t sCheck;
	bool bResult = false;

	if (pData == NULL)
	{
		return false;
	}

	/* 组包: 整个结构体先清零(填充字节确定), 再填标识/版本/数据, 最后算校验 */
	memset(&sNew, 0, sizeof(sNew));
	sNew.u32Magic = KEY_PARAMS_MAGIC;
	sNew.u16Version = KEY_PARAMS_VERSION;
	memcpy(&sNew.sParams, pData, sizeof(sNew.sParams));
	sNew.u16CheckSum = KeyParamsCalcSum(&sNew);

	if (ParamFlashWrite(PARAM_FLASH_SLOT_KEY, (const uint8_t *)&sNew, (uint16_t)sizeof(sNew)))
	{
		memcpy(&sCheck, (const void *)KEY_PARAMS_FLASH_ADDR, sizeof(sCheck));

		if (memcmp(&sCheck, &sNew, sizeof(sNew)) == 0)
		{
			/* 回读一致才同步 RAM 副本, 保证"能读到的一定是存进去的" */
			memcpy(&g_sKeyParams, &sNew.sParams, sizeof(g_sKeyParams));
			bResult = true;
		}
	}

	return bResult;
}


/* 单精度浮点按 IEEE754 大端写入(上位机 GeneralProtocol 用同样的字节序) */
static void PutFloatBigEndian(uint8_t *pDst, float fValue)
{
	uint32_t u32Bits = 0;

	memcpy(&u32Bits, &fValue, sizeof(u32Bits));

	pDst[0] = (uint8_t)((u32Bits >> 24) & 0xFFu);
	pDst[1] = (uint8_t)((u32Bits >> 16) & 0xFFu);
	pDst[2] = (uint8_t)((u32Bits >> 8) & 0xFFu);
	pDst[3] = (uint8_t)(u32Bits & 0xFFu);
}


static float GetFloatBigEndian(const uint8_t *pSrc)
{
	uint32_t u32Bits;
	float fValue = 0.0f;

	u32Bits = ((uint32_t)pSrc[0] << 24) |
			  ((uint32_t)pSrc[1] << 16) |
			  ((uint32_t)pSrc[2] << 8) |
			   (uint32_t)pSrc[3];

	memcpy(&fValue, &u32Bits, sizeof(fValue));

	return fValue;
}


void KeyParamsPack(const KeyParams *pParams, uint8_t *pDst)
{
	if (pParams == NULL || pDst == NULL)
	{
		return;
	}

	PutFloatBigEndian(&pDst[0],  pParams->fUpStartPhaseLeading);
	PutFloatBigEndian(&pDst[4],  pParams->fUpPhaseOffset);
	PutFloatBigEndian(&pDst[8],  pParams->fDownStartPhaseLeading);
	PutFloatBigEndian(&pDst[12], pParams->fDownPhaseOffset);
	PutFloatBigEndian(&pDst[16], pParams->fLeftStartPhaseLeading);
	PutFloatBigEndian(&pDst[20], pParams->fLeftPhaseOffset);
	PutFloatBigEndian(&pDst[24], pParams->fRightStartPhaseLeading);
	PutFloatBigEndian(&pDst[28], pParams->fRightPhaseOffset);
	PutFloatBigEndian(&pDst[32], pParams->fHGatherStartPhaseLeading);
	PutFloatBigEndian(&pDst[36], pParams->fHGatherPhaseOffset);
	PutFloatBigEndian(&pDst[40], pParams->fVGatherStartPhaseLeading);
	PutFloatBigEndian(&pDst[44], pParams->fVGatherPhaseOffset);
}


bool KeyParamsUnpack(const uint8_t *pSrc, KeyParams *pParams)
{
	if (pSrc == NULL || pParams == NULL)
	{
		return false;
	}

	pParams->fUpStartPhaseLeading      = GetFloatBigEndian(&pSrc[0]);
	pParams->fUpPhaseOffset            = GetFloatBigEndian(&pSrc[4]);
	pParams->fDownStartPhaseLeading    = GetFloatBigEndian(&pSrc[8]);
	pParams->fDownPhaseOffset          = GetFloatBigEndian(&pSrc[12]);
	pParams->fLeftStartPhaseLeading    = GetFloatBigEndian(&pSrc[16]);
	pParams->fLeftPhaseOffset          = GetFloatBigEndian(&pSrc[20]);
	pParams->fRightStartPhaseLeading   = GetFloatBigEndian(&pSrc[24]);
	pParams->fRightPhaseOffset         = GetFloatBigEndian(&pSrc[28]);
	pParams->fHGatherStartPhaseLeading = GetFloatBigEndian(&pSrc[32]);
	pParams->fHGatherPhaseOffset       = GetFloatBigEndian(&pSrc[36]);
	pParams->fVGatherStartPhaseLeading = GetFloatBigEndian(&pSrc[40]);
	pParams->fVGatherPhaseOffset       = GetFloatBigEndian(&pSrc[44]);

	return true;
}
