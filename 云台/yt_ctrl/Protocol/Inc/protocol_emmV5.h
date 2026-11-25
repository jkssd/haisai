/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_emmV5.h
  * @brief   Protocol 层 - 张大头 Emm_V5 闭环步进电机协议（实时位置读取）
  *
  * @details 参考"STM32F407_串口通讯__读取电机实时位置"工程：
  *           1) 发送读取命令： [addr, 0x36, 0x6B]
  *           2) 电机返回 8 字节帧：[addr, 0x36, sign, D3, D2, D1, D0, 0x6B]
  *           3) 位置 = (D3<<24|D2<<16|D1<<8|D0) * 360 / 65536，sign 决定正负
  *
  *           本模块只依赖 BSP 层的 UartRxRing_t，从环形缓冲区取字节做帧解析，
  *           不关心底层是哪个串口、哪个 DMA。
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __PROTOCOL_EMMV5_H__
#define __PROTOCOL_EMMV5_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "bsp_uart_ring.h"

/* Exported types ------------------------------------------------------------*/

/** @brief 电机实时位置解析结果 */
typedef struct
{
  uint32_t raw;      /*!< 编码器原始值 */
  int8_t   sign;     /*!< 方向：0=正，非0=负 */
  float    pos_deg;  /*!< 换算后的角度（度） */
} EmmV5_Pos_t;

/* Exported function prototypes ----------------------------------------------*/

/** 发送"读取电机实时位置"命令（S_CPOS, 0x36） */
HAL_StatusTypeDef Protocol_EmmV5_RequestPosition(UartRxRing_t *ring, uint8_t addr);

/** 在超时时间内等待并解析位置应答；1=有效帧 0=超时/校验失败 */
uint8_t Protocol_EmmV5_WaitPosition(UartRxRing_t *ring, uint8_t addr,
                                    uint32_t timeout, EmmV5_Pos_t *out);

#ifdef __cplusplus
}
#endif

#endif /* __PROTOCOL_EMMV5_H__ */
