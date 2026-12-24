#include "device_io.h"
#include "main.h"

/*==============================================================================
 *  device_io.c  ——  MCU 侧开关量输入采集与输出驱动
 *
 *  输入引脚由 MX_GPIO_Init() 配好（PA4~PA7 / PC1~PC3 输入），
 *  PC6/PC7、PB12~PB15 已是推挽输出，这里不再重复初始化引脚。
 *============================================================================*/

#define DIO_SAMPLE_PERIOD_MS    10U
#define DIO_DEBOUNCE_COUNT      3U

/* 输出引脚别名（与 docs/点位对照信息.txt 一致；CubeMX 引脚名见 main.h） */
#define VALVE_LAUNCH_GPIO_PORT      GPIOC
#define VALVE_LAUNCH_PIN            GPIO_PIN_7      /* PC7 发球阀继电器 */
#define VALVE_COLLECT_GPIO_PORT     GPIOC
#define VALVE_COLLECT_PIN           GPIO_PIN_6      /* PC6 收球阀继电器 */
#define RUN_SIGNAL_GPIO_PORT        GPIOB
#define RUN_SIGNAL_PIN              GPIO_PIN_13     /* PB13 运行信号 */
#define ALARM_SIGNAL_GPIO_PORT      GPIOB
#define ALARM_SIGNAL_PIN            GPIO_PIN_14     /* PB14 报警信号(蜂鸣器) */
#define LOCAL_ALARM_GPIO_PORT       GPIOB
#define LOCAL_ALARM_PIN             GPIO_PIN_15     /* PB15 就地报警(指示灯) */
#define POWER_LED_GPIO_PORT         GPIOB
#define POWER_LED_PIN               GPIO_PIN_12     /* PB12 电源指示 */

/* 输入引脚映射：保持 idx0~4 与串口帧 ID 0x65~0x69 一一对应 */
typedef struct
{
    uint8_t  u8Port;        /* 0=GPIOA 1=GPIOB 2=GPIOC */
    uint16_t u16Pin;
} DioInputDef_t;

static const DioInputDef_t s_astInputDef[DIO_IN_COUNT] =
{
    { 0U, GPIO_PIN_6 },     /* 0: 发球阀关 PA6 */
    { 0U, GPIO_PIN_7 },     /* 1: 发球阀开 PA7 */
    { 0U, GPIO_PIN_4 },     /* 2: 收球阀关 PA4 */
    { 0U, GPIO_PIN_5 },     /* 3: 收球阀开 PA5 */
    { 2U, GPIO_PIN_1 },     /* 4: 水流开关 PC1 */
    { 2U, GPIO_PIN_2 },     /* 5: 运行/停止 PC2 */
    { 2U, GPIO_PIN_3 }      /* 6: 启动无源 PC3 */
};

static uint8_t  s_au8Stable[DIO_IN_COUNT];
static uint8_t  s_au8Count[DIO_IN_COUNT];
static uint8_t  s_au8Rising[DIO_IN_COUNT];
static uint32_t s_u32LastSample;

/* 输出缓存：0xFF = 尚未写入过 */
static uint8_t s_u8ValveLaunch = 0xFFU;
static uint8_t s_u8ValveCollect = 0xFFU;
static uint8_t s_u8RunSignal = 0xFFU;
static uint8_t s_u8Alarm = 0xFFU;
static uint8_t s_u8LocalAlarm = 0xFFU;
static uint8_t s_u8PowerLed = 0xFFU;


static GPIO_TypeDef *DioPort(uint8_t u8Port)
{
    if (u8Port == 0U)
    {
        return GPIOA;
    }
    if (u8Port == 1U)
    {
        return GPIOB;
    }
    return GPIOC;
}


static uint8_t DioReadRaw(uint8_t u8Index)
{
    GPIO_PinState eState;

    if (u8Index >= DIO_IN_COUNT)
    {
        return 0U;
    }
    eState = HAL_GPIO_ReadPin(DioPort(s_astInputDef[u8Index].u8Port),
                              s_astInputDef[u8Index].u16Pin);
    return (eState == GPIO_PIN_SET) ? 1U : 0U;
}


static void DioWriteCached(uint8_t *pCache, GPIO_TypeDef *pPort, uint16_t u16Pin,
                           uint8_t u8On)
{
    uint8_t u8Val;

    u8Val = (u8On != 0U) ? 1U : 0U;
    if (*pCache == u8Val)
    {
        return;
    }
    *pCache = u8Val;
    HAL_GPIO_WritePin(pPort, u16Pin,
                      (u8Val != 0U) ? DIO_OUT_ON : DIO_OUT_OFF);
}


/*------------------------------------------------------------------------------
 *  初始化
 *----------------------------------------------------------------------------*/
void DeviceIoInit(void)
{
    uint8_t u8I;

    for (u8I = 0U; u8I < DIO_IN_COUNT; u8I++)
    {
        s_au8Stable[u8I] = 0U;
        s_au8Count[u8I]  = 0U;
        s_au8Rising[u8I] = 0U;
    }

    s_u8ValveLaunch  = 0xFFU;
    s_u8ValveCollect = 0xFFU;
    s_u8RunSignal    = 0xFFU;
    s_u8Alarm        = 0xFFU;
    s_u8LocalAlarm   = 0xFFU;
    s_u8PowerLed     = 0xFFU;

    s_u32LastSample = HAL_GetTick() - DIO_SAMPLE_PERIOD_MS;

    /* 上电先给一个确定的安全状态：两阀关、运行/报警灭、电源指示亮 */
    DeviceIoSetValve(0U, 0U);
    DeviceIoSetRunSignal(0U);
    DeviceIoSetAlarm(0U);
    DeviceIoSetLocalAlarm(0U);
    DeviceIoSetPowerLed(1U);
}


/*------------------------------------------------------------------------------
 *  10ms 采样 + 消抖
 *----------------------------------------------------------------------------*/
void DeviceIoProcess(void)
{
    uint32_t u32Now;
    uint8_t  u8I;
    uint8_t  u8Raw;

    u32Now = HAL_GetTick();
    if ((uint32_t)(u32Now - s_u32LastSample) < DIO_SAMPLE_PERIOD_MS)
    {
        return;
    }
    s_u32LastSample = u32Now;

    for (u8I = 0U; u8I < DIO_IN_COUNT; u8I++)
    {
        u8Raw = DioReadRaw(u8I);
        if (u8Raw == s_au8Stable[u8I])
        {
            s_au8Count[u8I] = 0U;
        }
        else
        {
            if (s_au8Count[u8I] < 0xFFU)
            {
                s_au8Count[u8I]++;
            }
            if (s_au8Count[u8I] >= DIO_DEBOUNCE_COUNT)
            {
                s_au8Count[u8I]  = 0U;
                s_au8Stable[u8I] = u8Raw;
                if (u8Raw != 0U)
                {
                    s_au8Rising[u8I] = 1U;
                }
            }
        }
    }
}


uint8_t DeviceIoGetInput(uint8_t u8Index)
{
    if (u8Index >= DIO_IN_COUNT)
    {
        return 0U;
    }
    return s_au8Stable[u8Index];
}


uint8_t DeviceIoTakeRisingEdge(uint8_t u8Index)
{
    uint8_t u8Ret;

    if (u8Index >= DIO_IN_COUNT)
    {
        return 0U;
    }
    u8Ret = s_au8Rising[u8Index];
    s_au8Rising[u8Index] = 0U;
    return u8Ret;
}


/*------------------------------------------------------------------------------
 *  输出控制
 *----------------------------------------------------------------------------*/
void DeviceIoSetValve(uint8_t u8LaunchOn, uint8_t u8CollectOn)
{
    DioWriteCached(&s_u8ValveLaunch,  VALVE_LAUNCH_GPIO_PORT,  VALVE_LAUNCH_PIN,  u8LaunchOn);
    DioWriteCached(&s_u8ValveCollect, VALVE_COLLECT_GPIO_PORT, VALVE_COLLECT_PIN, u8CollectOn);
}


void DeviceIoSetRunSignal(uint8_t u8On)
{
    DioWriteCached(&s_u8RunSignal, RUN_SIGNAL_GPIO_PORT, RUN_SIGNAL_PIN, u8On);
}


void DeviceIoSetAlarm(uint8_t u8On)
{
    DioWriteCached(&s_u8Alarm, ALARM_SIGNAL_GPIO_PORT, ALARM_SIGNAL_PIN, u8On);
}


void DeviceIoSetLocalAlarm(uint8_t u8On)
{
    DioWriteCached(&s_u8LocalAlarm, LOCAL_ALARM_GPIO_PORT, LOCAL_ALARM_PIN, u8On);
}


void DeviceIoSetPowerLed(uint8_t u8On)
{
    DioWriteCached(&s_u8PowerLed, POWER_LED_GPIO_PORT, POWER_LED_PIN, u8On);
}
