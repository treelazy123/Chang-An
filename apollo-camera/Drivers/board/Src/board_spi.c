/**
 *******************************************************************************
 * @file    board_spi.c
 * @brief   SPI5 + PA3 片选的板级对接（L2' 层）
 *
 * 只处理"这块板子怎么接"：校验 CubeMX 生成的 SPI5 速率，接管片选极性。
 * 引脚、RCC、RIF 与 SPI 参数由 Appli/Core/Src/spi.c 负责。
 *******************************************************************************
 */

#include "board_spi.h"
#include "spi.h"

_Static_assert(BOARD_SPI_MAX_SCK_HZ > 0U, "SCK 上限必须为正");

static uint32_t prescaler_divisor(uint32_t prescaler)
{
    switch (prescaler) {
    case SPI_BAUDRATEPRESCALER_2:   return 2U;
    case SPI_BAUDRATEPRESCALER_4:   return 4U;
    case SPI_BAUDRATEPRESCALER_8:   return 8U;
    case SPI_BAUDRATEPRESCALER_16:  return 16U;
    case SPI_BAUDRATEPRESCALER_32:  return 32U;
    case SPI_BAUDRATEPRESCALER_64:  return 64U;
    case SPI_BAUDRATEPRESCALER_128: return 128U;
    case SPI_BAUDRATEPRESCALER_256: return 256U;
    default:                        return 0U;
    }
}

int board_spi_init(board_spi_t *bus)
{
    uint32_t divisor;
    uint32_t kernel;
    uint32_t sck;

    if (bus == NULL || hspi5.Instance != BOARD_SPI_INSTANCE) {
        return -1;
    }

    /* 速率以 CubeMX 生成的实际分频为准，而不是假设时钟树 */
    divisor = prescaler_divisor((uint32_t)hspi5.Init.BaudRatePrescaler);
    if (divisor == 0U) {
        return -2;
    }
    kernel = HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_SPI5);
    if (kernel == 0U) {
        return -3;
    }
    sck = kernel / divisor;
    if (sck == 0U || sck > BOARD_SPI_MAX_SCK_HZ) {
        return -4;
    }

    /* MX_GPIO_Init 已把 PA3 置无效；这里再写一次，保证接管时从机未被选中 */
    HAL_GPIO_WritePin(BOARD_SPI_CS_PORT, BOARD_SPI_CS_PIN, GPIO_PIN_SET);

    bus->handle = &hspi5;
    bus->cs_port = BOARD_SPI_CS_PORT;
    bus->cs_pin = BOARD_SPI_CS_PIN;
    bus->max_sck_hz = BOARD_SPI_MAX_SCK_HZ;
    bus->kernel_hz = kernel;
    bus->sck_hz = sck;
    bus->cs_active_low = true;
    return 0;
}

void board_spi_cs_assert(const board_spi_t *bus)
{
    HAL_GPIO_WritePin(bus->cs_port, bus->cs_pin,
                      bus->cs_active_low ? GPIO_PIN_RESET : GPIO_PIN_SET);
}

void board_spi_cs_release(const board_spi_t *bus)
{
    HAL_GPIO_WritePin(bus->cs_port, bus->cs_pin,
                      bus->cs_active_low ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

int board_spi_raw_write(const uint8_t *buf, size_t len)
{
    HAL_StatusTypeDef status;
    uint32_t hold;

    if (hspi5.Instance != BOARD_SPI_INSTANCE || buf == NULL ||
        len == 0U || len > UINT16_MAX) {
        return -1;
    }

    HAL_GPIO_WritePin(BOARD_SPI_CS_PORT, BOARD_SPI_CS_PIN, GPIO_PIN_RESET);
    status = HAL_SPI_Transmit(&hspi5, (uint8_t *)buf, (uint16_t)len, 1000U);
    if (status != HAL_OK) {
        (void)HAL_SPI_Abort(&hspi5);
    }
    for (hold = 0U; hold < 64U; ++hold) {
        __NOP();
    }
    HAL_GPIO_WritePin(BOARD_SPI_CS_PORT, BOARD_SPI_CS_PIN, GPIO_PIN_SET);
    return (status == HAL_OK) ? 0 : -3;
}
