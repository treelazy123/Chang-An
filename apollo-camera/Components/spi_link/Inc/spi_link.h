/**
 *******************************************************************************
 * @file    spi_link.h
 * @brief   SPI 链路事务层（L2）：互斥 + 片选 + 一次完整传输 + 统计
 *
 * 契约：一次 spi_link_write/read/transfer() 对应一个不可分割的 CS 有效区间；
 * 调用方不接触片选，也不需要在外面加锁。组帧与拷贝在锁外完成，临界区只含
 * 总线事务。
 *
 * 生命周期：spi_link_init() 在调度器启动前做硬件 bring-up；
 *           spi_link_start() 在 osKernelInitialize() 之后创建互斥量。
 *******************************************************************************
 */

#ifndef SPI_LINK_H
#define SPI_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cmsis_os2.h"
#include "board_spi.h"

/*!< 从机上电等待。Power Deck 没有 READY 线，这是经验值，不是握手。 */
#ifndef SPI_LINK_STARTUP_DELAY_MS
#define SPI_LINK_STARTUP_DELAY_MS   1000U
#endif

/*!< 等锁上限：约一个帧周期，超时即丢帧，不无限挂起 */
#ifndef SPI_LINK_LOCK_TIMEOUT_MS
#define SPI_LINK_LOCK_TIMEOUT_MS    100U
#endif

/*!< 单次 HAL 传输超时；正常一帧约 19.1 ms */
#ifndef SPI_LINK_HAL_TIMEOUT_MS
#define SPI_LINK_HAL_TIMEOUT_MS     100U
#endif

/*!< 片选释放前的保持时间（64 个 NOP，约 0.1 µs） */
#define SPI_LINK_CS_HOLD_NOPS       64U

typedef struct {
    uint32_t kernel_hz;
    uint32_t sck_hz;
    uint32_t attempted;
    uint32_t sent;
    uint32_t failed;
    uint32_t rx_attempted;
    uint32_t rx_ok;
    uint32_t rx_failed;
    uint32_t last_hal_status;
    uint32_t last_hal_error;
} spi_link_stats_t;

typedef struct {
    board_spi_t     *bus;
    osMutexId_t      lock;
    uint32_t         lock_timeout_ms;
    uint32_t         hal_timeout_ms;
    spi_link_stats_t stats;
    bool             ready;
} spi_link_t;

/**
  * @brief 硬件 bring-up（RCC/GPIO/RIF/HAL_SPI_Init），不创建 RTOS 对象。
  * @note  允许在 osKernelInitialize() 之前调用。
  * @retval 0 成功，<0 失败
  */
int spi_link_init(spi_link_t *link, board_spi_t *bus);

/**
  * @brief 创建互斥量；必须在 osKernelInitialize() 之后调用。
  * @retval 0 成功（可重复调用），<0 失败
  */
int spi_link_start(spi_link_t *link);

/**
  * @brief 一次完整片选事务：CS 有效 -> 发送 -> CS 无效。
  * @param len 线上字节数，必须 <= UINT16_MAX
  * @retval 0 成功；-1 参数/未就绪；-2 等锁超时；-3 总线错误
  */
int spi_link_write(spi_link_t *link, const uint8_t *buf, size_t len);

/**
  * @brief 一次完整片选事务：CS 有效 -> 接收（主机产生时钟）-> CS 无效。
  * @param len 线上字节数，必须 <= UINT16_MAX
  * @retval 0 成功；-1 参数/未就绪；-2 等锁超时；-3 总线错误
  */
int spi_link_read(spi_link_t *link, uint8_t *buf, size_t len);

/**
  * @brief 一次完整片选事务：全双工同时收发，tx/rx 长度必须相同。
  * @param len 线上字节数，必须 <= UINT16_MAX
  * @retval 0 成功；-1 参数/未就绪；-2 等锁超时；-3 总线错误
  */
int spi_link_transfer(spi_link_t *link, const uint8_t *tx, uint8_t *rx,
                      size_t len);

/*!< 拷贝一份统计快照；link 未持锁时也能安全调用 */
int spi_link_snapshot(spi_link_t *link, spi_link_stats_t *out);

#endif /* SPI_LINK_H */
