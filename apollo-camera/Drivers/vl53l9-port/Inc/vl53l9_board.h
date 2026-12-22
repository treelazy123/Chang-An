/**
 *******************************************************************************
 * @file    vl53l9_board.h
 * @brief   VL53L9 的板级绑定（L2 层，Apollo 拥有）——**本文件不再含任何具体事实**
 *
 * 2026-10-27 起，本层的职责从"唯一允许写引脚号/句柄名/地址的地方"改成
 * **"把板级仲裁层（L2' Drivers/board/）的表项翻译成本驱动认识的宏名"**。
 *
 * 为什么要改：引脚号、外设句柄、DCMIPP 通道号、I2C 地址这些值里有相当一部分
 * **不属于 VL53L9**，而是"板上这份资源给谁用"。PF13 那根 CSI mux 选择线就是
 * 现成的例子——第二颗摄像头接 mux 另一路时，它同样要写 PF13，于是同一个引脚
 * 的电平被两份芯片私有头各决定一次，谁后初始化谁赢，编译期完全看不出来。
 * 所以这些值搬到 `Drivers/board/Inc/board_csi.h` / `board_bus.h` 的表里，
 * 一行一颗芯片；本文件只留 `#define VL53L9_BOARD_xxx board_yyy(tof)`。
 *
 * 依赖方向（自上而下）：
 *   L1 vl53l9_stm32.c / L3 tof.c  ->  本文件（别名）  ->  L2' board_*.h/.c
 *                                                          -> CubeMX 生成的句柄
 *
 * 本层仍然自己保留的东西，判据是"这颗芯片/这个模块独有、板上没人抢"：
 *   - VDDA / VDDIO：模块自己的供电，来自传感器模组而不是板的分配；
 *   - 传输超时：驱动侧的行为选择；
 *   - BUS_TYPE 的 CSI 半边、平台名：VL53L9 自己的能力声明；
 *   - 日志串口（huart7）：**过渡期例外**，理由见文件末尾。
 * 换板子时若这些值变了，仍然只改本文件。
 *
 * 关于开关：本头**不受 FEATURE_VL53L9 影响**（只有宏与 extern 声明，零代码、
 * 零体积）。开关若把整份头包进 #if，关闭态下 CubeIDE 索引器就把这些宏和声明
 * 当成不可达区域，"驱动搬进来至少能读能跳转"就取决于索引器对非活动区的处理
 * 策略——那是不可靠的依赖。开关只留在 .c 上，那里它才真的决定是否生成代码。
 *******************************************************************************
 */

#ifndef VL53L9_BOARD_H
#define VL53L9_BOARD_H

/* vl53l9_hal_modules.h 内部会先打开 I2C/UART/DCMIPP 三个模块开关再取
 * stm32n6xx_hal.h；不要把它换成裸的 stm32n6xx_hal.h，否则句柄类型不可见。
 * 它必须排在 board_*.h 之前：hal_conf.h 有 include guard，谁先被拉进来，
 * 模块可见集合就在那一刻定死。 */
#include "vl53l9_hal_modules.h"
#include "interface.h"      /* L0 契约头：vl53l9_device_t / platform_bus_type_t 等 */

/* 板级仲裁层。这两份头内部只引裸的 stm32n6xx_hal.h（不越权开门），
 * 所以本文件里 hal_modules.h 的顺序是它们的前置条件。 */
#include "board_csi.h"
#include "board_bus.h"

/* ------------------------------------------------------------------------- */
/* 总线与电气                                                                 */
/* ------------------------------------------------------------------------- */

/* 控制通路：句柄名 hi2c2 现在只出现在 board_bus.h 的表里，本层不认识它 */
#define VL53L9_BOARD_BUS_HANDLE      board_bus_i2c_port(tof)
#define VL53L9_BOARD_I2C_ADDR        board_bus_addr(tof)

/* BUS_TYPE 是 VL53L9 自己的能力声明（I2C 控制 + CSI 出流），不是板的分配，
 * 所以留在这里。控制面实际用哪种总线由 board_bus_kind(tof) 决定，
 * 二者不一致时由 vl53l9_stm32.c 里的 _Static_assert 在编译期拦下。 */
#define VL53L9_BOARD_BUS_TYPE        (PLATFORM_BUS_I2C | PLATFORM_BUS_CSI)

#define VL53L9_BOARD_VDDA            VDDA_3V3
#define VL53L9_BOARD_VDDIO           VDDIO_1V8

/* 参考时钟：值来自板表（MCO2 <- IC20 <- PLL4/64 -> PC9，实测 12.5 MHz，
 * 由 **FSBL** 的 SystemClock_Config 配置，Appli 继承）。 */
#define VL53L9_BOARD_EXT_CLOCK_HZ    board_xin_hz(tof)

/* I2C 传输超时。当前总线上升沿较慢（实测约 240~270us），
 * 8856 字节固件补丁实际耗时可能超过 10s，超时过短会截断 init
 * 并残留 BUSY/SDA 低。 */
#define VL53L9_BOARD_XFER_TIMEOUT    60000U

/* ------------------------------------------------------------------------- */
/* XSHUT / INT：复位脚与中断脚（表和 EXTI 线号都在 board_bus.h）              */
/* ------------------------------------------------------------------------- */

#define VL53L9_BOARD_XSHUT_PORT      board_reset_port(tof)     /*!< PD5 */
#define VL53L9_BOARD_XSHUT_PIN       board_reset_pin(tof)      /*!< GPIO_PIN_5 */
#define VL53L9_BOARD_XSHUT_PULSE_MS  board_reset_pulse_ms(tof)

#define VL53L9_BOARD_INT_PORT        board_int_port(tof)       /*!< PD0 */
#define VL53L9_BOARD_INT_PIN         board_int_pin(tof)        /*!< GPIO_PIN_0 */
#define VL53L9_BOARD_INT_IRQn        board_int_irqn(tof)       /*!< EXTI0_IRQn */

/* ------------------------------------------------------------------------- */
/* CSI 采集通路（全部来自 board_csi.h 的表）                                   */
/* ------------------------------------------------------------------------- */

#define VL53L9_BOARD_DCMIPP_HANDLE   board_csi_dcmipp(tof)
#define VL53L9_BOARD_CSI_PIPE        board_csi_pipe(tof)              /*!< DCMIPP_PIPE0 */
#define VL53L9_BOARD_CSI_VC          board_csi_vc(tof)                /*!< VC0 */
#define VL53L9_BOARD_CSI_IRQn        board_csi_irqn(tof)              /*!< CSI_IRQn */
#define VL53L9_BOARD_CSI_BITRATE     board_csi_bitrate(tof)           /*!< 1 Gbps/lane，须与 .ioc 的 BT_1000 同批改 */
#define VL53L9_BOARD_CSI_STATUS_DT   board_csi_status_dt(tof)         /*!< 0x2A = ISL/status line，与 Pipe0 RAW8 一致 */
#define VL53L9_BOARD_CSI_FRAME_DT    board_csi_frame_dt(tof)          /*!< 0x2A = RAW8 frame */

/* CSI mux 的引脚宏**已从本层删除**：mux 由 board_csi_select() 独占，
 * 用例层只能请求"切到 tof"，不能自己写 GPIO。留别名等于留后门。 */

/* ------------------------------------------------------------------------- */
/* 观测出口（调试上报）——过渡期例外                                            */
/* ------------------------------------------------------------------------- */

/* 日志串口开关。**默认关闭**，理由是分工程实测：
 *   Appli 的 .ioc 里没有 USART，所以既没有 usart.c 也没有 huart7，
 *   stm32n6xx_hal_conf.h 第 83 行的 HAL_UART_MODULE_ENABLED 仍是注释态，
 *   Drivers/STM32N6xx_HAL_Driver/Src/ 下也没有 stm32n6xx_hal_uart.c
 *   （以上均为 2026-10-26 实测）。此时任何对 HAL_UART_Transmit() 的调用
 *   都会在链接期报 undefined reference，把整个开态构建打死。
 * 打开条件（三者同时成立才置 1）：CubeMX 在 .ioc 里配好该 USART 并生成
 * usart.c/hu、hal_conf.h 里 UART 门被 CubeMX 自己打开、HAL 的 uart .c
 * 进了编译列表。置 1 之前不要用手工解注释去凑第二、三条。
 *
 * 为什么 huart7 的 extern 还留在这份"纯别名"文件里：日志串口目前只有 tof
 * 一个使用者，不构成争用；而它的类型可见性要靠上面的 vl53l9_hal_modules.h
 * 兜底（board 层按纪律不开 HAL 门）。等 CubeMX 真的配出 USART，这段连同
 * VL53L9_BOARD_LOG_UART_* 一起搬进 board_bus.h，命名 BOARD_LOG_UART_*。 */
#ifndef VL53L9_BOARD_LOG_UART_ENABLE
#define VL53L9_BOARD_LOG_UART_ENABLE    (0U)
#endif

extern UART_HandleTypeDef huart7;

#define VL53L9_BOARD_LOG_UART_HANDLE (&huart7)
#define VL53L9_BOARD_LOG_UART_BAUD   (115200U)

/* ------------------------------------------------------------------------- */
/* 平台标识                                                                    */
/* ------------------------------------------------------------------------- */

#define VL53L9_BOARD_NAME            "Apollo-VL53L9"

#endif /* VL53L9_BOARD_H */
