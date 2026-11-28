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
  *
  *          RECOVERY (this is the important part):
  *          The K230 reboots by itself (hardware watchdog, supervisor, brownout).
  *          Every reboot tears down and re-creates the CDC instance, so anything
  *          the host was in the middle of refers to a pipe that no longer exists.
  *          Three things must happen, or the host goes permanently deaf:
  *
  *            a) the software queue and the protocol parser must be flushed
  *               (a half-received frame would otherwise be spliced onto the
  *               first frame after reboot and rejected forever);
  *            b) the link generation must be bumped so upper layers can drop
  *               their own stale state;
  *            c) if enumeration does not reach READY again within
  *               RECOVER_TIMEOUT_MS, force USBH_ReEnumerate() -- a class Init
  *               that failed once (device still settling after reset) otherwise
  *               leaves gState stuck in HOST_ABORT_STATE forever.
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

/* Restart backoff for a link that dropped. Never gives up: a hard cap means one
 * unlucky run of attempts (peer still rebooting) leaves the board deaf forever,
 * which is exactly the failure being fixed. Instead each retry waits longer, up
 * to a cap, so a persistently absent peer costs almost nothing while a peer that
 * comes back is always picked up eventually.
 *
 * These only apply to a link that has ALREADY worked once (see SuperviseLink),
 * so they cannot disturb the first enumeration. */
#define BSP_CDC_RECOVER_MS      3000U
#define BSP_CDC_REENUM_GAP_MS   4000U
#define BSP_CDC_REENUM_GAP_MAX  60000U

/* How often to re-assert DTR/RTS. Cheap (control transfer, no data), and it is
 * what revives a peer that reset without the host noticing. */
#define BSP_CDC_DTR_REFRESH_MS  1000U

/* Consecutive failed DTR/RTS requests before the link is assumed dead.
 * A healthy link completes the request first try; one failure is noise. */
#define BSP_CDC_DTR_FAIL_LIMIT  3U

/* How many times a wedged link is force-restarted before we stop trying.
 * Bounded on purpose: repeated HCD restarts of a link that simply is not there
 * only add churn. */
/* (retry count is no longer capped; see the backoff in SuperviseLink) */

/* Private variables ---------------------------------------------------------*/
/*
 * Live diagnostics, published every loop so they can be read over SWD while the
 * board runs (the USB stack's own state lives inside hUsbHostFS and is painful
 * to decode by hand). Not used by the application.
 *   [0] gState              [1] Appli_state
 *   [2] device.is_connected [3] device.PortEnabled
 *   [4] device.is_disconnected  [5] device.is_ReEnumerated
 *   [6] s_recoveries (low)  [7] device.speed
 *   [8] times reached DEV_ATTACHED   [9] times reached ENUMERATION
 *   [10] times reached ABORT         [11] last EnumState
 *   [12] Control.state       [13] device.address
 *   [14] ClassNumber         [15] pActiveClass != NULL
 */
volatile uint8_t g_usb_diag[16];
static uint8_t   s_seen_gstate[16];   /* edge counter per gState value */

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

/* Link supervision ----------------------------------------------------------*/
static volatile uint8_t  s_link_gen = 0U;      /* bumped on every READY edge */
static uint8_t           s_was_ready = 0U;     /* 1 once the peer has been seen */
static uint8_t           s_lost = 0U;          /* peer was ready, now it is not */
static uint32_t          s_lost_ticks = 0U;    /* when READY was last seen */
static uint32_t          s_reenum_ticks = 0U;  /* last forced re-enumeration */
static uint8_t           s_reenum_done = 0U;   /* one kick per dropout */
static volatile uint16_t s_recoveries = 0U;    /* diagnostics */
static uint8_t           s_dtr_fails = 0U;     /* consecutive failed DTR requests */
static uint8_t           s_recover_tries = 0U; /* consecutive restart attempts (backoff) */
static uint8_t           s_prev_conn = 0U;     /* previous device.is_connected */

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
  * @brief  Force the shared control pipe back to a usable state.
  * @note   This is the single most important piece of link recovery in this file.
  *
  *         `USBH_CtlReq()` is a two-step state machine: the first call arms it
  *         (`RequestState = CMD_WAIT`, `Control.state = CTRL_SETUP`), every
  *         later call advances it. Only the completion path puts
  *         `RequestState` back to `CMD_SEND`.
  *
  *         If we arm a request and then walk away -- which is exactly what the
  *         DTR timeout used to do -- `RequestState` stays `CMD_WAIT` forever.
  *         From then on every control transfer in the whole stack takes the
  *         "advance the pending request" branch instead of starting a new
  *         SETUP, so enumeration can never get past its first request:
  *         device address stays 0, EnumState stays IDLE, and the host is
  *         permanently deaf even though the device is attached and the port is
  *         enabled. Verified on hardware: that was the real reason a K230 reboot
  *         killed the link for good.
  */
static void ResetControlPath(void)
{
  hUsbHostFS.RequestState = CMD_SEND;
  hUsbHostFS.Control.state = CTRL_IDLE;
  hUsbHostFS.Control.errorcount = 0U;
}

/**
  * @brief  Rebuild the whole USB host stack -- the software equivalent of the
  *         MCU reset that is known to fix this failure.
  *
  * @details USBH_Stop()/USBH_Start() alone are NOT enough: they keep the HCD
  *          initialised. A board reset re-runs `MX_USB_HOST_Init()`, i.e.
  *          `USBH_Init()` + `USBH_LL_Init()` (which calls `HAL_HCD_Init`, a full
  *          re-init of the OTG core) + class registration + `USBH_Start()`.
  *          `USBH_Init()` also clears exactly the fields that get stuck:
  *          pActiveClass, ClassNumber, gState, RequestState, Control.state,
  *          PortEnabled, is_connected/is_disconnected/is_ReEnumerated.
  *
  *          Measured rationale: after the K230 reset itself, the stack parked in
  *          HOST_DEV_WAIT_FOR_ATTACHMENT with RequestState == CMD_WAIT and
  *          Control.state == CTRL_SETUP. Nothing pumps control requests in that
  *          state, so it cannot recover on its own. `USBH_ReEnumerate` was a
  *          no-op there and `USBH_Stop`+`USBH_Start` did not clear it either.
  *          Only a full re-init does.
  */
static void RestartHostStack(void)
{
  (void)USBH_Stop(&hUsbHostFS);
  (void)USBH_LL_DeInit(&hUsbHostFS);   /* HAL_HCD_DeInit */
  MX_USB_HOST_Init();                  /* USBH_Init + RegisterClass + Start */

  /* Everything about the previous link is void now. */
  BSP_USB_CDC_Flush();
  s_rx_armed = 0U;
  s_dtr_sent = 0U;
  s_dtr_state = 0U;
  s_dtr_fails = 0U;

  s_was_ready = 0U;
  s_lost = 0U;
  s_reenum_done = 0U;
  s_recover_tries = 0U;
  s_link_gen++;
}

/**
  * @brief  Assert DTR+RTS on the attached CDC device (non-blocking state machine).
  * @note   Must run from the main loop while gState == HOST_CLASS.
  *
  *         Re-sent periodically, not once. Reason: the K230 can reset its USB
  *         peripheral (watchdog / machine.reset()) without the host ever seeing
  *         a disconnect, so Appli_state stays APPLICATION_READY and the host
  *         believes the link is fine. MicroPython's CDC only resumes pushing to
  *         the IN endpoint after a fresh SET_CONTROL_LINE_STATE, so re-asserting
  *         it is what brings a silently-reset peer back. The request is
  *         idempotent, so repeating it is harmless.
  */
static void DriveDtr(void)
{
  USBH_StatusTypeDef st;

  if (hUsbHostFS.gState != HOST_CLASS)
  {
    return;
  }

  if (s_dtr_state == 0U)
  {
    /* Not due yet? */
    if (s_dtr_sent && ((HAL_GetTick() - s_dtr_ticks) < BSP_CDC_DTR_REFRESH_MS))
    {
      return;
    }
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
      s_dtr_fails = 0U;            /* link answers again */
      s_dtr_ticks = HAL_GetTick();
      return;
    }
    if (st != USBH_BUSY)
    {
      s_dtr_state = 3U;            /* hard failure -> retried below */
      if (s_dtr_fails < 0xFFU) { s_dtr_fails++; }
      /* We are abandoning this request: hand the control pipe back cleanly or
       * it stays armed in CMD_WAIT and poisons every later control transfer. */
      ResetControlPath();
      return;
    }
    /* Timeout guard: never let this wedge forever.
     * Note: a timeout is NOT counted as a link failure. A genuinely dead peer
     * rejects the request outright (STALL / error) and takes the branch above;
     * a timeout on a live bus is far more likely to be us being slow, and
     * miscounting it would tear down a perfectly good link. */
    if ((HAL_GetTick() - s_dtr_ticks) > 500U)
    {
      s_dtr_state = 2U;            /* give up gracefully, treat as done */
      s_dtr_sent = 1U;
      s_dtr_ticks = HAL_GetTick();
      /* Critical: we stop pumping USBH_CtlReq here, so the request must be
       * retired explicitly, otherwise RequestState stays CMD_WAIT and the stack
       * can never enumerate again. */
      ResetControlPath();
    }
    return;
  }

  /* completed or failed previously -> allow the next periodic refresh */
  if ((HAL_GetTick() - s_dtr_ticks) > BSP_CDC_DTR_REFRESH_MS)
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

/**
  * @brief  Throw away everything belonging to the previous link.
  * @note   Called on every READY edge. Bumps the link generation so the
  *         protocol/application layer knows its parser state is meaningless.
  */
static void OnLinkEstablished(void)
{
  s_rx_head = 0U;
  s_rx_tail = 0U;
  s_rx_count = 0U;
  s_rx_armed = 0U;
  s_dtr_sent = 0U;
  s_dtr_state = 0U;
  s_dtr_fails = 0U;
  s_dtr_ticks = HAL_GetTick();

  s_lost = 0U;
  s_reenum_done = 0U;
  s_recover_tries = 0U;          /* link is healthy again */

  s_link_gen++;                     /* upper layers resync on this */
}

/**
  * @brief  Detect a receive path that is wedged and restart it.
  * @note   Silence alone is NOT evidence of a fault: the K230 sends nothing at
  *         all when no target is detected, and the CDC bulk IN pipe then just
  *         reports URB_NOTREADY (NAK) on every poll, which is the normal idle
  *         state. Re-enumerating on silence would tear the link down every
  *         couple of seconds -- far worse than the bug we are fixing.
  *
  *         What IS definitive is a failing control transfer. A CDC device that
  *         reset itself (watchdog / machine.reset()) without the host seeing a
  *         disconnect leaves the stack believing the link is fine, but every
  *         control request now times out or STALLs. DriveDtr() re-asserts
  *         DTR/RTS once a second, so a few consecutive failures cannot be a
  *         transient. That is the trigger.
  *
  * @retval 1 if the link was force-restarted this iteration.
  */
static uint8_t CheckRxStall(void)
{
  uint32_t now = HAL_GetTick();

  if (!s_rx_armed)
  {
    return 0U;
  }
  if (s_dtr_fails < BSP_CDC_DTR_FAIL_LIMIT)
  {
    return 0U;
  }
  if ((now - s_reenum_ticks) < BSP_CDC_REENUM_GAP_MS)
  {
    return 0U;
  }

  s_recoveries++;
  s_rx_armed = 0U;
  s_dtr_fails = 0U;
  s_reenum_ticks = now;
  s_reenum_done = 1U;
  s_was_ready = 0U;               /* next READY is treated as a fresh link */
  (void)USBH_ReEnumerate(&hUsbHostFS);
  return 1U;
}

/**
  * @brief  Watchdog for a link that is not READY (never came up, or dropped).
  * @note   Runs from the main loop while Appli_state != APPLICATION_READY.
  *
  *         Two different failure shapes need two different kicks:
  *
  *         a) the peer WAS working and disappeared. `USBH_ReEnumerate()` is the
  *            right tool, but it only does anything when the port is still
  *            enabled -- which it is, in that case.
  *
  *         b) the port never came up at all: the stack detected the device
  *            (device.is_connected == 1) but the port reset never completed, so
  *            it sits in HOST_DEV_WAIT_FOR_ATTACHMENT forever with
  *            PortEnabled == 0. `USBH_ReEnumerate()` is a NO-OP here (it bails
  *            out on !PortEnabled), which is exactly the trap that makes a
  *            board look permanently dead. The only way out is to tear the HCD
  *            down and start it again, which re-drives VBUS and re-arms the
  *            port reset.
  */
static void SuperviseLink(void)
{
  uint32_t now = HAL_GetTick();
  uint32_t gap;

  if (s_was_ready && !s_lost)
  {
    s_lost = 1U;
    s_lost_ticks = now;
    s_reenum_done = 0U;
    /* Drop the pending transfer: its pipe belongs to a device that is gone. */
    s_rx_armed = 0U;
    s_dtr_sent = 0U;
    s_dtr_state = 0U;

    /* Retire any control request we had armed, exactly once.
     *
     * This MUST be edge-triggered. Doing it every loop instead turns into a
     * livelock: MX_USB_HOST_Process() arms a request (RequestState = CMD_WAIT),
     * then this task clears it, then the next loop the stack arms it again --
     * enumeration can never complete. Measured on hardware: that is exactly what
     * stalled dev.address at 0 with gState parked in WAIT_FOR_ATTACHMENT after
     * the K230 reset itself, while heartbeats had already resumed briefly.
     *
     * A request left armed across the disconnect is still worth cleaning up
     * here, because its pipe is gone; but only once, so the stack is free to
     * drive its own enumeration requests afterwards. */
    if ((hUsbHostFS.RequestState != CMD_SEND) ||
        (hUsbHostFS.Control.state != CTRL_IDLE))
    {
      ResetControlPath();
    }
  }

  /* Only supervise a link that has already worked at least once.
   *
   * A link that has NEVER come up must be left completely alone: the K230
   * asserts D+ during its bootloader stage, long before its USB stack answers,
   * and each forced port reset restarts the enumeration attempt. Kicking in that
   * window makes a perfectly healthy peer look permanently dead -- verified on
   * hardware: with these restarts enabled the board sat in
   * HOST_IDLE/HOST_DEV_WAIT_FOR_ATTACHMENT forever and never enumerated once;
   * with them disabled the same wiring enumerated in seconds. The USB stack
   * retries enumeration by itself, so there is nothing to fix here anyway. */
  if (!s_was_ready)
  {
    return;
  }

  if (!s_lost)
  {
    return;                        /* link is up */
  }
  if ((now - s_lost_ticks) < BSP_CDC_RECOVER_MS)
  {
    return;
  }

  /* Exponential backoff: 10 s, 20 s, 40 s, then a 60 s ceiling. */
  gap = BSP_CDC_REENUM_GAP_MS;
  if (s_recover_tries > 0U)
  {
    uint8_t k = s_recover_tries;
    if (k > 3U) { k = 3U; }
    gap = BSP_CDC_REENUM_GAP_MS << k;
    if (gap > BSP_CDC_REENUM_GAP_MAX)
    {
      gap = BSP_CDC_REENUM_GAP_MAX;
    }
  }

  if (s_reenum_done && ((now - s_reenum_ticks) < gap))
  {
    return;                        /* still backing off */
  }

  /* Do not fight an enumeration that is genuinely in progress. */
  if (hUsbHostFS.gState == HOST_ENUMERATION ||
      hUsbHostFS.gState == HOST_CHECK_CLASS ||
      hUsbHostFS.gState == HOST_CLASS_REQUEST)
  {
    return;
  }

  /* A light restart (`USBH_ReEnumerate`) is only safe once the port itself is
   * enabled, i.e. the device is known to complete a port reset. With the port
   * down it is a no-op, and tearing the HCD down early can stop a slow-booting
   * peer from ever finishing. So the first attempt is skipped in that case --
   * but the heavy rebuild below is allowed through, because it is the only thing
   * that clears a genuinely wedged stack and it only runs for a link that has
   * already worked once. */
  if ((hUsbHostFS.device.PortEnabled == 0U) && (s_recover_tries == 0U))
  {
    return;
  }

  s_reenum_ticks = now;
  s_reenum_done = 1U;
  s_recoveries++;

  if (s_recover_tries < 0xFFU)
  {
    s_recover_tries++;
  }

  /*
   * Escalating recovery. Both steps are needed:
   *
   *  - USBH_ReEnumerate() rebuilds the *device* while keeping the HCD up. It is
   *    also the only step available while a port is enabled, and it is enough
   *    for the ordinary "peer went away for a moment" case.
   *
   *  - USBH_Stop() + USBH_Start() rebuilds the *whole host stack*: it runs
   *    DeInitStateMachine() (clears pipes, RequestState, Control.state and puts
   *    gState back to HOST_IDLE), stops the HCD, then restarts it and re-drives
   *    VBUS. That is precisely what a board reset does to the USB peripheral --
   *    and a board reset is the only thing the user reports as reliably fixing
   *    this failure. So after the first couple of cheap attempts, do the heavy
   *    one instead of retrying something that has already proven insufficient.
   *
   *    Measured failure this addresses: after the K230 reset itself,
   *    gState parked in HOST_DEV_WAIT_FOR_ATTACHMENT with
   *    RequestState == CMD_WAIT and Control.state == CTRL_SETUP (a request armed
   *    but never submitted). Nothing pumps USBH_CtlReq() in that state, so the
   *    link cannot come back on its own; only a stack rebuild clears it.
   */
  if (s_recover_tries <= 1U)
  {
    (void)USBH_ReEnumerate(&hUsbHostFS);
  }
  else
  {
    /* Heavy hammer: rebuild the host stack from scratch (see RestartHostStack). */
    RestartHostStack();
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
  s_dtr_fails = 0U;

  s_link_gen = 0U;
  s_was_ready = 0U;
  s_lost = 0U;
  s_lost_ticks = HAL_GetTick();
  s_reenum_ticks = HAL_GetTick();
  s_reenum_done = 0U;
  s_dtr_fails = 0U;
  s_recover_tries = 0U;
  s_prev_conn = 0U;
  s_recoveries = 0U;
}

void BSP_USB_CDC_Task(void)
{
  /* publish live state for SWD inspection */
  g_usb_diag[0] = (uint8_t)hUsbHostFS.gState;
  g_usb_diag[1] = (uint8_t)Appli_state;
  g_usb_diag[2] = hUsbHostFS.device.is_connected;
  g_usb_diag[3] = hUsbHostFS.device.PortEnabled;
  g_usb_diag[4] = hUsbHostFS.device.is_disconnected;
  g_usb_diag[5] = hUsbHostFS.device.is_ReEnumerated;
  g_usb_diag[6] = (uint8_t)(s_recoveries & 0xFFU);
  g_usb_diag[7] = hUsbHostFS.device.speed;

  /* count how often each gState value is entered (saturating) */
  if ((uint8_t)hUsbHostFS.gState < 16U)
  {
    if (s_seen_gstate[(uint8_t)hUsbHostFS.gState] < 0xFFU)
    {
      s_seen_gstate[(uint8_t)hUsbHostFS.gState]++;
    }
  }
  g_usb_diag[8]  = s_seen_gstate[HOST_DEV_ATTACHED];
  g_usb_diag[9]  = s_seen_gstate[HOST_ENUMERATION];
  g_usb_diag[10] = s_seen_gstate[HOST_ABORT_STATE];
  g_usb_diag[11] = (uint8_t)hUsbHostFS.EnumState;
  g_usb_diag[12] = (uint8_t)hUsbHostFS.Control.state;
  g_usb_diag[13] = hUsbHostFS.device.address;
  g_usb_diag[14] = (uint8_t)(hUsbHostFS.ClassNumber & 0xFFU);
  g_usb_diag[15] = (hUsbHostFS.pActiveClass != NULL) ? 1U : 0U;

  /* A fresh attach (0 -> 1) means something changed physically: give the
   * bounded retry budget a new chance. */
  if ((hUsbHostFS.device.is_connected != 0U) && (s_prev_conn == 0U))
  {
    s_recover_tries = 0U;
  }
  s_prev_conn = hUsbHostFS.device.is_connected;

  /* K230 not ready (unplugged / rebooting / not enumerated) */
  if (Appli_state != APPLICATION_READY)
  {
    s_rx_armed = 0U;
    s_dtr_sent = 0U;
    s_dtr_state = 0U;

    /* Retire an ORPHANED control request.
     *
     * Only the enumeration states pump USBH_CtlReq(); HOST_IDLE and
     * HOST_DEV_WAIT_FOR_ATTACHMENT never do. So a request that is left armed
     * while the state machine sits in WAIT_ATTACH is never advanced again and
     * the link stays dead forever.
     *
     * Measured on hardware right after the K230 reset itself:
     *     gState = WAIT_ATTACH, RequestState = CMD_WAIT, Control.state = CTRL_SETUP
     * i.e. armed but never submitted.
     *
     * Control.state == CTRL_SETUP is the safe-to-retire signal: USBH_HandleControl()
     * submits the URB inside that branch and immediately moves to CTRL_SETUP_WAIT,
     * so being *still* in CTRL_SETUP proves no transfer is in flight. Clearing in
     * any later state would abort a live transfer; clearing here cannot.
     *
     * This cannot livelock either: nothing re-arms a request while the stack is in
     * IDLE/WAIT_ATTACH, so this retires it once and enumeration is then free to
     * arm and pump its own requests. */
    if (((hUsbHostFS.gState == HOST_IDLE) ||
         (hUsbHostFS.gState == HOST_DEV_WAIT_FOR_ATTACHMENT) ||
         (hUsbHostFS.gState == HOST_DEV_DISCONNECTED)) &&
        (hUsbHostFS.RequestState == CMD_WAIT) &&
        (hUsbHostFS.Control.state == CTRL_SETUP))
    {
      ResetControlPath();
    }

    SuperviseLink();
    return;
  }

  /* READY edge: the peer (re)enumerated -- start from a clean slate */
  if (!s_was_ready || s_lost)
  {
    s_was_ready = 1U;
    ResetControlPath();            /* drop any stale control request */
    OnLinkEstablished();
  }
  s_lost_ticks = HAL_GetTick();

  /* Assert DTR/RTS first: CanMV will not transmit until the host does this */
  DriveDtr();

  /* Ready but no pending request -> submit once (callback re-arms) */
  if (!s_rx_armed)
  {
    ArmReceive();
  }
  else
  {
    (void)CheckRxStall();
  }
}

uint8_t BSP_USB_CDC_IsConnected(void)
{
  return (Appli_state == APPLICATION_READY) ? 1U : 0U;
}

void BSP_USB_CDC_Flush(void)
{
  s_rx_head = 0U;
  s_rx_tail = 0U;
  s_rx_count = 0U;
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

uint8_t BSP_USB_CDC_LinkGen(void)
{
  return s_link_gen;
}

uint16_t BSP_USB_CDC_Recoveries(void)
{
  return s_recoveries;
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
