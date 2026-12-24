#ifndef __CLEAN_PROCESS_H__
#define __CLEAN_PROCESS_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*==============================================================================
 *  clean_process.h  ——  胶球在线清洗主流程状态机（MCU 侧）
 *
 *  依据：资料/流程图2 + 客户口述确认项
 *      - 上电检查两个阀的关点位（Q10：两个都检查），异常则自动关闭并等关点位，
 *        发球阀超时取 0x2014、收球阀超时取 0x2016；
 *      - 物理面板只有运行/停止旋钮 PC2（高电平=运行，Q6）；打到停止立即停止
 *        当前所有动作（关阀、退出流程）；
 *      - HMI 控制方式 0x1508：0 远程 / 1 手动 / 2 自动；
 *          手动：运行开关闭合时，由 HMI 的 0x1504/0x1506 直接开关阀，
 *                带开到位超时保护（Q15 按建议）；
 *          自动：运行开关闭合且模式为自动时，按“发球→收球”流程循环执行；
 *                自动运行过程中忽略 HMI 的模式切换（Q4）；
 *      - 下次清洗倒计时只在自动模式下运行，从“收球阀关闭完成”开始计时（Q1），
 *        分钟显示向上取整：0 仅代表 0 分 0 秒（K1-4）。
 *
 *  输出给屏（ScreenLink report）：
 *      0x6A 下次清洗倒计时(分钟) / 0x6B 发球次数 / 0x6C 发球时长(秒)
 *      0x6D 间隔时长(秒，剩余倒计时秒) / 0x6E 收球时长(秒)
 *      0x6F 清洗次数总计 / 0xA0 设备流程状态
 *
 *  【待确认项（实现按以下暂定语义，见任务表）】
 *      - 0x6B/0x6C/0x6D/0x6E/0x6F 的精确语义；
 *      - 自动模式下上电/切到运行后是否立即执行首轮（当前实现：立即执行，
 *        本轮结束后才开始倒计时）；
 *      - 故障锁存后如何解除（当前实现：运行开关打到停止即清故障回待机）。
 *============================================================================*/

/* 设备流程状态（对应串口帧 ID 0xA0，也是屏侧 0x1602/0x1604 的位索引来源） */
#define CP_CODE_STANDBY          0U     /* 待机 */
#define CP_CODE_LAUNCH_OPEN      1U     /* 发球阀开 */
#define CP_CODE_LAUNCH_FEED      2U     /* 发射小球 */
#define CP_CODE_LAUNCH_CLOSE     3U     /* 发球阀关 */
#define CP_CODE_COLLECT_OPEN     4U     /* 收球阀开 */
#define CP_CODE_COLLECT_FEED     5U     /* 收回小球 */
#define CP_CODE_COLLECT_CLOSE    6U     /* 收球阀关 */
#define CP_CODE_INTERVAL         7U     /* 流程间隔 */

/* 发给屏的运行快照（由 ScreenLink 组帧时读取） */
typedef struct
{
    uint8_t  u8StateCode;           /* 0xA0 设备流程状态 0~7 */
    uint16_t u16CountdownMin;       /* 0x6A 下次清洗剩余分钟（向上取整） */
    uint16_t u16LaunchCount;        /* 0x6B 发球次数（累计） */
    uint16_t u16LaunchTime;         /* 0x6C 最近一次发球保持时长(秒) */
    uint16_t u16IntervalSec;        /* 0x6D 间隔剩余秒数(倒计时秒) */
    uint16_t u16CollectTime;        /* 0x6E 最近一次收球保持时长(秒) */
    uint16_t u16CleanTotal;         /* 0x6F 清洗次数总计（完成轮数） */
} CleanReport_t;

void CleanProcessInit(void);

/* 主循环调用（内部按 10ms 运行；依赖 DeviceIoProcess 与 ScreenLink 已刷新） */
void CleanProcessProcess(void);

/* 取运行快照（供 ScreenLink 每帧上报） */
const CleanReport_t *CleanProcessGetReport(void);

/* 当前是否处于流程运行中（1=发球/收球阶段，0=待机/间隔/故障） */
uint8_t CleanProcessIsRunning(void);

/* 当前是否故障锁存（1=点位超时等故障） */
uint8_t CleanProcessIsFault(void);

#ifdef __cplusplus
}
#endif

#endif /* __CLEAN_PROCESS_H__ */
