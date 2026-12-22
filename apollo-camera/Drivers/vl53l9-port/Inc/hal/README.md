# 为什么这里还剩 2 个 HAL 头

本目录是 **索引脚手架**，不是第二份 HAL。

VL53L9 的驱动代码（`Drivers/vl53l9-port`、`Components/tof`）要用
`I2C_HandleTypeDef`、`UART_HandleTypeDef`、`DCMIPP_HandleTypeDef` 三类类型。
它们的声明在 `stm32n6xx_hal_i2c.h / _uart.h / _dcmipp.h` 里，只要 `.ioc` 没配这些
外设，`Drivers/STM32N6xx_HAL_Driver/` 里就没有对应文件（CubeMX 只按需拷它用到的），
于是这里补头、不补 `.c`。

## 2026-10-26：5 份里有 3 份已经删除

驱动从 FSBL 搬到 Appli 之前，同事在 `.ioc` 里配上了 I2C2 与 DCMIPP+CSI 并
Generate Code，CubeMX 把这几个模块真正拷进了 HAL 目录。实测（`cmp`）：

| 本目录文件 | `Drivers/STM32N6xx_HAL_Driver/Inc/` 同名文件 | 处置 |
|---|---|---|
| stm32n6xx_hal_dcmipp.h | 存在，逐字节相同 | **已删除** |
| stm32n6xx_hal_i2c.h | 存在，逐字节相同 | **已删除** |
| stm32n6xx_hal_i2c_ex.h | 存在，逐字节相同 | **已删除** |
| stm32n6xx_hal_uart.h | **不存在** | 保留 |
| stm32n6xx_hal_uart_ex.h | **不存在** | 保留 |

删的是重复，不是内容：`.cproject` 的 include 顺序里 `../../Drivers/STM32N6xx_HAL_Driver/Inc`
排在 `../../Drivers/vl53l9-port/Inc/hal` 之前（实测 Appli/.cproject 的 listOptionValue 顺序），
所以同名头本来就由真 HAL 先命中，本目录那 3 份是纯粹的第二副本。

同时确认 `Drivers/STM32N6xx_HAL_Driver/Src/` 里有 `stm32n6xx_hal_dcmipp.c`、
`stm32n6xx_hal_i2c.c`、`stm32n6xx_hal_i2c_ex.c`、`stm32n6xx_hal_rif.c`，
**没有** `stm32n6xx_hal_uart.c` —— 这正是 `VL53L9_BOARD_LOG_UART_ENABLE`
必须默认置 0 的原因（详见 `../vl53l9_board.h` 的观测出口一节）：UART 只有头没有实现，
任何 `HAL_UART_Transmit()` 调用都会在链接期 undefined reference。

## 剩下的 2 份什么时候删

在 `.ioc` 里配上上报用的 USART 并 Generate Code，CubeMX 会把
`stm32n6xx_hal_uart.h/.c`、`_uart_ex.h/.c` 拷进 HAL 目录、把
`HAL_UART_MODULE_ENABLED` 在 `stm32n6xx_hal_conf.h` 里打开。那时：

1. 删除本目录这两份头与 `.cproject` 里 `../../Drivers/vl53l9-port/Inc/hal` 这条 include；
2. 把 `vl53l9_board.h` 的 `VL53L9_BOARD_LOG_UART_ENABLE` 置 1；
3. `vl53l9_hal_modules.h` 里 `#ifndef HAL_UART_MODULE_ENABLED` 那段兜底随之失效（它本来就是
   条件定义，不必删，但注释该改）。

## 来源与完整性

保留的两份从 `~/STM32Cube/Repository/STM32Cube_FW_N6_V1.4.0/Drivers/STM32N6xx_HAL_Driver/Inc/`
**逐字节复制**，未做任何修改（`cmp` 实测与 pack 一致；1.4.1 pack 抽查同内容）。

| 文件 | 行数 | sha256 前 16 位 |
|---|---|---|
| stm32n6xx_hal_uart.h | 1761 | 9ea297ce153359bd |
| stm32n6xx_hal_uart_ex.h | 367 | 50793749fdae2dc4 |

## 许可

两份文件均为 ST 原厂代码，沿用 `SLA0106`（STMicroelectronics
Proprietary Software / confidential）。仓库不得推到公开远端。
