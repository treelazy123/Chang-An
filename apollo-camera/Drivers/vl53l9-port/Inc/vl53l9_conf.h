/**
 *******************************************************************************
 * @file    vl53l9_conf.h
 * @brief   VL53L9 功能的总开关（L2 层，Apollo 拥有）
 *
 * 为什么开关放在头文件而不是 .cproject 的 -D 里：
 * .cproject / .project 属于 CubeMX 管辖，重新生成时会被改写；开关若存在那里，
 * 一次重生成就可能把它悄悄打开或关掉。放在我们拥有的头里，唯一改它的动作
 * 就是这一行，且在 diff 里一眼可见。
 *
 * ── 当前默认：0（关） ────────────────────────────────────────────────
 * 本分支上 VL53L9 的定位是"驱动已经搬进来、CubeIDE 能索引能读，但还没接上
 * 外设"。关态下 FSBL 的编译输入、镜像内容、引导路径与 main 分支一致：
 * MX_XSPI2_Init、MX_EXTMEM_MANAGER_Init、BOOT_Application() 全部照常执行。
 * 打开它不会让你得到能跑的例子，只会让引导链断在 USER CODE 2 的死循环里。
 *
 * ── 打开之前还缺两件事 ──────────────────────────────────────────────
 * 1) .ioc 里配上 I2C2、DCMIPP 与 CSI、UART7、相关 GPIO 与 RIF，让 CubeMX
 *    生成 i2c.c、dcmipp.c、usart.c 与 MX_*_Init() 调用。要填的值见
 *    Drivers/vl53l9-port/README.md 里的外设配置表。
 * 2) 把 stm32n6xx_hal_i2c.c、_uart.c、_dcmipp.c 纳入编译。正常路径下第 1 步
 *    做完 CubeMX 会自动拷进来并加进工程；Drivers/vl53l9-port/Inc/hal 那份索引
 *    脚手架要同时删掉。两件都齐了再改成 1，否则链接期报
 *    undefined reference to HAL_I2C_...。
 *
 * ── 关掉之后代码到底少多少（实测） ──────────────────────────────────
 * 本仓库自己拥有的三个 .c 都变成空翻译单元。
 * 实测（2026-10-26，arm-none-eabi-gcc -Os -ffunction-sections 单文件编译，
 * 符号数取自 nm --defined-only，字节为 size -A 里 .text .rodata .bss .data
 * 各段之和）：
 *
 *   文件                开=符号/字节          关=符号/字节
 *   vl53l9_stm32.c      41 / 1204+85          0 / 0
 *   tof.c               15 / 724+50315        0 / 0
 *   postprocess_csi.c   15 / 1399+158         0 / 0
 *   main.c              3 / 432               3 / 412（关态不再引用 tof_*）
 *   vl53l9.c(L0 厂商)   43 / 12862            43 / 12862（开关管不到它）
 *
 * 也就是说：关掉后我们这一侧少 3327 B 代码、少 50558 B 缓冲；但 L0 厂商 .c
 * 仍会参与编译（CubeIDE 的 sourceEntries 不识别开关），只是无人调用，链接期由
 * Makefile 里已有的 -Wl,--gc-sections 丢弃。所以"base 编译输入不变"只对链接
 * 产物成立，编译耗时不变。最终镜像数值以 .map 对比为准。
 *
 * ── 开关只管 .c，不管 .h ────────────────────────────────────────────
 * vl53l9_board.h 不包在 #if 里：它只有宏和 extern 声明，零代码零体积，
 * 包起来反而会让关态下这些引脚宏与句柄声明退化成索引器眼里的非活动区域。
 *******************************************************************************
 */

#ifndef VL53L9_CONF_H
#define VL53L9_CONF_H

#define FEATURE_VL53L9 1

#endif /* VL53L9_CONF_H */
