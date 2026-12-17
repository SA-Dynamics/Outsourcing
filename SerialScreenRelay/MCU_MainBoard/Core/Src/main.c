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
 *  阀门继电器输出（先做两路）
 *
 *  依据 docs/点位对照信息.txt：
 *      PC7 -> 发球阀继电器  <- HMI 0x1504 发球阀状态（应答 ID 0x03）
 *      PC6 -> 收球阀继电器  <- HMI 0x1506 收球阀状态（应答 ID 0x04）
 *
 *  PC6/PC7 已由 MX_GPIO_Init() 配成推挽输出（CubeMX 里引脚名是 K4/K3），
 *  这里只按屏下发的操作员状态写电平，不重复初始化引脚。
 *
 *  【电平极性】HMI 语义 0=关 / 1=开，这里默认 1 -> 高电平吸合。
 *  若驱动板为低电平有效，把 RELAY_ON_LEVEL 改成 GPIO_PIN_RESET 即可。
 *============================================================================*/
#define RELAY_LAUNCH_GPIO_PORT      GPIOC
#define RELAY_LAUNCH_GPIO_PIN       GPIO_PIN_7      /* PC7 发球阀继电器 */
#define RELAY_COLLECT_GPIO_PORT     GPIOC
#define RELAY_COLLECT_GPIO_PIN      GPIO_PIN_6      /* PC6 收球阀继电器 */

#define RELAY_ON_LEVEL              GPIO_PIN_SET
#define RELAY_OFF_LEVEL             GPIO_PIN_RESET

/* 通信中断失效策略：1 = 两路继电器全部断开（关阀）；0 = 保持最后状态
 * 注意：此前的"继电器咔哒/状态延迟 1s"根因是 USART2 RX DMA 被配成
 * DMA_CIRCULAR，链路一直解析旧帧导致连续超时；2026-12-17 已在 usart.c
 * 和 .ioc 中改为 DMA_NORMAL。链路正常后此处应保持 1，保留断链关阀保护。 */
#define RELAY_FAILSAFE_OFF_ON_LOST  1

static void ValveRelayApply(void)
{
  const ScreenStatus_t *pStatus = ScreenLinkGetStatus();
  GPIO_PinState eLaunch;
  GPIO_PinState eCollect;

#if RELAY_FAILSAFE_OFF_ON_LOST
  if (ScreenLinkIsUp() == 0U)
  {
    eLaunch  = RELAY_OFF_LEVEL;
    eCollect = RELAY_OFF_LEVEL;
  }
  else
#endif
  {
    eLaunch  = (pStatus->u8LaunchValveState != 0U) ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL;
    eCollect = (pStatus->u8CollectValveState != 0U) ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL;
  }

  HAL_GPIO_WritePin(RELAY_LAUNCH_GPIO_PORT, RELAY_LAUNCH_GPIO_PIN, eLaunch);
  HAL_GPIO_WritePin(RELAY_COLLECT_GPIO_PORT, RELAY_COLLECT_GPIO_PIN, eCollect);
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

  /* 启动与串口屏的一问一答链路：
   * 内部会启动 USART2 的 DMA 空闲接收，建立 10ms 调度节拍。
   * 必须在 MX_USART2_UART_Init() 之后调用。 */
  ScreenLinkInit(&huart2);

  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */

    /* 串口屏链路调度：非阻塞，内部按 10ms 周期组帧、发送、判超时。
     * 通信结果通过 ScreenLinkGetStatus() / ScreenLinkIsUp() 取用。 */
    ScreenLinkProcess();

    /* 阀门继电器输出：PC7 跟 0x1504(发球阀)，PC6 跟 0x1506(收球阀)。
     * 只有收到并校验通过的屏应答才会更新状态，本函数只做两次 GPIO 写。 */
    ValveRelayApply();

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
