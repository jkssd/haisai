/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_target.h
  * @brief   Protocol 层 - K230 靶心坐标帧协议（大/中/小三圆）
  *
  * @details 协议（仅识别到目标时 K230 才发送，未识别到不发送）：
  *
  *     $P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\n
  *
  *   sz   : 0=大圆, 1=中圆, 2=小圆（由同图比例聚类判定）
  *   x/y  : 靶心像素坐标；未识别到的段为空
  *   src  : 'B'=框+圆, 'F'=仅框, 'C'=仅圆, 'N'=未识别到
  *   CS   : '$' 后到 '*' 前所有字符的逐字节异或（2 位大写十六进制）
  *
  *   例： $P,0,320,240,B|1,,,N|2,150,120,B*4E
  *
  *   STM32 靠 500ms 超时判定目标丢失并灭 LED。
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __PROTOCOL_TARGET_H__
#define __PROTOCOL_TARGET_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Exported constants --------------------------------------------------------*/
#define TARGET_SRC_BOX_CIRCLE    0x42U   /* 'B' */
#define TARGET_SRC_BOX_ONLY      0x46U   /* 'F' */
#define TARGET_SRC_CIRCLE_ONLY   0x43U   /* 'C' */
#define TARGET_SRC_NONE          0x4EU   /* 'N' */
#define TARGET_CIRCLE_COUNT      3U      /* 大/中/小三段 */
#define TARGET_LINE_MAX          64U     /* 单行最大缓存长度 */

/* Exported types ------------------------------------------------------------*/

/** @brief 一个圆（大/中/小中的一段） */
typedef struct
{
  uint8_t  detected;   /*!< 1=本段识别到圆, 0=未识别到 */
  uint8_t  size;       /*!< 0=大, 1=中, 2=小 */
  uint8_t  src;        /*!< 'B'/'F'/'C'/'N' */
  uint16_t x;          /*!< 靶心 X（像素），未识别到为 0 */
  uint16_t y;          /*!< 靶心 Y（像素），未识别到为 0 */
} TargetCircle_t;

/** @brief 一帧三圆数据 */
typedef struct
{
  TargetCircle_t circle[TARGET_CIRCLE_COUNT];  /*!< [0]=大 [1]=中 [2]=小 */
} TargetInfo_t;

/* Exported function prototypes ----------------------------------------------*/

/** 复位解析器状态 */
void Protocol_Target_Reset(void);

/**
  * @brief 流式解析：逐字节喂入，成功解出一帧时返回 1 并填充 out
  * @param ch  : 输入字节
  * @param out : 解析结果（仅返回 1 时有效）
  * @retval 1=收到有效帧, 0=尚未完成/校验失败
  */
uint8_t Protocol_Target_ParseByte(uint8_t ch, TargetInfo_t *out);

#ifdef __cplusplus
}
#endif

#endif /* __PROTOCOL_TARGET_H__ */
