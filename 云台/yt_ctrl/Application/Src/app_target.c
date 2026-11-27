/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_target.c
  * @brief   Application - K230 target detection state machine
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "app_target.h"
#include "bsp_usb_cdc.h"
#include "protocol_target.h"

/* Private defines -----------------------------------------------------------*/
#define TARGET_TIMEOUT_MS   500U   /* no valid frame within this window -> target lost */

/* Private variables ---------------------------------------------------------*/
static uint8_t      s_detected = 0U;         /* current detection state */
static uint32_t     s_last_frame_tick = 0U;  /* tick of the last valid frame */
static TargetInfo_t s_target;

void APP_Target_Init(void)
{
  s_detected = 0U;
  s_last_frame_tick = 0U;
  Protocol_Target_Reset();
  /* initial state: LED off */
  HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, GPIO_PIN_RESET);
}

void APP_Target_Task(void)
{
  uint8_t ch;
  uint8_t got_frame;
  uint8_t has_circle;
  uint8_t new_state;
  uint8_t i;

  /* 1) feed USB-CDC bytes into the protocol parser */
  got_frame = 0U;
  while (BSP_USB_CDC_GetChar(&ch))
  {
    if (Protocol_Target_ParseByte(ch, &s_target))
    {
      got_frame = 1U;
      s_last_frame_tick = HAL_GetTick();
    }
  }

  /* 2) valid coordinate frame received:
   *    if any of the 3 segments carries a circle center (src='B' or 'C'), LED1 on;
   *    box-only (src='F') or nothing detected -> LED1 off. */
  if (got_frame)
  {
    has_circle = 0U;
    for (i = 0U; i < TARGET_CIRCLE_COUNT; i++)
    {
      if (s_target.circle[i].detected &&
          (s_target.circle[i].src == TARGET_SRC_BOX_CIRCLE ||
           s_target.circle[i].src == TARGET_SRC_CIRCLE_ONLY))
      {
        has_circle = 1U;
        break;
      }
    }

    new_state = has_circle ? 1U : 0U;
    if (new_state != s_detected)
    {
      s_detected = new_state;
      HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin,
                        s_detected ? GPIO_PIN_SET : GPIO_PIN_RESET);
    }
  }
  /* 3) no frame within timeout -> target lost, LED off */
  else if (s_detected && (HAL_GetTick() - s_last_frame_tick) > TARGET_TIMEOUT_MS)
  {
    s_detected = 0U;
    HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, GPIO_PIN_RESET);
  }
}

uint8_t APP_Target_IsDetected(void)
{
  return s_detected;
}
