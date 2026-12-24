#ifndef VARIABLEMANAGER_H
#define VARIABLEMANAGER_H

#include "sys.h"

/*==============================================================================
 *  VariableManager.h  ——  HMI 变量地址契约（2026-12-16 精简协议）
 *
 *  DGUS 的显示控件不认结构体，只认 VP 地址。本文件只维护"哪段地址放什么"
 *  以及最底层的 VP 读写封装；不再保存整块影子缓存。
 *
 *------------------------------------------------------------------------------
 *  【屏 -> MCU 上报区】VP 0x1500 起，偶数递增，每项占 1 字
 *      0x1500  清洗状态（0关/1开）           串口帧 ID 0x01
 *      0x1504  发球阀状态（0关/1开）         串口帧 ID 0x03
 *      0x1506  收球阀状态（0关/1开）         串口帧 ID 0x04
 *      0x1508  控制方式（0远程/1手动/2自动） 串口帧 ID 0x05
 *      （0x1502 槽位已删除；0x1501/0x1503 为保留空位）
 *
 *  【配置区】VP 0x2002~0x2036，点保存时写屏内 NOR Flash 并上报 MCU
 *      0x2002~0x201A 步长 2，共 13 项，串口帧 ID 0x06~0x12
 *      0x2030/0x2032/0x2036，共 3 项，串口帧 ID 0x13~0x15
 *      0x2054 保存按钮标志（写 0x0D0D 触发，C51 处理后清 0）
 *
 *  【MCU -> 屏 点位状态】VP 0x3500 起，偶数递增，每项占 1 字
 *      0x3500/02/04/06/08 对应串口帧 ID 0x65~0x69
 *
 *  【MCU -> 屏 运行上报】VP 0x3510 起，偶数递增，共 6 项，每项占 1 字
 *      0x3510 下次清洗流程倒计时(分钟)  串口帧 ID 0x6A
 *      0x3512 发球次数                  串口帧 ID 0x6B
 *      0x3514 发球时长(秒)              串口帧 ID 0x6C
 *      0x3516 间隔时长(秒)              串口帧 ID 0x6D
 *      0x3518 收球时长(秒)              串口帧 ID 0x6E
 *      0x351A 清洗次数总计              串口帧 ID 0x6F
 *
 *  【屏内显示（C51 写）】
 *      0x1600 小球动画（16 位循环左移，1s 一次）
 *      0x1602 英文界面状态显示（位背景闪烁，700ms 交替）
 *      0x1604 中文界面状态显示（同 0x1602）
 *
 *  【通信中断标志】VP 0x1510：0 正常 / 1 中断（3s 未收到 MCU 请求帧）
 *      供 HMI 通讯中断弹窗绑定；恢复收到帧后自动清 0。
 *  【流程状态码】VP 0x1514：0~7，与 MCU 串口帧 0xA0 一致
 *      供 HMI 做显示/按钮置灰条件（非 0 且非 7 视为运行中）；0x1602/0x1604 仍走位闪烁。
 *
 *  【既有 UI 变量】
 *      0x2000 密码输入框   0x2500 进入设置标志   0x0084 切页（见 ParamSettings）
 *      0x0010 DGUS RTC 只读源（年 月 日 周 时 分 秒 保留，C51 只读后经 0x80 下发）
 *      与上面区块无重叠。
 *
 *  【地址落在曲线缓冲区内】
 *  0x1500/0x3500 落在 DGUS 动态曲线缓冲区 0x1000-0x4FFF，不启用动态曲线
 *  功能时就是普通变量区；若以后要加曲线，必须整体搬走并同步组态。
 *============================================================================*/

#define VM_STATUS_BASE          0x1500
#define VM_STATUS_SPAN_WORDS    9       /* 0x1500~0x1508 共 9 个字 */

#define VM_LINK_LOST_VP         0x1510  /* 通信中断标志：0 正常 / 1 中断 */
#define VM_STATE_CODE_VP        0x1514  /* 流程状态码 0~7（与 0xA0 一致） */

#define VM_BALL_ANIM_VP         0x1600  /* 小球动画 */
#define VM_STATUS_EN_VP         0x1602  /* 英文状态位背景 */
#define VM_STATUS_CN_VP         0x1604  /* 中文状态位背景 */

#define VM_INPUT_BASE           0x3500  /* 点位检测显示区 */
#define VM_INPUT_COUNT          5       /* 0x3500/02/04/06/08 */

#define VM_REPORT_BASE          0x3510  /* 运行上报区 0x3510~0x351A */
#define VM_REPORT_COUNT         6       /* 0x6A~0x6F */

#define VM_RTC_SYS_VP           0x0010  /* DGUS RTC：年 月 日 周 时 分 秒 保留 */

#define VM_CONFIG_CLEAN_BASE    0x2002
#define VM_CONFIG_CLEAN_COUNT   13      /* 0x2002~0x201A，步长 2 */
#define VM_CONFIG_COUNT         16      /* 13 清洗 + 3 Modbus */

#define VM_SAVE_FLAG_VP         0x2054
#define VM_SAVE_FLAG_MAGIC      0x0D0D

/* 初始化。当前没有影子缓存要清，保留接口供 main 的初始化序列使用。 */
void VariableManagerInit(void);

/* 读 0x1500~0x1508 共 9 个字（18 字节，大端）到 pBuf */
void VmReadStatusArea(u8 *pBuf);

/* 把一个点位状态写到 0x3500 + idx*2（idx = 0~4） */
void VmWriteInputPoint(u8 u8Index, u8 u8Value);

/* 把运行上报写到 0x3510 + idx*2（idx = 0~5，对应 0x6A~0x6F） */
void VmWriteReportValue(u8 u8Index, u16 u16Value);

/* 写小球动画 0x1600、状态位背景 0x1602/0x1604 */
void VmWriteBallAnim(u16 u16Value);
void VmWriteStatusBits(u16 u16Bits);

/* 写通信中断标志 0x1510（0 正常 / 1 中断） */
void VmWriteLinkLost(u8 u8Lost);

/* 写流程状态码 0x1514（0~7） */
void VmWriteStateCode(u8 u8StateCode);

/* 读 DGUS RTC 0x0010 共 4 字（8 字节：年 月 日 周 时 分 秒 保留） */
void VmReadRtc(u8 *pBuf8);

/* 配置区第 idx 项（0~15）的 VP 地址 */
u16  VmConfigAddr(u8 u8Index);

/* 读/写配置区第 idx 项（1 个字） */
u16  VmReadConfigValue(u8 u8Index);
void VmWriteConfigValue(u8 u8Index, u16 u16Value);

/* 清保存标志 0x2054 */
void VmClearSaveFlag(void);

#endif
