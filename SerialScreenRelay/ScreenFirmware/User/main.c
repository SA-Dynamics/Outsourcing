#include "sys.h"
#include "Timer.h"
#include "Uart2.h"
#include "Protocol.h"
#include "VariableManager.h"
#include "DeviceHandler.h"
#include "ConfigManager.h"
#include "ParamSettings.h"

/*==============================================================================
 *  main.c  ——  T5L OS 核主程序（屏侧，协议从机）
 *
 *  【整体结构】
 *
 *      sys_init()            1ms 时基先跑起来，之后所有计时都靠它
 *      ProtocolInit()        协议状态机复位
 *      Uart2Init()           打开 UART2 中断，开始收 MCU 的帧
 *      VariableManagerInit() 建立 VP 影子缓存，刷新界面初值
 *      DeviceHandlerInit()   命令边沿检测复位
 *      主循环                每 1ms 做一次：超时检查 + 收帧应答 + 界面逻辑
 *
 *  【为什么主循环不做别的事】
 *  屏侧的实时性要求全部集中在"及时应答 MCU 的请求"上。10ms 一帧，
 *  如果某一帧超时没回，MCU 侧会判丢包、重发，甚至判定通信中断。
 *  所以主循环里绝对不能出现阻塞等待，所有耗时操作都要拆成状态机。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  UART2 波特率
 *
 *  必须与 MCU 侧 MCU_MainBoard/Core/Inc/screen_link.h 里的定义完全一致。
 *  两边任何一个改动而另一个没改，表现是"屏幕数据全不刷新"，但串口
 *  收不到任何错误——因为波特率不对时收到的是乱码，连帧头都匹配不上。
 *
 *  115200 下的一帧时序预算（详见 DeviceHandler.c 的 SendReply 注释）：
 *      请求帧 18 字节 ≈ 1.6ms
 *      应答帧 42 字节 ≈ 3.6ms
 *      往返合计       ≈ 5.2ms   ->  10ms 周期余量 4.8ms
 *  如果以后要加长上报内容，优先把这里改成 460800，
 *  T5L 与 STM32 都能整除分频，不需要改硬件。
 *----------------------------------------------------------------------------*/
#define SCREEN_UART_BAUD        115200UL


/*------------------------------------------------------------------------------
 *  主程序
 *----------------------------------------------------------------------------*/
void main(void)
{
	u32 u32LastTick;
	u32 u32NowTick;

	/* ---- 1. 系统初始化 ----
	 * 必须先跑，它启动 1ms 节拍。此后 GetTick() 才有意义，
	 * 所有 xdata 变量也才可访问。 */
	sys_init();

	/* ---- 1.5 计时模块 ----
	 * 只清零"起点不可信"的异常计数，不依赖 C_STARTUP 的隐式清零。
	 * 必须放在 sys_init() 之后：sys_init 之前 xdata 还没映射，
	 * 之后 1ms 节拍才是真实时间。 */
	TimerInit();

	/* ---- 2. 协议与串口 ----
	 * 先初始化协议状态机，再开串口中断。顺序反了的话，
	 * 中断可能在状态机还是随机值时进来。 */
	ProtocolInit();
	Uart2Init(SCREEN_UART_BAUD);

	/* ---- 3. 变量与界面 ----
	 * VariableManagerInit 只初始化 RAM 影子缓存，**不写 VP**。
	 * 0x15xx 的初值由 DGUS 组态工程负责，C51 上电再覆盖一次会把
	 * 组态里配好的初值冲掉；当前阶段屏侧对这些地址只读不写。 */
	VariableManagerInit();
	ConfigManagerInit();
	DeviceHandlerInit();
	ParamSettingsInit();

	u32LastTick = GetTick();

	/* ---- 4. 主循环 ----
	 * 用"tick 变化才执行"的方式做 1ms 节拍，而不是空转死等。
	 * 这样即使某一轮因为发送应答多花了 4ms，回来后会连续补几拍，
	 * 计时不会累积漂移。 */
	while (1)
	{
		u32NowTick = GetTick();

		if (u32NowTick != u32LastTick)
		{
			u32LastTick = u32NowTick;

			/* 残帧超时保护：半截帧不能一直挂着，否则通信会假死 */
			ProtocolTick1ms();

			/* 收帧、解析点位/确认、组应答。
			 * 没有新帧时这里只做几次判断就返回，开销可忽略。 */
			DeviceHandlerProcess();

			/* 配置保存：100ms 轮询 0x2054，检测到 0x0D0D 后
			 * 写屏内 Flash、清标志、置待确认事件。 */
			ConfigManagerProcess();

			/* 界面侧的参数录入/密码校验状态机。
			 * 内部按 100ms 分频轮询 0x2500，不是每拍都读 VP。 */
			ParamSettingsHandler();
		}
	}
}
