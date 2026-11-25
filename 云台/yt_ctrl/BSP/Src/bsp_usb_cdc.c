/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usb_cdc.c
  * @brief   BSP 层 - USB CDC 虚拟串口驱动实现
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "bsp_usb_cdc.h"
#include "usbd_cdc_if.h"   /* STM32 USB Device CDC 中间件接口 */

/* Private defines -----------------------------------------------------------*/
#ifndef USB_CDC_TX_QUEUE_SIZE
#define USB_CDC_TX_QUEUE_SIZE   512U
#endif
#define USB_CDC_TX_STAGE_SIZE   64U   /* 每次 USB IN 包最大提交字节数 */

/* Private variables ---------------------------------------------------------*/
static uint8_t  s_tx_queue[USB_CDC_TX_QUEUE_SIZE];
static volatile uint16_t s_tx_head = 0U;
static volatile uint16_t s_tx_tail = 0U;
static volatile uint16_t s_tx_count = 0U;
/* 提交给 USB 库的暂存区，必须保持到该次 IN 传输完成 */
static uint8_t s_tx_stage[USB_CDC_TX_STAGE_SIZE];

void BSP_USB_CDC_Init(void)
{
  s_tx_head = 0U;
  s_tx_tail = 0U;
  s_tx_count = 0U;
}

void BSP_USB_CDC_PutChar(uint8_t ch)
{
  /* 队列满则丢弃最老字节，保证最新数据能发出去 */
  s_tx_queue[s_tx_head] = ch;
  s_tx_head = (uint16_t)((s_tx_head + 1U) % USB_CDC_TX_QUEUE_SIZE);
  if (s_tx_count < USB_CDC_TX_QUEUE_SIZE)
  {
    s_tx_count++;
  }
  else
  {
    s_tx_tail = (uint16_t)((s_tx_tail + 1U) % USB_CDC_TX_QUEUE_SIZE);
  }
}

uint8_t BSP_USB_CDC_Send(const uint8_t *buf, uint16_t len)
{
  uint16_t i;
  if (buf == NULL || len == 0U)
  {
    return 1U;
  }
  for (i = 0U; i < len; i++)
  {
    BSP_USB_CDC_PutChar(buf[i]);
  }
  return 1U;
}

void BSP_USB_CDC_TxTask(void)
{
  uint16_t n = 0U;

  /* 上一包还在发送时不改写 s_tx_stage */
  if (CDC_IsTxBusy() || s_tx_count == 0U)
  {
    return;
  }

  while ((n < USB_CDC_TX_STAGE_SIZE) && (s_tx_count > 0U))
  {
    s_tx_stage[n++] = s_tx_queue[s_tx_tail];
    s_tx_tail = (uint16_t)((s_tx_tail + 1U) % USB_CDC_TX_QUEUE_SIZE);
    s_tx_count--;
  }

  if (n > 0U)
  {
    (void)CDC_Transmit_FS(s_tx_stage, n);
  }
}

uint8_t BSP_USB_CDC_IsConnected(void)
{
  return CDC_IsConnected();
}

uint8_t BSP_USB_CDC_TxEmpty(void)
{
  return (s_tx_count == 0U) ? 1U : 0U;
}
