#ifndef SCREEN_CONFIG_H
#define SCREEN_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*==============================================================================
 *  screen_config.h  ——  MCU 侧配置参数持久化（STM32F401 内部 Flash）
 *
 *  存放内容：从 HMI 收到的 16 项配置（已解码，波特率存实际值 9600/19200/115200；
 *            115200 超出 16 位，故全部按 32 位存，Flash 布局 v2）
 *  存放位置：Flash 扇区 5（0x08020000，128KB，本工程代码目前远小于 128KB）
 *
 *  保存策略：先与上次保存值逐项比较，相同则不擦不写，直接返回成功；
 *            不同才擦除扇区并写入 + 读回校验（适配屏侧连续重发 C8 的幂等）。
 *============================================================================*/

#define SCREEN_CFG_COUNT        16U

void      ScreenConfigInit(void);
uint8_t   ScreenConfigIsValid(void);
const uint32_t *ScreenConfigGetSaved(void);

/* 与 Flash 已保存值比较；相同返回 1（不写）；不同则擦写并校验。
 * 返回 1 = 成功/无需写，0 = Flash 操作失败。 */
uint8_t   ScreenConfigSaveIfChanged(const uint32_t *pCfg);

#ifdef __cplusplus
}
#endif

#endif /* SCREEN_CONFIG_H */
