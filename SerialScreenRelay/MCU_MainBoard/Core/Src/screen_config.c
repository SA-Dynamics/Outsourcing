#include "screen_config.h"
#include "screen_protocol.h"
#include "stm32f4xx_hal.h"

/*==============================================================================
 *  screen_config.c  ——  MCU 侧配置参数持久化（STM32F401RC 内部 Flash）
 *
 *  【Flash 布局 v2】
 *  扇区 5 起始地址 0x08020000（STM32F401xC 256KB 的最后 128KB 扇区）。
 *  写入 19 个 32 位字：
 *      word0     魔数 0x53435231 ("SCR1")
 *      word1     (版本<<16) | 项数(16)
 *      word2~17  16 项配置，每项 1 个 32 位字（波特率 115200 超过 16 位，必须 32 位存）
 *      word18    CRC16(低16) | (~CRC16)(高16)，范围 word0~word17 共 72 字节
 *
 *  【功耗/寿命】只有配置确实变化才擦写；屏侧因应答丢失重复发 C8 时，
 *  比较相同直接返回，不擦 Flash。
 *============================================================================*/

#define SCREEN_CFG_FLASH_ADDR       0x08020000UL
#define SCREEN_CFG_FLASH_SECTOR     FLASH_SECTOR_5
#define SCREEN_CFG_MAGIC            0x53435231UL
#define SCREEN_CFG_VERSION          2U
#define SCREEN_CFG_WORDS            19U
#define SCREEN_CFG_CRC_BYTES        72U     /* word0~word17 */


static uint8_t  s_bValid;
static uint32_t s_au32Saved[SCREEN_CFG_COUNT];


/*------------------------------------------------------------------------------
 *  读取 Flash 并校验
 *----------------------------------------------------------------------------*/
void ScreenConfigInit(void)
{
    uint32_t u32Word0;
    uint32_t u32Word1;
    uint32_t u32CrcWord;
    uint16_t u16Crc;
    uint16_t u16I;

    s_bValid = 0U;
    for (u16I = 0U; u16I < SCREEN_CFG_COUNT; u16I++)
    {
        s_au32Saved[u16I] = 0U;
    }

    u32Word0 = *(volatile uint32_t *)SCREEN_CFG_FLASH_ADDR;
    u32Word1 = *(volatile uint32_t *)(SCREEN_CFG_FLASH_ADDR + 4U);

    if (u32Word0 != SCREEN_CFG_MAGIC)
    {
        return;
    }
    if ((u32Word1 >> 16) != SCREEN_CFG_VERSION)
    {
        return;
    }
    if ((u32Word1 & 0xFFFFU) != SCREEN_CFG_COUNT)
    {
        return;
    }

    u16Crc = ScreenProtocolCrc16((const uint8_t *)SCREEN_CFG_FLASH_ADDR,
                                 SCREEN_CFG_CRC_BYTES);
    u32CrcWord = *(volatile uint32_t *)(SCREEN_CFG_FLASH_ADDR + 72U);
    if ((u32CrcWord & 0xFFFFU) != (uint32_t)u16Crc)
    {
        return;
    }
    if (((u32CrcWord >> 16) & 0xFFFFU) != (uint32_t)(uint16_t)(~u16Crc))
    {
        return;
    }

    for (u16I = 0U; u16I < SCREEN_CFG_COUNT; u16I++)
    {
        s_au32Saved[u16I] = *(volatile uint32_t *)(SCREEN_CFG_FLASH_ADDR + 8U + (uint32_t)u16I * 4U);
    }

    s_bValid = 1U;
}


uint8_t ScreenConfigIsValid(void)
{
    return s_bValid;
}


const uint32_t *ScreenConfigGetSaved(void)
{
    return s_au32Saved;
}


/*------------------------------------------------------------------------------
 *  与已保存值比较；仅不同时才擦写
 *----------------------------------------------------------------------------*/
uint8_t ScreenConfigSaveIfChanged(const uint32_t *pCfg)
{
    uint32_t au32Buf[SCREEN_CFG_WORDS];
    FLASH_EraseInitTypeDef erase;
    uint32_t u32SectorErr;
    uint16_t u16Crc;
    uint16_t u16I;
    uint8_t  bSame;
    uint8_t  bOk;
    HAL_StatusTypeDef st;

    if (pCfg == 0)
    {
        return 0U;
    }

    /* ---- 1. 比较：相同直接返回成功，不擦写 ---- */
    bSame = s_bValid;
    if (bSame)
    {
        for (u16I = 0U; u16I < SCREEN_CFG_COUNT; u16I++)
        {
            if (s_au32Saved[u16I] != pCfg[u16I])
            {
                bSame = 0U;
                break;
            }
        }
    }
    if (bSame != 0U)
    {
        return 1U;
    }

    /* ---- 2. 组包 ---- */
    au32Buf[0] = SCREEN_CFG_MAGIC;
    au32Buf[1] = ((uint32_t)SCREEN_CFG_VERSION << 16) | (uint32_t)SCREEN_CFG_COUNT;
    for (u16I = 0U; u16I < SCREEN_CFG_COUNT; u16I++)
    {
        au32Buf[2U + u16I] = pCfg[u16I];
    }
    u16Crc = ScreenProtocolCrc16((const uint8_t *)au32Buf, SCREEN_CFG_CRC_BYTES);
    au32Buf[18] = (uint32_t)u16Crc | ((uint32_t)(uint16_t)(~u16Crc) << 16);

    /* ---- 3. 擦除扇区 5 + 写入 ---- */
    bOk = 1U;
    HAL_FLASH_Unlock();
    __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                           FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    erase.TypeErase    = FLASH_TYPEERASE_SECTORS;
    erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    erase.Sector       = SCREEN_CFG_FLASH_SECTOR;
    erase.NbSectors    = 1U;
    u32SectorErr       = 0U;

    if (HAL_FLASHEx_Erase(&erase, &u32SectorErr) != HAL_OK)
    {
        bOk = 0U;
    }
    else
    {
        for (u16I = 0U; u16I < SCREEN_CFG_WORDS; u16I++)
        {
            st = HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD,
                                   SCREEN_CFG_FLASH_ADDR + (uint32_t)u16I * 4U,
                                   (uint64_t)au32Buf[u16I]);
            if (st != HAL_OK)
            {
                bOk = 0U;
                break;
            }
        }
    }
    HAL_FLASH_Lock();

    if (bOk == 0U)
    {
        return 0U;
    }

    /* ---- 4. 读回校验并刷新缓存 ---- */
    for (u16I = 0U; u16I < SCREEN_CFG_WORDS; u16I++)
    {
        if (*(volatile uint32_t *)(SCREEN_CFG_FLASH_ADDR + (uint32_t)u16I * 4U) != au32Buf[u16I])
        {
            return 0U;
        }
    }

    for (u16I = 0U; u16I < SCREEN_CFG_COUNT; u16I++)
    {
        s_au32Saved[u16I] = pCfg[u16I];
    }
    s_bValid = 1U;

    return 1U;
}
