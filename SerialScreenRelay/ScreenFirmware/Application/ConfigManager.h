#ifndef CONFIGMANAGER_H
#define CONFIGMANAGER_H

#include "sys.h"

/*==============================================================================
 *  ConfigManager.h  ——  配置参数保存/上电加载/事件待确认（屏侧）
 *
 *  配置区 16 项：
 *      idx 0~12  -> VP 0x2002~0x201A（步长 2），清洗配置，串口帧 ID 0x06~0x12
 *      idx 13~15 -> VP 0x2030/0x2032/0x2036，Modbus 配置，ID 0x13~0x15
 *      idx 14（0x2032）VP 为 4 字节原始波特率 9600/19200/115200，
 *      内部与 Flash 存索引 1/2/3；0x20A0 索引变化时同步改写 0x2032。
 *
 *  触发 1：HMI 把 0x2054 写成 0x0D0D（保存全部）
 *      1) 读当前配置 16 项
 *      2) 立即写入屏内 NOR Flash
 *      3) 清 0x2054
 *      4) 置待发送事件（附带配置数据 + 0xC8 子码 1/2/3），持续到收到 MCU 同子码 0xE4
 *  触发 2：HMI 把 0x2052 写成 0x0D0D（串口设置保存确认）
 *      只保存 0x2030/0x2032/0x2036（Modbus 三项）：清洗项沿用上次已保存值，
 *      清 0x2052，置待发送事件 C8=2（含 0x2030/0x2032/0x2036），持续到收到 E4=2
 *
 *  上电：
 *      - 从 NOR Flash 拉取配置写回 VP（校验失败则保留组态默认值）
 *      - 置待发送事件 C8=3（所有配置），首次收到 MCU 帧后的应答即带出，
 *        同样持续到收到 E4=3
 *============================================================================*/

#define CFG_SUBCODE_CLEAN       1       /* 清洗配置数据 */
#define CFG_SUBCODE_MODBUS      2       /* Modbus 配置数据 */
#define CFG_SUBCODE_ALL         3       /* 所有配置数据 */

#define CFG_ID_EVENT_SAVE       0xC8    /* 屏 -> MCU：保存事件 */
#define CFG_ID_EVENT_ACK        0xE4    /* MCU -> 屏：保存确认 */

/* 初始化（sys_init 之后、DeviceHandlerInit 之前调用） */
void ConfigManagerInit(void);

/* 每 1ms 调用一次；内部 100ms 轮询 0x2054（保存全部）/ 0x2052（串口设置保存确认） */
void ConfigManagerProcess(void);

/* 待发送事件查询（DeviceHandler 组应答时使用） */
u8 ConfigManagerIsPending(void);
u8 ConfigManagerGetPendingSubcode(void);

/* 收到 MCU 的 0xE4 确认（DeviceHandler 解析到后调用） */
void ConfigManagerOnAck(u8 u8Subcode);

/* 待发送快照中第 idx 项的帧数据字节数（2 字节或 1 字节） */
u8 ConfigManagerItemBytes(u8 u8Index);

/* 第 idx 项帧数据的第 bytePos 字节（大端；idx 14 直接输出内部索引 1/2/3） */
u8 ConfigManagerItemByte(u8 u8Index, u8 u8BytePos);

/* 写 Flash 自检失败标志（第一阶段仅记录，供 HMI 后续弹窗用） */
u8 ConfigManagerFlashFailed(void);

/* T5L 内部 NOR Flash 读写（经 0xFF00 缓存区中转，供报警记录等其它模块复用）
 *   u32Addr ：NOR 字地址（1 地址 = 2 字节，需为偶数）
 *   u16Words：字数（须为偶数）；0xFF00~0xFFFF 缓存区不能被组态占用
 *   pBuf    ：u8 缓冲（按字打包，高字节在前） */
void ConfigFlashWrite(u32 u32Addr, u8 *pBuf, u16 u16Words);
void ConfigFlashRead(u32 u32Addr, u8 *pBuf, u16 u16Words);

#endif
