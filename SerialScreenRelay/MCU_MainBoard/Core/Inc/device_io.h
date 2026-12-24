#ifndef __DEVICE_IO_H__
#define __DEVICE_IO_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*==============================================================================
 *  device_io.h  ——  MCU 侧开关量输入采集（消抖）与输出驱动
 *
 *  输入（点位对照信息.txt）：
 *      idx0  0x3500/ID 0x65  发球阀关点位  PA6 (S2)
 *      idx1  0x3502/ID 0x66  发球阀开点位  PA7 (S1)
 *      idx2  0x3504/ID 0x67  收球阀关点位  PA4 (S4)
 *      idx3  0x3506/ID 0x68  收球阀开点位  PA5 (S3)
 *      idx4  0x3508/ID 0x69  水流开关      PC1 (S7)
 *      idx5                  运行/停止开关 PC2 (S6)  高电平=运行
 *      idx6                  启动无源信号  PC3 (S5)  上升沿
 *
 *  输出：
 *      PC7 发球阀继电器 / PC6 收球阀继电器
 *      PB13 运行信号 / PB14 报警信号 / PB15 就地报警 / PB12 电源指示
 *
 *  所有输入按 10ms 采样、连续 3 次一致才翻转（约 30ms 消抖）。
 *  有效电平：输入默认高电平有效；输出默认高电平有效，均集中在下面宏里。
 *============================================================================*/

/* 输入索引 */
#define DIO_IN_LAUNCH_CLOSED    0U      /* 发球阀关点位 */
#define DIO_IN_LAUNCH_OPEN      1U      /* 发球阀开点位 */
#define DIO_IN_COLLECT_CLOSED   2U      /* 收球阀关点位 */
#define DIO_IN_COLLECT_OPEN     3U      /* 收球阀开点位 */
#define DIO_IN_FLOW             4U      /* 水流开关 */
#define DIO_IN_RUN_SWITCH       5U      /* 运行/停止开关：1=运行 0=停止 */
#define DIO_IN_START_PULSE      6U      /* 启动无源信号 */
#define DIO_IN_COUNT            7U

/* 输出有效电平（硬件确定后只改这里） */
#define DIO_OUT_ON              GPIO_PIN_SET
#define DIO_OUT_OFF             GPIO_PIN_RESET

void DeviceIoInit(void);

/* 10ms 采样一次，消抖并产生边沿标志；主循环调用 */
void DeviceIoProcess(void);

/* 读消抖后的输入电平（0/1） */
uint8_t DeviceIoGetInput(uint8_t u8Index);

/* 读并清除一次上升沿标志（启动无源脉冲用） */
uint8_t DeviceIoTakeRisingEdge(uint8_t u8Index);

/* 输出控制（带状态缓存，仅在变化时写引脚） */
void DeviceIoSetValve(uint8_t u8LaunchOn, uint8_t u8CollectOn);
void DeviceIoSetRunSignal(uint8_t u8On);
void DeviceIoSetAlarm(uint8_t u8On);
void DeviceIoSetLocalAlarm(uint8_t u8On);
void DeviceIoSetPowerLed(uint8_t u8On);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_IO_H__ */
