/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_motor.c
  * @brief   Application 层 - 电机实时位置读取与上传业务实现
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "app_motor.h"
#include <stdio.h>
#include "bsp_usart2.h"
#include "bsp_usb_cdc.h"
#include "protocol_emmV5.h"

/* Private defines -----------------------------------------------------------*/
#define MOTOR_ADDR        1U      /* 电机地址 */
#define POS_READ_PERIOD   200U    /* 位置读取周期(ms) */
#define MOTOR_RX_TIMEOUT  100U    /* 应答超时(ms) */

static EmmV5_Pos_t s_motor_pos;

void APP_Motor_Init(void)
{
  /* 等待电机驱动上电初始化完成 */
  HAL_Delay(500);
}

void APP_Motor_Task(void)
{
  /* 周期性读取电机实时位置，并通过 USB-CDC 上传到上位机 */
  if (Protocol_EmmV5_RequestPosition(&g_usart2_rx_ring, MOTOR_ADDR) == HAL_OK)
  {
    if (Protocol_EmmV5_WaitPosition(&g_usart2_rx_ring, MOTOR_ADDR,
                                     MOTOR_RX_TIMEOUT, &s_motor_pos))
    {
      /* 收到有效应答：通信正常，上传实时位置 */
      printf("MOTOR OK  | POS = %8.2f deg | raw = %lu | dir = %d\r\n",
             s_motor_pos.pos_deg,
             (unsigned long)s_motor_pos.raw,
             (int)s_motor_pos.sign);
      HAL_GPIO_TogglePin(LED1_GPIO_Port, LED1_Pin);
    }
    else
    {
      /* 超时无应答：上报通信异常 */
      printf("MOTOR FAIL| no valid reply from addr %u (check wiring/baud/motor)\r\n",
             (unsigned)MOTOR_ADDR);
    }
  }
  HAL_Delay(POS_READ_PERIOD);
}
