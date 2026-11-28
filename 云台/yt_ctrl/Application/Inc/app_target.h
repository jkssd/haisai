/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_target.h
  * @brief   Application 层 - K230 链路健康 + 靶心识别状态业务
  *
  * @details 从 USB-CDC 接收队列解析两类帧：
  *           - 心跳帧 $H,<seq>：与目标无关、持续发送，用来判断 K230 是否正常
  *           - 坐标帧 $P,... ：识别到目标才发
  *
  *          只有心跳新鲜时才处理坐标帧：
  *           - 有圆心坐标 -> LED1 亮
  *           - 目标超时 / 心跳超时 -> LED1 灭
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __APP_TARGET_H__
#define __APP_TARGET_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* Exported function prototypes ----------------------------------------------*/

/** 应用初始化 */
void APP_Target_Init(void);

/** 主循环任务：解析心跳/坐标帧 + 更新 LED 状态（每轮调用） */
void APP_Target_Task(void);

/** 查询当前是否识别到目标（LED 状态） */
uint8_t APP_Target_IsDetected(void);

/** 查询链路是否健康（最近有心跳，未超时） */
uint8_t APP_Target_IsLinkAlive(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_TARGET_H__ */
