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
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "tim.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */
typedef enum
{
  LED_MODE_ON = 0U,      /* 常亮 */
  LED_MODE_BLINK,       /* 闪烁 */
  LED_MODE_BREATH,      /* PWM 呼吸 */
  LED_MODE_COUNT        /* 状态总数 */
} LED_Mode_t;
/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/* 除 LED6 之外的 7 颗灯，全部置高（低电平点亮）保持熄灭 */
#define LED_OTHER_PINS (LED0_Pin | LED1_Pin | LED2_Pin | LED3_Pin | \
                        LED4_Pin | LED5_Pin | LED7_Pin)

#define PWM_DUTY_MAX     1000U   /* TIM10 的 ARR+1，亮度取值范围 0~1000 */
#define BLINK_PERIOD_MS  500U    /* 闪烁状态 500ms 翻转一次 */
#define BREATH_TICK_MS   4U      /* 呼吸状态每 4ms 更新一次占空比 */
#define BREATH_STEP      4       /* 每次更新的亮度步进，约 1s 渐亮 + 1s 渐暗 */

/*
 * LED6 是低电平点亮，TIM10_CH1 用 PWM1 + 极性 HIGH：
 * CCR 越小，低电平占空比越大，灯越亮。所以比较值 = (1000 - 亮度)。
 */
#define LED6_SetBrightness(b) \
  __HAL_TIM_SET_COMPARE(&htim10, TIM_CHANNEL_1, (PWM_DUTY_MAX - (uint32_t)(b)))
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */
volatile uint8_t key_event = 0;   /* EXTI 回调置 1，主循环处理 */
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */
  LED_Mode_t mode = LED_MODE_ON;     /* 上电默认：LED6 常亮 */
  uint8_t key_busy = 0;             /* 已处理一次按下，等待松开 */
  uint8_t release_seen = 0;         /* 已检测到松开，开始消抖计时 */
  uint32_t release_tick = 0;        /* 松开消抖起始时刻 */
  uint32_t last_tick = 0;           /* 上一次刷新时刻（闪烁/呼吸） */
  uint8_t blink_on = 1U;            /* 闪烁状态当前是亮还是灭 */
  int16_t breath_level = 0;         /* 呼吸亮度 0~1000 */
  int8_t breath_dir = 1;            /* 1: 渐亮, -1: 渐暗 */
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
  MX_TIM10_Init();
  /* USER CODE BEGIN 2 */
  HAL_GPIO_WritePin(GPIOF, LED_OTHER_PINS, GPIO_PIN_SET);  /* 其他 LED 全部熄灭 */

  if (HAL_TIM_PWM_Start(&htim10, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  LED6_SetBrightness(PWM_DUTY_MAX);   /* 上电状态：LED6 常亮 */
  last_tick = HAL_GetTick();
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    uint32_t now = HAL_GetTick();
    uint32_t brightness;

    /* 1. K1 按下：常亮 -> 闪烁 -> 呼吸 -> 常亮，循环切换 */
    if (key_event && !key_busy)
    {
      key_event = 0;
      key_busy = 1;
      last_tick = now;
      mode = (LED_Mode_t)(((uint8_t)mode + 1U) % (uint8_t)LED_MODE_COUNT);

      switch (mode)
      {
        case LED_MODE_ON:
          LED6_SetBrightness(PWM_DUTY_MAX);    /* 100% 占空比 = 常亮 */
          break;

        case LED_MODE_BLINK:
          blink_on = 1U;
          LED6_SetBrightness(PWM_DUTY_MAX);    /* 从亮开始闪 */
          break;

        case LED_MODE_BREATH:
          breath_level = 0;                   /* 从最暗开始渐亮 */
          breath_dir = 1;
          LED6_SetBrightness(0U);
          break;

        default:
          break;
      }
    }

    /* 等待松手并做 20ms 消抖，避免一次按下被重复计数 */
    if (key_busy)
    {
      if (HAL_GPIO_ReadPin(K1_GPIO_Port, K1_Pin) == GPIO_PIN_SET)
      {
        if (!release_seen)
        {
          release_seen = 1;
          release_tick = now;
        }
        else if ((now - release_tick) >= 20U)
        {
          key_busy = 0;
          release_seen = 0;
          key_event = 0;        /* 丢掉松开过程中的抖动 */
        }
      }
      else
      {
        release_seen = 0;
      }
    }

    /* 2. 三种状态统一用 TIM10_CH1 的比较值控制亮度 */
    switch (mode)
    {
      case LED_MODE_BLINK:
        if ((now - last_tick) >= BLINK_PERIOD_MS)
        {
          last_tick = now;
          blink_on = (uint8_t)!blink_on;
          LED6_SetBrightness(blink_on ? PWM_DUTY_MAX : 0U);
        }
        break;

      case LED_MODE_BREATH:
        if ((now - last_tick) >= BREATH_TICK_MS)
        {
          last_tick = now;

          breath_level = (int16_t)(breath_level + (int16_t)breath_dir * BREATH_STEP);
          if (breath_level >= (int16_t)PWM_DUTY_MAX)
          {
            breath_level = (int16_t)PWM_DUTY_MAX;
            breath_dir = -1;
          }
          else if (breath_level <= 0)
          {
            breath_level = 0;
            breath_dir = 1;
          }

          /* 平方映射，亮度变化更接近人眼感受的「呼吸」 */
          brightness = ((uint32_t)breath_level * (uint32_t)breath_level) / PWM_DUTY_MAX;
          LED6_SetBrightness(brightness);
        }
        break;

      case LED_MODE_ON:
      default:
        /* 常亮不需要在主循环里反复刷新，占空比切换状态时已设置好 */
        break;
    }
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
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 8;
  RCC_OscInitStruct.PLL.PLLN = 336;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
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
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */
void HAL_GPIO_EXTI_Callback(uint16_t GPIO_Pin)
{
  if (GPIO_Pin == K1_Pin)
  {
    key_event = 1;   /* 中断回调只置标志，不延时、不点灯 */
  }
}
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
