/**
 *******************************************************************************
 * @file    vd55g1_board.h
 * @brief   VD55G1 的板级绑定（L2 层）——纯别名层，不含任何具体事实
 *
 * 与 vl53l9_board.h 同一规则：引脚号、句柄名、DCMIPP 通道、I2C 地址这些值
 * 里相当一部分不属于 VD55G1，而是"板上这份资源给谁用"。它们住在 L2'
 * 的 board_bus.h / board_csi.h，一行一颗芯片；本文件只做
 *   #define VD55G1_BOARD_xxx board_yyy(cam0)
 * 换板子或改 mux 时只动 L2'，L1/L0 一行不改。
 *
 * 本层保留的少数几项是 VD55G1 **自己的**行为参数（超时、ID、包长），
 * 判据仍然是"没人跟它抢"。
 *
 * 依赖方向（自上而下）：
 *   L1 vd55g1_stm32.c  ->  本文件（别名）  ->  L2' board_*.h  ->  CubeMX 生成物
 *
 * mux 宏刻意不在这里开后门：选路由 board_csi_select(BOARD_SENSOR_CAM0) 独占。
 *
 * 本头不受 FEATURE_VD55G1 影响——只有宏定义，零代码零体积；包起来会让
 * 关态下这些宏在索引器里退化成非活动区（同 vl53l9_board.h 的理由）。
 *******************************************************************************
 */

#ifndef VD55G1_BOARD_H
#define VD55G1_BOARD_H

#include "stm32n6xx_hal.h"
#include "board_csi.h"
#include "board_bus.h"

/* ------------------------------------------------------------------------- */
/* 控制通路                                                                    */
/* ------------------------------------------------------------------------- */

#define VD55G1_BOARD_BUS_HANDLE      board_bus_i2c_port(cam0)
#define VD55G1_BOARD_BUS_ADDR        board_bus_addr(cam0)      /*!< 0x20 = 7-bit 0x10 的 HAL 形式 */
#define VD55G1_BOARD_BUS_KIND        board_bus_kind(cam0)

/* 复位（XSHUT/NRST）。值来自 board_bus.h 的 cam0 行；同一块 Apollo-Demo
 * 板上是 PA1，换板时只改 board_bus.h，本层与 L1/L3 不用动。 */
#define VD55G1_BOARD_RESET_PORT      board_reset_port(cam0)
#define VD55G1_BOARD_RESET_PIN       board_reset_pin(cam0)
#define VD55G1_BOARD_RESET_PULSE_MS  board_reset_pulse_ms(cam0)

/* 参考时钟：MCO1/PA8，12 MHz（L2' 的 cam0 行）；tof 才是 MCO2/PC9 12.5 MHz */
#define VD55G1_BOARD_XIN_HZ          board_xin_hz(cam0)

/* 传输超时：驱动侧行为选择，不是板分配，留在本层。
 * patch 约 30 KB，400 kHz 下 0.6–0.9 s，启动阶段别用短超时。 */
#define VD55G1_BOARD_XFER_TIMEOUT    1000U

/* ------------------------------------------------------------------------- */
/* 数据通路                                                                    */
/* ------------------------------------------------------------------------- */

#define VD55G1_BOARD_DCMIPP_HANDLE   board_csi_dcmipp(cam0)
#define VD55G1_BOARD_CSI_PIPE        board_csi_pipe(cam0)
#define VD55G1_BOARD_CSI_VC          board_csi_vc(cam0)
#define VD55G1_BOARD_CSI_DT          board_csi_dt(cam0)
#define VD55G1_BOARD_CSI_BITRATE     board_csi_bitrate(cam0)
#define VD55G1_BOARD_CSI_IRQn        board_csi_irqn(cam0)

/* Sensor 侧写死的 RAW8 data type（0x2A），与 .ioc 的 BPP8 成对 */
#define VD55G1_BOARD_CSI_STATUS_DT   board_csi_status_dt(cam0)

/* ------------------------------------------------------------------------- */
/* 芯片自身事实（无人争用，留在本层）                                           */
/* ------------------------------------------------------------------------- */

#define VD55G1_BOARD_CHIP_ID         (0x53354731U)   /*!< 0x0000 的 model ID */
#define VD55G1_BOARD_NAME            "Apollo-VD55G1"

/* 一期默认配置策略：1.0 Gbps 与 tof 对齐、无 lane swap、GPIO 输入、AWU 关。
 * 来自调研 §3.3 / §4.3；分辨率与帧率由 L3 用例按场景给。 */
#define VD55G1_BOARD_DEFAULT_DATARATE  (1000000000UL)
#define VD55G1_BOARD_DEFAULT_LANE_SWAP (0)

#endif /* VD55G1_BOARD_H */
