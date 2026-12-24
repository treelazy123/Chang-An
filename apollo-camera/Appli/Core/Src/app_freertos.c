/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * File Name          : app_freertos.c
  * Description        : FreeRTOS applicative file
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "app_freertos.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "board_sensor.h"
#if FEATURE_VL53L9
#include "tof.h"
#else
#include "main.h"
void camera_task(void *argument);
#endif
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN Variables */
#if FEATURE_VL53L9
/* 采集线程，优先级 High：platform_wait_for_event() 自旋等帧，被抢占白烧 CPU。

   栈 64 KB 静态（stack_mem/cb_mem 成对给出才走 xTaskCreateStatic 静态分支，
   不动 8 KB 的 configTOTAL_HEAP_SIZE）。每帧栈峰值 sharpener 链 ≈33.7 KB（.su
   实测）；PSPLIM 越界当场 MemManage，原 2 KB 首帧即炸。64 KB 的前提是
   ratenorm fast_mode（vl53l9_transform.c:1159 强制开启），若被关掉该链膨胀到
   ≈505 KB，立刻不够。 */
#define TOF_TASK_STACK_BYTES    (64U * 1024U)

__attribute__((aligned(8))) static uint8_t s_tof_stack_mem[TOF_TASK_STACK_BYTES];
static StaticTask_t s_tof_tcb;

osThreadId_t tofTaskHandle;
const osThreadAttr_t tofTask_attributes = {
  .name = "tofTask",
  .priority = (osPriority_t) osPriorityHigh,
  .stack_mem = s_tof_stack_mem,
  .stack_size = sizeof(s_tof_stack_mem),
  .cb_mem = &s_tof_tcb,
  .cb_size = sizeof(s_tof_tcb)
};
#endif
/* USER CODE END Variables */
/* Definitions for defaultTask */
osThreadId_t defaultTaskHandle;
const osThreadAttr_t defaultTask_attributes = {
  .name = "defaultTask",
  .priority = (osPriority_t) osPriorityNormal,
  .stack_size = 128 * 4
};

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN FunctionPrototypes */
#if FEATURE_VL53L9
void StartTofTask(void *argument);
#endif
/* USER CODE END FunctionPrototypes */

/**
  * @brief  FreeRTOS initialization
  * @param  None
  * @retval None
  */
void MX_FREERTOS_Init(void) {
  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* USER CODE BEGIN RTOS_MUTEX */
  /* add mutexes, ... */
  /* USER CODE END RTOS_MUTEX */

  /* USER CODE BEGIN RTOS_SEMAPHORES */
  /* add semaphores, ... */
  /* USER CODE END RTOS_SEMAPHORES */

  /* USER CODE BEGIN RTOS_TIMERS */
  /* start timers, add new ones, ... */
  /* USER CODE END RTOS_TIMERS */

  /* USER CODE BEGIN RTOS_QUEUES */
  /* add queues, ... */
  /* USER CODE END RTOS_QUEUES */
  /* creation of defaultTask */
  defaultTaskHandle = osThreadNew(StartDefaultTask, NULL, &defaultTask_attributes);

  /* USER CODE BEGIN RTOS_THREADS */
#if FEATURE_VD55G1
  static StaticTask_t camera_tcb;
  static uint8_t camera_stack[16384] __attribute__((aligned(8)));
  static const osThreadAttr_t camera_attr = {
    .name = "camera", .priority = osPriorityAboveNormal,
    .stack_mem = camera_stack, .stack_size = sizeof(camera_stack),
    .cb_mem = &camera_tcb, .cb_size = sizeof(camera_tcb)
  };
  if (!osThreadNew(camera_task, NULL, &camera_attr)) Error_Handler();
#endif
#if FEATURE_VL53L9
  /* 传感器与 CSI 通道已在 main() 由 tof_init() 建好，这里只挂采集线程。 */
  tofTaskHandle = osThreadNew(StartTofTask, NULL, &tofTask_attributes);
#endif
  /* USER CODE END RTOS_THREADS */

  /* USER CODE BEGIN RTOS_EVENTS */
  /* add events, ... */
  /* USER CODE END RTOS_EVENTS */

}
/* USER CODE BEGIN Header_StartDefaultTask */
/**
* @brief Function implementing the defaultTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartDefaultTask */
void StartDefaultTask(void *argument)
{
  /* USER CODE BEGIN defaultTask */
  /* Infinite loop */
  for(;;)
  {
    osDelay(1);
  }
  /* USER CODE END defaultTask */
}

/* Private application code --------------------------------------------------*/
/* USER CODE BEGIN Application */
#if FEATURE_VL53L9
/* USER CODE BEGIN Header_StartTofTask */
/**
* @brief Function implementing the tofTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartTofTask */
void StartTofTask(void *argument)
{
  (void)argument;
  /* USER CODE BEGIN tofTask */
  /* tof_task() 内部等帧、后处理、上报，节拍由传感器决定；不要插 osDelay，会人为丢帧。 */
  for(;;)
  {
    (void)tof_task();
  }
  /* USER CODE END tofTask */
}
#endif
/* USER CODE END Application */

