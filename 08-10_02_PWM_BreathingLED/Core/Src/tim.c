/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    tim.c
  * @brief   This file provides code for the configuration
  *          of the TIM instances.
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
#include "tim.h"

/* USER CODE BEGIN 0 */

/**
  * @brief  使能 TIM10 时钟，并把 PF6(LED6) 复用成 TIM10_CH1(AF3)。
  *         放在用户代码区，CubeMX 重新生成代码时不会丢失、也不会和
  *         自动生成的 HAL_TIM_PWM_MspInit() 发生重名冲突。
  */
static void LED6_PWM_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};

  __HAL_RCC_TIM10_CLK_ENABLE();
  __HAL_RCC_GPIOF_CLK_ENABLE();

  GPIO_InitStruct.Pin       = LED6_Pin;               /* PF6 */
  GPIO_InitStruct.Mode      = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull      = GPIO_PULLUP;             /* PWM 未启动前保持 LED 熄灭 */
  GPIO_InitStruct.Speed     = GPIO_SPEED_FREQ_LOW;
  GPIO_InitStruct.Alternate = GPIO_AF3_TIM10;          /* PF6 -> TIM10_CH1 */
  HAL_GPIO_Init(LED6_GPIO_Port, &GPIO_InitStruct);
}

/* USER CODE END 0 */

TIM_HandleTypeDef htim10;

/* TIM10 init function */
void MX_TIM10_Init(void)
{
  TIM_OC_InitTypeDef sConfigOC = {0};

  /* USER CODE BEGIN TIM10_Init 0 */
  /*
   * LED6 = PF6 = TIM10_CH1 (AF3)，LED 为低电平点亮。
   * APB2 定时器时钟 168MHz：168 分频 -> 1MHz，计数 1000 -> PWM 频率 1kHz。
   * PWM 模式 1 + 极性 HIGH 时，CCR 越小输出低电平时间越长、灯越亮：
   *   CCR = 0     -> 持续低电平 -> 全亮
   *   CCR = 1000  -> 持续高电平 -> 全灭 (1000 > ARR=999)
   * 因此 main.c 里用 (1000 - 亮度) 作为比较值。
   */
  LED6_PWM_GPIO_Init();          /* 必须在 HAL_TIM_PWM_Init() 之前使能 TIM10 时钟 */
  /* USER CODE END TIM10_Init 0 */

  /* USER CODE BEGIN TIM10_Init 1 */

  /* USER CODE END TIM10_Init 1 */
  htim10.Instance = TIM10;
  htim10.Init.Prescaler = 168 - 1;
  htim10.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim10.Init.Period = 1000 - 1;
  htim10.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim10.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  if (HAL_TIM_PWM_Init(&htim10) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_PWM1;
  sConfigOC.Pulse = 0;                       /* 上电即常亮，随后由主循环接管 */
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_PWM_ConfigChannel(&htim10, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM10_Init 2 */

  /* USER CODE END TIM10_Init 2 */

}

/* USER CODE BEGIN 1 */

/* USER CODE END 1 */
