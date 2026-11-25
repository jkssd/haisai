/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_uart_ring.h
  * @brief   BSP 层 - 通用串口环形接收驱动（DMA 循环模式 + 空闲中断）
  *
  * @details 每个串口对应一个 "接收句柄" UartRxRing_t，保存：
  *           串口句柄、DMA 暂存区、软件环形区、读写位置与状态。
  *           不同串口各用各的句柄和缓冲区，通过 huart 指针自动分发回调。
  *           DMA 循环模式由 NDTR 计算真实写位置，增量搬运，不丢不重。
  *
  * @note     使用：
  *             UartRxRing_Init(&ring, &huartX, dma_buf, N, ring_buf, M);
  *             UartRxRing_Start(&ring);            // 启动一次即可
  *             // HAL_UARTEx_RxEventCallback 内调用 UartRxRing_OnRxEvent(huart)
  *             UartRxRing_Pop(&ring, &ch);         // 主循环取数据
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __BSP_UART_RING_H__
#define __BSP_UART_RING_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Exported types ------------------------------------------------------------*/

/** @brief 串口接收句柄：一个串口对应一个实例 */
typedef struct
{
  UART_HandleTypeDef *huart;   /*!< 关联的串口句柄，例如 &huart2 */
  uint8_t  *dma_buf;           /*!< DMA 循环暂存区（HAL 直接往这里写） */
  uint16_t  dma_buf_size;      /*!< DMA 暂存区大小 */
  uint16_t  dma_last_pos;      /*!< 上次统计到的 DMA 写位置 */
  uint8_t  *ring_buf;          /*!< 软件环形缓冲区 */
  uint16_t  ring_buf_size;     /*!< 环形缓冲区容量 */
  volatile uint16_t head;      /*!< 写指针（中断中更新） */
  volatile uint16_t tail;      /*!< 读指针（主循环中更新） */
  volatile uint16_t count;     /*!< 当前已缓存字节数 */
  uint8_t  started;            /*!< 接收是否已启动 */
} UartRxRing_t;

/* Exported function prototypes ----------------------------------------------*/

/** 初始化一个串口接收句柄（不启动接收） */
void UartRxRing_Init(UartRxRing_t *ring, UART_HandleTypeDef *huart,
                     uint8_t *dma_buf, uint16_t dma_buf_size,
                     uint8_t *ring_buf, uint16_t ring_buf_size);

/** 启动 DMA + 空闲中断接收（循环模式，只需调用一次） */
HAL_StatusTypeDef UartRxRing_Start(UartRxRing_t *ring);

/** RxEvent 回调分发：按 huart 找到对应句柄并搬移新数据 */
void UartRxRing_OnRxEvent(UART_HandleTypeDef *huart);

/** 从环形区读取一个字节；1=读到 0=空 */
uint8_t UartRxRing_Pop(UartRxRing_t *ring, uint8_t *ch);

/** 查询环形区可读字节数 */
uint16_t UartRxRing_Available(UartRxRing_t *ring);

/** 清空环形区 */
void UartRxRing_Flush(UartRxRing_t *ring);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_UART_RING_H__ */
