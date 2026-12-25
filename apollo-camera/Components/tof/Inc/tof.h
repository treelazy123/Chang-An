/**
 *******************************************************************************
 * @file    tof.h
 * @brief   VL53L9 用例层对外接口（L3 层，Apollo 拥有）
 *
 * base 侧（FSBL/Appli 的 main.c）只通过本头访问用例层；换传感器、换上报方式、
 * 改档位都在本层内部完成，不外溢。
 *
 * 依赖方向：tof.c -> L0 公开 API + L1 的 platform_* + L2 的 vl53l9_board.h（别名）
 *           -> L2' 的 board_csi.h / board_bus.h（分配表与 mux 仲裁）。
 *******************************************************************************
 */

#ifndef TOF_H
#define TOF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!< 返回值约定：0 成功/无事件，>0 有进展，<0 失败 */

/**
  * @brief 上电、初始化传感器、配置 CSI 输出并起流，同时建好后处理管线。
  * @retval 0 成功，<0 失败（调用方决定是否 Error_Handler）
  * @note   使用手动同步，tof_task() 每帧触发并重建 CSI 接收。
  */
int tof_init(void);

/**
  * @brief 主循环轮询：等待一帧 CSI 事件 -> 解析 -> 后处理 -> 按节拍上报。
  * @retval 1  处理了一帧
  * @retval 0  超时未收到帧（可用 tof_get_dcmipp_error() 取通路错误位）
  * @retval <0 解析或后处理失败
  */
int tof_task(void);

/**
  * @brief 停止出帧并关闭 CSI pipe。
  * @retval 0 成功，<0 失败
  */
int tof_stop(void);

/*!< 只读观测：最近一次失败码、通路错误位、已处理/已接收帧数与 SPI 统计 */
int      tof_get_last_error(void);
uint32_t tof_get_dcmipp_error(void);
uint32_t tof_get_frame_count(void);
uint32_t tof_get_received_count(void);
uint32_t tof_get_sensor_skipped(void);
uint32_t tof_get_spi_failed(void);

/**
  * @brief 深度图（毫米，float）与像素数。
  * @return 深度图首地址；尚未出帧或快速视频模式下为 NULL
  */
const float *tof_get_depth(void);
uint16_t     tof_get_resolution(void);

#ifdef __cplusplus
}
#endif

#endif /* TOF_H */
