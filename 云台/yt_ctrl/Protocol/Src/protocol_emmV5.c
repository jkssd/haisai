/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_emmV5.c
  * @brief   Protocol 层 - Emm_V5 实时位置读取协议实现
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "protocol_emmV5.h"

/* Private defines -----------------------------------------------------------*/
#define EMMV5_FUNC_READ_POS     0x36U   /* 读取电机实时位置功能码 */
#define EMMV5_CHECK_BYTE        0x6BU   /* 协议固定校验字节 */
#define EMMV5_POS_FRAME_LEN     8U      /* 应答帧长度 */

/* 帧解析状态（跨轮询保持，允许一帧分多次到达） */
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

  /* 读取系统参数（S_CPOS）： addr + 0x36 + 0x6B */
  cmd[0] = addr;
  cmd[1] = EMMV5_FUNC_READ_POS;
  cmd[2] = EMMV5_CHECK_BYTE;

  /* 清掉旧应答和解析状态，避免解析到旧帧 */
  UartRxRing_Flush(ring);
  EmmV5_ParserReset();

  return HAL_UART_Transmit(ring->huart, cmd, 3, 100U);
}

/** 内部：逐字节解析位置应答帧（滑动窗口匹配帧头） */
static uint8_t EmmV5_ParsePosFrame(UartRxRing_t *ring, uint8_t addr,
                                    EmmV5_Pos_t *out)
{
  uint8_t ch;

  while (UartRxRing_Pop(ring, &ch))
  {
    if (s_frame_idx == 0U && ch != addr)
    {
      continue;   /* 不是帧头，跳过 */
    }

    s_frame[s_frame_idx++] = ch;

    if (s_frame_idx == 2U && s_frame[1] != EMMV5_FUNC_READ_POS)
    {
      s_frame_idx = 0U;   /* 功能码不符，重新找帧头 */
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
      return 1U;   /* 收到有效应答：STM32 <-> 电机通信正常 */
    }
  }
  return 0U;       /* 超时：通信异常 */
}
