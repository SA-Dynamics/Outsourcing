#include "ParamSettings.h"
#include "sys.h"
#include "Timer.h"


/*==============================================================================
 *  ParamSettings.c  ——  参数设置界面的密码登录状态机
 *
 *  一次完整的按键事件：
 *
 *      [组态] 按下"进入设置"按钮 -> 写 0x2500 = 0x0D0D
 *      [C51 ] 100ms 内读到这里   -> 清 0x2500，进入"查密码"
 *      [C51 ] 读 0x2000          -> 与 888 比较
 *      [C51 ] 无论对错            -> 清 0x2000（输入框回零）
 *      [C51 ] 正确才写 0x0084    -> 切到页面 4
 *      [C51 ] 回到"等按钮"
 *
 *  【为什么分两个状态，而不是一次读完】
 *  一次处理要连做 3 次 VP 操作（读标志、读密码、清密码，正确时再加写页面），
 *  每次都要等 GUI 核让出总线，单次可能到几十微秒。全塞进一拍会让这一拍
 *  明显变长，挤占 E0 应答的时序余量。拆成两拍后，每拍只做 2~3 次操作，
 *  代价是密码判定晚 1ms —— 对人工按键完全无感。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  常量
 *----------------------------------------------------------------------------*/

/* 固定密码。十进制 888 = 0x0378。
 * 组态的密码输入框按"数据变量"（2 字节无符号）绑定 0x2000，
 * 所以屏上输入 888 时，这个地址里存的就是 0x0378。 */
#define PARAM_SETTING_PASSWORD      888

/* 组态分配的 VP 地址 */
#define PWD_INPUT_VP                0x2000      /* 密码输入框，占 1 字 */
#define ENTER_FLAG_VP               0x2500      /* 进入按钮标志，占 1 字 */
#define ENTER_FLAG_MAGIC            0x0D0D      /* 按钮按下时组态写入的值 */

/* 系统变量 0x0084（PAC_Set），占 2 字，按 D3/D2/D1/D0 排列
 *   D3 = 0x5A            启动一次页面处理，CPU 处理完自动清零
 *   D2 = 0x01            处理模式：页面切换
 *   D1:D0 = 图片 ID      目标页面号
 * 合成 32 位就是 0x5A01_0004。C51 是大端，直接把这个 u32 的地址
 * 交给 sys_write_vp，写出去就是 D3 D2 D1 D0 的顺序，不需要拆字节。
 * （这一点和 STM32 相反 —— 那边必须手工拆，这里拆了反而错。）
 */
#define PAGE_CTRL_VP                0x0084
#define PAGE_CTRL_START             0x5A
#define PAGE_CTRL_MODE_PIC          0x01
#define PAGE_PARAM_SETTING          4

/* 0x2500 的轮询间隔。
 * 不连续读的原因：VP 读取要占用 GUI 核的总线，发起后必须等 APP_ACK，
 * GUI 正在刷屏时可能等到毫秒级。每 1ms 读一次既没有意义，还会和
 * 通信应答抢总线。
 * 100ms 的依据：人按下按钮到看到反应，200ms 以内都感觉是"立刻"。
 * 最坏情况（刚好错过一拍）多等 100ms，仍然远在感知阈值内；
 * 而好处是把常态总线占用从"每 1ms 一次"降到"每 100ms 一次"。 */
#define ENTER_POLL_MS               100


/*------------------------------------------------------------------------------
 *  状态
 *----------------------------------------------------------------------------*/
typedef enum
{
    PARAM_ST_WAIT_ENTER = 0,        /* 等按钮按下 */
    PARAM_ST_CHECK_PASSWORD,        /* 按钮已按下，读密码比对 */
    PARAM_ST_WAIT_RELEASE           /* 已处理，等按钮值回落，防止重复触发 */
} ParamStep_e;

/* 用 u8 存状态而不是 enum 变量：C51 的 enum 占 2 字节，
 * 这里只有三个取值，1 字节足够，赋值也更省指令。
 * 【注意】不写存储区 = 落 xdata（本工程是 Large 模式），
 * 所以下面几个状态变量都在 ParamSettingsInit() 里显式赋值，
 * 绝不依赖"上电是 0"这个假设 —— xdata 复位后是 RAM 残留，
 * 不是 0。 */
static u8  s_u8Step;

/* 轮询节拍。由 TimerIsPeriod 维护，不需要手动赋值。 */
static u32 s_u32PollTick;

/* 进入 WAIT_RELEASE 的时刻，用于超时兜底 */
static u32 s_u32ReleaseTick;

/* 全 0 缓冲，用来把某个 VP 清 0。
 * 必须是可寻址的实体数组 —— sys_write_vp 要的是指针，不能传常量 0。 */
static idata u8 s_au8Zero[2];


/*------------------------------------------------------------------------------
 *  初始化
 *
 *  必须在 sys_init() 之后调用：这里要用 GetCurTimerCount() 对齐节拍起点，
 *  而毫秒计数是 sys_init() 里启动的 T2 中断产生的。
 *----------------------------------------------------------------------------*/
void ParamSettingsInit(void)
{
    s_u8Step         = PARAM_ST_WAIT_ENTER;
    s_u32PollTick    = GetCurTimerCount();      /* 从此刻起算 100ms */
    s_u32ReleaseTick = 0;

    s_au8Zero[0] = 0;
    s_au8Zero[1] = 0;
}


/*------------------------------------------------------------------------------
 *  主处理，每 1ms 调用一次
 *----------------------------------------------------------------------------*/
void ParamSettingsHandler(void)
{
	/* 【为什么要显式 idata】
	 * 本工程是 Large 模式（uvproj 的 MemoryModel=2），局部变量不加
	 * 存储区修饰会落 xdata，每次读写都要 DPTR + MOVX。这几个变量
	 * 都是要立刻交给 sys_read_vp / sys_write_vp 的：
	 *   - 指针如果指向 xdata，C51 会生成 3 字节通用指针，解引用前
	 *     先判断存储区，比 idata 指针（2 字节、直接 MOV）慢一截；
	 *   - 每次 VP 操作都在 1ms 节拍里跑，能省则省。
	 * static 是因为 C51 的局部变量本来就静态分配，写不写都一样；
	 * 写明 static 是为了让"这块内存在函数外也是同一个"这件事显式可见。 */
	static idata u8  s_au8Vp[2];	/* 读回缓冲：1 个字 = 2 字节，高字节在前 */
	static idata u32 s_u32PageCmd;	/* 页面切换命令字 */
	u16 u16Flag;
	u16 u16Pwd;

	switch (s_u8Step)
	{
	case PARAM_ST_WAIT_ENTER:
		/* 按 100ms 分频。没到时间就直接返回，不碰任何 VP。
		 * 注意这里用 TimerIsPeriod 而不是 TimerIsTimeout：
		 * 后者"判断完不推进起点"，拿来做轮询会立刻每 1ms 都成立；
		 * 而且它带起点合理性检查，起点为 0 时会一直返回"未超时"，
		 * 导致轮询永远不触发（详见 Timer.h 的说明）。 */
		if (!TimerIsPeriod(&s_u32PollTick, ENTER_POLL_MS))
		{
			return;
		}

		sys_read_vp(ENTER_FLAG_VP, s_au8Vp, 1);		/* 1 字 = 2 字节 */

		/* 屏上读回来的就是大端字节流：s_au8Vp[0] 高字节、s_au8Vp[1] 低字节。
		 * 直接拼成 u16，不要交换（这是 C51 侧的正确写法）。 */
		u16Flag = ((u16)s_au8Vp[0] << 8) | (u16)s_au8Vp[1];

		if (u16Flag != ENTER_FLAG_MAGIC)
		{
			return;									/* 没按，继续等 */
		}

		/* 清标志，形成握手。
		 * 不清的后果：组态只在按下时写一次 0x0D0D，之后一直保持，
		 * 于是每 100ms 都会重新走一遍"读密码 -> 清密码"，
		 * 而且操作员刚输入的新密码会被立刻清掉，看起来像"输不进去"。 */
		sys_write_vp(ENTER_FLAG_VP, s_au8Zero, 1);

		s_u8Step = PARAM_ST_CHECK_PASSWORD;
		break;

	case PARAM_ST_CHECK_PASSWORD:
		sys_read_vp(PWD_INPUT_VP, s_au8Vp, 1);
		u16Pwd = ((u16)s_au8Vp[0] << 8) | (u16)s_au8Vp[1];

		/* 无论对错都先复位输入框。
		 * 顺序是"先读后清"，不能反 —— 清了再读就永远是 0，
		 * 而 0 恰好不等于 888，表现为"密码怎么输都错"。 */
		sys_write_vp(PWD_INPUT_VP, s_au8Zero, 1);

		if (u16Pwd == PARAM_SETTING_PASSWORD)
		{
			/* 0x5A01_0004 -> D3=5A D2=01 D1:D0=0004 -> 切到页面 4 */
			s_u32PageCmd = ((u32)PAGE_CTRL_START    << 24)
			             | ((u32)PAGE_CTRL_MODE_PIC << 16)
			             | ((u32)PAGE_PARAM_SETTING);

			/* 第三个参数是**字数**：2 字 = 4 字节，覆盖 0x0084 / 0x0085。
			 * 值本身由 DGUS 处理完自动清零，这里不用管。 */
			sys_write_vp(PAGE_CTRL_VP, (u8 *)&s_u32PageCmd, 2);
		}
		/* 不匹配：什么都不做。密码已经清掉了，界面停在原页面，
		 * 操作员看不到任何"错误提示" —— 这是当前需求；
		 * 如果以后要提示，在这里置一个报警码即可。 */

		/* 注意转到"等释放"而不是直接回 WAIT_ENTER。
		 * 原因：如果组态把按钮配成"按住期间一直是 0x0D0D"（点动式
		 * 也可能因为刷新时机让 0x0D0D 残留几拍），直接回 WAIT_ENTER
		 * 就会在 100ms 后再触发一次。虽然密码已被清 0、不会误切页，
		 * 但会白白多做两次 VP 操作，也会让"按键一次"这个语义变得不确定。 */
		s_u32ReleaseTick = GetCurTimerCount();
		s_u8Step = PARAM_ST_WAIT_RELEASE;
		break;

	case PARAM_ST_WAIT_RELEASE:
		if (!TimerIsPeriod(&s_u32PollTick, ENTER_POLL_MS))
		{
			return;
		}

		sys_read_vp(ENTER_FLAG_VP, s_au8Vp, 1);
		u16Flag = ((u16)s_au8Vp[0] << 8) | (u16)s_au8Vp[1];

		if (u16Flag != ENTER_FLAG_MAGIC)
		{
			s_u8Step = PARAM_ST_WAIT_ENTER;			/* 已回落，可以再次触发 */
		}
		else if (TimerIsTimeout(s_u32ReleaseTick, 3000))
		{
			/* 兜底：3 秒还没回落，说明组态把按钮配成了"保持型"
			 * （按下写 0x0D0D 后不再改）。不强制恢复的话，界面会
			 * 永远停在 WAIT_RELEASE，"进入设置"按钮彻底失效 ——
			 * 这是可用性故障，比重复触发严重得多。
			 * 强制回 WAIT_ENTER 后，每 3 秒会重新触发一次。
			 * 若真遇到这种组态，正确做法是把按钮改成点动式，
			 * 或者由组态在离开界面时清 0x2500。 */
			s_u8Step = PARAM_ST_WAIT_ENTER;
		}
		break;

	default:
		/* 状态变量被意外写坏时自愈，不要卡死在未知状态里 */
		s_u8Step = PARAM_ST_WAIT_ENTER;
		break;
	}
}
