/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_target.c
  * @brief   Protocol 层 - K230 靶心坐标帧解析实现（大/中/小三圆）
  *
  * @details 协议：
  *     $P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\n
  *   sz=0大 1中 2小；未识别到的段为 "<sz>,,,N"。
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "protocol_target.h"

/* ASCII 行解析状态 */
static char     s_line[TARGET_LINE_MAX];
static uint8_t  s_line_len = 0U;

/* 最近一次心跳帧里的诊断字段（见 ParseHeartbeat） */
static TargetHeartbeat_t s_hb;

/* 内部工具 ------------------------------------------------------------------*/
static uint8_t HexVal(char c)
{
  if (c >= '0' && c <= '9') { return (uint8_t)(c - '0'); }
  if (c >= 'A' && c <= 'F') { return (uint8_t)(c - 'A' + 10U); }
  if (c >= 'a' && c <= 'f') { return (uint8_t)(c - 'a' + 10U); }
  return 0xFFU;
}

static const char *ParseUint(const char *p, uint16_t *out)
{
  uint32_t v = 0U;
  uint8_t any = 0U;
  while (*p >= '0' && *p <= '9')
  {
    v = (v * 10U) + (uint32_t)(*p - '0');
    if (v > 0xFFFFU) { v = 0xFFFFU; }
    p++;
    any = 1U;
  }
  if (!any) { return NULL; }
  *out = (uint16_t)v;
  return p;
}

/**
  * @brief 解析一段 "<sz>,<x>,<y>,<src>"
  * @param seg    : 段起始
  * @param seg_end: 段结束（'|' 或 '*' 位置）
  * @param out    : 输出
  */
static uint8_t ParseSegment(const char *seg, const char *seg_end,
                            TargetCircle_t *out)
{
  const char *p = seg;
  uint16_t sz, x = 0U, y = 0U;
  uint8_t  src;
  uint8_t  has_x, has_y;

  /* 字段1：size */
  p = ParseUint(p, &sz);
  if (p == NULL || *p != ',' || sz >= TARGET_CIRCLE_COUNT) { return 0U; }
  p++;

  /* 字段2：x（"1,,,N" 这种空段允许为空） */
  has_x = (*p != ',' && *p != '\0') ? 1U : 0U;
  if (has_x)
  {
    p = ParseUint(p, &x);
    if (p == NULL || *p != ',') { return 0U; }
  }
  if (*p != ',') { return 0U; }
  p++;

  /* 字段3：y（允许为空） */
  has_y = (*p != ',' && *p != '\0') ? 1U : 0U;
  if (has_y)
  {
    p = ParseUint(p, &y);
    if (p == NULL || *p != ',') { return 0U; }
  }
  if (*p != ',') { return 0U; }
  p++;

  /* 字段4：src */
  src = (uint8_t)(*p);
  if (src == TARGET_SRC_NONE)
  {
    /* 未识别段：无需坐标 */
    out->detected = 0U;
    out->size     = (uint8_t)sz;
    out->src      = TARGET_SRC_NONE;
    out->x = out->y = 0U;
    return 1U;
  }
  if (src != TARGET_SRC_BOX_CIRCLE &&
      src != TARGET_SRC_BOX_ONLY &&
      src != TARGET_SRC_CIRCLE_ONLY)
  {
    return 0U;
  }
  if (!has_x || !has_y) { return 0U; }   /* 有 src 就必须有坐标 */
  p++;
  if (p > seg_end) { return 0U; }

  out->detected = 1U;
  out->size     = (uint8_t)sz;
  out->src      = src;
  out->x        = x;
  out->y        = y;
  return 1U;
}

/** 解析一行完整帧 */
static uint8_t ParseLine(const char *line, TargetInfo_t *out)
{
  const char *star;
  const char *seg;
  const char *p;
  uint8_t  hi, lo;
  uint8_t  chk_field, chk_calc = 0U;
  uint8_t  len = 0U;
  uint8_t  i, nseg;

  while (line[len] != '\0' && len < TARGET_LINE_MAX) { len++; }
  if (len < 16U) { return 0U; }

  if (line[0] != '$' || line[1] != 'P' || line[2] != ',') { return 0U; }

  star = NULL;
  for (p = line + 1; *p != '\0'; p++)
  {
    if (*p == '*') { star = p; break; }
  }
  if (star == NULL) { return 0U; }
  if (star[1] == '\0' || star[2] == '\0') { return 0U; }
  hi = HexVal(star[1]);
  lo = HexVal(star[2]);
  if (hi == 0xFFU || lo == 0xFFU) { return 0U; }
  chk_field = (uint8_t)((hi << 4) | lo);
  for (p = &line[1]; p < star; p++) { chk_calc ^= (uint8_t)(*p); }
  if (chk_calc != chk_field) { return 0U; }

  /* 逐段解析：固定三段，用 '|' 分隔 */
  nseg = 0U;
  seg = &line[3];
  p = seg;
  while (1)
  {
    const char *end = p;
    while (*end != '\0' && *end != '|' && *end != '*') { end++; }
    if (nseg >= TARGET_CIRCLE_COUNT) { return 0U; }
    if (!ParseSegment(seg, end, &out->circle[nseg])) { return 0U; }
    nseg++;
    if (*end == '|') { seg = end + 1; p = seg; continue; }
    break;   /* '*' */
  }
  if (nseg != TARGET_CIRCLE_COUNT) { return 0U; }

  /* 初始化 unused 字段一致性（已在 ParseSegment 中完成） */
  for (i = 0U; i < TARGET_CIRCLE_COUNT; i++)
  {
    out->circle[i].detected = out->circle[i].detected ? 1U : 0U;
  }
  return 1U;
}

/**
  * @brief 解析心跳帧 "$H,<seq>[,<gap_ms>[,<phase>]]*<CS>"
  * @details 与坐标帧共用 '$' 起帧与异或校验，只是载荷不同。
  *          seq 之后的可选字段是 K230 附带的诊断信息：
  *            gap_ms = 上一段时间里主循环最慢的一轮耗时
  *            phase  = 那一轮里最耗时的阶段编号（0=未知）
  *          这样不用接串口，STM32 就能把"K230 为什么卡顿"带回给我们看。
  *          可选字段允许缺省，老格式 "$H,<seq>" 仍然合法。
  * @retval 1=合法心跳
  */
static uint8_t ParseHeartbeat(const char *line)
{
  const char *star;
  const char *p;
  uint8_t  hi, lo, calc = 0U;
  uint8_t  len = 0U;
  uint16_t v;
  uint8_t  field;

  while (line[len] != '\0' && len < TARGET_LINE_MAX) { len++; }
  if (len < 7U) { return 0U; }            /* 最短 "$H,0*1E" */

  if (line[0] != '$' || line[1] != 'H' || line[2] != ',') { return 0U; }

  star = NULL;
  for (p = line + 1; *p != '\0'; p++)
  {
    if (*p == '*') { star = p; break; }
  }
  if (star == NULL) { return 0U; }
  if (star[1] == '\0' || star[2] == '\0') { return 0U; }

  hi = HexVal(star[1]);
  lo = HexVal(star[2]);
  if (hi == 0xFFU || lo == 0xFFU) { return 0U; }
  for (p = &line[1]; p < star; p++) { calc ^= (uint8_t)(*p); }
  if (calc != (uint8_t)((hi << 4) | lo)) { return 0U; }

  /* 载荷：$ 之后是 "H,<digits>[,<digits>[,<digits>]]"，最后一个数字紧贴 '*' */
  p = &line[3];
  s_hb.seq = 0U;
  s_hb.gap_ms = 0U;
  s_hb.phase = 0U;

  for (field = 0U; field < 3U; field++)
  {
    p = ParseUint(p, &v);
    if (p == NULL) { return 0U; }        /* 必须至少有一个数字 */

    if (field == 0U)      { s_hb.seq = v; }
    else if (field == 1U) { s_hb.gap_ms = v; }
    else                  { s_hb.phase = (uint8_t)((v > 255U) ? 255U : v); }

    if (p == star) { return 1U; }        /* 正常结束 */
    if (*p != ',') { return 0U; }        /* 只能是 ',' 或 '*' */
    p++;
    if (p == star) { return 0U; }        /* 逗号后必须有数字 */
  }

  return 0U;                             /* 字段太多 */
}

const TargetHeartbeat_t *Protocol_Target_LastHeartbeat(void)
{
  return &s_hb;
}

/* 对外接口 ------------------------------------------------------------------*/
void Protocol_Target_Reset(void)
{
  s_line_len = 0U;
}

uint8_t Protocol_Target_ParseByte(uint8_t ch, TargetInfo_t *out)
{
  if (out == NULL) { return TARGET_PARSE_NONE; }

  if (ch == '\n' || ch == '\r')
  {
    if (s_line_len > 0U)
    {
      s_line[s_line_len] = '\0';
      s_line_len = 0U;

      if ((s_line[0] == '$') && (s_line[1] == 'H') && (s_line[2] == ','))
      {
        return ParseHeartbeat(s_line) ? TARGET_PARSE_HEARTBEAT
                                      : TARGET_PARSE_NONE;
      }
      if (ParseLine(s_line, out)) { return TARGET_PARSE_FRAME; }
    }
    return TARGET_PARSE_NONE;
  }

  /*
   * Resync on the frame delimiter.
   *
   * The K230 reboots on its own watchdog and dumps its boot banner on the very
   * same USB-CDC link that carries the frames. It can also reset mid-frame, so
   * we may be holding a half-received "$P,0,320,..." when unrelated text
   * starts arriving. Simply appending to the buffer concatenates the two and
   * every subsequent frame inherits the corruption.
   *
   * '$' can never appear inside a valid frame body, so its arrival always means
   * "a new frame starts here": throw away whatever was buffered and restart.
   */
  if (ch == '$')
  {
    s_line[0] = (char)ch;
    s_line_len = 1U;
    return TARGET_PARSE_NONE;
  }

  if (ch >= 0x20U && ch < 0x7FU)
  {
    if (s_line_len < (TARGET_LINE_MAX - 1U))
    {
      s_line[s_line_len++] = (char)ch;
    }
    else
    {
      /* Overlong line: it cannot be a valid frame. Drop it and wait for the
       * next '$' rather than resuming in the middle of the garbage. */
      s_line_len = 0U;
    }
  }
  else
  {
    s_line_len = 0U;
  }
  return TARGET_PARSE_NONE;
}
