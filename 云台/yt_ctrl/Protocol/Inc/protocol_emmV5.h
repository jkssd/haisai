/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_emmV5.h
  * @brief   Protocol - Zhangdatou Emm_V5 closed-loop stepper (position read)
  *
  * @details Mirrors the reference project "STM32F407_UART_read_motor_position":
  *           1) send read command: [addr, 0x36, 0x6B]
  *           2) motor replies 8 bytes: [addr, 0x36, sign, D3, D2, D1, D0, 0x6B]
  *           3) position = (D3<<24|D2<<16|D1<<8|D0) * 360 / 65536, sign gives direction
  *
  *           This module only depends on BSP's UartRxRing_t; it parses bytes
  *           from the ring buffer and does not care which UART/DMA is used.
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

/** @brief Parsed motor position */
typedef struct
{
  uint32_t raw;      /*!< raw encoder value */
  int8_t   sign;     /*!< direction: 0=positive, non-zero=negative */
  float    pos_deg;  /*!< converted angle (degrees) */
} EmmV5_Pos_t;

/* Exported function prototypes ----------------------------------------------*/

/** Send the "read position" command (S_CPOS, 0x36). */
HAL_StatusTypeDef Protocol_EmmV5_RequestPosition(UartRxRing_t *ring, uint8_t addr);

/** Wait (blocking) for the position reply; 1=valid frame, 0=timeout/bad checksum
 *  @note BLOCKING: busy-waits internally - do not use in a loop that must poll USB. */
uint8_t Protocol_EmmV5_WaitPosition(UartRxRing_t *ring, uint8_t addr,
                                    uint32_t timeout, EmmV5_Pos_t *out);

/** Non-blocking parse: only bytes already buffered, returns immediately.
 *  @retval 1=complete frame parsed, 0=not enough data */
uint8_t Protocol_EmmV5_PollPosition(UartRxRing_t *ring, uint8_t addr,
                                    EmmV5_Pos_t *out);

#ifdef __cplusplus
}
#endif

#endif /* __PROTOCOL_EMMV5_H__ */
