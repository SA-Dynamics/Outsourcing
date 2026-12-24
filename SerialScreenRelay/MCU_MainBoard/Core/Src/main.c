/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "dma.h"
#include "usart.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "screen_link.h"
#include "rtc.h"
#include "device_io.h"
#include "clean_process.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
/*==============================================================================
 *  主循环调度
 *
 *  - ScreenLinkProcess()    每 10ms 与串口屏问答（点位/上报/配置/校时/3s断链）
 *  - DeviceIoProcess()      每 10ms 采样开关量输入（消抖）并驱动输出
 *  - CleanProcessProcess()  每 10ms 跑清洗主流程状态机（自动/手动/停止）
 *
 *  旧的“PC7 跟 0x1504、PC6 跟 0x1506 直驱”已移除（F2-10）：
 *  现在阀的输出只由清洗状态机在运行开关 PC2=1 时决定，PC2=0 立即关阀。
 *============================================================================*/
static void SyncPointInputsToLink(void)
{
    uint8_t u8I;

    /* idx0~4 与串口帧 ID 0x65~0x69 一一对应 */
    for (u8I = 0U; u8I < SCREEN_POINT_COUNT; u8I++)
    {
        ScreenLinkSetPointInput(u8I, DeviceIoGetInput(u8I));
    }
}


static void RefreshLinkReport(void)
{
    const CleanReport_t *pRpt;
    ScreenLinkReport_t   sLinkRpt;

    pRpt = CleanProcessGetReport();

    sLinkRpt.u8StateCode             = pRpt->u8StateCode;
    sLinkRpt.au16Report[0]           = pRpt->u16CountdownMin;   /* 0x6A */
    sLinkRpt.au16Report[1]           = pRpt->u16LaunchCount;    /* 0x6B */
    sLinkRpt.au16Report[2]           = pRpt->u16LaunchTime;     /* 0x6C */
    sLinkRpt.au16Report[3]           = pRpt->u16IntervalSec;    /* 0x6D */
    sLinkRpt.au16Report[4]           = pRpt->u16CollectTime;    /* 0x6E */
    sLinkRpt.au16Report[5]           = pRpt->u16CleanTotal;     /* 0x6F */
    ScreenLinkSetReport(&sLinkRpt);
}
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_DMA_Init();
  MX_USART2_UART_Init();
  MX_USART1_UART_Init();
  /* USER CODE BEGIN 2 */

  /* RTC：LSE 32768Hz + VBAT 电池保持；屏侧无 RTC，校时由 0x80 下发。
   * 必须在 MX_GPIO_Init()（PC14/PC15 已由 CubeMX 配成 LSE）之后调用。
   * 若 LSE 起振失败会自动降级 LSI，不阻塞主流程。 */
  MX_RTC_Init();

  /* 输入采集/输出驱动：先建立安全状态（两阀关、报警灭、电源灯亮） */
  DeviceIoInit();

  /* 启动与串口屏的一问一答链路：
   * 内部会启动 USART2 的 DMA 空闲接收，建立 10ms 调度节拍。
   * 必须在 MX_USART2_UART_Init() 之后调用。 */
  ScreenLinkInit(&huart2);

  /* 清洗主流程状态机（上电先检查两阀关点位） */
  CleanProcessInit();

  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */

    /* 1. 串口屏链路调度（非阻塞，10ms 周期组帧/发送/判超时/3s断链） */
    ScreenLinkProcess();

    /* 2. 开关量输入采样消抖 + 输出驱动 */
    DeviceIoProcess();

    /* 3. 清洗主流程状态机（根据运行开关/模式/点位推进） */
    CleanProcessProcess();

    /* 4. 把点位输入与运行快照送入链路，供下一帧上报屏 */
    SyncPointInputsToLink();
    RefreshLinkReport();

  /* USER CODE END 3 */
  }
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE2);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 8;
  RCC_OscInitStruct.PLL.PLLN = 336;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV4;
  RCC_OscInitStruct.PLL.PLLQ = 4;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
