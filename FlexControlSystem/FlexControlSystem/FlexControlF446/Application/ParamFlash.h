/**
 * @file    ParamFlash.h
 * @brief   F446 掉电参数统一 Flash 存储(扇区擦除 + 多槽位保留)
 * @note    STM32F446RET6: 512KB Flash, 扇区分布——
 *            扇区0~3 : 16KB x4   (0x08000000 / 0x08004000 / 0x08008000 / 0x0800C000)
 *            扇区4    : 64KB     (0x08010000)
 *            扇区5~7 : 128KB x3  (0x08020000 / 0x08040000 / 0x08060000)
 *
 *          F4 的擦除粒度是整个扇区(没有 F1 的 1KB 页), 且擦除期间 CPU 从 Flash
 *          取指会停顿: 16KB 扇区典型 250ms/最大 500ms, 64KB 最大 1.1s,
 *          128KB 最大 2s。为了保证保存参数时不超过上位机心跳(1s)与指令应答
 *          超时(3s), 三组参数统一放进空闲的 16KB **扇区3**, 各占一个 1KB 槽位:
 *
 *            槽位0 0x0800C000  KeyParameters (相位参数)
 *            槽位1 0x0800C400  SaveParams    (IP)
 *            槽位2 0x0800C800  OfflineParams (脱机控制参数)
 *
 *          擦除按扇区进行, 所以任一槽位保存时, ParamFlash 先把另外两个槽位
 *          的原始内容备份到 RAM, 擦除扇区3后再原样写回, 保证互不破坏。
 *
 * @warning 当前固件占扇区0~2(约 43KB), 距扇区3(48KB 起)余量约 5KB;
 *          以后代码若超过 48KB 需要把参数区整体挪到后面的大扇区(同时注意
 *          擦除时间会变长, 要复核上位机超时)。
 */
#ifndef PARAMFLASH_H
#define PARAMFLASH_H

#include "main.h"
#include <stdbool.h>

#define PARAM_FLASH_SECTOR          FLASH_SECTOR_3
#define PARAM_FLASH_BASE            0x0800C000u
#define PARAM_FLASH_SECTOR_SIZE     0x4000u

#define PARAM_FLASH_SLOT_KEY        0u
#define PARAM_FLASH_SLOT_IP         1u
#define PARAM_FLASH_SLOT_OFFLINE    2u
#define PARAM_FLASH_SLOT_SIZE       1024u

#define PARAM_FLASH_KEY_ADDR        (PARAM_FLASH_BASE + 0x000u)
#define PARAM_FLASH_IP_ADDR         (PARAM_FLASH_BASE + 0x400u)
#define PARAM_FLASH_OFFLINE_ADDR    (PARAM_FLASH_BASE + 0x800u)

/**
 * @brief  把一块参数写入指定槽位(整扇区擦除, 其它两个槽位自动保留)
 * @param  u32Slot  槽位号 PARAM_FLASH_SLOT_xxx
 * @param  pData    待写数据(长度必须为偶数, 调用方保证)
 * @param  u16Len   字节数, 不超过该槽位的最大长度
 * @return true=擦除+编程全部成功(是否回读一致由调用方再校验)
 */
bool ParamFlashWrite(uint32_t u32Slot, const uint8_t *pData, uint16_t u16Len);

#endif /* PARAMFLASH_H */
