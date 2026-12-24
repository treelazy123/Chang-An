/**
 *******************************************************************************
 * @file    vd55g1_conf.h
 * @brief   VD55G1 功能总开关（L2，Apollo 拥有）
 *
 * 规则与 vl53l9_conf.h 一致：开关放在我们拥有的头里，不写到 .cproject 的 -D。
 * CubeMX 重生成会改写 .cproject，把开关放在那里等于把"这颗传感器是否参与构建"
 * 交给生成工具决定。
 *
 * ── 当前状态：FEATURE_VD55G1 = 1 / HW_CONFIRMED = 1 ────────────────────
 * 已确认 Apollo_base 与 Apollo-Demo 是同一块板，cam0 板级事实按参考相机工程
 * reference/apollo_cam_reference 落地：I2C1(hi2c1, PC1/PE5)、XSHUTDOWN=PA1、
 * XCLK=MCO1/PA8 12 MHz、CSI mux PF13 低电平、Pipe1/VC0/RAW8。
 * 这三处"事实"分别住在 board_bus.h / board_csi.h / 本文件的两个签名宏里；
 * 换板时只改 board_*.h，再把 HW_CONFIRMED 重新评估一次。
 *
 * 注意 .ioc 仍只生成 I2C2/PB10-PB11 与 MCO2/PC9；I2C1、PA1、MCO1/PA8
 * 是在 CubeMX 生成的 USER CODE 区补的本地补丁，CubeMX 重生成后会被保留，
 * 但 .ioc 不会显示它们。DCMIPP Pipe1 若尚未在 .ioc 里配置，帧回调仍等不到。
 *
 * ── ISP：一期不接 ───────────────────────────────────────────────────────
 * VD55G1 是单色全局快门，且传感器内部已有 AE/暗校准/DPC/NR/gamma（调研 §5.3）。
 * ISP 的 AWB/CCM/demosaic 对它无意义，gamma/降噪还可能叠成双份。一期数据面
 * 走 RAW8 -> DCMIPP Pipe1 -> MONO_Y8_G8_1 直通，不开 ISP。
 * 若要开，见 FEATURE_VD55G1_ISP 的注释——需要独立里程碑（调研 M5，3–10 人日），
 * 本仓库的 STM32_ISP_Library 已挪到 reference/  parking，不参与编译。
 *******************************************************************************
 */

#ifndef VD55G1_CONF_H
#define VD55G1_CONF_H

/* 总开关：0 = 适配层为空翻译单元；1 = 参与编译（还需 HW_CONFIRMED=1） */
#include "board_sensor.h"

/* 硬件签名：M0 核对完 cam0 的 I2C/复位/电源/XCLK/mux 后置 1 */
#define VD55G1_BOARD_HW_CONFIRMED   1

/* ISP 预留位：一期固定 0。将来打开需要同时把 reference/STM32_ISP_Library 挪回
 * Drivers 并补三样东西（调研 §5.3 / §6.5）：
 *   1) ISP_AppliHelpersTypeDef：GetSensorInfo 必须补 name / bayer_pattern=MONO /
 *      color_depth=8 / gain-exposure min-max，否则 ISP_Init 失败或 AE 被夹死；
 *   2) 单色 IQ 参数头：demosaic=MONO、AWB/CCM 关、BLC 与 contrast 视需要开；
 *   3) AE 只能留一个环——一期用传感器内部 EXP_MODE_AUTO，ISP 的 ST-AE 必须关。
 * 未齐之前不要置 1。 */
#define FEATURE_VD55G1_ISP          0

#endif /* VD55G1_CONF_H */
