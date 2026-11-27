/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_motor.c
  * @brief   Application - motor real-time position polling (NON-BLOCKING)
  *
  * @note    Why non-blocking matters:
  *          USB Host in this project runs in the main loop (USBH_Process) and
  *          pulls data from the K230 CDC IN endpoint. If the loop stalls for
  *          even tens of ms, K230's IN endpoint backs up and the camera pipeline
  *          drops frames. The old code did HAL_Delay(200) + a 100 ms busy-wait
  *          every cycle (~300 ms of stall), which is why frames were dropped the
  *          moment targets were detected (telemetry started flowing).
  *
  *          Now: a tick-based state machine that never blocks. It just sends a
  *          read request every POS_READ_PERIOD_MS and consumes whatever bytes
  *          have already arrived.
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "app_motor.h"
#include "bsp_usart2.h"
#include "protocol_emmV5.h"

/* Private defines -----------------------------------------------------------*/
#define MOTOR_ADDR          1U      /* motor address */
#define POS_READ_PERIOD_MS  200U    /* how often to issue a read request */
#define MOTOR_REPLY_MS      100U    /* give the motor this long to answer */

/* Private variables ---------------------------------------------------------*/
static EmmV5_Pos_t s_motor_pos;
static uint32_t    s_last_req_tick = 0U;
static uint8_t     s_pending = 0U;     /* a request is awaiting its reply */

void APP_Motor_Init(void)
{
  /* wait for motor driver power-up (one-time, before the main loop) */
  HAL_Delay(500);
  s_last_req_tick = HAL_GetTick();
  s_pending = 0U;
}

void APP_Motor_Task(void)
{
  uint32_t now = HAL_GetTick();

  if (s_pending)
  {
    /* Consume only what is already buffered - never spin here. */
    if (Protocol_EmmV5_PollPosition(&g_usart2_rx_ring, MOTOR_ADDR, &s_motor_pos))
    {
      s_pending = 0U;                 /* got a valid reply */
      s_last_req_tick = now;
    }
    else if ((now - s_last_req_tick) > MOTOR_REPLY_MS)
    {
      s_pending = 0U;                 /* timed out; retry next period */
      s_last_req_tick = now;
    }
    return;                           /* always return immediately */
  }

  if ((now - s_last_req_tick) >= POS_READ_PERIOD_MS)
  {
    if (Protocol_EmmV5_RequestPosition(&g_usart2_rx_ring, MOTOR_ADDR) == HAL_OK)
    {
      s_pending = 1U;
      s_last_req_tick = now;
    }
  }
}
