/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.h
  * @brief          : Header for main.c file.
  *                   This file contains the common defines of the application.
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

/* Define to prevent recursive inclusion -------------------------------------*/
#ifndef __MAIN_H
#define __MAIN_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "stm32h7xx_hal.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */

/* USER CODE END Includes */

/* Exported types ------------------------------------------------------------*/
/* USER CODE BEGIN ET */

/* USER CODE END ET */

/* Exported constants --------------------------------------------------------*/
/* USER CODE BEGIN EC */

/* USER CODE END EC */

/* Exported macro ------------------------------------------------------------*/
/* USER CODE BEGIN EM */

/* USER CODE END EM */

/* Exported functions prototypes ---------------------------------------------*/
void Error_Handler(void);
void MX_GPIO_Init(void);

/* USER CODE BEGIN EFP */

/* USER CODE END EFP */

/* Private defines -----------------------------------------------------------*/
#define LED_MCU_0_Pin GPIO_PIN_5
#define LED_MCU_0_GPIO_Port GPIOE
#define Buzzer_Pin GPIO_PIN_6
#define Buzzer_GPIO_Port GPIOE
#define ETH_NRST_Pin GPIO_PIN_13
#define ETH_NRST_GPIO_Port GPIOC
#define LED_MCU_1_Pin GPIO_PIN_6
#define LED_MCU_1_GPIO_Port GPIOA
#define RD_Mode_1_Pin GPIO_PIN_0
#define RD_Mode_1_GPIO_Port GPIOB
#define RS_Mode_2_Pin GPIO_PIN_1
#define RS_Mode_2_GPIO_Port GPIOB
#define RS_Mode_3_Pin GPIO_PIN_2
#define RS_Mode_3_GPIO_Port GPIOB
#define RS_RX_3_Pin GPIO_PIN_7
#define RS_RX_3_GPIO_Port GPIOE
#define RS_TX_3_Pin GPIO_PIN_8
#define RS_TX_3_GPIO_Port GPIOE
#define RS_Mode_4_Pin GPIO_PIN_9
#define RS_Mode_4_GPIO_Port GPIOE
#define RS_Mode_5_Pin GPIO_PIN_10
#define RS_Mode_5_GPIO_Port GPIOE
#define RS_Mode_6_Pin GPIO_PIN_11
#define RS_Mode_6_GPIO_Port GPIOE
#define RS_TX_6_Pin GPIO_PIN_14
#define RS_TX_6_GPIO_Port GPIOB
#define RS_RX_6_Pin GPIO_PIN_15
#define RS_RX_6_GPIO_Port GPIOB
#define SIM_TX_Pin GPIO_PIN_8
#define SIM_TX_GPIO_Port GPIOD
#define SIM_RX_Pin GPIO_PIN_9
#define SIM_RX_GPIO_Port GPIOD
#define SIM_PWR_KEY_Pin GPIO_PIN_10
#define SIM_PWR_KEY_GPIO_Port GPIOD
#define SIM_CTS_Pin GPIO_PIN_11
#define SIM_CTS_GPIO_Port GPIOD
#define SIM_RTS_Pin GPIO_PIN_12
#define SIM_RTS_GPIO_Port GPIOD
#define SIM_NRST_Pin GPIO_PIN_13
#define SIM_NRST_GPIO_Port GPIOD
#define SIM_DTR_Pin GPIO_PIN_14
#define SIM_DTR_GPIO_Port GPIOD
#define SIM_RI_Pin GPIO_PIN_15
#define SIM_RI_GPIO_Port GPIOD
#define RS_TX_5_Pin GPIO_PIN_6
#define RS_TX_5_GPIO_Port GPIOC
#define RS_RX_5_Pin GPIO_PIN_7
#define RS_RX_5_GPIO_Port GPIOC
#define RS_RX_4_Pin GPIO_PIN_0
#define RS_RX_4_GPIO_Port GPIOD
#define RS_TX_4_Pin GPIO_PIN_1
#define RS_TX_4_GPIO_Port GPIOD
#define RS_RX_2_Pin GPIO_PIN_5
#define RS_RX_2_GPIO_Port GPIOD
#define RS_TX_2_Pin GPIO_PIN_6
#define RS_TX_2_GPIO_Port GPIOD
#define RS_RX_1_Pin GPIO_PIN_5
#define RS_RX_1_GPIO_Port GPIOB
#define RS_TX_1_Pin GPIO_PIN_6
#define RS_TX_1_GPIO_Port GPIOB
#define SD_Detect_Pin GPIO_PIN_8
#define SD_Detect_GPIO_Port GPIOB

/* USER CODE BEGIN Private defines */

/* USER CODE END Private defines */

#ifdef __cplusplus
}
#endif

#endif /* __MAIN_H */
