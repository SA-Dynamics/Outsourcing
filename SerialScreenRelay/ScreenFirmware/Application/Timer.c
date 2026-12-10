#include "Timer.h"

/*==============================================================================
 *  Timer.c  ——  毫秒计时与超时判断
 *
 *  底层时基来自 sys.c：T2 每 1ms 中断一次，把 idata 里的 u32 自增。
 *  这里不产生时间，只负责"取时间"和"算差值"，所以没有任何中断代码。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  "起点不可信"的累计次数
 *
 *  【为什么用 static 而不是让调用方自己数】
 *  这个计数要能反映"任何一处超时判断遇到过异常起点"，放在模块内部
 *  才不会被漏统计。上层只读，不写。
 *
 *  【为什么必须显式写 idata —— 这不是风格问题，是踩过的坑】
 *  不写存储区类型时，C51 可能把它放进 xdata。而 xdata 在 T5L 上有两个
 *  特殊约束：
 *     - 带初值的 xdata 走 ?XD?INIT，由 C_STARTUP 在 main() 之前拷贝，
 *       而那时 sys_init() 还没把 32KB RAM 映射出来，**初值全部丢失**
 *       （本项目已经因此出过一次"常量表读出来全是垃圾地址"的事故）；
 *     - 不带初值的 xdata 不会被任何启动代码清零，上电后是 RAM 残留值。
 *  两种情况下这个计数器都可能从 65535 开始 → 一上电就是"饱和"状态，
 *  把真正的异常掩盖掉。
 *  显式 idata 之后：它落在 8051 片内 256 字节 RAM，复位即可访问，
 *  C_STARTUP 也会清零 ?ID? 段，不依赖 sys_init 的映射时机。
 *
 *  【为什么还要在 TimerInit 里再清一次】
 *  不依赖启动代码的行为。别人换编译器版本、改 startup.a51、或者把
 *  TimerInit 调到别的顺序，都不会影响结果的确定性。
 *
 *  【饱和而不是回绕】
 *  计数到 0xFFFF 就不再增加。如果它绕回 0，现象是"这个问题从来没发生过"
 *  —— 把最需要追的线索抹掉了。饱和至少保留"发生过很多次"这个事实。
 *----------------------------------------------------------------------------*/
static idata u16 s_u16AnomalyCount;


void TimerInit(void)
{
	s_u16AnomalyCount = 0;
}


u16 TimerGetAnomalyCount(void)
{
	return s_u16AnomalyCount;
}


void TimerClearAnomaly(void)
{
	s_u16AnomalyCount = 0;
}


/**
  * @brief  取当前毫秒计数
  * @param  None
  * @retval 开机以来累计毫秒数（u32，约 49.7 天回绕一次）
  *
  * 直接透传 GetTick()。GetTick() 内部关中断读 u32，
  * 保证不会读到"低字节已进位、高字节还没进"的半新半旧值。
  */
u32 GetCurTimerCount(void)
{
	return GetTick();
}


/**
  * @brief  把计时起点记到调用方给的变量里
  * @param  pCount 指向保存起点的 u32 变量
  * @retval None
  *
  * 【为什么判空】
  * 传 0 会写地址 0，而 8051 的地址 0 是 bank0 的 R0 ——
  * 直接改掉工作寄存器，现象是"某个不相关的变量莫名变化"，
  * 排查时会一路怀疑到编译器优化上去。
  *
  * 【关于指针开销】
  * C51 里 `u32 *` 是通用指针（3 字节，带存储区标识），
  * 解引用时要先判断变量在 data / idata / xdata 哪一块，比直接赋值慢。
  * 所以这个函数适合"偶尔重置一次"的场合；高频路径直接用
  * `t0 = GetCurTimerCount();` 更省。
  */
void ResetTimerCount(u32 *pCount)
{
	if (pCount != 0)
	{
		*pCount = GetTick();
	}
}


/**
  * @brief  求两个时刻之间的毫秒差
  * @param  u32LastCount 较早的时刻
  * @param  u32CurCount  较晚的时刻
  * @retval 差值，单位 ms
  *
  * 【为什么直接减就够，不需要判哪个大】
  * u32 的无符号减法本身就是模 2^32 运算。
  * 设 last = 0xFFFFFF00、cur = 0x00000100（已经绕过一圈），
  * cur - last 在 32 位无符号下 = 0x200 = 512，正好是真实经过的毫秒数。
  *
  * 【原写法的等价性证明】
  * 原来写的是：
  *     (cur >= last) ? (cur - last) : (0xFFFFFFFF - last + cur + 1)
  * 第二支在数学上恒等于第一支：
  *     0xFFFFFFFF - last + cur + 1
  *   = (2^32 - 1) - last + cur + 1
  *   = 2^32 - last + cur
  *   ≡ cur - last   (mod 2^32)
  * 所以整个三元表达式等价于 cur - last —— 它没有"额外提供保护"，
  * 保护本来就来自无符号减法自身。区别只是 C51 上要多跑
  * 三次 32 位软件加减（?L?SUB 库），白烧几十个机器周期。
  *
  * 【唯一限制】
  * 两次采样的跨度必须小于 2^32 ms（约 49.7 天）。超过这个跨度，
  * 差值会绕回来算成一个很小的数。没有真实场景会这样用。
  */
u32 GetTimerTickDelta(const u32 u32LastCount, const u32 u32CurCount)
{
	return (u32)(u32CurCount - u32LastCount);
}


/**
  * @brief  判断从 u32StartMs 起是否已超时
  * @param  u32StartMs   计时起点
  * @param  u32TimeoutMs 超时阈值（ms）
  * @retval 1 = 已超时，0 = 未超时（含"起点不可信"的降级返回）
  *
  * 【这是防 tick 溢出的真正手段】
  * 先减后比，减法在模 2^32 下天然跨回绕，所以 t0 在回绕点前后都正确。
  * 反例（错误写法）：
  *     if (GetCurTimerCount() >= u32StartMs + u32TimeoutMs)   ← 错
  * 这一写法在 tick 绕回后，右边会变成一个很小的数，
  * 于是"当前 >= 小数"立刻成立，超时瞬间误触发；换个时刻又会永远不成立。
  * 把减法关进这个函数里，调用方就没机会写错。
  *
  * 【u32TimeoutMs = 0】恒返回 1，即"立即超时"，属合理语义。
  *
  * 【针对"极低误判"的两道防线】
  *
  *  第一道：回绕。差值法本身已正确，无需额外处理。
  *          回绕不是需要"应对"的异常，它是无符号减法的自然属性。
  *
  *  第二道：起点不可信。这才是真正会出事的地方，处理原则是
  *          "异常时不判超时，而不是判超时"：
  *
  *              if (elapsed > TIMER_SANE_LIMIT_MS) {
  *                  异常计数 +1;
  *                  return 0;          <- 明确返回"未超时"
  *              }
  *
  *          为什么方向必须是 0 而不是 1：
  *          超时判定最终会驱动"切断阀门 / 停机 / 报警"。若因一个被写坏的
  *          起点就动作，等于设备自己制造事故；若因起点异常而暂不动作、
  *          同时把异常计数上报，结果是维护人员来处理，过程可控。
  *          两者后果的量级完全不同。
  *
  *          这个选择有代价：真出异常时保护会"慢一拍"。所以异常计数
  *          必须被消费 —— 上层要定期读 TimerGetAnomalyCount()，
  *          一旦增长就点亮界面报警或写进屏内 NOR。只加检查不上报，
  *          等于把保护关掉却不告诉任何人。
  *
  * 【为什么不做"确认窗口"】
  * 曾考虑要求 elapsed >= timeout + 固定确认量才返回真。这没有意义：
  * tick 单调递增，真超时只会晚一点触发；而真误判来自起点被写坏，
  * 那种情况下 elapsed 会直接冲到几十亿，早被上限拦住。
  * 要"连续两拍确认"，应放在状态机调用侧（见 Timer.h 末尾的标准用法），
  * 放这里会引入隐式状态，反而更难验证。
  */
u8 TimerIsTimeout(const u32 u32StartMs, const u32 u32TimeoutMs)
{
	u32 u32Elapsed;

	u32Elapsed = (u32)(GetCurTimerCount() - u32StartMs);

	/* 第二道防线：起点合理性检查。
	 * 仅当 u32TimeoutMs 本身小于上限时才启用 —— 否则"24 小时超时"
	 * 这类合法用法会被误当成异常吞掉。 */
	if ((u32TimeoutMs < TIMER_SANE_LIMIT_MS) &&
	    (u32Elapsed     > TIMER_SANE_LIMIT_MS))
	{
		if (s_u16AnomalyCount != 0xFFFF)
		{
			s_u16AnomalyCount++;    /* 饱和计数，不回绕到 0 */
		}

		return 0;                       /* 关键：异常时不产生"超时"动作 */
	}

	if (u32Elapsed >= u32TimeoutMs)
	{
		return 1;
	}

	return 0;
}


/**
  * @brief  超时判断（失效安全版）—— 起点不可信时按"已超时"处理
  * @param  u32StartMs   计时起点
  * @param  u32TimeoutMs 超时阈值（ms）
  * @retval 1 = 已超时或无法判断，0 = 确定未超时
  *
  * 【和 TimerIsTimeout 的区别只有一处：异常时返回什么】
  *  TimerIsTimeout         异常 -> 返回 0（当作没超时，不做动作）
  *  TimerIsTimeoutFailSafe 异常 -> 返回 1（当作已超时，立即动作）
  *
  * 【为什么必须由调用方显式选，不能只留一个默认】
  * "异常时该不该动作"取决于这个超时在保护什么，两种场合方向完全相反：
  *
  *   保护性超时（阀门卡死、限位不到、流程停滞）
  *       -> 用 FailSafe 版。设备停在危险中间态时，"无法判断"本身
  *          就是最危险的情况，必须按最坏情况处置（切断/报警）。
  *          这时若用普通版，起点一坏就永远不动作，保护等于没有。
  *
  *   非保护性计时（界面刷新、日志节流、通信统计窗口）
  *       -> 用普通版。异常时不做动作，避免因为一个坏数去切流程。
  *
  * 如果把两者混成一个函数、由库替使用者决定方向，那么无论选哪个方向
  * 都会有一半场合是错的 —— 而且错在"安全侧"，很难在测试里发现。
  * 所以这里明确拆成两个入口，逼调用方在写代码时想清楚。
  *
  * 【异常计数在两种版本里都会递增】
  * 方向不同，但"记下这次异常"是一致的。上层照旧要定期读
  * TimerGetAnomalyCount() 并上报。
  */
u8 TimerIsTimeoutFailSafe(const u32 u32StartMs, const u32 u32TimeoutMs)
{
	u32 u32Elapsed;

	u32Elapsed = (u32)(GetCurTimerCount() - u32StartMs);

	if ((u32TimeoutMs < TIMER_SANE_LIMIT_MS) &&
	    (u32Elapsed     > TIMER_SANE_LIMIT_MS))
	{
		if (s_u16AnomalyCount != 0xFFFF)
		{
			s_u16AnomalyCount++;
		}

		return 1;               /* 无法判断 -> 按最坏情况处置 */
	}

	if (u32Elapsed >= u32TimeoutMs)
	{
		return 1;
	}

	return 0;
}


/**
  * @brief  周期节拍判断
  * @param  pLastMs     上次放行时刻，调用方提供一个静态 u32（初值 0 即可）
  * @param  u32PeriodMs 周期（ms）
  * @retval 1 = 该执行一次（内部已把 *pLastMs 更新为现在），0 = 未到
  *
  * 【为什么要单独一个函数，不能复用 TimerIsTimeout】
  * 两者语义不同，混用会出隐蔽的"永远不执行"：
  *
  *   TimerIsTimeout(start, ms)  读起点，判断，**不改起点**。
  *                              超过阈值后一直返回 1，靠调用方自己重置起点。
  *   TimerIsPeriod(&last, ms)   判断，**并负责推进起点**，调用方不用管。
  *
  * 更要命的一点：TimerIsTimeout 带起点合理性检查，当 start = 0（未初始化）
  * 且设备已运行一段时间时，elapsed 会超出 TIMER_SANE_LIMIT_MS，函数返回 0。
  * 用它做轮询节拍 -> 轮询永远不触发，而且不报错、不报警，现场表现为
  * "按钮怎么按都没反应"，查起来极难。TimerIsPeriod 不会踩这个坑：
  * 它把"起点未初始化"直接解释为"首次调用"，立即放行一次并重新对齐。
  *
  * 【为什么用 *pLastMs = now，而不是 *pLastMs += period】
  * += 能保持严格等间隔，但一旦某一拍被阻塞（比如碰上一次较长的 VP 写），
  * 之后会连续触发去"追赶"欠下的节拍，形成一次小风暴。
  * = now 牺牲一点长期精度（平均周期略大于设定值），换来"永远不会追赶"。
  * 本项目的用途是轮询按钮/状态，不需要严格等间隔，稳定优先。
  *
  * 【精度上限】调用频率决定抖动。在 1ms 节拍里调用，抖动 <= 1ms。
  * 若放到几十毫秒才调一次，就别指望 100ms 周期能准。
  */
u8 TimerIsPeriod(u32 *pLastMs, const u32 u32PeriodMs)
{
	u32 u32Now;
	u32 u32Elapsed;

	if (pLastMs == 0)
	{
		return 0;                       /* 传空指针：不执行，也不写内存 */
	}

	u32Now     = GetCurTimerCount();
	u32Elapsed = (u32)(u32Now - *pLastMs);

	/* 首次调用（*pLastMs 还是 0）或起点不可信：
	 * 立即放行一次并重新对齐，避免把自己锁死在"永不触发"。
	 * 注意这里不计入 TimerGetAnomalyCount() —— 周期任务遇到"第一次执行"
	 * 是正常现象，不应当成异常上报，否则一上电就报"时基异常"。 */
	if (u32Elapsed > TIMER_SANE_LIMIT_MS)
	{
		*pLastMs = u32Now;
		return 1;
	}

	if (u32Elapsed >= u32PeriodMs)
	{
		*pLastMs = u32Now;
		return 1;
	}

	return 0;
}
