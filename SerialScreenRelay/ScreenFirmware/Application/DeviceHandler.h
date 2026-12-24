#ifndef DEVICEHANDLER_H
#define DEVICEHANDLER_H

#include "sys.h"

/*==============================================================================
 *  DeviceHandler.h  ——  请求接收与应答组帧（屏侧）
 *
 *  职责：
 *      1) 收到 MCU 合法请求后解析并写 VP：
 *          0x65~0x69 点位      -> 0x3500/02/04/06/08
 *          0x6A~0x6F 运行上报   -> 0x3510/12/14/16/18/1A
 *          0xA0 设备流程状态    -> 0x1600 小球动画 / 0x1602 & 0x1604 状态位闪烁
 *          0xE4 保存确认        -> 通知 ConfigManager 清除待确认事件
 *      2) 组应答：4 个操作员控制状态（0x01/0x03/0x04/0x05）
 *                + 校时 0x80（6 字节 年月日时分秒，由 DGUS RTC 0x0010 变化触发）
 *                + 待发送的配置数据与 0xC8 事件（若有）
 *      3) 每 1ms 维护：3s 通信中断标志 VP 0x1510、状态位 700ms 闪烁、
 *         小球动画 1s 左移；每 100ms 读 DGUS RTC 判断是否变化需下发
 *      4) 通过 UART2 发出
 *============================================================================*/

/* 初始化（在 ConfigManagerInit 之后调用） */
void DeviceHandlerInit(void);

/* 每 1ms 调用一次 */
void DeviceHandlerProcess(void);

/* 通信存活判定：1 = 3s 内收到过合法请求帧，0 = 通信中断 */
u8 DeviceHandlerIsLinkAlive(void);

#endif
