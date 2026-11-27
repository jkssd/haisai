/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    app_target.h
  * @brief   Application 层 - K230 靶心识别状态业务
  *
  * @details 从 USB-CDC 接收队列解析靶心坐标帧：
  *           - 识别到目标: LED1 亮，并通过 USB-CDC 上传坐标
  *           - 目标丢失/超时: LED1 灭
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

/** 主循环任务：解析靶心帧 + 更新 LED 状态（每轮调用） */
void APP_Target_Task(void);

/** 查询当前是否识别到目标 */
uint8_t APP_Target_IsDetected(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_TARGET_H__ */
