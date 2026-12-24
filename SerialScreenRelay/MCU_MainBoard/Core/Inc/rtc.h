#ifndef __RTC_H__
#define __RTC_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "stm32f4xx_hal.h"

/*==============================================================================
 *  rtc.h  ——  MCU 侧实时时钟（LSE，掉电由 VBAT 电池保持）
 *
 *  用途：屏侧没有电池/RTC，时间校准由 HMI 输入后经串口帧 ID 0x80 下发
 *        （6 字节：年(2位) 月 日 时 分 秒），MCU 写入本 RTC；
 *        日志时间戳、界面显示时间都以本 RTC 为准。
 *
 *  时钟源：优先 LSE（32.768kHz，PC14/PC15），失败时自动降级 LSI（约 32kHz），
 *          降级只影响走时精度，不影响功能；可通过 RtcIsLseRunning() 查询。
 *============================================================================*/

extern RTC_HandleTypeDef hrtc;

/* 初始化（在 MX_GPIO_Init/MX_USARTx_Init 之后调用；内部完成 LSE/LSI 选择与
 * 预分频设置，首次上电若日历无效会先置为 2026-01-01 00:00:00） */
void MX_RTC_Init(void);

/* 校验并写入日期时间；参数为十进制：年份 2 位（26 表示 2026）
 * 返回 1 = 成功，0 = 参数非法或写入失败 */
uint8_t RtcSetDateTime(uint8_t u8Year2, uint8_t u8Month, uint8_t u8Day,
                       uint8_t u8Hour, uint8_t u8Min, uint8_t u8Sec);

/* 读取当前日期时间（格式同上），返回 1 = 成功 */
uint8_t RtcGetDateTime(uint8_t *pYear2, uint8_t *pMonth, uint8_t *pDay,
                       uint8_t *pHour, uint8_t *pMin, uint8_t *pSec);

/* 1 = 当前使用 LSE；0 = LSE 未起振、已降级 LSI */
uint8_t RtcIsLseRunning(void);

#ifdef __cplusplus
}
#endif

#endif /* __RTC_H__ */
