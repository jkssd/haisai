/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_uart_ring.c
  * @brief   BSP 层 - 通用串口环形接收驱动实现
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "bsp_uart_ring.h"

/* 最多支持的串口接收句柄个数，可按实际外设数量调整 */
#ifndef UART_RING_MAX_HANDLES
#define UART_RING_MAX_HANDLES   4U
#endif

/* 已注册的句柄表（全局分发用） */
static UartRxRing_t *s_ring_handles[UART_RING_MAX_HANDLES];
static uint8_t       s_ring_handle_count = 0U;

/** 内部：向环形区写一个字节（满则丢弃），1=成功 0=满 */
static uint8_t UartRxRing_PushByte(UartRxRing_t *ring, uint8_t ch)
{
  if (ring->count >= ring->ring_buf_size)
  {
    return 0U;
  }
  ring->ring_buf[ring->head] = ch;
  ring->head = (uint16_t)((ring->head + 1U) % ring->ring_buf_size);
  ring->count++;
  return 1U;
}

/** 内部：根据 huart 指针找到已注册的句柄 */
static UartRxRing_t *UartRxRing_FindByHuart(UART_HandleTypeDef *huart)
{
  uint8_t i;
  for (i = 0U; i < s_ring_handle_count; i++)
  {
    if (s_ring_handles[i] != NULL && s_ring_handles[i]->huart == huart)
    {
      return s_ring_handles[i];
    }
  }
  return NULL;
}

void UartRxRing_Init(UartRxRing_t *ring,
                     UART_HandleTypeDef *huart,
                     uint8_t *dma_buf, uint16_t dma_buf_size,
                     uint8_t *ring_buf, uint16_t ring_buf_size)
{
  if (ring == NULL || huart == NULL ||
      dma_buf == NULL || dma_buf_size == 0U ||
      ring_buf == NULL || ring_buf_size == 0U)
  {
    return;
  }

  ring->huart        = huart;
  ring->dma_buf      = dma_buf;
  ring->dma_buf_size = dma_buf_size;
  ring->dma_last_pos = 0U;
  ring->ring_buf     = ring_buf;
  ring->ring_buf_size= ring_buf_size;
  ring->head         = 0U;
  ring->tail         = 0U;
  ring->count        = 0U;
  ring->started      = 0U;

  if (UartRxRing_FindByHuart(huart) == NULL &&
      s_ring_handle_count < UART_RING_MAX_HANDLES)
  {
    s_ring_handles[s_ring_handle_count++] = ring;
  }
}

HAL_StatusTypeDef UartRxRing_Start(UartRxRing_t *ring)
{
  HAL_StatusTypeDef status;

  if (ring == NULL || ring->huart == NULL ||
      ring->dma_buf == NULL || ring->dma_buf_size == 0U)
  {
    return HAL_ERROR;
  }

  /* 先置状态再启动，避免启动瞬间中断被丢弃 */
  ring->dma_last_pos = 0U;
  ring->started = 1U;

  status = HAL_UARTEx_ReceiveToIdle_DMA(ring->huart,
                                         ring->dma_buf,
                                         ring->dma_buf_size);
  if (status != HAL_OK)
  {
    ring->started = 0U;
  }
  return status;
}

void UartRxRing_OnRxEvent(UART_HandleTypeDef *huart)
{
  UartRxRing_t *ring;
  uint16_t dma_write_pos, remaining, pos, n;

  if (huart == NULL)
  {
    return;
  }
  ring = UartRxRing_FindByHuart(huart);
  if (ring == NULL || ring->huart->hdmarx == NULL || !ring->started)
  {
    return;
  }

  /* NDTR: DMA 剩余字节；已写入 = 容量 - 剩余 */
  remaining = (uint16_t)__HAL_DMA_GET_COUNTER(ring->huart->hdmarx);
  if (remaining > ring->dma_buf_size)
  {
    remaining = ring->dma_buf_size;
  }
  dma_write_pos = (uint16_t)(ring->dma_buf_size - remaining);

  pos = ring->dma_last_pos;
  n = 0U;
  while (pos != dma_write_pos && n < ring->dma_buf_size)
  {
    (void)UartRxRing_PushByte(ring, ring->dma_buf[pos]);
    pos = (uint16_t)((pos + 1U) % ring->dma_buf_size);
    n++;
  }
  ring->dma_last_pos = dma_write_pos;
}

uint8_t UartRxRing_Pop(UartRxRing_t *ring, uint8_t *ch)
{
  if (ring == NULL || ch == NULL || ring->count == 0U)
  {
    return 0U;
  }
  *ch = ring->ring_buf[ring->tail];
  ring->tail = (uint16_t)((ring->tail + 1U) % ring->ring_buf_size);
  ring->count--;
  return 1U;
}

uint16_t UartRxRing_Available(UartRxRing_t *ring)
{
  return (ring == NULL) ? 0U : ring->count;
}

void UartRxRing_Flush(UartRxRing_t *ring)
{
  if (ring == NULL)
  {
    return;
  }
  ring->head = 0U;
  ring->tail = 0U;
  ring->count = 0U;
}
