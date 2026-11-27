/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usb_cdc.h
  * @brief   BSP - USB Host CDC driver (receives target coords from K230)
  *
  * @details STM32 is the USB host, K230 is the USB CDC device.
  *          Call BSP_USB_CDC_Task() from the main loop to drive reception;
  *          the protocol layer fetches bytes via BSP_USB_CDC_GetChar().
  *
  *          The link is expected to be flaky: the K230 reboots on its own
  *          watchdog, drops off the bus, re-enumerates and starts a brand-new
  *          CDC instance. Everything tied to the old instance (pending IN
  *          transfer, DTR state, half-received bytes) must be discarded when
  *          that happens, otherwise the host keeps waiting on a transfer that
  *          will never complete and stops receiving for good.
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

/** Init RX queue (call after MX_USB_HOST_Init()). */
void BSP_USB_CDC_Init(void);

/** Main loop: drive USB CDC reception (call every loop). */
void BSP_USB_CDC_Task(void);

/** Is K230 enumerated and ready. */
uint8_t BSP_USB_CDC_IsConnected(void);

/** Pop one byte from RX queue; 1=got, 0=empty. */
uint8_t BSP_USB_CDC_GetChar(uint8_t *ch);

/** Any unprocessed bytes in RX queue. */
uint8_t BSP_USB_CDC_RxPending(void);

/** Total received bytes (diagnostics). */
uint32_t BSP_USB_CDC_RxBytes(void);

/** DTR/RTS request state: 0=idle 1=busy 2=done 3=failed (diagnostics). */
uint8_t BSP_USB_CDC_DtrState(void);

/** Drop everything buffered for the current link. */
void BSP_USB_CDC_Flush(void);

/**
  * @brief  Link generation counter.
  * @note   Incremented every time the K230 finishes a (re-)enumeration.
  *         Upper layers compare it against a saved copy to detect that the
  *         peer was rebooted and their own state is stale.
  */
uint8_t BSP_USB_CDC_LinkGen(void);

/** How many times a stalled IN transfer was force-restarted (diagnostics). */
uint16_t BSP_USB_CDC_Recoveries(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_USB_CDC_H__ */
