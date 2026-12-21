/**
 *******************************************************************************
 * @file    spi_link.c
 * @brief   SPI 链路事务层实现：CS 区间原子化，锁只包总线
 *******************************************************************************
 */

#include "spi_link.h"

int spi_link_init(spi_link_t *link, board_spi_t *bus)
{
    int ret;

    if (link == NULL || bus == NULL) {
        return -1;
    }

    ret = board_spi_init(bus);
    if (ret != 0) {
        return ret;
    }

    link->bus = bus;
    link->lock = NULL;
    link->lock_timeout_ms = SPI_LINK_LOCK_TIMEOUT_MS;
    link->hal_timeout_ms = SPI_LINK_HAL_TIMEOUT_MS;
    link->stats = (spi_link_stats_t){0};
    link->stats.kernel_hz = bus->kernel_hz;
    link->stats.sck_hz = bus->sck_hz;
    link->ready = true;

    /* 从机上电/复位后需要一点时间才接受第一帧；不是握手，没有回读 */
    HAL_Delay(SPI_LINK_STARTUP_DELAY_MS);
    return 0;
}

int spi_link_start(spi_link_t *link)
{
    if (link == NULL || !link->ready) {
        return -1;
    }
    if (link->lock != NULL) {
        return 0;
    }
    link->lock = osMutexNew(NULL);
    return (link->lock != NULL) ? 0 : -2;
}

/* tx/rx 二选一表示单向，二者都给表示全双工；计数分别落到发送/接收两组 */
static int spi_link_io(spi_link_t *link, const uint8_t *tx, uint8_t *rx,
                       size_t len)
{
    HAL_StatusTypeDef status;
    uint32_t hold;

    if (link == NULL || !link->ready || link->lock == NULL ||
        (tx == NULL && rx == NULL) || len == 0U || len > UINT16_MAX) {
        return -1;
    }

    if (tx != NULL) {
        ++link->stats.attempted;
    }
    if (rx != NULL) {
        ++link->stats.rx_attempted;
    }

    if (osMutexAcquire(link->lock, link->lock_timeout_ms) != osOK) {
        if (tx != NULL) {
            ++link->stats.failed;
        }
        if (rx != NULL) {
            ++link->stats.rx_failed;
        }
        return -2;
    }

    board_spi_cs_assert(link->bus);
    if (tx != NULL && rx != NULL) {
        status = HAL_SPI_TransmitReceive(link->bus->handle, tx, rx,
                                         (uint16_t)len, link->hal_timeout_ms);
    } else if (tx != NULL) {
        status = HAL_SPI_Transmit(link->bus->handle, (uint8_t *)tx,
                                  (uint16_t)len, link->hal_timeout_ms);
    } else {
        status = HAL_SPI_Receive(link->bus->handle, rx,
                                 (uint16_t)len, link->hal_timeout_ms);
    }
    link->stats.last_hal_status = (uint32_t)status;
    link->stats.last_hal_error = link->bus->handle->ErrorCode;
    /* 出错先停 SPI，再放片选，避免从机把残帧当新帧头 */
    if (status != HAL_OK) {
        (void)HAL_SPI_Abort(link->bus->handle);
    }
    for (hold = 0U; hold < SPI_LINK_CS_HOLD_NOPS; ++hold) {
        __NOP();
    }
    board_spi_cs_release(link->bus);

    if (status == HAL_OK) {
        if (tx != NULL) {
            ++link->stats.sent;
        }
        if (rx != NULL) {
            ++link->stats.rx_ok;
        }
    } else {
        if (tx != NULL) {
            ++link->stats.failed;
        }
        if (rx != NULL) {
            ++link->stats.rx_failed;
        }
    }

    osMutexRelease(link->lock);
    return (status == HAL_OK) ? 0 : -3;
}

int spi_link_write(spi_link_t *link, const uint8_t *buf, size_t len)
{
    return spi_link_io(link, buf, NULL, len);
}

int spi_link_read(spi_link_t *link, uint8_t *buf, size_t len)
{
    return spi_link_io(link, NULL, buf, len);
}

int spi_link_transfer(spi_link_t *link, const uint8_t *tx, uint8_t *rx,
                      size_t len)
{
    return spi_link_io(link, tx, rx, len);
}

int spi_link_snapshot(spi_link_t *link, spi_link_stats_t *out)
{
    if (link == NULL || out == NULL) {
        return -1;
    }
    if (link->lock != NULL) {
        (void)osMutexAcquire(link->lock, link->lock_timeout_ms);
    }
    *out = link->stats;
    if (link->lock != NULL) {
        (void)osMutexRelease(link->lock);
    }
    return 0;
}
