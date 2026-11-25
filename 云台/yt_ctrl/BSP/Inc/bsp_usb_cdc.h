/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usb_cdc.h
  * @brief   BSP 层 - USB CDC 虚拟串口驱动（向上位机上传数据）
  *
  * @details 只负责"板子 -> 上位机"方向，走 USB 虚拟串口；与 USART2（电机口）
  *           完全独立。printf 已重定向到本模块（fputc -> BSP_USB_CDC_PutChar），
  *           主循环调用 BSP_USB_CDC_TxTask() 把队列数据真正发出。
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __BSP_USB_CDC_H__
#define __BSP_USB_CDC_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Exported function prototypes ----------------------------------------------*/

/** 初始化发送队列（在 MX_USB_DEVICE_Init() 之后调用） */
void BSP_USB_CDC_Init(void);

/** 上传一个字节（非阻塞，写发送队列） */
void BSP_USB_CDC_PutChar(uint8_t ch);

/** 上传一段数据（非阻塞） */
uint8_t BSP_USB_CDC_Send(const uint8_t *buf, uint16_t len);

/** 主循环调用：把队列数据分包通过 USB CDC 发出 */
void BSP_USB_CDC_TxTask(void);

/** 串口助手是否已打开端口（DTR 有效） */
uint8_t BSP_USB_CDC_IsConnected(void);

/** 发送队列是否为空 */
uint8_t BSP_USB_CDC_TxEmpty(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_USB_CDC_H__ */
