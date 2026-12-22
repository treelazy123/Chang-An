/**
 *******************************************************************************
 * @file    vl53l9_hal_modules.h
 * @brief   替 VL53L9 打开它需要的三个 HAL 模块开关（L2 层，Apollo 拥有）
 *
 * 要解决的问题：stm32n6xx_hal_conf.h 里的
 *   HAL_I2C_MODULE_ENABLED / HAL_UART_MODULE_ENABLED / HAL_DCMIPP_MODULE_ENABLED
 * 三行是注释掉的（实测行号 52 / 83 / 42），而 hal_conf.h 底部用
 *   #ifdef HAL_xxx_MODULE_ENABLED -> #include "stm32n6xx_hal_xxx.h"
 * 决定哪些模块类型可见（实测行号 296 / 344 / 476）。所以只要这三行还注释着，
 * I2C_HandleTypeDef、UART_HandleTypeDef、DCMIPP_HandleTypeDef 在驱动侧就是
 * 未定义类型，CubeIDE 索引不到，也编译不过。
 *
 * 为什么不去直接解那三行注释：
 * stm32n6xx_hal_conf.h 是 CubeMX 管辖的文件。外设没进 .ioc 之前把它改了，
 * 下一次 Generate Code 会按 .ioc 重新生成、把改动抹掉；更糟的是同事的 .ioc
 * 与我们的不一致时，同一个工程在两台机器上会编出两套不同的 HAL 可见集合。
 * 所以这三行由我们自己的头来打开，且必须赶在 stm32n6xx_hal.h 之前。
 *
 * 语义边界：本头只打开**类型与原型声明**的可见性，不等于这些模块被编进镜像。
 * 模块的 .c 不在 base 的编译列表里（CubeMX 没拷进来），链接期不会实现它们；
 * MX_I2C2_Init() 这类初始化也不存在。也就是说：本头买到的是「能读、能跳转、
 * 能做语法检查」，运行要等 .ioc 配上外设——要填的值见同目录 README.md。
 *
 * #ifndef 保护：将来 .ioc 配上外设后 CubeMX 会在 hal_conf.h 里自己定义这三个
 * 宏，届时这里逐个跳过，不会撞出宏重定义。
 *
 * 使用限制：一个 .c 里谁先 include stm32n6xx_hal.h，模块可见集合就在那一刻定死
 * （hal_conf.h 有 include guard，第二次包含不再做任何事）。所以本头只能出现在
 * 驱动侧的 .c / vl53l9_board.h 这条链上，且要排在 main.h 这类会自己引 hal.h 的
 * 头之前；CubeMX 生成的文件一律不引本头，否则会把 base 的 TU 也拖进来越权开关。
 *******************************************************************************
 */

#ifndef VL53L9_HAL_MODULES_H
#define VL53L9_HAL_MODULES_H

#ifndef HAL_I2C_MODULE_ENABLED
#define HAL_I2C_MODULE_ENABLED
#endif

#ifndef HAL_UART_MODULE_ENABLED
#define HAL_UART_MODULE_ENABLED
#endif

#ifndef HAL_DCMIPP_MODULE_ENABLED
#define HAL_DCMIPP_MODULE_ENABLED
#endif

/* 必须紧随其后：hal_conf.h 一旦被带进来，模块可见集合就定死了 */
#include "stm32n6xx_hal.h"

#endif /* VL53L9_HAL_MODULES_H */
