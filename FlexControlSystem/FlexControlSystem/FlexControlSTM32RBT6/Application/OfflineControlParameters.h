/**
 * @file    OfflineControlParameters.h
 * @brief   脱机控制参数(上位机主界面各控制按钮的参数)的掉电保存与拆包收发
 * @note    与 KeyParameters(h) 的定位相同: 只负责"寄存 + 存取 + 拆包", 不解释业务 ——
 *          参数体里哪个字节是电压、哪个是亮度, 由上位机决定, 本模块只保证
 *          "整包进去, 整包出来, 字节不动"。
 *
 *          与 SaveParams / KeyParameters 的差别: 那两个是定长小结构体, 一条指令
 *          一帧就够; 本模块整包 274 字节, 超过下位机 64 字节的发送帧缓冲,
 *          所以按协议第 14/15 节拆包:
 *            保存 0x51: 数据域 = 1 字节包索引 + 载荷(<=52), 应答 0x52 = 1 字节结果
 *            读取 0x53: 数据域 = 1 字节包索引,               应答 0x54 = 1 字节结果
 *                                                                     [+ 1 字节索引 + 载荷]
 *          上位机逐包发送、逐包等应答; 下位机把包按索引攒在 RAM 里, 收齐、
 *          校验通过后整页写一次 Flash(不是每包写一次)。
 */
#ifndef OFFLINECONTROLPARAMETERS_H
#define OFFLINECONTROLPARAMETERS_H


#include "main.h"
#include <stdbool.h>

/* ============================ Flash 布局 ==================================== */

/*
 * RBT6: 128KB Flash(0x08000000~0x0801FFFF), 页大小 1KB, 共 128 页。
 *   第 62 页 0x0800F800 -> KeyParameters.c (相位参数)
 *   第 63 页 0x0800FC00 -> SaveParams.c    (IP)
 *   第126 页 0x0801F800 -> 本模块          (脱机控制参数)
 * 当前固件约 39KB(占 0x08000000~0x08009C00), 与第 126 页相距 87KB,
 * 不会被代码覆盖; 整包 274 字节, 一页(1KB)足够。
 *
 * 换型号时必须同时改这里和另外两个模块的地址:
 *   F103C8( 64KB) -> 本模块无空页可用(只剩 63 页, 已被 IP 占用)
 *   F103RC(256KB) -> 0x0803F800
 */
#ifndef OFFLINE_PARAMS_FLASH_ADDR
#define OFFLINE_PARAMS_FLASH_ADDR       0x0801F800u
#endif
#define OFFLINE_PARAMS_PAGE_SIZE        1024u

/* ============================ 整包格式 ====================================== */

/*
 * 与上位机 ControlPanel::ExportControlParamsBlob() 逐字节一致:
 *
 *   [0..1]    魔数 'O' 'C'          -> 擦除态(0xFF) / 别人的数据都能识别出来
 *   [2]       版本                  -> 换布局时 +1, 旧数据自动判无效
 *   [3..4]    整包长度(大端) = 274
 *   [5..11]   保存时刻: 年(2B 大端) 月 日 时 分 秒
 *             —— 下位机没有 RTC, 这个时间是**上位机保存时填进去的**, 本模块原样存取
 *   [12..271] 参数体 260 字节
 *   [272..273] 校验(大端) = 前面所有字节累加和 & 0xFFFF
 *
 * 参数体 260 字节(全部大端), 只列分段, 不解释字段含义(见上位机侧注释):
 *   [0..134]   9 组运动 x 15B: f32 电压, f32 频率, f32 时间, i16 角度, u8 保持
 *              顺序: 上/下/左/右/聚拢/水平居中/垂直居中/分散/翻面
 *   [135..149] 料仓 15B(布局同上, 角度字段恒 0, 仅为对齐)
 *   [150..165] 光源 A~D 各 4B: u8 亮度, u16 时间(秒), u8 保持
 *   [166..177] 聚拢序列 12B: f32 水平段时长, f32 垂直段时长, f32 段间间隔
 *   [178..179] 位置修正 2B: i8 水平, i8 垂直
 *   [180..219] 组合运动 G1 的 8 步 x 5B: i8 动作类型, f32 运行时间
 *   [220..259] 组合运动 G2 的 8 步 x 5B
 */
#define OFFLINE_PARAMS_MAGIC0           0x4Fu       /* 'O' */
#define OFFLINE_PARAMS_MAGIC1           0x43u       /* 'C' */
#define OFFLINE_PARAMS_VERSION          0x01u
#define OFFLINE_PARAMS_HEAD_LEN         12u
#define OFFLINE_PARAMS_BODY_LEN         260u
#define OFFLINE_PARAMS_TOTAL_LEN        (OFFLINE_PARAMS_HEAD_LEN + OFFLINE_PARAMS_BODY_LEN + 2u)

/*
 * 拆包载荷: 每个 0x51/0x54 报文的数据域 = 1 字节索引 + 最多 52 字节载荷。
 * 为什么是 52 而不是把 64 字节的帧塞满:
 *   0x54 整帧 = 8(帧头尾/命令/长度/校验) + 1(结果) + 1(索引) + 52 = 62 字节,
 *   给 UART_SEND_DATA_LEN / RESPOND_FRAME_MAX_SIZE(都是 64) 留 2 字节余量;
 *   收方向的 0x51 整帧 = 8 + 1 + 52 = 61 字节, 也在 Network.c 的
 *   NETWORK_FRAME_DATA_LEN(64) 之内。
 * 改这个值必须同步改上位机 GeneralProtocolItems::iOFFLINE_PKT_PAYLOAD。
 */
#define OFFLINE_PARAMS_PKT_PAYLOAD      52u
#define OFFLINE_PARAMS_PKT_NUM \
	((OFFLINE_PARAMS_TOTAL_LEN + OFFLINE_PARAMS_PKT_PAYLOAD - 1u) / OFFLINE_PARAMS_PKT_PAYLOAD)

/* ============================ 数据结构 ====================================== */

/**
 * @brief 0x51 保存包的处理结果
 * @note  映射到协议 0x52 的 1 字节结果: ERROR -> 1(失败), 其余 -> 0(成功)
 */
typedef enum
{
	OFFLINE_PKT_ERROR = 0,		/**< 包序错/长度非法/校验错/写 Flash 失败 */
	OFFLINE_PKT_ACCEPTED = 1,	/**< 已收下, 还没收齐 */
	OFFLINE_PKT_COMPLETED = 2,	/**< 收齐并已写入 Flash(回读校验通过) */
}OfflinePktResult;


/* ============================ 对外接口 ====================================== */

/**
 * @brief  取脱机控制参数: 先铺默认值, 再尝试用 Flash 里的值覆盖
 * @return true = Flash 里有有效参数; false = 擦除态/版本不符/校验错/从未保存,
 *         当前 RAM 副本是**固件内置默认值**(与上位机 DefaultConfig.ini 一致)
 * @note   无论返回值如何, RAM 副本一定是一份完整的 274 字节整包 ——
 *         0x53 读取永远有东西可给, 不需要为"空 Flash"写特殊分支。
 *         默认值的时间戳是全 0, 上位机据此提示"默认参数(未保存过)"。
 *         必须在主循环启动前调用一次(FlexControlInit)。
 */
bool GetOfflineControlParams(void);

/**
 * @brief 当前 RAM 副本是否来自 Flash(true) 还是内置默认值(false)
 */
bool OfflineParamsIsFromFlash(void);

/**
 * @brief 整包长度(固定 274, 给上位机/测试确认用)
 */
uint16_t OfflineParamsTotalLen(void);

/**
 * @brief 处理一个 0x51 保存包
 * @param  u8Index 包索引, 从 0 开始, 必须严格连续
 * @param  pData   载荷(索引之后的字节), 首包必须包含 12 字节包头
 * @param  u8Len   载荷长度(1~52)
 * @return OFFLINE_PKT_ACCEPTED / OFFLINE_PKT_COMPLETED / OFFLINE_PKT_ERROR
 * @note   收齐后才做整包校验(魔数 + 版本 + 长度 + 累加和)并写 Flash,
 *         所以中间包永远只是"暂存", 不会出现"写了一半"的半成品参数。
 *         擦页期间 CPU 从 Flash 取指会停顿 20~40ms —— 调用方(FlexControl)
 *         必须在首包到达时就停执行器, 见 OfflineSaveHandler 的注释。
 */
OfflinePktResult OfflineParamsOnSavePacket(const uint8_t u8Index, const uint8_t *pData, const uint8_t u8Len);

/**
 * @brief 取第 u8Index 包的载荷(0x53 读取用)
 * @param  pDst     输出缓冲
 * @param  u8MaxLen 缓冲长度
 * @return 实际拷贝的字节数; 0 = 索引越界(调用方回 0x54 失败)
 */
uint8_t OfflineParamsGetPacket(const uint8_t u8Index, uint8_t *pDst, const uint8_t u8MaxLen);


/* ============================ 脱机执行取值 ==================================
 * 2026-11-29 三十次(协议第 11/12/13 节)。
 *
 * 脱机指令的帧里只有 索引 + 时间 + 无限标志, 电压/频率/角度/调节系数/亮度
 * 都要从这里补。所以这组接口是"Flash 参数 → 执行层参数"的桥, 拆包逻辑一行
 * 不动, 只做读取。
 *
 * 索引直接用协议值(1~9), 内部减 1 后按固定顺序取 —— 整包运动段的顺序就是
 * 协议索引 1~9(上/下/左/右/聚拢/水平/垂直/分散/翻面), 不需要额外映射表。
 * 这也意味着: 以后调换整包顺序, 这里和协议必须一起改。
 */
typedef struct
{
	float   fVoltage;			/**< 电压(V), 整包存的就是物理值 */
	float   fFrequency;			/**< 频率(Hz) */
	float   fTimeUse;			/**< 默认时长(秒), 脱机指令会用帧里的时间覆盖它 */
	int16_t s16AngleOffset;		/**< 角度偏移(度) */
	int8_t  s8ModifyCoeff;		/**< 位置修正系数(-50~50), 只有水平/垂直居中非 0 */
}OfflineMotionParam;

/**
 * @brief  取某个运动索引的参数(脱机执行用)
 * @param  u8Index 协议运动索引 1~9(1上 2下 3左 4右 5聚拢 6水平 7垂直 8分散 9翻面)
 * @param  pOut    输出
 * @return true = 索引合法且已填入; false = 索引越界, pOut 不变
 * @note   调节系数不是每动作独立存的: 整包里只有"水平修正/垂直修正"两个值,
 *         水平居中(6)取前者、垂直居中(7)取后者、其余动作一律 0 —— 与上位机
 *         ControlPanel::GetModifyCoeff 的规则完全一致。
 */
bool OfflineParamsGetMotion(const uint8_t u8Index, OfflineMotionParam *pOut);

/**
 * @brief  取料仓参数(脱机 0x35 用)
 * @param  pOut 输出(角度字段恒 0, 调节系数恒 0)
 * @return true = 已填入(RAM 副本永远可读, 不会失败)
 */
bool OfflineParamsGetBin(OfflineMotionParam *pOut);

/**
 * @brief  取某路光源的亮度(脱机 0x39 用)
 * @param  u8Index       光源索引 1~4(A~D)
 * @param  pu8Brightness 输出亮度 0~100
 * @return true = 索引合法; false = 越界
 * @note   亮度上限在整包里就是 0~100 的 u8, 这里额外夹一次: 坏包(比如
 *         全 0xFF 擦除态被误当有效)不能让 4 路灯一起跑到 255。
 */
bool OfflineParamsGetLightBrightness(const uint8_t u8Index, uint8_t *pu8Brightness);

#endif
