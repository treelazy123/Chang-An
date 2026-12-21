/**
 *******************************************************************************
 * @file    board_bus.h
 * @brief   板上"控制通路与芯片管脚"资源的唯一分配表（L2' 层，板级仲裁者）
 *
 * 管三件事，都是**多颗芯片会抢**的：
 *   1. 挂在同一条 I2C 上的地址分配（`0x52` 不是 VL53L9 的属性，是"这条线上第几号"）；
 *   2. 每颗芯片的复位脚与中断脚，以及中断脚落在哪条 EXTI 线上——
 *      EXTI 线号 = 引脚号，所以 PD0 与 PC0 会撞成同一条 EXTI0，
 *      两颗芯片各自写 `GPIO_PIN_0` 时看不出问题，注册中断时才发现；
 *   3. CubeMX 生成的句柄名，是整个驱动栈里**唯一**允许出现 `hi2c2` 这种
 *      生成物符号的地方。
 *
 * 与 `board_csi.h` 的分工：本头管"控制面"（配置寄存器读写、复位、中断），
 * `board_csi.h` 管"数据面"（串行流进 DCMIPP 的通路）。判据是一句话：
 * **这根线/这个编号是为传像素服务的，还是为"把命令送进去、把事件捞出来"服务的？**
 *
 * 前提：`HAL_I2C_MODULE_ENABLED` 必须由 CubeMX 在 `stm32n6xx_hal_conf.h` 里打开
 * （实测 Appli 第 52 行已是打开态，FSBL 第 52 行仍是注释）。本层不越权开门，
 * 所以 **FSBL 不该 include 本头**——它没有 I2C，也不需要传感器。
 *
 * 过渡期例外：日志串口的 `huart7` extern 仍留在 `vl53l9_board.h`，因为 Appli 现在
 * 没有 USART（`Src/` 里没有 `stm32n6xx_hal_uart.c`，UART 门是注释态），它的类型
 * 可见性靠 `vl53l9_hal_modules.h` 兜底。等 CubeMX 真的配出 USART，这个 extern
 * 连同 `VL53L9_BOARD_LOG_UART_*` 应当搬进本头，命名 `BOARD_LOG_UART_*`。
 *******************************************************************************
 */

#ifndef BOARD_BUS_H
#define BOARD_BUS_H

#include "stm32n6xx_hal.h"

/* ------------------------------------------------------------------------- */
/* CubeMX 生成的句柄（定义在 Appli/Core/Src/{i2c,dcmipp}.c 里）                */
/* ------------------------------------------------------------------------- */

extern I2C_HandleTypeDef hi2c2;
void MX_I2C2_Recover(void);

/* ------------------------------------------------------------------------- */
/* 控制总线分配表                                                             */
/* ------------------------------------------------------------------------- */

/* ---- tof：I2C2，7-bit 0x52（VL53L9 默认地址，厂商头 vl53l9.h:38）---------
 * 实测 `Apollo_base.ioc` 未给 I2C2 挂第二片设备，所以地址表目前只有一行。
 * 加第二颗时先确认原理图上是同一颗 I2C2 还是另一路总线。 */
#define BOARD_BUS_KIND_tof        BOARD_BUS_I2C          /*!< 传输方式 */
#define BOARD_BUS_I2C_PORT_tof    (&hi2c2)               /*!< 挂在哪个外设 */
#define BOARD_BUS_ADDR_tof        (0x52U)                /*!< HAL DevAddress，7-bit 0x29 左移一位 */

/* ------------------------------------------------------------------------- */
/* 复位 / 电源控制脚                                                          */
/* ------------------------------------------------------------------------- */

/* PD5 -> XSHUT/NRST，普通 GPIO 输出（实测 .ioc 的 PD5 配为输出，非复用） */
#define BOARD_RESET_PORT_tof      GPIOD
#define BOARD_RESET_PIN_tof       GPIO_PIN_5
#define BOARD_RESET_PULSE_MS_tof  (50U)                  /*!< 上电/复位脉冲宽度下限 */

/* ------------------------------------------------------------------------- */
/* 中断脚与 EXTI                                                             */
/* ------------------------------------------------------------------------- */

/* PD0 -> TOF_INT。实测 Appli/Core/Src/gpio.c:58 是 GPIO_MODE_IT_FALLING，
 * 与厂商参考实现里"上升沿"的说法相反；板上以 .ioc 为准。
 * EXTI 线号 = 引脚号：PD0 -> EXTI_LINE_0/EXTI0_IRQn（stm32n6xx_it.c:184 已有 handler）。 */
#define BOARD_INT_PORT_tof        GPIOD
#define BOARD_INT_PIN_tof         GPIO_PIN_0
#define BOARD_INT_EXTI_LINE_tof   EXTI_LINE_0
#define BOARD_INT_IRQn_tof        EXTI0_IRQn

/* ---- 下一颗芯片加行（示例）
 * #define BOARD_BUS_I2C_PORT_cam0  (&hi2c2)
 * #define BOARD_BUS_ADDR_cam0      (0x6CU)
 * #define BOARD_INT_PORT_cam0      GPIOC
 * #define BOARD_INT_PIN_cam0       GPIO_PIN_1     <- EXTI1，与 tof 的 EXTI0 不撞
 * #define BOARD_INT_EXTI_LINE_cam0 EXTI_LINE_1
 * 反例：写成 GPIO_PIN_0 就撞了——同一个 port 都不同也无济于事，EXTI 线按引脚号复用。
 */

/* ------------------------------------------------------------------------- */
/* 行键访问器                                                                 */
/* ------------------------------------------------------------------------- */

#define _board_concat(b, a)  b##a
#define _board_paste2(b, a)  _board_concat(b, a)

#define board_bus_kind(k)        _board_paste2(BOARD_BUS_KIND_, k)
#define board_bus_i2c_port(k)    _board_paste2(BOARD_BUS_I2C_PORT_, k)
#define board_bus_addr(k)        _board_paste2(BOARD_BUS_ADDR_, k)
#define board_reset_port(k)      _board_paste2(BOARD_RESET_PORT_, k)
#define board_reset_pin(k)       _board_paste2(BOARD_RESET_PIN_, k)
#define board_reset_pulse_ms(k)  _board_paste2(BOARD_RESET_PULSE_MS_, k)
#define board_int_port(k)        _board_paste2(BOARD_INT_PORT_, k)
#define board_int_pin(k)         _board_paste2(BOARD_INT_PIN_, k)
#define board_int_exti_line(k)   _board_paste2(BOARD_INT_EXTI_LINE_, k)
#define board_int_irqn(k)        _board_paste2(BOARD_INT_IRQn_, k)

/* 传输方式枚举：L1 用它决定往 platform_bus_type_t 里填什么 */
typedef enum {
    BOARD_BUS_I2C = 1,
    BOARD_BUS_SPI = 2,
    BOARD_BUS_I3C = 3
} board_bus_kind_t;

#endif /* BOARD_BUS_H */
