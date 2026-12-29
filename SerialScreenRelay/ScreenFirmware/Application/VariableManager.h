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
 *      ※ 0x1500~0x1506 现由 C51 独占写入（按键转发的结果，见【按键输入区】），
 *        HMI 的按键控件不要再直接写这四个地址，只写 0x1700~0x1706。
 *
 *  【按键输入区】VP 0x1700 起，偶数递增，每项占 1 字（HMI 按键控件写这里）
 *      0x1700 清洗按键       -> 手动时转发到 0x1500
 *      0x1702 复位按键       -> 手动时转发到 0x1502
 *      0x1704 发球阀开按键   -> 手动时转发到 0x1504
 *      0x1706 收球阀开按键   -> 手动时转发到 0x1506
 *      转发规则（2026-12-25 用户定稿）：
 *        - 0x1508=1（手动）：按键值(0/1)透传到对应 0x1500~0x1506（变化才写）；
 *        - 0x1508=2（自动）/ 0（远程）：不写目标地址（等价于按键被锁），
 *          并把被按下的 0x1700~0x1706 周期复位回 0（非 0 才写），同时影子清 0，
 *          切回手动不会补发自动态按下的旧按键。
 *      一次读 7 字（0x1700/02/04/06，奇数下标为保留空位）。
 *
 *  【配置区】VP 0x2002~0x2036，点保存时写屏内 NOR Flash 并上报 MCU
 *      0x2002~0x201A 步长 2，共 13 项，串口帧 ID 0x06~0x12
 *      0x2030/0x2032/0x2036，共 3 项，串口帧 ID 0x13~0x15
 *      0x2032 Modbus 波特率是 4 字节变量（2 字，大端 32 位），
 *              HMI 存原始值 9600/19200/115200（115200 超出 16 位，故占 4 字节）；
 *              屏侧内部/Flash 只存索引 1/2/3，读 VP 时原始值 -> 索引、写 VP 时索引 -> 原始值。
 *      0x2054 保存按钮标志（写 0x0D0D 触发，保存全部 16 项，C51 处理后清 0）
 *      0x2052 串口设置保存确认（写 0x0D0D 触发，只保存 0x2030/0x2032/0x2036，C51 处理后清 0）
 *
 *  【485 波特率设置索引】VP 0x20A0（HMI 写 1/2/3，默认 1）
 *      1 -> 9600 / 2 -> 19200 / 3 -> 115200
 *      C51 每 100ms 读一次；索引变化（合法 1~3）时把对应原始值写入 0x2032（4 字节）。
 *      上电由 ConfigManager 用 Flash 恢复的索引回写 0x20A0，保证选择框与实际一致。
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
 *  【通信中断 / 流程状态码】不占用 VP（2026-12-25 取消 0x1510 / 0x1514）
 *      断链标志 s_bLinkLost、流程状态码 s_u8StateCode 只保存在 DeviceHandler.c
 *      的内部 RAM 变量里，通过 C 接口（DeviceHandlerIsLinkAlive() 等）查询即可。
 *      按钮的“自动态不可操作”改由 0x1700~0x1706 按键闸门实现，不再需要状态码 VP。
 *
 *  【RTC 设置界面（屏无 RTC 硬件，MCU 0x80 送当前时间，屏 0x20~0x25 回写校时）】
 *      0x2100 RTC 加载触发：HMI 写 0x0D0D -> C51 清 0 并从 MCU 最近时间重填下面 6 项（仅此一次，不自动跟随）
 *      0x2102 年（含 +2000，如 2026）  0x2104 月  0x2106 日
 *      0x2108 时  0x210A 分  0x210C 秒
 *      0x210E RTC 下发触发：HMI 写 0x0D0D -> C51 清 0 并读取 6 项经 0x20~0x25 发 MCU
 *      注意：0x2100/0x2102/0x2104/.../0x210E 是偶数地址步进（中间隔保留空位），
 *      一次总线读回需从 0x2100 读 15 个字，有效值在下标 0,2,4,...,14。
 *
 *  【主界面实时 RTC 显示（DGUS 系统变量 0x0010，4 字）】
 *      0x0010~0x0017：年(0~99) 月 日 星期(0~6) 时 分 秒 未定义（HEX），
 *      屏无 RTC 硬件不会自走，由 C51 每次收到 MCU 0x80 时写入（VmWriteSysRtc），
 *      正常运行时 MCU 约每秒带一帧 0x80，因此主界面每秒跳一次。
 *      星期编码：0=周一 ... 6=周日（与迪文 0x0010 约定一致）。
 *
 *  【英文报警页（第 1 页，7 条，2026-12-25 新增）】
 *      0x4000 起的变量区，每条占 0x40 字（128 字节），第 i 条地址 = 0x4000 + i*0x40：
 *      0x4000 / 0x4040 / 0x4080 / 0x40C0 / 0x4100 / 0x4140 / 0x4180
 *      每条内容为 ASCII(GBK) 字符串："YYYY-MM-DD HH:MM:SS <英文报警文本>"
 *      新来的警报永远排在第 1 条（0x4000），旧的整体下移，第 7 条被挤出。
 *      报警索引（MCU 0x90）与文本：
 *          1 Collect ball valve closing timeout
 *          2 Collect ball valve opening timeout
 *          3 Launch ball valve closing timeout
 *          4 Launch ball valve opening timeout
 *
 *  【既有 UI 变量】
 *      0x2000 密码输入框   0x2500 进入设置标志   0x0084 切页（见 ParamSettings）
 *      与上面区块无重叠。
 *
 *  【地址落在曲线缓冲区内】
 *  0x1500/0x3500 落在 DGUS 动态曲线缓冲区 0x1000-0x4FFF，不启用动态曲线
 *  功能时就是普通变量区；若以后要加曲线，必须整体搬走并同步组态。
 *============================================================================*/

#define VM_STATUS_BASE          0x1500
#define VM_STATUS_SPAN_WORDS    9       /* 0x1500~0x1508 共 9 个字 */

#define VM_BTN_BASE             0x1700  /* 按键输入区 0x1700~0x1706（HMI 按键写这里） */
#define VM_BTN_COUNT            4       /* 4 个按键变量：清洗/复位/发球/收球 */
#define VM_BTN_WORDS            7       /* 0x1700..0x1706 共 7 个字（偶数下标有效） */
#define VM_MODE_WORD_OFF        8       /* 0x1508 相对 0x1500 的字偏移 */
#define VM_MODE_MANUAL          1       /* 0x1508=1 手动：按键透传 */

#define VM_BALL_ANIM_VP         0x1600  /* 小球动画 */
#define VM_STATUS_EN_VP         0x1602  /* 英文状态位背景 */
#define VM_STATUS_CN_VP         0x1604  /* 中文状态位背景 */

#define VM_INPUT_BASE           0x3500  /* 点位检测显示区 */
#define VM_INPUT_COUNT          5       /* 0x3500/02/04/06/08 */

#define VM_REPORT_BASE          0x3510  /* 运行上报区 0x3510~0x351A */
#define VM_REPORT_COUNT         6       /* 0x6A~0x6F */

#define VM_RTC_SYS_VP           0x0010  /* DGUS 系统 RTC 显示（4 字，8 字节） */
#define VM_RTC_SYS_WORDS        4

#define VM_RTC_LOAD_TRIG_VP     0x2100  /* 写 0x0D0D 触发从 MCU 当前时间加载设置项 */
#define VM_RTC_YEAR_VP          0x2102  /* 年（含 +2000） */
#define VM_RTC_YEAR_BASE        0x2102  /* 6 项连续：年/月/日/时/分/秒 */
#define VM_RTC_FIELD_COUNT      6
#define VM_RTC_SET_TRIG_VP      0x210E  /* 写 0x0D0D 触发经 0x20~0x25 下发 MCU */
#define VM_RTC_TRIG_MAGIC       0x0D0D

#define VM_CONFIG_CLEAN_BASE    0x2002
#define VM_CONFIG_CLEAN_COUNT   13      /* 0x2002~0x201A，步长 2 */
#define VM_CONFIG_COUNT         16      /* 13 清洗 + 3 Modbus */
#define VM_CONFIG_MODBUS_BAUD_IDX 14U   /* 0x2032，内部存索引 1/2/3 */
#define VM_CONFIG_MODBUS_BAUD_VP  0x2032

#define VM_BAUD_INDEX_VP        0x20A0  /* 485 波特率索引设置 1/2/3 */
#define VM_BAUD_IDX_9600        1U
#define VM_BAUD_IDX_19200       2U
#define VM_BAUD_IDX_115200      3U

#define VM_SAVE_FLAG_VP         0x2054  /* 保存全部（清洗 + Modbus） */
#define VM_SAVE_FLAG_MAGIC      0x0D0D

/* 串口设置保存确认：写 0x0D0D 只保存 0x2030/0x2032/0x2036（Modbus 三项） */
#define VM_SERIAL_SAVE_FLAG_VP  0x2052
#define VM_SERIAL_SAVE_FLAG_MAGIC 0x0D0D

/* 英文报警页：8 页 × 每页 7 条 = 56 条
 *   第 p 页基地址 = 0x4000 + p*0x200 字（0x4000/0x4200/.../0x4E00）
 *   第 p 页第 s 条地址 = 0x4000 + p*0x200 + s*0x40，每条 0x40 字 = 128 字节
 *   全局序号 idx = p*7 + s（0~55）：0 为最新（第 1 页第 1 条） */
#define VM_ALARM_BASE           0x4000
#define VM_ALARM_PAGE_WORDS     0x200U
#define VM_ALARM_PAGE_COUNT     8U
#define VM_ALARM_ENTRY_WORDS    0x40U       /* 每条占 0x40 字 = 128 字节 */
#define VM_ALARM_ENTRY_BYTES    128U
#define VM_ALARM_ENTRY_COUNT    7U          /* 每页 7 条 */
#define VM_ALARM_MAX_COUNT      56U         /* 8 页共 56 条 */

/* 中文报警页：布局与英文完全一致，基地址 0x5000（第 p 页 = 0x5000 + p*0x200，
 * 第八页 0x5E00），同一全局序号 idx 在英文页与中文页各占一条，内容为 GBK */
#define VM_ALARM_CN_BASE        0x5000

/* 清空全部报警触发变量：写 0x0D0D 清空 56 条中英文显示与 NOR 存储，屏侧随后清 0 */
#define VM_ALARM_CLEAR_VP       0x1400
#define VM_ALARM_CLEAR_MAGIC    0x0D0D

/* 初始化。当前没有影子缓存要清，保留接口供 main 的初始化序列使用。 */
void VariableManagerInit(void);

/* 读 0x1500~0x1508 共 9 个字（18 字节，大端）到 pBuf */
void VmReadStatusArea(u8 *pBuf);

/* 读按键输入区 0x1700~0x1706 共 7 个字到 pBuf7（有效项在下标 0/2/4/6） */
void VmReadBtnArea(u16 *pBuf7);

/* 把一个点位状态写到 0x3500 + idx*2（idx = 0~4） */
void VmWriteInputPoint(u8 u8Index, u8 u8Value);

/* 把运行上报写到 0x3510 + idx*2（idx = 0~5，对应 0x6A~0x6F） */
void VmWriteReportValue(u8 u8Index, u16 u16Value);

/* 写小球动画 0x1600、状态位背景 0x1602/0x1604 */
void VmWriteBallAnim(u16 u16Value);
void VmWriteStatusBits(u16 u16Bits);

/* 一次读回 0x2100~0x210E 共 15 字（变量按偶数地址步进，中间有保留空位）到 pBuf15：
 *   [0]=0x2100 加载触发   [2]=0x2102 年  [4]=0x2104 月  [6]=0x2106 日
 *   [8]=0x2108 时         [10]=0x210A 分 [12]=0x210C 秒 [14]=0x210E 下发触发 */
void VmReadRtcRegs(u16 *pBuf15);

/* 把 6 个 u16（年含 +2000 / 月 / 日 / 时 / 分 / 秒）分别写入
 * 0x2102/0x2104/0x2106/0x2108/0x210A/0x210C（偶数步进，逐项写） */
void VmWriteRtcFields(u16 *pFields6);

/* 清指定触发变量（0x2100 或 0x210E）为 0 */
void VmClearRtcTrig(u16 u16Vp);

/* 把 MCU 0x80 的 6 字节时间（年0~99/月/日/时/分/秒）写入 DGUS 系统 RTC 0x0010
 * （内部自动计算星期 0=周一..6=周日），供主界面实时 RTC 控件显示 */
void VmWriteSysRtc(const u8 *pTime6);

/* 配置区第 idx 项（0~15）的 VP 地址 */
u16  VmConfigAddr(u8 u8Index);

/* 读/写配置区第 idx 项：
 *   普通项 1 个字；idx=14（0x2032）是 4 字节变量（2 字，大端），
 *   对外统一用“波特率索引 1/2/3”读写（原始值 9600/19200/115200 仅在 VP 里） */
u16  VmReadConfigValue(u8 u8Index);
void VmWriteConfigValue(u8 u8Index, u16 u16Value);

/* 波特率索引(1/2/3) <-> 原始值(9600/19200/115200)；非法返回 0 */
u32  VmBaudIndexToRate(u8 u8Index);
u8   VmBaudRateToIndex(u32 u32Rate);

/* 读/写 0x20A0 波特率设置索引（1 字） */
u16  VmReadBaudIndexVp(void);
void VmWriteBaudIndexVp(u16 u16Index);

/* 按索引把对应原始值以 4 字节写入 0x2032（索引非法则不写） */
void VmWriteBaudRateFromIndex(u8 u8Index);

/* 清保存标志 0x2054 */
void VmClearSaveFlag(void);

/* 清串口设置保存标志 0x2052 */
void VmClearSerialSaveFlag(void);

/* 报警第 idx 条（0~55：第 idx/7 页第 idx%7 条）的 128 字节内容整条读/写
 *   VmWriteAlarmEntry   -> 英文页 0x4000 起（ASCII）
 *   VmWriteAlarmCnEntry -> 中文页 0x5000 起（GBK） */
void VmReadAlarmEntry(u8 u8Index, u8 *pBuf);
void VmWriteAlarmEntry(u8 u8Index, u8 *pBuf);
void VmWriteAlarmCnEntry(u8 u8Index, u8 *pBuf);

/* 清报警清除触发变量 0x1400 为 0 */
void VmClearAlarmTrig(void);

#endif
