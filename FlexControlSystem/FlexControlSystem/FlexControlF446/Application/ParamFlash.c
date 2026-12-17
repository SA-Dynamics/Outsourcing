/**
 * @file    ParamFlash.c
 * @brief   F446 掉电参数统一 Flash 存储实现
 * @note    只做三件事: 备份其它槽位 -> 擦除扇区3 -> 回写其它槽位并写入目标槽位。
 *          回读比较/校验和仍由各参数模块自己做, 这里不关心数据格式。
 */
#include "ParamFlash.h"
#include "KeyParameters.h"
#include "SaveParams.h"
#include "OfflineControlParameters.h"
#include <string.h>

/* 三个槽位的起始地址与最大数据长度(长度均来自各模块的落盘结构体大小) */
static const uint32_t s_au32SlotAddr[3] =
{
	PARAM_FLASH_KEY_ADDR,
	PARAM_FLASH_IP_ADDR,
	PARAM_FLASH_OFFLINE_ADDR,
};

static const uint16_t s_au16SlotMaxLen[3] =
{
	(uint16_t)sizeof(KeyParamsFlash_t),
	(uint16_t)sizeof(SaveParams_t),
	(uint16_t)OFFLINE_PARAMS_TOTAL_LEN,
};

/* 备份另外两个槽位用的 RAM 缓冲(F446RE 有 128KB RAM, 2KB 占用很小) */
static uint8_t s_au8SlotBackup[2][PARAM_FLASH_SLOT_SIZE];

/* 长度向上取偶(半字编程) */
static uint16_t ParamFlashRoundEven(const uint16_t u16Len)
{
	return (uint16_t)((u16Len + 1u) & ~1u);
}

/**
 * @brief  从 pSrc 按半字编程写入 u32Addr
 * @note   0xFFFF 半字跳过不写(擦除后本来就是 0xFF, 没必要重复编程)
 */
static bool ParamFlashProgram(const uint32_t u32Addr, const uint8_t *pSrc, const uint16_t u16Len)
{
	uint16_t i;
	uint16_t u16Value;
	uint32_t u32Dst = u32Addr;

	for (i = 0u; i < (uint16_t)(u16Len / 2u); i++)
	{
		u16Value = (uint16_t)((uint16_t)pSrc[2u * i] | ((uint16_t)pSrc[2u * i + 1u] << 8));

		if (u16Value != 0xFFFFu)
		{
			if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD, u32Dst, u16Value) != HAL_OK)
			{
				return false;
			}
		}

		u32Dst += 2u;
	}

	return true;
}

bool ParamFlashWrite(uint32_t u32Slot, const uint8_t *pData, uint16_t u16Len)
{
	FLASH_EraseInitTypeDef sErase = {0};
	uint32_t u32SectorError = 0;
	uint8_t u8BackupNum = 0u;
	uint8_t u8BackupIdx = 0u;
	uint32_t s;
	bool bResult = false;

	if ((u32Slot >= 3u) || (pData == NULL) || (u16Len == 0u) ||
		(u16Len > s_au16SlotMaxLen[u32Slot]) || ((u16Len & 1u) != 0u))
	{
		return false;
	}

	/* 1. 擦除前先备份另外两个槽位的原始内容 */
	for (s = 0u; s < 3u; s++)
	{
		if (s == u32Slot)
		{
			continue;
		}

		memcpy(s_au8SlotBackup[u8BackupNum], (const void *)s_au32SlotAddr[s],
			   ParamFlashRoundEven(s_au16SlotMaxLen[s]));
		u8BackupNum++;
	}

	HAL_FLASH_Unlock();

	/* 先清掉可能残留的错误标志, 否则擦除会直接返回 HAL_ERROR
	 * (F4 的错误标志与 F1 不同: 没有 FLASH_FLAG_PGERR, 多了 OPERR/PGAERR/PGPERR/PGSERR) */
	__HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
						   FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

	/* 2. 擦除整个扇区3 */
	sErase.TypeErase    = FLASH_TYPEERASE_SECTORS;
	sErase.Sector       = PARAM_FLASH_SECTOR;
	sErase.NbSectors    = 1u;
	sErase.VoltageRange = FLASH_VOLTAGE_RANGE_3;	/* 2.7~3.6V, x32 并行度, 擦除最快 */

	if (HAL_FLASHEx_Erase(&sErase, &u32SectorError) == HAL_OK)
	{
		/* 3. 把另外两个槽位原样写回 */
		bResult = true;
		for (s = 0u; (s < 3u) && bResult; s++)
		{
			if (s == u32Slot)
			{
				continue;
			}

			bResult = ParamFlashProgram(s_au32SlotAddr[s], s_au8SlotBackup[u8BackupIdx],
										ParamFlashRoundEven(s_au16SlotMaxLen[s]));
			u8BackupIdx++;
		}

		/* 4. 写入目标槽位 */
		if (bResult)
		{
			bResult = ParamFlashProgram(s_au32SlotAddr[u32Slot], pData, u16Len);
		}
	}

	HAL_FLASH_Lock();

	return bResult;
}
