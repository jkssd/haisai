/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_motor.h
  * @brief   Application 层 - 电机实时位置读取与上传业务
  *
  * @details 业务逻辑：周期性读取电机实时位置（经 USART2 + Emm_V5 协议），
  *           然后把位置/通信状态通过 USB-CDC 上传到上位机串口助手。
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __APP_MOTOR_H__
#define __APP_MOTOR_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Exported function prototypes ----------------------------------------------*/

/** 应用初始化（在 BSP 与协议初始化之后调用） */
void APP_Motor_Init(void);

/** 应用主任务：主循环中周期性调用 */
void APP_Motor_Task(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_MOTOR_H__ */
