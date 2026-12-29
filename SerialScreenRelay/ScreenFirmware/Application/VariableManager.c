#include "VariableManager.h"
#include "sys.h"

/*==============================================================================
 *  VariableManager.c  ——  HMI 变量地址契约与底层 VP 读写
 *============================================================================*/

void VariableManagerInit(void)
{
	/* 当前阶段不维护影子缓存；HMI 初值由组态工程负责，
	 * 配置区由 ConfigManagerInit 从上电 Flash 拉取后覆盖。 */
}


/*------------------------------------------------------------------------------
 *  读 0x1500~0x1508 共 9 个字（一次总线占用搬完）
 *----------------------------------------------------------------------------*/
void VmReadStatusArea(u8 *pBuf)
{
	sys_read_vp(VM_STATUS_BASE, pBuf, VM_STATUS_SPAN_WORDS);
}


/*------------------------------------------------------------------------------
 *  写一个点位状态到 VP 0x3500 + idx*2
 *  第三参数是字数：1 字 = 2 字节；u16 在 C51 中就是高字节在前。
 *----------------------------------------------------------------------------*/
void VmWriteInputPoint(u8 u8Index, u8 u8Value)
{
	static idata u16 s_u16Val;

	if (u8Index >= VM_INPUT_COUNT)
	{
		return;
	}

	s_u16Val = (u16)u8Value;
	sys_write_vp((u16)(VM_INPUT_BASE + (u16)u8Index * 2U),
	             (u8 *)&s_u16Val, 1);
}


/*------------------------------------------------------------------------------
 *  写运行上报到 VP 0x3510 + idx*2（idx = 0~5）
 *----------------------------------------------------------------------------*/
void VmWriteReportValue(u8 u8Index, u16 u16Value)
{
	static idata u16 s_u16Val;

	if (u8Index >= VM_REPORT_COUNT)
	{
		return;
	}

	s_u16Val = u16Value;
	sys_write_vp((u16)(VM_REPORT_BASE + (u16)u8Index * 2U),
	             (u8 *)&s_u16Val, 1);
}


void VmWriteBallAnim(u16 u16Value)
{
	static idata u16 s_u16Val;

	s_u16Val = u16Value;
	sys_write_vp(VM_BALL_ANIM_VP, (u8 *)&s_u16Val, 1);
}


/* 0x1602 与 0x1604 内容相同，分别写（中间 0x1603 保留不动） */
void VmWriteStatusBits(u16 u16Bits)
{
	static idata u16 s_u16Val;

	s_u16Val = u16Bits;
	sys_write_vp(VM_STATUS_EN_VP, (u8 *)&s_u16Val, 1);
	sys_write_vp(VM_STATUS_CN_VP, (u8 *)&s_u16Val, 1);
}


/*------------------------------------------------------------------------------
 *  读按键输入区 0x1700~0x1706 共 7 字（有效项在下标 0/2/4/6）
 *  0x1700 清洗 / 0x1702 复位 / 0x1704 发球阀开 / 0x1706 收球阀开
 *----------------------------------------------------------------------------*/
void VmReadBtnArea(u16 *pBuf7)
{
	if (pBuf7 == 0)
	{
		return;
	}
	sys_read_vp(VM_BTN_BASE, (u8 *)pBuf7, VM_BTN_WORDS);
}


void VmReadRtcRegs(u16 *pBuf15)
{
	if (pBuf15 == 0)
	{
		return;
	}
	/* 校准页变量是“偶数地址步进”：0x2100/0x2102/0x2104/.../0x210E，
	 * 相邻变量之间隔 1 个保留字，必须从 0x2100 一次读 15 个字：
	 *   [0]=0x2100 加载触发   [2]=0x2102 年  [4]=0x2104 月
	 *   [6]=0x2106 日         [8]=0x2108 时  [10]=0x210A 分
	 *   [12]=0x210C 秒        [14]=0x210E 下发触发
	 * （奇数下标是空位，不要当数据用） */
	sys_read_vp(VM_RTC_LOAD_TRIG_VP, (u8 *)pBuf15, 15);
}


void VmWriteRtcFields(u16 *pFields6)
{
	u8 i;

	if (pFields6 == 0)
	{
		return;
	}
	/* 逐项写到各自的偶数地址 0x2102 + i*2（年/月/日/时/分/秒）。
	 * 不能当连续 6 字从 0x2102 一次写：那会写到 0x2103/0x2105 等保留空位，
	 * 并把第 3 项写到 0x2104、第 5 项写到 0x2106，造成 0x2106 显示“分”。 */
	for (i = 0; i < VM_RTC_FIELD_COUNT; i++)
	{
		sys_write_vp((u16)(VM_RTC_YEAR_BASE + (u16)i * 2U),
		             (u8 *)&pFields6[i], 1);
	}
}


void VmClearRtcTrig(u16 u16Vp)
{
	static idata u16 s_u16Zero;

	s_u16Zero = 0;
	sys_write_vp(u16Vp, (u8 *)&s_u16Zero, 1);
}


/*------------------------------------------------------------------------------
 *  写 DGUS 系统 RTC 0x0010（4 字）：年 月 日 星期 时 分 秒 保留
 *      星期：0=周一 ... 6=周日
 *      用 Sakamoto 公式，返回 0=周日..6=周六，再转成周一为 0：
 *          week = (w + 6) % 7
 *      例：2026-12-22 算得 w=2（周二） -> week=1，与协议示例一致。
 *----------------------------------------------------------------------------*/
void VmWriteSysRtc(const u8 *pTime6)
{
	static idata u8 s_au8Rtc[8];
	static code u8 s_au8Tab[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
	u8  u8Year;
	u8  u8Month;
	u8  u8Day;
	u8  u8Hour;
	u8  u8Min;
	u8  u8Sec;
	u16 u16Y;
	u16 u16Sum;
	u8  u8W;

	if (pTime6 == 0)
	{
		return;
	}

	u8Year  = pTime6[0];
	u8Month = pTime6[1];
	u8Day   = pTime6[2];
	u8Hour  = pTime6[3];
	u8Min   = pTime6[4];
	u8Sec   = pTime6[5];

	/* 基本合法性检查：非法时间不写，避免主界面显示乱码 */
	if ((u8Year > 99U) || (u8Month < 1U) || (u8Month > 12U) ||
	    (u8Day < 1U) || (u8Day > 31U) ||
	    (u8Hour > 23U) || (u8Min > 59U) || (u8Sec > 59U))
	{
		return;
	}

	u16Y   = (u16)u8Year + 2000U;
	if (u8Month < 3U)
	{
		u16Y--;                          /* 1/2 月按上一年的 13/14 月处理 */
	}
	u16Sum = u16Y;
	u16Sum += (u16)(u16Y / 4U);
	u16Sum -= (u16)(u16Y / 100U);
	u16Sum += (u16)(u16Y / 400U);
	u16Sum += (u16)s_au8Tab[u8Month - 1U];
	u16Sum += (u16)u8Day;
	u8W = (u8)(u16Sum % 7U);             /* 0=周日 .. 6=周六 */
	u8W = (u8)((u8W + 6U) % 7U);         /* 0=周一 .. 6=周日 */

	s_au8Rtc[0] = u8Year;
	s_au8Rtc[1] = u8Month;
	s_au8Rtc[2] = u8Day;
	s_au8Rtc[3] = u8W;
	s_au8Rtc[4] = u8Hour;
	s_au8Rtc[5] = u8Min;
	s_au8Rtc[6] = u8Sec;
	s_au8Rtc[7] = 0U;

	sys_write_vp(VM_RTC_SYS_VP, (u8 *)s_au8Rtc, VM_RTC_SYS_WORDS);
}


/*------------------------------------------------------------------------------
 *  配置区地址映射
 *      0~12  -> 0x2002 + idx*2   （0x2002~0x201A）
 *      13    -> 0x2030
 *      14    -> 0x2032（4 字节，占 2 个连续字：0x2032 高字 / 0x2033 低字）
 *      15    -> 0x2036
 *----------------------------------------------------------------------------*/
u16 VmConfigAddr(u8 u8Index)
{
	if (u8Index < VM_CONFIG_CLEAN_COUNT)
	{
		return (u16)(VM_CONFIG_CLEAN_BASE + (u16)u8Index * 2U);
	}

	if (u8Index == 13U)
	{
		return 0x2030;
	}
	if (u8Index == 14U)
	{
		return 0x2032;
	}
	if (u8Index == 15U)
	{
		return 0x2036;
	}

	return 0;
}


u32 VmBaudIndexToRate(u8 u8Index)
{
	if (u8Index == VM_BAUD_IDX_9600)
	{
		return 9600UL;
	}
	if (u8Index == VM_BAUD_IDX_19200)
	{
		return 19200UL;
	}
	if (u8Index == VM_BAUD_IDX_115200)
	{
		return 115200UL;
	}
	return 0UL;
}


u8 VmBaudRateToIndex(u32 u32Rate)
{
	if (u32Rate == 9600UL)
	{
		return VM_BAUD_IDX_9600;
	}
	if (u32Rate == 19200UL)
	{
		return VM_BAUD_IDX_19200;
	}
	if (u32Rate == 115200UL)
	{
		return VM_BAUD_IDX_115200;
	}
	return 0U;
}


/* 读 0x2032 的 4 字节原始波特率（2 字大端：高字在前） */
static u32 VmReadBaudRateVp(void)
{
	static idata u16 s_au16Buf[2];

	sys_read_vp(VM_CONFIG_MODBUS_BAUD_VP, (u8 *)s_au16Buf, 2);
	return (((u32)s_au16Buf[0] << 16) | (u32)s_au16Buf[1]);
}


/* 写 0x2032 的 4 字节原始波特率（2 字大端：高字在前） */
static void VmWriteBaudRateVp(u32 u32Rate)
{
	static idata u16 s_au16Buf[2];

	s_au16Buf[0] = (u16)((u32Rate >> 16) & 0xFFFFUL);
	s_au16Buf[1] = (u16)(u32Rate & 0xFFFFUL);
	sys_write_vp(VM_CONFIG_MODBUS_BAUD_VP, (u8 *)s_au16Buf, 2);
}


void VmWriteBaudIndexVp(u16 u16Index)
{
	static idata u16 s_u16Val;

	s_u16Val = u16Index;
	sys_write_vp(VM_BAUD_INDEX_VP, (u8 *)&s_u16Val, 1);
}


u16 VmReadBaudIndexVp(void)
{
	static idata u16 s_u16Val;

	sys_read_vp(VM_BAUD_INDEX_VP, (u8 *)&s_u16Val, 1);
	return s_u16Val;
}


void VmWriteBaudRateFromIndex(u8 u8Index)
{
	u32 u32Rate;

	u32Rate = VmBaudIndexToRate(u8Index);
	if (u32Rate != 0UL)
	{
		VmWriteBaudRateVp(u32Rate);
	}
}


u16 VmReadConfigValue(u8 u8Index)
{
	static idata u16 s_u16Val;
	u16 u16Addr;

	if (u8Index >= VM_CONFIG_COUNT)
	{
		return 0;
	}

	/* 0x2032 是 4 字节变量：读 2 字拼成 32 位原始值，再转成索引 1/2/3 */
	if (u8Index == VM_CONFIG_MODBUS_BAUD_IDX)
	{
		return (u16)VmBaudRateToIndex(VmReadBaudRateVp());
	}

	u16Addr = VmConfigAddr(u8Index);
	if (u16Addr == 0)
	{
		return 0;
	}

	sys_read_vp(u16Addr, (u8 *)&s_u16Val, 1);
	return s_u16Val;
}


void VmWriteConfigValue(u8 u8Index, u16 u16Value)
{
	u16 u16Addr;

	if (u8Index >= VM_CONFIG_COUNT)
	{
		return;
	}

	/* 0x2032：参数是索引 1/2/3，按对应原始值写 4 字节到 VP */
	if (u8Index == VM_CONFIG_MODBUS_BAUD_IDX)
	{
		VmWriteBaudRateFromIndex((u8)u16Value);
		return;
	}

	u16Addr = VmConfigAddr(u8Index);
	if (u16Addr == 0)
	{
		return;
	}

	sys_write_vp(u16Addr, (u8 *)&u16Value, 1);
}


void VmClearSaveFlag(void)
{
	static idata u8 s_au8Zero[2];

	s_au8Zero[0] = 0;
	s_au8Zero[1] = 0;
	sys_write_vp(VM_SAVE_FLAG_VP, s_au8Zero, 1);
}


void VmClearSerialSaveFlag(void)
{
	static idata u8 s_au8Zero[2];

	s_au8Zero[0] = 0;
	s_au8Zero[1] = 0;
	sys_write_vp(VM_SERIAL_SAVE_FLAG_VP, s_au8Zero, 1);
}


/*------------------------------------------------------------------------------
 *  英文报警页（8 页 × 7 条）：全局序号 0~55 -> 页 p=idx/7、页内 s=idx%7，
 *  地址 = 0x4000 + p*0x200 + s*0x40，各占 0x40 字
 *----------------------------------------------------------------------------*/
static u16 VmAlarmAddr(u16 u16Base, u8 u8Index)
{
	u8  u8Page;
	u8  u8Slot;

	u8Page = 0;
	u8Slot = u8Index;
	while (u8Slot >= VM_ALARM_ENTRY_COUNT)
	{
		u8Slot = (u8)(u8Slot - VM_ALARM_ENTRY_COUNT);
		u8Page++;
	}
	return (u16)(u16Base + (u16)u8Page * VM_ALARM_PAGE_WORDS
	             + (u16)u8Slot * VM_ALARM_ENTRY_WORDS);
}


void VmReadAlarmEntry(u8 u8Index, u8 *pBuf)
{
	if ((u8Index >= VM_ALARM_MAX_COUNT) || (pBuf == 0))
	{
		return;
	}
	sys_read_vp(VmAlarmAddr(VM_ALARM_BASE, u8Index), pBuf, VM_ALARM_ENTRY_WORDS);
}


void VmWriteAlarmEntry(u8 u8Index, u8 *pBuf)
{
	if ((u8Index >= VM_ALARM_MAX_COUNT) || (pBuf == 0))
	{
		return;
	}
	sys_write_vp(VmAlarmAddr(VM_ALARM_BASE, u8Index), pBuf, VM_ALARM_ENTRY_WORDS);
}


void VmWriteAlarmCnEntry(u8 u8Index, u8 *pBuf)
{
	if ((u8Index >= VM_ALARM_MAX_COUNT) || (pBuf == 0))
	{
		return;
	}
	sys_write_vp(VmAlarmAddr(VM_ALARM_CN_BASE, u8Index), pBuf, VM_ALARM_ENTRY_WORDS);
}


void VmClearAlarmTrig(void)
{
	static idata u8 s_au8Zero[2];

	s_au8Zero[0] = 0;
	s_au8Zero[1] = 0;
	sys_write_vp(VM_ALARM_CLEAR_VP, s_au8Zero, 1);
}
