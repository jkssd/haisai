/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    protocol_target.h
  * @brief   Protocol 层 - K230 靶心坐标帧 + 心跳帧协议
  *
  * @details 两种帧共用同一条 USB-CDC，都以 '$' 开头、以 '*<CS>' 结尾：
  *
  *   1) 坐标帧 —— 只在识别到目标时发送，没识别到就不发
  *
  *      $P,<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>|<sz>,<x>,<y>,<src>*<CS>\n
  *
  *      sz   : 0=大圆, 1=中圆, 2=小圆（由同图比例聚类判定）
  *      x/y  : 靶心像素坐标；未识别到的段为空
  *      src  : 'B'=框+圆, 'F'=仅框, 'C'=仅圆, 'N'=未识别到
  *
  *      例： $P,0,320,240,B|1,,,N|2,150,120,B*4E
  *
  *   2) 心跳帧 —— 只要 K230 的脚本还活着就持续发送，与有没有识别到目标无关
  *
  *      $H,<seq>*<CS>\n
  *
  *      seq  : 0..99 循环递增，STM32 不用它做逻辑，但它在动就说明对方不是
  *             卡在某个死循环里重复吐同一行
  *
  *      例： $H,7*1E
  *
  *   CS : '$' 后到 '*' 前所有字符的逐字节异或（2 位大写十六进制），两种帧一致
  *
  *   为什么需要心跳：
  *     坐标帧是"有目标才发"的，所以"没有数据"既可能是没识别到目标，也可能是
  *     K230 挂了/脚本崩了/链路断了。两者在字节流上完全一样，STM32 无从区分。
  *     有了心跳，"链路活着但没有目标"与"链路死了"就能分开判断：
  *       - 心跳新鲜 -> 链路正常，此时才处理坐标帧
  *       - 心跳超时 -> 认定 K230 异常，丢弃坐标逻辑、强制灭灯
  *
  *   超时门限见 Application 层 TARGET_HEARTBEAT_TIMEOUT_MS。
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

/* Protocol_Target_ParseByte() 的返回码 */
#define TARGET_PARSE_NONE        0U      /* 还没凑够一帧 / 校验失败 / 未知帧 */
#define TARGET_PARSE_FRAME       1U      /* 解出一帧坐标数据，out 有效 */
#define TARGET_PARSE_HEARTBEAT   2U      /* 解出一帧心跳，out 不变 */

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

/**
  * @brief 心跳帧附带的可选诊断字段
  * @note  K230 侧统计"主循环最慢一轮"的耗时和所在阶段，随心跳发回来。
  *        不接串口也能从 STM32 侧读出来，用于定位 K230 卡顿。
  *        老格式 "$H,<seq>" 不带这两个字段，此时两者为 0。
  */
typedef struct
{
  uint16_t seq;      /*!< 序号 0..99 */
  uint16_t gap_ms;   /*!< 最近一段时间内主循环最慢一轮的耗时（ms） */
  uint8_t  phase;    /*!< 那一轮里最耗时的阶段编号，0=未知 */
} TargetHeartbeat_t;

/* Exported function prototypes ----------------------------------------------*/

/** 复位解析器状态 */
void Protocol_Target_Reset(void);

/**
  * @brief 流式解析：逐字节喂入，按返回码区分坐标帧 / 心跳帧
  * @param ch  : 输入字节
  * @param out : 坐标解析结果（仅返回 TARGET_PARSE_FRAME 时有效）
  * @retval TARGET_PARSE_NONE / TARGET_PARSE_FRAME / TARGET_PARSE_HEARTBEAT
  */
uint8_t Protocol_Target_ParseByte(uint8_t ch, TargetInfo_t *out);

/**
  * @brief 取最近一次心跳帧附带的诊断字段（见 TargetHeartbeat_t）
  * @retval 指向内部静态结构的指针；未收到过心跳时各字段为 0
  */
const TargetHeartbeat_t *Protocol_Target_LastHeartbeat(void);

#ifdef __cplusplus
}
#endif

#endif /* __PROTOCOL_TARGET_H__ */
