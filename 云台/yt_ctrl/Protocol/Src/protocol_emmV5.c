/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_emmV5.c
  * @brief   Protocol - Emm_V5 real-time position read
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "protocol_emmV5.h"

/* Private defines -----------------------------------------------------------*/
#define EMMV5_FUNC_READ_POS     0x36U   /* read real-time position function code */
#define EMMV5_CHECK_BYTE        0x6BU   /* fixed protocol check byte */
#define EMMV5_POS_FRAME_LEN     8U      /* reply frame length */

/* parser state (kept across polls; a frame may arrive in pieces) */
static uint8_t s_frame[EMMV5_POS_FRAME_LEN];
static uint8_t s_frame_idx = 0U;

static void EmmV5_ParserReset(void)
{
  s_frame_idx = 0U;
}

HAL_StatusTypeDef Protocol_EmmV5_RequestPosition(UartRxRing_t *ring, uint8_t addr)
{
  uint8_t cmd[3];

  if (ring == NULL || ring->huart == NULL)
  {
    return HAL_ERROR;
  }

  /* read system param (S_CPOS): addr + 0x36 + 0x6B */
  cmd[0] = addr;
  cmd[1] = EMMV5_FUNC_READ_POS;
  cmd[2] = EMMV5_CHECK_BYTE;

  /* drop stale reply bytes/state so we never parse an old frame */
  UartRxRing_Flush(ring);
  EmmV5_ParserReset();

  return HAL_UART_Transmit(ring->huart, cmd, 3, 100U);
}

/** Internal: byte-wise parse of the position reply (sliding header match). */
static uint8_t EmmV5_ParsePosFrame(UartRxRing_t *ring, uint8_t addr,
                                    EmmV5_Pos_t *out)
{
  uint8_t ch;

  while (UartRxRing_Pop(ring, &ch))
  {
    if (s_frame_idx == 0U && ch != addr)
    {
      continue;   /* not a frame header, skip */
    }

    s_frame[s_frame_idx++] = ch;

    if (s_frame_idx == 2U && s_frame[1] != EMMV5_FUNC_READ_POS)
    {
      s_frame_idx = 0U;   /* wrong function code, resync */
      continue;
    }

    if (s_frame_idx == EMMV5_POS_FRAME_LEN)
    {
      s_frame_idx = 0U;
      if (s_frame[0] == addr &&
          s_frame[1] == EMMV5_FUNC_READ_POS &&
          s_frame[7] == EMMV5_CHECK_BYTE)
      {
        out->sign = (int8_t)s_frame[2];
        out->raw = ((uint32_t)s_frame[3] << 24) |
                   ((uint32_t)s_frame[4] << 16) |
                   ((uint32_t)s_frame[5] << 8)  |
                   ((uint32_t)s_frame[6] << 0);
        out->pos_deg = (float)out->raw * 360.0f / 65536.0f;
        if (out->sign)
        {
          out->pos_deg = -out->pos_deg;
        }
        return 1U;
      }
    }
  }
  return 0U;
}

uint8_t Protocol_EmmV5_WaitPosition(UartRxRing_t *ring, uint8_t addr,
                                     uint32_t timeout, EmmV5_Pos_t *out)
{
  uint32_t start = HAL_GetTick();

  if (ring == NULL || out == NULL)
  {
    return 0U;
  }

  out->raw = 0U;
  out->sign = 0;
  out->pos_deg = 0.0f;

  while ((HAL_GetTick() - start) < timeout)
  {
    if (EmmV5_ParsePosFrame(ring, addr, out))
    {
      return 1U;   /* valid reply: STM32 <-> motor link OK */
    }
  }
  return 0U;       /* timeout: link problem */
}

/*
 * Non-blocking variant: consumes only bytes already buffered, returns at once.
 * Safe to call from the main loop: no busy-wait on the motor's reply window.
 * Otherwise the USB Host stack is starved and K230's IN endpoint backs up (dropped frames).
 */
uint8_t Protocol_EmmV5_PollPosition(UartRxRing_t *ring, uint8_t addr,
                                     EmmV5_Pos_t *out)
{
  if (ring == NULL || out == NULL)
  {
    return 0U;
  }
  return EmmV5_ParsePosFrame(ring, addr, out);
}
