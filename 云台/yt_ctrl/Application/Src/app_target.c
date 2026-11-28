/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_target.c
  * @brief   Application - K230 link health + target detection state machine
  *
  * @note    为什么需要心跳：
  *          坐标帧是"识别到目标才发"的，所以"没有数据"既可能是没识别到目标，
  *          也可能是 K230 崩了/链路断了。两者在字节流上完全一样。心跳帧
  *          ($H,<seq>) 与目标无关、持续发送，把这两种情况区分开：
  *
  *            - 心跳新鲜  -> 链路正常，此时才处理坐标帧、才允许点灯
  *            - 心跳超时  -> 认定 K230 异常，丢弃坐标逻辑并强制灭灯
  *
  *          这样 LED 亮 == "链路活着 且 真的拿到了圆心坐标"，不会因为
  *          残留的半截帧或恢复瞬间的脏数据误亮。
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "app_target.h"
#include "bsp_usb_cdc.h"
#include "protocol_target.h"

/* Private defines -----------------------------------------------------------*/
/* 最后一次有效坐标帧之后多久算目标丢失（与心跳无关，纯目标层面） */
#define TARGET_TIMEOUT_MS   500U
/* 心跳超时：K230 每 500ms 发一次，连续漏 3 次才判定 K230 断联。
 *
 * 【不变式】必须大于 K230 侧的发送冷却窗口与心跳间隔之和：
 *     K230 的 _TX_COOLDOWN_MS(700) + HEARTBEAT_GAP_MS(500) = 1200ms
 * 因为一次打印卡顿期间心跳也会被压住，若超时短于这个和，正常抖动就会被
 * 误判成断联（灭灯 + 丢弃坐标 + 随后又"重连"）。
 * 当前 1500 > 1200，留 300ms 余量。改任一侧都要一起核算。 */
#define TARGET_HEARTBEAT_TIMEOUT_MS   1500U

/* Private variables ---------------------------------------------------------*/
static uint8_t      s_detected = 0U;         /* LED / 目标状态 */
static uint32_t     s_last_frame_tick = 0U;  /* 最近一次有效坐标帧 */
static TargetInfo_t s_target;
static uint8_t      s_link_gen = 0U;         /* 上次见到的 USB 链路代数 */

static uint8_t      s_hb_seen = 0U;          /* 是否收到过心跳 */
static uint32_t     s_hb_tick = 0U;          /* 最近一次心跳时刻 */
static uint16_t     s_hb_count = 0U;         /* 心跳累计（诊断） */
static uint8_t      s_link_alive = 0U;       /* 心跳判定结果 */

/* K230 卡顿诊断（随心跳帧带回，只用于观察） */
static uint16_t     s_worst_gap = 0U;        /* 见过的最慢一轮 */
static uint8_t      s_worst_phase = 0U;      /* 那轮的阶段 */
static uint16_t     s_last_gap = 0U;         /* 最近一帧报的耗时 */
static uint8_t      s_stall_count = 0U;      /* >1s 的次数 */

/* 供 SWD 观察（不参与逻辑）：
 *   [0]=alive [1..4]=心跳年龄(ms,LE) [5]=心跳计数
 *   [6..7]=K230 报告的主循环最慢一轮耗时 (LE16)
 *   [8]=那一轮最耗时的阶段编号   [9]=收到过的最差耗时低字节
 *   [10]=最差耗时高字节          [11]=超过 1000ms 的次数
 */
volatile uint8_t g_target_diag[12];

static void ApplyLed(uint8_t on)
{
  s_detected = on ? 1U : 0U;
  HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin,
                    s_detected ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

void APP_Target_Init(void)
{
  s_detected = 0U;
  s_last_frame_tick = 0U;
  s_link_gen = BSP_USB_CDC_LinkGen();

  s_hb_seen = 0U;
  s_hb_tick = 0U;
  s_hb_count = 0U;
  s_link_alive = 0U;

  g_target_diag[0] = 0U;
  g_target_diag[1] = 0U;
  g_target_diag[2] = 0U;
  g_target_diag[3] = 0U;
  g_target_diag[4] = 0U;
  g_target_diag[5] = 0U;

  Protocol_Target_Reset();
  /* initial state: LED off */
  HAL_GPIO_WritePin(LED1_GPIO_Port, LED1_Pin, GPIO_PIN_RESET);
}

void APP_Target_Task(void)
{
  uint8_t ch;
  uint8_t r;
  uint8_t got_frame;
  uint8_t has_circle;
  uint8_t i;
  uint8_t gen;
  uint32_t now;

  /* 0) K230 重新枚举了 -> 之前的解析状态和"心跳已见"全部作废 */
  gen = BSP_USB_CDC_LinkGen();
  if (gen != s_link_gen)
  {
    s_link_gen = gen;
    Protocol_Target_Reset();
    BSP_USB_CDC_Flush();
    s_last_frame_tick = 0U;
    s_hb_seen = 0U;
    s_link_alive = 0U;
    if (s_detected)
    {
      ApplyLed(0U);
    }
  }

  /* 1) 消化 USB-CDC 字节：心跳更新链路活性，坐标帧先记下来 */
  got_frame = 0U;
  while (BSP_USB_CDC_GetChar(&ch))
  {
    r = Protocol_Target_ParseByte(ch, &s_target);
    if (r == TARGET_PARSE_HEARTBEAT)
    {
      const TargetHeartbeat_t *hb = Protocol_Target_LastHeartbeat();

      s_hb_tick = HAL_GetTick();
      s_hb_seen = 1U;
      if (s_hb_count < 0xFFFFU) { s_hb_count++; }

      /* K230 报告的主循环卡顿（诊断用，不参与判定） */
      if ((hb != NULL) && (hb->gap_ms > 0U))
      {
        s_last_gap = hb->gap_ms;
        if (hb->gap_ms > s_worst_gap)
        {
          s_worst_gap = hb->gap_ms;
          s_worst_phase = hb->phase;
        }
        if (hb->gap_ms > 1000U)
        {
          if (s_stall_count < 0xFFU) { s_stall_count++; }
        }
      }
    }
    else if (r == TARGET_PARSE_FRAME)
    {
      got_frame = 1U;
      s_last_frame_tick = HAL_GetTick();
    }
    else
    {
      /* 未完成/校验失败：什么都不做 */
    }
  }

  /* 2) 判定链路是否活着 */
  now = HAL_GetTick();
  if (s_hb_seen && ((now - s_hb_tick) <= TARGET_HEARTBEAT_TIMEOUT_MS))
  {
    s_link_alive = 1U;
  }
  else
  {
    if (s_link_alive)
    {
      /* 刚刚掉线：丢弃半截帧并灭灯，避免恢复瞬间用脏数据误判 */
      Protocol_Target_Reset();
      ApplyLed(0U);
      s_last_frame_tick = 0U;
    }
    s_link_alive = 0U;
  }

  /* 3) 只有链路活着才处理坐标判断 */
  if (s_link_alive && got_frame)
  {
    has_circle = 0U;
    for (i = 0U; i < TARGET_CIRCLE_COUNT; i++)
    {
      if (s_target.circle[i].detected &&
          (s_target.circle[i].src == TARGET_SRC_BOX_CIRCLE ||
           s_target.circle[i].src == TARGET_SRC_CIRCLE_ONLY))
      {
        has_circle = 1U;
        break;
      }
    }
    if ((has_circle ? 1U : 0U) != s_detected)
    {
      ApplyLed(has_circle);
    }
  }
  /* 4) 链路正常但目标在超时内没再出现 -> 灭灯 */
  else if (s_link_alive && s_detected &&
           ((now - s_last_frame_tick) > TARGET_TIMEOUT_MS))
  {
    ApplyLed(0U);
  }
  else
  {
    /* 链路不活着：LED 已在上面被强制熄灭了，这里什么都不做 */
  }

  /* 诊断快照 */
  g_target_diag[0] = s_link_alive;
  g_target_diag[1] = (uint8_t)((now - s_hb_tick) & 0xFFU);
  g_target_diag[2] = (uint8_t)(((now - s_hb_tick) >> 8) & 0xFFU);
  g_target_diag[3] = (uint8_t)(((now - s_hb_tick) >> 16) & 0xFFU);
  g_target_diag[4] = (uint8_t)(((now - s_hb_tick) >> 24) & 0xFFU);
  g_target_diag[5] = (uint8_t)(s_hb_count & 0xFFU);
  g_target_diag[6] = (uint8_t)(s_last_gap & 0xFFU);
  g_target_diag[7] = (uint8_t)((s_last_gap >> 8) & 0xFFU);
  g_target_diag[8] = s_worst_phase;
  g_target_diag[9] = (uint8_t)(s_worst_gap & 0xFFU);
  g_target_diag[10] = (uint8_t)((s_worst_gap >> 8) & 0xFFU);
  g_target_diag[11] = s_stall_count;
}

uint8_t APP_Target_IsDetected(void)
{
  return s_detected;
}

uint8_t APP_Target_IsLinkAlive(void)
{
  return s_link_alive;
}
