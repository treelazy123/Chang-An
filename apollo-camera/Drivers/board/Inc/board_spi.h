/**
 *******************************************************************************
 * @file    board_spi.h
 * @brief   板上 SPI 数据通路的唯一分配表（L2' 层）
 *
 * 管四件事：挂在哪个 SPI 实例、片选在哪根脚、片选有效电平、链路速率上限。
 * 这些不是某颗芯片的属性，而是这块板子的布线事实；芯片侧不直接写
 * GPIOA / GPIO_PIN_3 / SPI5。
 *
 * 引脚、RCC、RIF 与 SPI5 参数由 CubeMX 生成（Appli/Core/Src/spi.c）；本层
 * 只校验生成结果并接管片选时序。前提是 .ioc 已启用 SPI5 且
 * HAL_SPI_MODULE_ENABLED 已打开（Appli/Core/Inc/stm32n6xx_hal_conf.h）。
 * FSBL 没有 SPI，不应 include 本头。
 *******************************************************************************
 */

#ifndef BOARD_SPI_H
#define BOARD_SPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stm32n6xx_hal.h"

/* 实测 Apollo -> Power Deck 线束；PF13 仍是 CSI mux，不要复用 */
#define BOARD_SPI_INSTANCE     SPI5
#define BOARD_SPI_SIGNAL_PORT  GPIOF
#define BOARD_SPI_SCK_PIN      GPIO_PIN_15
#define BOARD_SPI_MOSI_PIN     GPIO_PIN_11
#define BOARD_SPI_MISO_PIN     GPIO_PIN_12
#define BOARD_SPI_AF           GPIO_AF5_SPI5
#define BOARD_SPI_CS_PORT      GPIOA
#define BOARD_SPI_CS_PIN       GPIO_PIN_3
#define BOARD_SPI_MAX_SCK_HZ   (6250000U)

typedef struct {
    SPI_HandleTypeDef *handle;  /*!< 指向 CubeMX 生成的 hspi5 */
    GPIO_TypeDef     *cs_port;
    uint16_t          cs_pin;
    uint32_t          max_sck_hz;
    uint32_t          kernel_hz;
    uint32_t          sck_hz;
    bool              cs_active_low;
} board_spi_t;

/**
  * @brief 接管 CubeMX 生成的 hspi5：校验速率上限，填好 bus，并把片选置无效。
  * @retval 0 成功，<0 失败（失败时总线不可用）
  */
int board_spi_init(board_spi_t *bus);

/*!< 片选：按板上极性拉有效/无效 */
void board_spi_cs_assert(const board_spi_t *bus);
void board_spi_cs_release(const board_spi_t *bus);

/*!< 启动诊断用：不依赖 spi_link/RTOS 互斥量，直接用当前 SPI5 参数发一帧 */
int board_spi_raw_write(const uint8_t *buf, size_t len);

#endif /* BOARD_SPI_H */
