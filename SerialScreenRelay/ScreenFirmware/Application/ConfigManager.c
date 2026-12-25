#include "ConfigManager.h"
#include "VariableManager.h"
#include "Protocol.h"
#include "Timer.h"
#include "sys.h"

/*==============================================================================
 *  ConfigManager.c  ——  配置保存/上电加载/事件待确认
 *
 *  【T5L 内部 NOR Flash 操作接口】
 *  系统变量 0x0008 是 NOR Flash 操作命令口（8 字节）：
 *      byte0     操作码：0xA5 写 / 0x5A 读
 *      byte1~3   NOR Flash 地址（32 位，必须为偶数；1 地址 = 2 字节）
 *      byte4~5   缓存区 VP 地址（本模块用 0xFF00，256 字 = 512 字节）
 *      byte6~7   读写字数（必须为偶数）
 *  操作完成后 byte0 自动清 0；读写都要经 0xFF00 缓存区中转。
 *  注意 0xFF00~0xFFFF 不能被组态占用（组态工程未使用该区间）。
 *============================================================================*/


/*------------------------------------------------------------------------------
 *  常量
 *----------------------------------------------------------------------------*/
#define CFG_POLL_MS             100     /* 0x2054 轮询间隔 */
#define CFG_FLASH_ADDR          0x000000UL
#define CFG_FLASH_MAGIC         0x4346  /* 'CF' */
#define CFG_FLASH_VERSION       0x0101
#define CFG_FLASH_WORDS         20      /* 必须为偶数 */
#define CFG_FLASH_CRC_BYTES     36      /* magic/version + 16 项 = 18 字 = 36 字节 */

#define CFG_NOR_CMD_VP          0x0008
#define CFG_NOR_CACHE_VP        0xFF00
#define CFG_NOR_OP_WRITE        0xA5
#define CFG_NOR_OP_READ         0x5A
#define CFG_NOR_WAIT_LIMIT      2000    /* 等待操作完成的 1ms 级上限，防死等 */

#define CFG_SAVE_WAIT_TRIGGER   0
#define CFG_SAVE_WAIT_RELEASE   1


/*------------------------------------------------------------------------------
 *  状态（全部 xdata，初值在 ConfigManagerInit 里赋）
 *----------------------------------------------------------------------------*/
static xdata u16 s_au16FlashBuf[CFG_FLASH_WORDS];
static xdata u16 s_au16Saved[VM_CONFIG_COUNT];   /* 上次保存/上电加载值 */
static xdata u16 s_au16Cur[VM_CONFIG_COUNT];     /* 读 VP 当前值/快照 */
static xdata u16 s_au16Pending[VM_CONFIG_COUNT]; /* 待发送事件的数据快照 */
static xdata u8  s_au8NorCmd[8];

static u8  s_u8SaveStep;
static u8  s_u8Pending;
static u8  s_u8PendingSubcode;
static u8  s_bFlashFailed;
static u32 s_u32PollTick;
static u32 s_u32ReleaseTick;


/*------------------------------------------------------------------------------
 *  NOR Flash 读写（官方 11.NOR FLASH 例程接口）
 *
 *  等待循环加超时上限：正常几毫秒内 byte0 清 0；如果硬件异常一直不清 0，
 *  宁可置失败标志返回，也不能卡死主循环导致通信彻底中断。
 *----------------------------------------------------------------------------*/
static void NorFlashWait(void)
{
	u16 u16Wait = CFG_NOR_WAIT_LIMIT;

	while (1)
	{
		sys_read_vp(CFG_NOR_CMD_VP, s_au8NorCmd, 2);
		if (s_au8NorCmd[0] == 0)
		{
			break;
		}
		if (u16Wait == 0)
		{
			s_bFlashFailed = 1;
			break;
		}
		u16Wait--;
		sys_delay_about_ms(1);
	}
}


void ConfigFlashWrite(u32 u32Addr, u8 *pBuf, u16 u16Words)
{
	u8 i;

	/* 先经 0xFF00 缓存区中转 */
	sys_write_vp(CFG_NOR_CACHE_VP, pBuf, u16Words);

	s_au8NorCmd[0] = CFG_NOR_OP_WRITE;
	s_au8NorCmd[1] = (u8)((u32Addr >> 16) & 0xFFUL);
	s_au8NorCmd[2] = (u8)((u32Addr >> 8) & 0xFFUL);
	s_au8NorCmd[3] = (u8)(u32Addr & 0xFFUL);
	s_au8NorCmd[4] = (u8)((CFG_NOR_CACHE_VP >> 8) & 0xFFU);
	s_au8NorCmd[5] = (u8)(CFG_NOR_CACHE_VP & 0xFFU);
	s_au8NorCmd[6] = (u8)((u16Words >> 8) & 0xFFU);
	s_au8NorCmd[7] = (u8)(u16Words & 0xFFU);

	sys_write_vp(CFG_NOR_CMD_VP, s_au8NorCmd, 4);
	NorFlashWait();

	for (i = 0; i < 8; i++)
	{
		s_au8NorCmd[i] = 0;
	}
}


void ConfigFlashRead(u32 u32Addr, u8 *pBuf, u16 u16Words)
{
	u8 i;

	s_au8NorCmd[0] = CFG_NOR_OP_READ;
	s_au8NorCmd[1] = (u8)((u32Addr >> 16) & 0xFFUL);
	s_au8NorCmd[2] = (u8)((u32Addr >> 8) & 0xFFUL);
	s_au8NorCmd[3] = (u8)(u32Addr & 0xFFUL);
	s_au8NorCmd[4] = (u8)((CFG_NOR_CACHE_VP >> 8) & 0xFFU);
	s_au8NorCmd[5] = (u8)(CFG_NOR_CACHE_VP & 0xFFU);
	s_au8NorCmd[6] = (u8)((u16Words >> 8) & 0xFFU);
	s_au8NorCmd[7] = (u8)(u16Words & 0xFFU);

	sys_write_vp(CFG_NOR_CMD_VP, s_au8NorCmd, 4);
	NorFlashWait();

	/* 从缓存区取出到调用者缓冲区 */
	sys_read_vp(CFG_NOR_CACHE_VP, pBuf, u16Words);

	for (i = 0; i < 8; i++)
	{
		s_au8NorCmd[i] = 0;
	}
}


/*------------------------------------------------------------------------------
 *  把 s_au16Cur 写进 NOR Flash，并读回校验
 *----------------------------------------------------------------------------*/
static void ConfigSaveFlash(void)
{
	u8  i;
	u16 u16Crc;

	s_au16FlashBuf[0] = CFG_FLASH_MAGIC;
	s_au16FlashBuf[1] = CFG_FLASH_VERSION;
	for (i = 0; i < VM_CONFIG_COUNT; i++)
	{
		s_au16FlashBuf[2U + i] = s_au16Cur[i];
	}

	u16Crc = ProtocolCrc16((const u8 *)s_au16FlashBuf, CFG_FLASH_CRC_BYTES);
	s_au16FlashBuf[18] = u16Crc;
	s_au16FlashBuf[19] = (u16)(~u16Crc);

	ConfigFlashWrite(CFG_FLASH_ADDR, (u8 *)s_au16FlashBuf, CFG_FLASH_WORDS);

	/* 读回校验：写 Flash 属于低频关键操作，多花几毫秒换一个确定的结果 */
	for (i = 0; i < CFG_FLASH_WORDS; i++)
	{
		s_au16FlashBuf[i] = 0;
	}
	ConfigFlashRead(CFG_FLASH_ADDR, (u8 *)s_au16FlashBuf, CFG_FLASH_WORDS);

	for (i = 0; i < CFG_FLASH_WORDS; i++)
	{
		/* 读回的值与刚写入的内容逐字比对；s_au16FlashBuf 已被读回覆盖，
		 * 所以只能拿原始值重建后再比。 */
		if (i == 0)
		{
			if (s_au16FlashBuf[0] != CFG_FLASH_MAGIC) { s_bFlashFailed = 1; return; }
		}
		else if (i == 1)
		{
			if (s_au16FlashBuf[1] != CFG_FLASH_VERSION) { s_bFlashFailed = 1; return; }
		}
		else if ((i >= 2) && (i < 18))
		{
			if (s_au16FlashBuf[i] != s_au16Cur[i - 2U]) { s_bFlashFailed = 1; return; }
		}
		else if (i == 18)
		{
			if (s_au16FlashBuf[18] != u16Crc) { s_bFlashFailed = 1; return; }
		}
		else
		{
			if (s_au16FlashBuf[19] != (u16)(~u16Crc)) { s_bFlashFailed = 1; return; }
		}
	}
}


/*------------------------------------------------------------------------------
 *  上电初始化
 *----------------------------------------------------------------------------*/
void ConfigManagerInit(void)
{
	u8  i;
	u16 u16Crc;
	u8  bFlashOk;

	s_u8SaveStep       = CFG_SAVE_WAIT_TRIGGER;
	s_u8Pending        = 0;
	s_u8PendingSubcode = 0;
	s_bFlashFailed     = 0;
	s_u32PollTick      = GetCurTimerCount();
	s_u32ReleaseTick   = 0;

	for (i = 0; i < 8; i++)
	{
		s_au8NorCmd[i] = 0;
	}
	for (i = 0; i < CFG_FLASH_WORDS; i++)
	{
		s_au16FlashBuf[i] = 0;
	}

	ConfigFlashRead(CFG_FLASH_ADDR, (u8 *)s_au16FlashBuf, CFG_FLASH_WORDS);

	bFlashOk = 0;
	if ((s_au16FlashBuf[0] == CFG_FLASH_MAGIC) &&
	    (s_au16FlashBuf[1] == CFG_FLASH_VERSION))
	{
		u16Crc = ProtocolCrc16((const u8 *)s_au16FlashBuf, CFG_FLASH_CRC_BYTES);
		if ((s_au16FlashBuf[18] == u16Crc) &&
		    (s_au16FlashBuf[19] == (u16)(~u16Crc)))
		{
			bFlashOk = 1;
		}
	}

	if (bFlashOk)
	{
		/* Flash 有效：加载到 VP，保证界面显示与保存值一致 */
		for (i = 0; i < VM_CONFIG_COUNT; i++)
		{
			s_au16Saved[i] = s_au16FlashBuf[2U + i];
			s_au16Cur[i]   = s_au16FlashBuf[2U + i];
			VmWriteConfigValue(i, s_au16FlashBuf[2U + i]);
		}
	}
	else
	{
		/* Flash 为空/损坏：保留组态上电默认值，以当前 VP 为基准 */
		for (i = 0; i < VM_CONFIG_COUNT; i++)
		{
			s_au16Cur[i]   = VmReadConfigValue(i);
			s_au16Saved[i] = s_au16Cur[i];
		}
	}

	/* 上电同步：待发送所有配置 + C8=3，持续到收到 E4=3 */
	for (i = 0; i < VM_CONFIG_COUNT; i++)
	{
		s_au16Pending[i] = s_au16Cur[i];
	}
	s_u8Pending        = 1;
	s_u8PendingSubcode = CFG_SUBCODE_ALL;
}


/*------------------------------------------------------------------------------
 *  每 1ms 调用：100ms 轮询 0x2054 保存按钮
 *
 *  触发处理顺序（按需求）：
 *      读当前配置 -> 写屏 Flash -> 清 0x2054 -> 置待发送事件
 *----------------------------------------------------------------------------*/
void ConfigManagerProcess(void)
{
	static idata u8 s_au8Vp[2];
	u16 u16Flag;
	u8  i;
	u8  bCleanDiff;
	u8  bModbusDiff;
	u8  u8Subcode;

	switch (s_u8SaveStep)
	{
	case CFG_SAVE_WAIT_TRIGGER:
		if (!TimerIsPeriod(&s_u32PollTick, CFG_POLL_MS))
		{
			return;
		}

		sys_read_vp(VM_SAVE_FLAG_VP, s_au8Vp, 1);
		u16Flag = ((u16)s_au8Vp[0] << 8) | (u16)s_au8Vp[1];
		if (u16Flag != VM_SAVE_FLAG_MAGIC)
		{
			return;
		}

		/* 1) 读当前配置并判断哪些组有变化 */
		for (i = 0; i < VM_CONFIG_COUNT; i++)
		{
			s_au16Cur[i] = VmReadConfigValue(i);
		}

		bCleanDiff = 0;
		for (i = 0; i < VM_CONFIG_CLEAN_COUNT; i++)
		{
			if (s_au16Cur[i] != s_au16Saved[i])
			{
				bCleanDiff = 1;
			}
		}
		bModbusDiff = 0;
		for (i = VM_CONFIG_CLEAN_COUNT; i < VM_CONFIG_COUNT; i++)
		{
			if (s_au16Cur[i] != s_au16Saved[i])
			{
				bModbusDiff = 1;
			}
		}

		/* 2) 立即写屏内 Flash（失败只记录标志，仍继续上报流程） */
		ConfigSaveFlash();

		/* 3) 清保存标志 */
		VmClearSaveFlag();

		/* 4) 更新快照并置待确认事件
		 *    子码：仅清洗变 -> 1；仅 Modbus 变 -> 2；
		 *          两组都变或都没变(整块推送) -> 3（所有配置） */
		for (i = 0; i < VM_CONFIG_COUNT; i++)
		{
			s_au16Saved[i]   = s_au16Cur[i];
			s_au16Pending[i] = s_au16Cur[i];
		}

		if (bCleanDiff && (!bModbusDiff))
		{
			u8Subcode = CFG_SUBCODE_CLEAN;
		}
		else if ((!bCleanDiff) && bModbusDiff)
		{
			u8Subcode = CFG_SUBCODE_MODBUS;
		}
		else
		{
			u8Subcode = CFG_SUBCODE_ALL;
		}

		s_u8PendingSubcode = u8Subcode;
		s_u8Pending        = 1;

		s_u32ReleaseTick = GetCurTimerCount();
		s_u8SaveStep     = CFG_SAVE_WAIT_RELEASE;
		break;

	case CFG_SAVE_WAIT_RELEASE:
		/* 等 0x2054 回落为 0 再允许下次触发；3 秒兜底防保持型按钮卡死 */
		if (!TimerIsPeriod(&s_u32PollTick, CFG_POLL_MS))
		{
			return;
		}

		sys_read_vp(VM_SAVE_FLAG_VP, s_au8Vp, 1);
		u16Flag = ((u16)s_au8Vp[0] << 8) | (u16)s_au8Vp[1];

		if (u16Flag != VM_SAVE_FLAG_MAGIC)
		{
			s_u8SaveStep = CFG_SAVE_WAIT_TRIGGER;
		}
		else if (TimerIsTimeout(s_u32ReleaseTick, 3000))
		{
			s_u8SaveStep = CFG_SAVE_WAIT_TRIGGER;
		}
		break;

	default:
		s_u8SaveStep = CFG_SAVE_WAIT_TRIGGER;
		break;
	}
}


u8 ConfigManagerIsPending(void)
{
	return s_u8Pending;
}


u8 ConfigManagerGetPendingSubcode(void)
{
	return s_u8PendingSubcode;
}


void ConfigManagerOnAck(u8 u8Subcode)
{
	if ((s_u8Pending != 0) && (u8Subcode == s_u8PendingSubcode))
	{
		s_u8Pending = 0;
	}
}


u8 ConfigManagerItemBytes(u8 u8Index)
{
	if (u8Index >= VM_CONFIG_COUNT)
	{
		return 0;
	}
	/* idx 0~11 为 2 字节；idx 12(0x201A 设备ID) 及 13~15 为 1 字节 */
	return (u8Index < 12U) ? 2 : 1;
}


u8 ConfigManagerItemByte(u8 u8Index, u8 u8BytePos)
{
	u16 u16Val;

	if (u8Index >= VM_CONFIG_COUNT)
	{
		return 0;
	}

	u16Val = s_au16Pending[u8Index];

	if (u8Index < 12U)
	{
		if (u8BytePos == 0)
		{
			return (u8)(u16Val >> 8);       /* 高字节在前 */
		}
		return (u8)(u16Val & 0x00FF);
	}

	/* 0x2032 Modbus 波特率：HMI 存原始值，发帧映射为 1/2/3。
	 * 非 9600/19200/115200 暂不处理，返回 0（后续再解决）。 */
	if (u8Index == 14U)
	{
		if (u16Val == 9600U)
		{
			return 1;
		}
		if (u16Val == 19200U)
		{
			return 2;
		}
		if (u16Val == 115200U)
		{
			return 3;
		}
		return 0;
	}

	/* 0x201A 设备ID、0x2030 地址、0x2036 校验：取低字节 */
	return (u8)(u16Val & 0x00FF);
}


u8 ConfigManagerFlashFailed(void)
{
	return s_bFlashFailed;
}
