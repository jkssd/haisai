/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    bsp_usb_cdc.c
  * @brief   BSP - USB Host CDC driver (receives target coords from K230)
  *
  * @details STM32 runs as USB host (Host_Only); the cable goes straight to the
  *          K230 CDC port.
  *
  *          IMPORTANT: ST's USBH CDC class never issues CDC_SET_CONTROL_LINE_STATE,
  *          so DTR stays low. CanMV/MicroPython only starts pushing data to the
  *          IN endpoint once the host asserts DTR. Without it both sides look
  *          "connected" but no byte ever arrives. We therefore send
  *          SET_CONTROL_LINE_STATE(DTR|RTS) once after the class becomes active.
  *
  *          Receive flow:
  *            1) main loop calls MX_USB_HOST_Process() to pump the stack;
  *            2) once READY, arm USBH_CDC_Receive();
  *            3) packet completes -> USBH_CDC_ReceiveCallback() pushes bytes
  *               into the software queue and re-arms immediately.
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "bsp_usb_cdc.h"
#include "usb_host.h"
#include "usbh_cdc.h"

/* usb_host.h does not export these (CubeMX omits extern); declare here.
 * Defined in USB_HOST/App/usb_host.c. */
extern USBH_HandleTypeDef hUsbHostFS;
extern ApplicationTypeDef  Appli_state;

/* Private defines -----------------------------------------------------------*/
#define USB_CDC_RX_CHUNK        64U     /* per-receive chunk length for CDC */
#ifndef USB_CDC_RX_QUEUE_SIZE
#define USB_CDC_RX_QUEUE_SIZE   512U
#endif

/* CDC class control-request code (mirrors usbh_cdc.h) */
#define BSP_CDC_SET_CONTROL_LINE_STATE   0x22U
#define BSP_CDC_DTR_RTS                  0x0003U  /* bit0=DTR, bit1=RTS */

/* Private variables ---------------------------------------------------------*/
/* RX queue: USB callback -> main-loop protocol parser */
static uint8_t  s_rx_queue[USB_CDC_RX_QUEUE_SIZE];
static volatile uint16_t s_rx_head = 0U;
static volatile uint16_t s_rx_tail = 0U;
static volatile uint16_t s_rx_count = 0U;

/* CDC RX buffer: must stay valid until the callback fires */
static uint8_t  s_usb_rx_buf[USB_CDC_RX_CHUNK];
static volatile uint8_t  s_rx_armed = 0U;   /* a receive request is pending */
static volatile uint32_t s_rx_bytes = 0U;   /* total bytes received (diagnostics) */
static volatile uint8_t  s_dtr_sent = 0U;   /* DTR/RTS already asserted */
static volatile uint8_t  s_dtr_state = 0U;  /* 0=idle 1=busy 2=done 3=fail */
static volatile uint32_t s_dtr_ticks = 0U;  /* timestamp for timeout/backoff */

/* Private functions ---------------------------------------------------------*/

/** Push bytes into the software queue (drop oldest when full). */
static void PushBytes(const uint8_t *buf, uint32_t len)
{
  uint32_t i;
  for (i = 0U; i < len; i++)
  {
    s_rx_queue[s_rx_head] = buf[i];
    s_rx_head = (uint16_t)((s_rx_head + 1U) % USB_CDC_RX_QUEUE_SIZE);
    if (s_rx_count < USB_CDC_RX_QUEUE_SIZE)
    {
      s_rx_count++;
    }
    else
    {
      s_rx_tail = (uint16_t)((s_rx_tail + 1U) % USB_CDC_RX_QUEUE_SIZE);
    }
  }
}

/**
  * @brief  Assert DTR+RTS on the attached CDC device (non-blocking state machine).
  * @note   Must run from the main loop while gState == HOST_CLASS.
  */
static void DriveDtr(void)
{
  USBH_StatusTypeDef st;

  if (s_dtr_sent)
  {
    return;
  }
  if (hUsbHostFS.gState != HOST_CLASS)
  {
    return;
  }

  if (s_dtr_state == 0U)
  {
    /* Only guard on IDLE *before* starting; once armed we must keep pumping
     * USBH_CtlReq or the control transfer never advances. */
    if (hUsbHostFS.Control.state != CTRL_IDLE)
    {
      return;
    }

    hUsbHostFS.Control.setup.b.bmRequestType =
        (uint8_t)(USB_H2D | USB_REQ_TYPE_CLASS | USB_REQ_RECIPIENT_INTERFACE);
    hUsbHostFS.Control.setup.b.bRequest = BSP_CDC_SET_CONTROL_LINE_STATE;
    hUsbHostFS.Control.setup.b.wValue.w = BSP_CDC_DTR_RTS;
    hUsbHostFS.Control.setup.b.wIndex.w = 0U;
    hUsbHostFS.Control.setup.b.wLength.w = 0U;

    s_dtr_state = 1U;              /* busy */
    s_dtr_ticks = HAL_GetTick();
    (void)USBH_CtlReq(&hUsbHostFS, NULL, 0U);
    return;
  }

  if (s_dtr_state == 1U)
  {
    /* Keep driving the request to completion */
    st = USBH_CtlReq(&hUsbHostFS, NULL, 0U);
    if (st == USBH_OK)
    {
      s_dtr_state = 2U;            /* done */
      s_dtr_sent = 1U;
      return;
    }
    if (st != USBH_BUSY)
    {
      s_dtr_state = 3U;            /* failed -> retried below */
      return;
    }
    /* Timeout guard: never let this wedge forever */
    if ((HAL_GetTick() - s_dtr_ticks) > 500U)
    {
      s_dtr_state = 2U;            /* give up gracefully, treat as done */
      s_dtr_sent = 1U;
    }
    return;
  }

  /* failed previously -> retry with backoff */
  if ((HAL_GetTick() - s_dtr_ticks) > 2000U)
  {
    s_dtr_state = 0U;
  }
}

/** Submit one CDC receive; silently fails if busy/not ready. */
static void ArmReceive(void)
{
  if (Appli_state != APPLICATION_READY)
  {
    s_rx_armed = 0U;
    return;
  }
  if (USBH_CDC_Receive(&hUsbHostFS, s_usb_rx_buf, USB_CDC_RX_CHUNK) == USBH_OK)
  {
    s_rx_armed = 1U;
  }
  else
  {
    s_rx_armed = 0U;
  }
}

/* Exported functions --------------------------------------------------------*/

void BSP_USB_CDC_Init(void)
{
  s_rx_head = 0U;
  s_rx_tail = 0U;
  s_rx_count = 0U;
  s_rx_armed = 0U;
  s_rx_bytes = 0U;
  s_dtr_sent = 0U;
  s_dtr_state = 0U;
  s_dtr_ticks = 0U;
}

void BSP_USB_CDC_Task(void)
{
  /* K230 not ready (unplugged / not enumerated): clear flags, re-arm later */
  if (Appli_state != APPLICATION_READY)
  {
    s_rx_armed = 0U;
    s_dtr_sent = 0U;
    s_dtr_state = 0U;
    return;
  }

  /* Assert DTR/RTS first: CanMV will not transmit until the host does this */
  DriveDtr();

  /* Ready but no pending request -> submit once (callback re-arms) */
  if (!s_rx_armed)
  {
    ArmReceive();
  }
}

uint8_t BSP_USB_CDC_IsConnected(void)
{
  return (Appli_state == APPLICATION_READY) ? 1U : 0U;
}

uint8_t BSP_USB_CDC_GetChar(uint8_t *ch)
{
  if (ch == NULL || s_rx_count == 0U)
  {
    return 0U;
  }
  *ch = s_rx_queue[s_rx_tail];
  s_rx_tail = (uint16_t)((s_rx_tail + 1U) % USB_CDC_RX_QUEUE_SIZE);
  s_rx_count--;
  return 1U;
}

uint8_t BSP_USB_CDC_RxPending(void)
{
  return (s_rx_count > 0U) ? 1U : 0U;
}

uint32_t BSP_USB_CDC_RxBytes(void)
{
  return s_rx_bytes;
}

/** 0=idle 1=busy 2=done 3=failed (diagnostics) */
uint8_t BSP_USB_CDC_DtrState(void)
{
  return s_dtr_state;
}

/*
 * Overrides the __weak callback in usbh_cdc.c: called when a packet completes.
 * CDC state is back to CDC_IDLE, so another USBH_CDC_Receive() is safe.
 */
void USBH_CDC_ReceiveCallback(USBH_HandleTypeDef *phost)
{
  uint16_t len = USBH_CDC_GetLastReceivedDataSize(phost);

  if (len > 0U)
  {
    if (len > USB_CDC_RX_CHUNK) { len = USB_CDC_RX_CHUNK; }
    PushBytes(s_usb_rx_buf, len);
    s_rx_bytes += len;
  }

  s_rx_armed = 0U;
  ArmReceive();      /* re-arm immediately to avoid data loss */
}
