/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usart2.h
  * @brief   BSP 层 - USART2 板级封装（专用于电机通信口）
  *
  * @details USART2: PA2=TX, PA3=RX, 115200。
  *           本模块管理 USART2 的 DMA 暂存区与软件环形区，并对外提供
  *           一个已初始化好的接收句柄 g_usart2_rx_ring，供协议层使用。
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __BSP_USART2_H__
#define __BSP_USART2_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "bsp_uart_ring.h"

/* Exported variables --------------------------------------------------------*/
/** USART2 接收句柄（DMA+空闲中断+环形缓冲），协议层从这里取电机应答 */
extern UartRxRing_t g_usart2_rx_ring;

/* Exported function prototypes ----------------------------------------------*/

/** 初始化 USART2 的环形接收并启动（在 MX_USART2_UART_Init 之后调用） */
void BSP_USART2_RingInit(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_USART2_H__ */
