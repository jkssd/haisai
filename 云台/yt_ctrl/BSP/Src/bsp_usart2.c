/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usart2.c
  * @brief   BSP 层 - USART2 板级封装实现
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "bsp_usart2.h"
#include "usart.h"   /* CubeMX 生成的 huart2 / MX_USART2_UART_Init */

/* USART2 接收缓冲区 */
#define USART2_DMA_RX_BUF_SIZE    128U
#define USART2_RING_BUF_SIZE      256U

static uint8_t s_usart2_dma_rx_buf[USART2_DMA_RX_BUF_SIZE];
static uint8_t s_usart2_ring_buf[USART2_RING_BUF_SIZE];

UartRxRing_t g_usart2_rx_ring;

void BSP_USART2_RingInit(void)
{
  UartRxRing_Init(&g_usart2_rx_ring,
                  &huart2,
                  s_usart2_dma_rx_buf, USART2_DMA_RX_BUF_SIZE,
                  s_usart2_ring_buf,   USART2_RING_BUF_SIZE);
  (void)UartRxRing_Start(&g_usart2_rx_ring);
}
