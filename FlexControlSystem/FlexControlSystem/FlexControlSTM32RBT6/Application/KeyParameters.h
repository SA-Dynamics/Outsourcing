/**
 * @file    KeyParameters.h
 * @brief   固件参数(相位超前 / 相位偏移)的掉电保存与协议裸数据打包
 * @note    与 SaveParams(h) 的定位相同: 只负责"寄存 + 存取", 不解释业务。
 *          与 SaveParams 的区别是数据结构里全是 float, 而 Flash 只能按半字编程,
 *          所以这里用一个带标识/版本/校验的包装结构体整体落盘, 校验和为字节累加。
 *
 *          数据格式(与上位机协议 0x16 / 0x17 完全一致):
 *            每组动作 2 个 float, 顺序: 上 / 下 / 左 / 右 / 水平居中 / 垂直居中;
 *            全部按 IEEE754 大端(on-the-wire)传输, 共 12 * 4 = 48 字节。
 */
#ifndef KEYPARAMETERS_H
#define KEYPARAMETERS_H


#include "main.h"
#include <stdbool.h>

/* ============================ Flash 布局 ==================================== */

/*
 * RBT6: 128KB Flash, 页大小 1KB(中容量产品)。
 * SaveParams(保存IP) 占了 0x0800FC00(第 63 页), 这里取它前面一页 0x0800F800,
 * 两块互不干扰; 当前固件约 30KB, 与该页相距很远, 不会被代码覆盖。
 *
 * 换型号时必须同时改这里和 SaveParams.h 里的地址:
 *   F103C8( 64KB) -> 固件 > 61KB 时无空页可用
 *   F103RC(256KB) -> 0x0803F800
 */
#ifndef KEY_PARAMS_FLASH_ADDR
#define KEY_PARAMS_FLASH_ADDR           0x0800F800u
#endif
#define KEY_PARAMS_FLASH_PAGE_SIZE      1024u

/* 结构体标识与版本: 换布局(加字段/改顺序)时把版本 +1, 旧数据自动判为无效回退默认值 */
#define KEY_PARAMS_MAGIC                0x4B50524Du     /* "KPRM" */
#define KEY_PARAMS_VERSION              0x0001u

/* 12 个 float 的协议裸数据长度(0x16 应答 / 0x17 下发帧的数据域主体) */
#define KEY_PARAMS_FLOAT_NUM            12
#define KEY_PARAMS_DATA_LEN             (KEY_PARAMS_FLOAT_NUM * 4)

/* ============================ 数据结构 ====================================== */

/**
 * @brief 相位参数(顺序与协议一致, 不要随意调整字段顺序)
 */
typedef struct
{
	float fUpStartPhaseLeading;
	float fUpPhaseOffset;
	float fDownStartPhaseLeading;
	float fDownPhaseOffset;
	float fLeftStartPhaseLeading;
	float fLeftPhaseOffset;
	float fRightStartPhaseLeading;
	float fRightPhaseOffset;
	float fHGatherStartPhaseLeading;
	float fHGatherPhaseOffset;
	float fVGatherStartPhaseLeading;
	float fVGatherPhaseOffset;
}KeyParams;

/**
 * @brief Flash 中的参数块(整体擦写, 写入前清零所以填充字节确定, 可按 sizeof 回读比较)
 */
typedef struct
{
	uint32_t u32Magic;			/**< 标识, 判断这一页是否写过            */
	uint16_t u16Version;		/**< 布局版本                            */
	uint16_t u16Reserved;		/**< 预留/对齐(让 float 从 4 字节边界开始)*/
	KeyParams sParams;			/**< 12 个 float                         */
	uint16_t u16CheckSum;		/**< 前面所有字节的累加和(简单校验)      */
}KeyParamsFlash_t;


extern KeyParams g_sKeyParams;

/**
 * @brief 上一次 GetKeyParams() 是否真的从 Flash 取到了有效值
 * @note  纯诊断用, 不影响 g_sKeyParams 的可用性(它永远是一组合法值)。
 *        false = 擦除态/版本不符/校验错/还没调用过, 当前是默认值。
 *        Flash 里存的值可能碰巧等于默认值, 光看数值分不出来, 调试时看这个标志。
 */
extern bool g_bKeyParamsFromFlash;


/* ============================ 对外接口 ====================================== */

/**
 * @brief  取固件参数: 先铺默认值, 再尝试用 Flash 里的值覆盖
 * @return true = Flash 里有有效参数(已覆盖默认值);
 *         false= Flash 无效(擦除态/版本不符/校验错/从未保存), g_sKeyParams 是默认值
 * @note   无论返回值如何, g_sKeyParams 一定是一组合法可用的值 —— 协议 0x16 的
 *         首字节就是拿这个返回值填的, 上位机据此提示"读自 Flash"还是"默认值"。
 */
bool GetKeyParams(void);

/**
 * @brief  把参数写入 Flash(擦一页 -> 逐半字编程 -> 回读比较), 成功后同步 g_sKeyParams
 * @param  pData 待保存的参数
 * @return true = 擦除/编程/回读校验全部通过, false = 任一步失败(Flash 内容未确认)
 * @note   擦除一页约 20~40ms, 期间 CPU 从 Flash 取指会停顿, 调用前应先停执行器;
 *         上层(FlexControl)负责停电机/料仓/光源。
 */
bool SaveKeyParams(KeyParams *pData);

/**
 * @brief  把 12 个 float 按 IEEE754 大端打包成 48 字节(协议 0x16 应答用)
 */
void KeyParamsPack(const KeyParams *pParams, uint8_t *pDst);

/**
 * @brief  把 48 字节大端裸数据解回 12 个 float(协议 0x17 下发帧用)
 * @return true = 解析成功(指针有效)
 */
bool KeyParamsUnpack(const uint8_t *pSrc, KeyParams *pParams);

#endif
