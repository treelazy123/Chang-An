/**
 *******************************************************************************
 * @file    tof.c
 * @brief   VL53L9 用例层（L3）：采帧 -> 解析 -> 后处理 -> 按节拍上报
 *
 * 职责：持有采集节拍与 CSI 帧几何，串接 vl53l9 驱动与后处理，对外提供
 *       tof_init() 与 tof_task() 两个入口。分层约定：
 *   - 不 include "main.h"，不调用 CubeMX 的 Error_Handler()：失败只记状态码
 *     并返回，由调用方决定如何处理。
 *   - 板级事实（CSI mux、DCMIPP 通道、上报串口、I2C 句柄与地址）由
 *     Drivers/board/ 的分配表提供，本层不定义；board_csi_select() 是本层
 *     向下调用 L2' 的唯一入口——占用 CSI mux 属于用例发起的动作。
 *   - CSI 帧几何（100x148 + 1 状态行）由本层写入传感器的 hw_config，
 *     属于用例属性，归本层持有。
 *
 * SPI 数据面：每帧原始 CSI 经 DPT format 3 编码后由 spi_link 发出，
 *   线上固定 14920 B；UART 上报作为可选旁路保留。
 *
 * 上报帧格式（小端）与 PC 端 examples/pc_uart_recv.py 对齐：
 *   [16B 头: magic/seq/len_csi/len_snap][CSI 原始帧][深度图 float][2B CRC16]
 *******************************************************************************
 */

#include "vl53l9_conf.h"

#if FEATURE_VL53L9

#include <stdbool.h>
#include <string.h>
#include "cmsis_os2.h"

#include "tof.h"
#include "vl53l9_board.h"   /* 间接带入 board_csi.h / board_bus.h，顺序不能倒 */
#include "board_csi.h"      /* L2' 仲裁层：board_csi_select() 与 board_sensor_t */
#include "interface.h"
#include "vl53l9.h"
#include "vl53l9_reg.h"
#include "vl53l9_device.h"
#include "vl53l9_platform.h"
#include "vl53l9_utils.h"
#include "postprocess_csi.h"
#include "spi_link.h"
#include "dpt_codec.h"
#include "frame_stream.h"

/* ------------------------------------------------------------------------- */
/* 用例配置                                                                   */
/* ------------------------------------------------------------------------- */

#define TOF_CSI_FRAME_W        (100U)
#define TOF_CSI_FRAME_H        (148U)
#define TOF_CSI_STATUS_LINES   (1U)
/*!< 解析器定位元数据用的是精确字节数，不是 sizeof(buffer) */
#define TOF_CSI_FRAME_SIZE     (TOF_CSI_FRAME_W * (TOF_CSI_FRAME_H + TOF_CSI_STATUS_LINES))
/*!< 收帧缓冲按 32 的倍数向上取整，避免 cache invalidate 波及相邻变量 */
#define TOF_CSI_BUFFER_SIZE    (14912U)
/* 图片使用 I2C，视频可先试 CSI。OUTPUT_I3C 对应本板上的 I2C 控制接口。 */
#define TOF_USE_I2C_READBACK   (1)
#ifndef APOLLO_VIDEO
#define APOLLO_VIDEO 0
#endif
#if APOLLO_VIDEO
__asm__(".ident \"ApolloVideo=L9\"");
#endif

#ifndef APOLLO_L9_TRY_CSI
#define APOLLO_L9_TRY_CSI 1
#endif
#define TOF_FAST_VIDEO (TOF_USE_I2C_READBACK && APOLLO_VIDEO)
#define TOF_DEPTH_PIXELS       (54U * 42U)        /*!< binning=2 时的深度图像素数 */
#define TOF_I2C_DATA_SIZE      (TOF_DEPTH_PIXELS * 3U * 2U + TOF_DEPTH_PIXELS / 2U)
#define TOF_I2C_RAW_SIZE       (TOF_I2C_DATA_SIZE + sizeof(vl53l9_metadata_t))
#define TOF_I2C_RAW_BUFFER_SIZE (14848U)
#define TOF_I2C_DIAG_OFFSET    (TOF_I2C_DATA_SIZE)
#define TOF_I2C_DIAG_SIZE      (TOF_CSI_FRAME_SIZE - TOF_I2C_RAW_SIZE)
#define TOF_I2C_DIAG_MAGIC     (0x47414944UL) /* "DIAG" little-endian */
#define TOF_I2C_DIAG_VERSION   (1U)
#define TOF_I2C_FRAME_READY_TIMEOUT_MS (1000U)
#define TOF_MANUAL_FRAME_WAIT_MS (60U)
#define TOF_MANUAL_TRIGGER_TRIES (TOF_FAST_VIDEO ? 1U : 2U)
#define TOF_STATUS_PERIOD_MS   (1000U)
#define TOF_DPHY_LOCK_WAIT_MS  (10U)
#define TOF_RETRY_DELAY_MS     (20U)
#define TOF_FSM_STANDBY        (2U)
#define TOF_FSM_STREAMING      (3U)

#define TOF_DUMP_MAGIC         (0x55AA55AAU)
#define TOF_DUMP_HDR_SIZE      (16U)
#define TOF_DUMP_TIMEOUT_MS    (5000U)
/*!< 每 N 帧上报一次；115200 下阻塞发一帧约 2 s，期间 DMA 仍在覆写缓冲 */
#define TOF_DUMP_EVERY_N       (10U)
/*!< 每 N 个传感器帧发一次 SPI；1 = 每帧都发 */
#define TOF_SPI_EVERY_N        (1U)
#define TOF_STATUS_TAG         (0x5D000001UL)
#define TOF_STATUS_MAGIC       (0x53544154UL)
#define TOF_STATUS_WORDS       (105U)
#define TOF_DIAG_SAMPLE_MS     (5U)

/* ------------------------------------------------------------------------- */
/* 内部状态                                                                   */
/* ------------------------------------------------------------------------- */

__attribute__((aligned(32))) static volatile uint8_t s_csi_buffer[TOF_CSI_BUFFER_SIZE];
/*!< 任务私有副本：解析、SPI 与 UART 都读它，不与 DMA 抢同一块内存 */
__attribute__((aligned(32))) static uint8_t s_frame_buffer[TOF_CSI_BUFFER_SIZE];
#if TOF_USE_I2C_READBACK
_Static_assert(TOF_I2C_RAW_SIZE <= TOF_I2C_RAW_BUFFER_SIZE, "I2C raw buffer too small");
_Static_assert(sizeof(vl53l9_metadata_t) == 100U, "metadata layout changed");
_Static_assert((TOF_I2C_DIAG_SIZE >= 56U) && (TOF_I2C_DIAG_SIZE <= 64U),
               "I2C diag padding layout changed");
__attribute__((aligned(32))) static uint8_t s_i2c_raw[TOF_I2C_RAW_BUFFER_SIZE];
static bool s_use_csi;
static bool s_restore_i2c;
static uint32_t s_i2c_trig_ms;
static uint32_t s_i2c_wait_ms;
static uint32_t s_i2c_get_ms;
static uint32_t s_i2c_capture_ms;
static uint32_t s_i2c_parse_ms;
static uint32_t s_i2c_cur_spi_ms;
static uint32_t s_i2c_cur_post_ms;
static uint32_t s_i2c_prev_spi_ms;
static uint32_t s_i2c_prev_post_ms;
static uint32_t s_i2c_prev_cycle_ms;
static uint32_t s_i2c_period_ms;
static uint32_t s_i2c_last_capture_tick;
#endif
static float s_snapshot[TOF_DEPTH_PIXELS];

/*!< 每流私有线上缓冲；编码在锁外完成，不共享 */
__attribute__((aligned(32))) static uint8_t s_spi_wire[DPT_WIRE_SIZE];
static board_spi_t    s_spi_bus;
static spi_link_t     s_spi_link;
static frame_stream_t s_spi_stream;

_Static_assert(TOF_CSI_FRAME_SIZE == DPT_PAYLOAD_SIZE, "CSI/DPT size mismatch");

static uint8_t s_calib_data[VL53L9_CALIB_DATA_SIZE];

#if VL53L9_BOARD_LOG_UART_ENABLE
/* 16B 头 + CSI 原始帧 + 深度快照 + 2B CRC */
static uint8_t s_dump_buf[TOF_DUMP_HDR_SIZE + TOF_CSI_FRAME_SIZE +
                          sizeof(s_snapshot) + 2U];
#endif

static int      s_last_error;
static uint32_t s_frame_count;
static bool     s_streaming;
static bool     s_hw_ready;
static bool     s_link_started;
static bool     s_capture_armed;
static bool     s_cycle_ready;
static bool     s_rx_stalled;
static uint32_t s_last_status_tick;
static uint32_t s_received_count;
static uint32_t s_sensor_skipped;
static uint32_t s_last_sensor_seq;
static uint32_t s_spi_failed;
static uint32_t s_timeout_count;
static uint32_t s_abort_count;
static uint32_t s_rearm_fail;
static uint32_t s_last_i2c_recover_tick;
static uint32_t s_i2c_recover_count;

/* 触发等待窗口诊断：状态帧在 park 之后采样，必须单独记录 streaming 窗口内的观测值。 */
static int      s_diag_trig_rc;
static uint32_t s_diag_tries;
static uint32_t s_diag_wait_ms;
static uint32_t s_diag_win_ms;
static uint32_t s_diag_trig_ms;
static uint32_t s_diag_begin_ms;
static uint32_t s_diag_park_ms;
static uint32_t s_diag_task_ms;
static uint32_t s_diag_fcnt_before;
static uint32_t s_diag_fcnt_after_trig;
static uint32_t s_diag_fcnt_last;
static uint32_t s_diag_fcnt_delta_max;
static uint8_t  s_diag_cmd_err_before;
static uint8_t  s_diag_cmd_err_after_trig;
static uint8_t  s_diag_cmd_err_last;
static uint8_t  s_diag_cmd_err_or;
static uint8_t  s_diag_fsm_before;
static uint8_t  s_diag_fsm_last;
static uint8_t  s_diag_fr_or;
static uint16_t s_diag_err_code_or;
static uint8_t  s_diag_err_status_or;
static uint32_t s_diag_sr1_or;
static uint32_t s_diag_sr1_last;
static uint32_t s_diag_sr0_or;
static uint32_t s_diag_err1_or;
static uint32_t s_diag_err2_or;
static uint32_t s_diag_cmsr1_or;
static uint32_t s_diag_cmsr2_or;
static uint32_t s_diag_dcm_err_or;
static uint32_t s_diag_p0dcc_max;
static uint32_t s_diag_p0dcc_last;
static uint32_t s_diag_evt_or;
static uint8_t  s_diag_intr_initial;
static uint8_t  s_diag_intr_last;
static uint32_t s_diag_intr_edges;
static uint32_t s_diag_intr_low;
static uint32_t s_diag_samples;
static uint32_t s_diag_read_fail;

extern volatile platform_event_t platform_evt;

/* ------------------------------------------------------------------------- */
/* 时钟输出：PC9/AP_CLK 12.5MHz（TIM3_CH4 PWM）                               */
/* ------------------------------------------------------------------------- */

static void tof_pc9_settle(void)
{
    for (volatile uint32_t i = 0U; i < 64U; i++) {
        __NOP();
    }
    (void)GPIOC->IDR;
}

/* 实测 MCO2/AF0 在 PC9 上输出恒低，改用 TIM3_CH4(AF2) PWM 输出
 * 12.5MHz、50% 占空比。必须在 L9 上电/复位/初始化之前调用。 */
static void tof_pc9_tim3_clock_enable(void)
{
    uint32_t tim_clk_hz = HAL_RCCEx_GetTIMGFreq();
    uint32_t ticks = (tim_clk_hz >= 25000000U) ? (tim_clk_hz / 12500000U) : 16U;

    if ((ticks < 2U) || (ticks > 65536U)) {
        ticks = 16U;
    }

    __HAL_RCC_GPIOC_CLK_ENABLE();
    LL_RCC_DisableMCO(LL_RCC_MCO2);
    __HAL_RCC_TIM3_CLK_ENABLE();
    __HAL_RCC_TIM3_FORCE_RESET();
    __HAL_RCC_TIM3_RELEASE_RESET();

    MODIFY_REG(GPIOC->OTYPER, 1UL << 9, 0U);
    MODIFY_REG(GPIOC->OSPEEDR, 3UL << 18, 3UL << 18);
    MODIFY_REG(GPIOC->PUPDR, 3UL << 18, 0U);
    MODIFY_REG(GPIOC->AFR[1], 0xFUL << 4, 2UL << 4);
    MODIFY_REG(GPIOC->MODER, 3UL << 18, 2UL << 18);

    TIM3->CR1 = 0U;
    TIM3->PSC = 0U;
    TIM3->ARR = ticks - 1U;
    TIM3->CCR4 = ticks / 2U;
    TIM3->CCMR2 = (TIM3->CCMR2 & ~(TIM_CCMR2_OC4M | TIM_CCMR2_CC4S)) |
                  (6UL << TIM_CCMR2_OC4M_Pos) | TIM_CCMR2_OC4PE;
    TIM3->CCER = TIM_CCER_CC4E;
    TIM3->EGR = TIM_EGR_UG;
    TIM3->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;
    tof_pc9_settle();
}

/* ------------------------------------------------------------------------- */
/* 上报                                                                       */
/* ------------------------------------------------------------------------- */

#if VL53L9_BOARD_LOG_UART_ENABLE
/* CRC16-CCITT-FALSE（多项式 0x1021，初值 0xFFFF），与 PC 端
   binascii.crc_hqx(data, 0xFFFF) 结果一致 */
static uint16_t dump_crc16(const uint8_t *p, uint32_t len)
{
    uint16_t crc = 0xFFFFU;
    while (len-- > 0U) {
        crc ^= (uint16_t)((uint16_t)(*p++) << 8);
        for (uint32_t i = 0U; i < 8U; i++) {
            crc = (crc & 0x8000U) ? (uint16_t)((uint16_t)(crc << 1) ^ 0x1021U)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void dump_send(uint32_t seq)
{
    uint32_t len_csi  = TOF_CSI_FRAME_SIZE;
    uint32_t len_snap = sizeof(s_snapshot);
    uint32_t hdr[4]   = { TOF_DUMP_MAGIC, seq, len_csi, len_snap };
    uint16_t crc;

    /* 先复制再发送：发送期间 DMA 会继续写 s_csi_buffer */
    memcpy(&s_dump_buf[TOF_DUMP_HDR_SIZE], s_frame_buffer, len_csi);
    memcpy(&s_dump_buf[TOF_DUMP_HDR_SIZE + len_csi], s_snapshot, len_snap);
    memcpy(&s_dump_buf[0], hdr, TOF_DUMP_HDR_SIZE);

    crc = dump_crc16(&s_dump_buf[TOF_DUMP_HDR_SIZE], len_csi + len_snap);
    memcpy(&s_dump_buf[TOF_DUMP_HDR_SIZE + len_csi + len_snap], &crc, 2U);

    if (HAL_UART_Transmit(VL53L9_BOARD_LOG_UART_HANDLE, s_dump_buf,
                          sizeof(s_dump_buf), TOF_DUMP_TIMEOUT_MS) != HAL_OK) {
        /* 超时只丢本帧，不卡死测距循环 */
        HAL_UART_AbortTransmit(VL53L9_BOARD_LOG_UART_HANDLE);
    }
}
#else
/* 日志串口不可用时（当前 Appli 就是这态：没有 usart.c/huart7，UART HAL 的 .c
   也不在编译列表里），组包缓冲、CRC 与发送一起不生成——否则 HAL_UART_Transmit()
   在链接期就是 undefined reference。调用点不动，帧计数与 s_snapshot 更新照常，
   只是不上报；把 vl53l9_board.h 的 VL53L9_BOARD_LOG_UART_ENABLE 置 1 即恢复。 */
static void dump_send(uint32_t seq)
{
    (void)seq;
}
#endif

static void diag_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static bool tof_l9_read_reg(uint16_t addr, uint8_t *dst, uint32_t size)
{
    return HAL_I2C_Mem_Read(VL53L9_BOARD_BUS_HANDLE, VL53L9_BOARD_I2C_ADDR,
                            addr, I2C_MEMADD_SIZE_16BIT, dst,
                            (uint16_t)size, 100U) == HAL_OK;
}

static bool tof_diag_probe_sensor(uint8_t *fsm, uint8_t *cmd_err, uint8_t *frame_ready,
                                  uint16_t *err_code, uint8_t *err_status, uint32_t *fcnt)
{
    uint8_t sys[3] = {0U, 0U, 0U};
    uint8_t err[3] = {0U, 0U, 0U};
    uint32_t counter = 0U;
    bool ok = true;

    if (!tof_l9_read_reg(VL53L9_REGADDR_SYSTEM_FSM, sys, sizeof(sys))) {
        ok = false;
    }
    if (!tof_l9_read_reg(VL53L9_REGADDR_FRAME_COUNTER, (uint8_t *)&counter, sizeof(counter))) {
        ok = false;
    }
    if (!tof_l9_read_reg(VL53L9_REGADDR_ERROR_CODE, err, sizeof(err))) {
        ok = false;
    }
    *fsm = sys[0];
    *cmd_err = sys[1];
    *frame_ready = sys[2];
    *err_code = (uint16_t)((uint16_t)err[0] | ((uint16_t)err[1] << 8));
    *err_status = err[2];
    *fcnt = counter;
    return ok;
}

static void tof_diag_accumulate_sensor(uint8_t fsm, uint8_t cmd_err, uint8_t frame_ready,
                                       uint16_t err_code, uint8_t err_status, uint32_t fcnt)
{
    uint32_t delta = fcnt - s_diag_fcnt_before;

    s_diag_fsm_last = fsm;
    s_diag_cmd_err_last = cmd_err;
    s_diag_cmd_err_or |= cmd_err;
    s_diag_fr_or |= (uint8_t)(frame_ready & VL53L9_REGFIELD_FRAME_READY);
    s_diag_err_code_or |= err_code;
    s_diag_err_status_or |= err_status;
    s_diag_fcnt_last = fcnt;
    if ((delta < 0x80000000U) && (delta > s_diag_fcnt_delta_max)) {
        s_diag_fcnt_delta_max = delta;
    }
}

static void tof_diag_sample_fast(void)
{
    DCMIPP_HandleTypeDef *hd = VL53L9_BOARD_DCMIPP_HANDLE;
    uint32_t p0dcc;
    uint8_t intr;

    intr = (HAL_GPIO_ReadPin(VL53L9_BOARD_INT_PORT, VL53L9_BOARD_INT_PIN) == GPIO_PIN_SET) ? 1U : 0U;
    if (intr != s_diag_intr_last) {
        ++s_diag_intr_edges;
    }
    s_diag_intr_last = intr;
    if (intr == 0U) {
        ++s_diag_intr_low;
    }
    ++s_diag_samples;

    s_diag_sr1_last = CSI->SR1;
    s_diag_sr1_or |= s_diag_sr1_last;
    s_diag_sr0_or |= CSI->SR0;
    s_diag_err1_or |= CSI->ERR1;
    s_diag_err2_or |= CSI->ERR2;
    s_diag_cmsr1_or |= hd->Instance->CMSR1;
    s_diag_cmsr2_or |= hd->Instance->CMSR2;
    s_diag_dcm_err_or |= hd->ErrorCode;
    p0dcc = hd->Instance->P0DCCNTR & DCMIPP_P0DCCNTR_CNT;
    s_diag_p0dcc_last = p0dcc;
    if (p0dcc > s_diag_p0dcc_max) {
        s_diag_p0dcc_max = p0dcc;
    }
    s_diag_evt_or |= (uint32_t)platform_evt;
}

static void tof_diag_sample_sensor(void)
{
    uint8_t fsm = 0U;
    uint8_t cmd_err = 0U;
    uint8_t frame_ready = 0U;
    uint8_t err_status = 0U;
    uint16_t err_code = 0U;
    uint32_t fcnt = 0U;

    if (tof_diag_probe_sensor(&fsm, &cmd_err, &frame_ready, &err_code, &err_status, &fcnt)) {
        tof_diag_accumulate_sensor(fsm, cmd_err, frame_ready, err_code, err_status, fcnt);
    } else {
        ++s_diag_read_fail;
    }
}

static void tof_diag_window_reset(void)
{
    s_diag_trig_rc = 0;
    s_diag_tries = 0U;
    s_diag_wait_ms = 0U;
    s_diag_win_ms = 0U;
    s_diag_trig_ms = 0U;
    s_diag_fcnt_before = 0U;
    s_diag_fcnt_after_trig = 0U;
    s_diag_fcnt_last = 0U;
    s_diag_fcnt_delta_max = 0U;
    s_diag_cmd_err_before = 0U;
    s_diag_cmd_err_after_trig = 0U;
    s_diag_cmd_err_last = 0U;
    s_diag_cmd_err_or = 0U;
    s_diag_fsm_before = 0U;
    s_diag_fsm_last = 0U;
    s_diag_fr_or = 0U;
    s_diag_err_code_or = 0U;
    s_diag_err_status_or = 0U;
    s_diag_sr1_or = 0U;
    s_diag_sr1_last = 0U;
    s_diag_sr0_or = 0U;
    s_diag_err1_or = 0U;
    s_diag_err2_or = 0U;
    s_diag_cmsr1_or = 0U;
    s_diag_cmsr2_or = 0U;
    s_diag_dcm_err_or = 0U;
    s_diag_p0dcc_max = 0U;
    s_diag_p0dcc_last = 0U;
    s_diag_evt_or = 0U;
    s_diag_intr_edges = 0U;
    s_diag_intr_low = 0U;
    s_diag_samples = 0U;
    s_diag_read_fail = 0U;
    s_diag_intr_initial =
        (HAL_GPIO_ReadPin(VL53L9_BOARD_INT_PORT, VL53L9_BOARD_INT_PIN) == GPIO_PIN_SET) ? 1U : 0U;
    s_diag_intr_last = s_diag_intr_initial;
}

static void tof_status_fill(uint8_t *payload)
{
    DCMIPP_HandleTypeDef *hd = VL53L9_BOARD_DCMIPP_HANDLE;
    uint8_t fail_mask = 0U;
    bool l9_ok = true;
    uint32_t pins = 0U;
    uint8_t fsm = 0U;
    uint8_t command = 0U;
    uint8_t command_error = 0U;
    uint8_t frame_ready = 0U;
    uint16_t error_code = 0U;
    uint8_t error_status = 0U;
    uint8_t synchro = 0U;
    uint8_t power_mode = 0U;
    uint8_t output_if = 0U;
    uint8_t signaling_mode = 0U;
    uint16_t csi_width = 0U;
    uint16_t csi_height = 0U;
    uint8_t csi_vc = 0U;
    uint8_t csi_dt = 0U;
    uint32_t csi_data_rate = 0U;
    uint32_t frame_counter = 0U;
    uint32_t l9_ext_clock = 0U;
    uint32_t l9_vdda = 0U;
    uint32_t l9_vddio = 0U;
    uint32_t l9_intr_out = 0U;
    uint16_t l9_csi2_isl = 0U;
    uint32_t words[TOF_STATUS_WORDS];
    uint32_t flags;

#define TOF_STATUS_RD(bit, addr, var)                                       \
    do {                                                                    \
        (var) = 0;                                                          \
        if (!l9_ok || !tof_l9_read_reg((addr), (uint8_t *)&(var),           \
                                       sizeof(var))) {                      \
            fail_mask |= (uint8_t)(1U << (bit));                            \
            if ((bit) == 0U) { l9_ok = false; }                             \
        }                                                                   \
    } while (0)

    TOF_STATUS_RD(0U,  VL53L9_REGADDR_SYSTEM_FSM, fsm);
    TOF_STATUS_RD(1U,  VL53L9_REGADDR_COMMAND, command);
    TOF_STATUS_RD(2U,  VL53L9_REGADDR_COMMAND_ERROR, command_error);
    TOF_STATUS_RD(3U,  VL53L9_REGADDR_FRAME_READY, frame_ready);
    TOF_STATUS_RD(4U,  VL53L9_REGADDR_FRAME_COUNTER, frame_counter);
    TOF_STATUS_RD(5U,  VL53L9_REGADDR_ERROR_CODE, error_code);
    TOF_STATUS_RD(6U,  VL53L9_REGADDR_ERROR_STATUS, error_status);
    TOF_STATUS_RD(7U,  VL53L9_REGADDR_SYNCHRO, synchro);
    TOF_STATUS_RD(8U,  VL53L9_REGADDR_POWER_MODE, power_mode);
    TOF_STATUS_RD(9U,  VL53L9_REGADDR_OUTPUT_IF, output_if);
    TOF_STATUS_RD(10U, VL53L9_REGADDR_FRAME_SIGNALING_MODE, signaling_mode);
    TOF_STATUS_RD(11U, VL53L9_REGADDR_CSI2_FRAME_WIDTH, csi_width);
    TOF_STATUS_RD(12U, VL53L9_REGADDR_CSI2_FRAME_HEIGHT, csi_height);
    TOF_STATUS_RD(13U, VL53L9_REGADDR_CSI2_VIRTUAL_CHANNEL, csi_vc);
    TOF_STATUS_RD(14U, VL53L9_REGADDR_CSI2_FRAME_DATA_TYPE, csi_dt);
    TOF_STATUS_RD(15U, VL53L9_REGADDR_CSI2_DATA_RATE, csi_data_rate);
    TOF_STATUS_RD(16U, VL53L9_REGADDR_EXT_CLOCK, l9_ext_clock);
    TOF_STATUS_RD(17U, VL53L9_REGADDR_VDDIO_CFG, l9_vddio);
    TOF_STATUS_RD(18U, VL53L9_REGADDR_VDDA_CFG, l9_vdda);
    TOF_STATUS_RD(19U, VL53L9_REGADDR_INTR_OUTPUT_MODE, l9_intr_out);
    TOF_STATUS_RD(20U, VL53L9_REGADDR_CSI2_ISL, l9_csi2_isl);

#undef TOF_STATUS_RD

    if (HAL_GPIO_ReadPin(VL53L9_BOARD_XSHUT_PORT, VL53L9_BOARD_XSHUT_PIN) == GPIO_PIN_SET) {
        pins |= 0x1U;
    }
    if (HAL_GPIO_ReadPin(VL53L9_BOARD_INT_PORT, VL53L9_BOARD_INT_PIN) == GPIO_PIN_SET) {
        pins |= 0x2U;
    }

    flags = (s_streaming ? 0x1U : 0U) |
            (s_capture_armed ? 0x2U : 0U) |
            (s_link_started ? 0x4U : 0U) |
            (s_hw_ready ? 0x8U : 0U) |
            (s_cycle_ready ? 0x10U : 0U) |
            0x20U; /* manual sync mode */

    memset(words, 0, sizeof(words));
    words[0]  = TOF_STATUS_MAGIC;
    words[1]  = s_timeout_count;
    words[2]  = flags;
    words[3]  = (uint32_t)s_last_error;
    words[4]  = (uint32_t)platform_evt;
    words[5]  = pins;
    words[6]  = fsm;
    words[7]  = command;
    words[8]  = command_error;
    words[9]  = frame_ready;
    words[10] = frame_counter;
    words[11] = error_code;
    words[12] = error_status;
    words[13] = synchro;
    words[14] = power_mode;
    words[15] = output_if;
    words[16] = signaling_mode;
    words[17] = csi_width;
    words[18] = csi_height;
    words[19] = csi_vc;
    words[20] = csi_dt;
    words[21] = csi_data_rate;
    words[22] = fail_mask;
    words[23] = s_frame_count;
    words[24] = s_received_count;
    words[25] = s_sensor_skipped;
    words[26] = s_last_sensor_seq;
    words[27] = s_spi_failed;
    words[28] = HAL_GetTick();
    words[29] = (uint32_t)hd->State;
    words[30] = hd->ErrorCode;
    words[31] = (uint32_t)hd->PipeState[DCMIPP_PIPE0];
    words[32] = hd->Instance->CMCR;
    words[33] = hd->Instance->CMSR1;
    words[34] = hd->Instance->CMSR2;
    words[35] = hd->Instance->CMIER;
    words[36] = hd->Instance->P0FCTCR;
    words[37] = hd->Instance->P0FSCR;
    words[38] = hd->Instance->P0PPM0AR1;
    words[39] = hd->Instance->P0DCCNTR;
    words[40] = hd->Instance->P0SR;
    words[41] = hd->Instance->P0CFSCR;
    words[42] = hd->Instance->P0CFCTCR;
    words[43] = CSI->CR;
    words[44] = CSI->PCR;
    words[45] = CSI->SR0;
    words[46] = CSI->SR1;
    words[47] = CSI->IER0;
    words[48] = CSI->IER1;
    words[49] = CSI->PRCR;
    words[50] = CSI->PFCR;
    words[51] = CSI->PMCR;
    words[52] = CSI->PTCR0;
    words[53] = CSI->PTCR1;
    words[54] = CSI->PTSR;
    words[55] = CSI->ERR1;
    words[56] = CSI->ERR2;
    words[57] = CSI->LMCFGR;
    words[58] = CSI->VC0CFGR1;
    words[59] = NVIC->ISER[1];
    words[60] = NVIC->ISPR[1];
    words[61] = NVIC->IABR[1];
    words[62] = s_abort_count;
    words[63] = s_rearm_fail;
    words[64] = s_i2c_recover_count;
    words[65] = l9_ext_clock;
    words[66] = l9_vddio | (l9_vdda << 8) | (l9_intr_out << 16);
    words[67] = l9_csi2_isl;
    words[68] = (uint32_t)s_diag_trig_rc;
    words[69] = s_diag_tries;
    words[70] = s_diag_wait_ms;
    words[71] = s_diag_begin_ms;
    words[72] = s_diag_park_ms;
    words[73] = s_diag_task_ms;
    words[74] = s_diag_fcnt_before;
    words[75] = s_diag_fcnt_after_trig;
    words[76] = s_diag_fcnt_last;
    words[77] = s_diag_fcnt_delta_max;
    words[78] = s_diag_cmd_err_before;
    words[79] = s_diag_cmd_err_after_trig;
    words[80] = s_diag_cmd_err_or;
    words[81] = s_diag_fsm_before;
    words[82] = s_diag_fsm_last;
    words[83] = s_diag_fr_or;
    words[84] = s_diag_err_code_or;
    words[85] = s_diag_err_status_or;
    words[86] = s_diag_sr1_or;
    words[87] = s_diag_sr1_last;
    words[88] = s_diag_sr0_or;
    words[89] = s_diag_err1_or;
    words[90] = s_diag_err2_or;
    words[91] = s_diag_cmsr1_or;
    words[92] = s_diag_cmsr2_or;
    words[93] = s_diag_dcm_err_or;
    words[94] = s_diag_p0dcc_max;
    words[95] = s_diag_p0dcc_last;
    words[96] = s_diag_evt_or;
    words[97] = (uint32_t)s_diag_intr_initial | ((uint32_t)s_diag_intr_last << 8);
    words[98] = s_diag_intr_edges;
    words[99] = s_diag_intr_low;
    words[100] = s_diag_samples;
    words[101] = s_diag_read_fail;
    words[102] = s_diag_trig_ms;
    words[103] = s_diag_cmd_err_last;
    words[104] = s_diag_win_ms;

    for (uint32_t i = 0U; i < TOF_STATUS_WORDS; i++) {
        diag_put_u32(payload + (i * 4U), words[i]);
    }
}

static int tof_status_send(void)
{
    frame_meta_t meta;
    int ret;

    memset(s_frame_buffer, 0, DPT_PAYLOAD_SIZE);
    tof_status_fill(s_frame_buffer);
    meta.sequence = TOF_STATUS_TAG;
    meta.timestamp_ms = HAL_GetTick();
    meta.format = DPT_FORMAT;
    meta.flags = 0U;
    ret = g_dpt_codec.encode(NULL, s_frame_buffer, DPT_PAYLOAD_SIZE, &meta,
                             s_spi_wire);
    if (ret != 0) {
        return ret;
    }
    return board_spi_raw_write(s_spi_wire, DPT_WIRE_SIZE);
}

static void tof_status_send_periodic(void)
{
    uint32_t now = HAL_GetTick();

    if ((s_last_status_tick != 0U) &&
        ((now - s_last_status_tick) < TOF_STATUS_PERIOD_MS)) {
        return;
    }
    s_last_status_tick = (now == 0U) ? 1U : now;
    (void)tof_status_send();
}

/* ------------------------------------------------------------------------- */
/* CSI pipe / 传感器手动逐帧采集                                              */
/* ------------------------------------------------------------------------- */

static void tof_capture_close(void)
{
    if (s_rx_stalled || platform_csi_pipe_busy() != 0 ||
        platform_stop_csi_pipe() != 0) {
        ++s_abort_count;
        (void)platform_abort_csi_pipe();
    }
    s_capture_armed = false;
    s_rx_stalled = false;
}

static int tof_fsm_read_recover(uint8_t *state)
{
    int ret = vl53l9_read8(&device[0], VL53L9_REGADDR_SYSTEM_FSM, state);

    if (ret != 0) {
        uint32_t now = HAL_GetTick();
        if ((now - s_last_i2c_recover_tick) >= 1000U) {
            s_last_i2c_recover_tick = now;
            MX_I2C2_Recover();
            ++s_i2c_recover_count;
            ret = vl53l9_read8(&device[0], VL53L9_REGADDR_SYSTEM_FSM, state);
        }
    }
    return ret;
}

static int tof_manual_park(void)
{
    uint32_t park_start = HAL_GetTick();
    uint8_t state = 0U;
    int read_ret = tof_fsm_read_recover(&state);
    int stop_ret = 0;

    if ((read_ret == 0) && (state == TOF_FSM_STREAMING)) {
        stop_ret = vl53l9_stop(&device[0]);
    }
    platform_disable_event(PLATFORM_CAM_PIPE_FRAME_EVT);
    platform_disable_event(PLATFORM_GPIO_IT_EVT);
    if (s_capture_armed) {
        tof_capture_close();
    }
    s_streaming = false;
    s_cycle_ready = false;
    s_diag_park_ms = HAL_GetTick() - park_start;

    if (stop_ret != 0) {
        s_last_error = stop_ret;
        return -1;
    }
    if (read_ret != 0) {
        s_last_error = read_ret;
        return read_ret;
    }
    return 0;
}

static int tof_manual_begin_frame(void)
{
    uint8_t state = 0U;
    int ret;

    ret = tof_manual_park();
    if (ret != 0) {
        return -1;
    }

    (void)board_csi_select(BOARD_SENSOR_TOF);

    ret = (int)DCMIPP_ReinitCSI();
    if (ret != (int)HAL_OK) {
        s_last_error = ret;
        return -11;
    }

    SCB_CleanInvalidateDCache_by_Addr((uint32_t *)s_csi_buffer, sizeof(s_csi_buffer));
    platform_enable_event(PLATFORM_CAM_PIPE_FRAME_EVT);
    platform_enable_event(PLATFORM_GPIO_IT_EVT);

    ret = platform_start_csi_pipe((uint8_t *)s_csi_buffer);
    if (ret != 0) {
        platform_disable_event(PLATFORM_CAM_PIPE_FRAME_EVT);
        platform_disable_event(PLATFORM_GPIO_IT_EVT);
        s_last_error = ret;
        return -7;
    }
    s_capture_armed = true;
    s_rx_stalled = false;

    if (!s_hw_ready || !s_received_count) {
        HAL_Delay(TOF_DPHY_LOCK_WAIT_MS);
    }

    ret = vl53l9_start(&device[0]);
    if (ret != 0) {
        s_last_error = ret;
        platform_disable_event(PLATFORM_CAM_PIPE_FRAME_EVT);
        platform_disable_event(PLATFORM_GPIO_IT_EVT);
        tof_capture_close();
        return -8;
    }

    ret = tof_fsm_read_recover(&state);
    if ((ret != 0) || (state != TOF_FSM_STREAMING)) {
        s_last_error = (ret != 0) ? ret : -17;
        platform_disable_event(PLATFORM_CAM_PIPE_FRAME_EVT);
        platform_disable_event(PLATFORM_GPIO_IT_EVT);
        tof_capture_close();
        return -17;
    }

    s_streaming = true;
    s_cycle_ready = true;
    return 0;
}

static bool tof_manual_trigger_and_wait(void)
{
    uint32_t tries;
    uint32_t window_start = HAL_GetTick();
    uint8_t fsm = 0U;
    uint8_t cmd_err = 0U;
    uint8_t frame_ready = 0U;
    uint8_t err_status = 0U;
    uint16_t err_code = 0U;
    uint32_t fcnt = 0U;

    tof_diag_window_reset();
    if (tof_diag_probe_sensor(&fsm, &cmd_err, &frame_ready, &err_code,
                              &err_status, &fcnt)) {
        s_diag_fsm_before = fsm;
        s_diag_cmd_err_before = cmd_err;
        s_diag_fcnt_before = fcnt;
        tof_diag_accumulate_sensor(fsm, cmd_err, frame_ready, err_code,
                                   err_status, fcnt);
    } else {
        ++s_diag_read_fail;
    }

    for (tries = 0U; tries < TOF_MANUAL_TRIGGER_TRIES; ++tries) {
        uint8_t state = 0U;
        int ret = tof_fsm_read_recover(&state);
        uint32_t wait_start;
        uint32_t spin = 0U;
        bool got_frame = false;
        uint32_t trig_start;

        s_diag_tries = tries + 1U;
        if ((ret != 0) || (state != TOF_FSM_STREAMING)) {
            s_last_error = (ret != 0) ? ret : -14;
            s_diag_win_ms = HAL_GetTick() - window_start;
            return false;
        }
        platform_acknowledge_event(PLATFORM_GPIO_IT_EVT);
        platform_acknowledge_event(PLATFORM_CAM_PIPE_FRAME_EVT);

        trig_start = HAL_GetTick();
        ret = vl53l9_trigger_frame_nowait(&device[0]);
        s_diag_trig_ms = HAL_GetTick() - trig_start;
        s_diag_trig_rc = ret;
        if (ret != 0) {
            s_last_error = ret;
            s_diag_win_ms = HAL_GetTick() - window_start;
            return false;
        }

        wait_start = HAL_GetTick();
        for (;;) {
            uint32_t now;

            if ((platform_evt & PLATFORM_CAM_PIPE_FRAME_EVT) != 0U) {
                got_frame = true;
                break;
            }
            now = HAL_GetTick();
            if ((now - wait_start) >= TOF_MANUAL_FRAME_WAIT_MS) {
                break;
            }
            if ((++spin & 0x0FU) == 0U) {
                tof_diag_sample_fast();
            }
        }
        s_diag_wait_ms += HAL_GetTick() - wait_start;
        tof_diag_sample_fast();
        tof_diag_sample_sensor();

        if (tries == 0U) {
            s_diag_cmd_err_after_trig = s_diag_cmd_err_last;
            s_diag_fcnt_after_trig = s_diag_fcnt_last;
        }
        if (s_diag_cmd_err_last != 0U) {
            s_last_error = -15;
            s_diag_win_ms = HAL_GetTick() - window_start;
            return false;
        }
        if (got_frame) {
            s_diag_win_ms = HAL_GetTick() - window_start;
            return true;
        }
        if (s_diag_fsm_last != TOF_FSM_STREAMING) {
            s_last_error = -14;
            s_diag_win_ms = HAL_GetTick() - window_start;
            return false;
        }
    }
    s_last_error = -30;
    s_diag_win_ms = HAL_GetTick() - window_start;
    return false;
}

static bool tof_csi_frame_has_error(void)
{
    const uint32_t packet_errors = DCMIPP_CSI_FLAG_SYNCERR | DCMIPP_CSI_FLAG_WDERR |
                                   DCMIPP_CSI_FLAG_SPKTERR | DCMIPP_CSI_FLAG_IDERR |
                                   DCMIPP_CSI_FLAG_ECCERR | DCMIPP_CSI_FLAG_CRCERR;

    return ((VL53L9_BOARD_DCMIPP_HANDLE->ErrorCode & ~HAL_DCMIPP_CSI_ERROR_CECC) != 0U) ||
           ((CSI->SR0 & packet_errors) != 0U);
}

static int tof_capture_csi(void)
{
    if (!s_cycle_ready) {
        uint32_t begin_start = HAL_GetTick();
        int ret = tof_manual_begin_frame();
        s_diag_begin_ms = HAL_GetTick() - begin_start;
        if (ret) {
            ++s_rearm_fail;
            return ret;
        }
    }
    if (!tof_manual_trigger_and_wait()) {
        ++s_timeout_count;
        s_rx_stalled = true;
        (void)tof_manual_park();
        return -30;
    }
    s_capture_armed = false;
    s_cycle_ready = false;
    s_rx_stalled = false;
    platform_acknowledge_event(PLATFORM_CAM_PIPE_FRAME_EVT);
    platform_acknowledge_event(PLATFORM_GPIO_IT_EVT);

    /* Snapshot DMA has stopped. Reject incomplete frames before copying. */
    if (tof_csi_frame_has_error()) {
        s_last_error = -20;
        return -20;
    }
    uint32_t bytes = VL53L9_BOARD_DCMIPP_HANDLE->Instance->P0DCCNTR & DCMIPP_P0DCCNTR_CNT;
    if (bytes != TOF_CSI_FRAME_SIZE) {
        s_last_error = -21;
        return -21;
    }
    SCB_InvalidateDCache_by_Addr((uint32_t *)s_csi_buffer, sizeof(s_csi_buffer));
    memcpy(s_frame_buffer, (const void *)s_csi_buffer, TOF_CSI_FRAME_SIZE);
    return 0;
}

#if TOF_USE_I2C_READBACK
static int tof_i2c_ensure_streaming(void)
{
    uint8_t state = 0U;
    uint32_t wait_start;
    int ret = tof_fsm_read_recover(&state);

    if (ret != 0) {
        s_last_error = ret;
        return -1;
    }
    if (state == TOF_FSM_STREAMING) {
        ret = vl53l9_stop(&device[0]);
        if (ret != 0) {
            s_last_error = ret;
            return -1;
        }
        wait_start = HAL_GetTick();
        do {
            ret = tof_fsm_read_recover(&state);
            if ((ret == 0) && (state == TOF_FSM_STANDBY)) {
                break;
            }
            HAL_Delay(2U);
        } while ((HAL_GetTick() - wait_start) < 200U);
        if ((ret != 0) || (state != TOF_FSM_STANDBY)) {
            s_last_error = (ret != 0) ? ret : -18;
            return -18;
        }
    } else if (state != TOF_FSM_STANDBY) {
        s_last_error = -18;
        return -18;
    }

    ret = vl53l9_start(&device[0]);
    if (ret != 0) {
        s_last_error = ret;
        return -8;
    }
    ret = tof_fsm_read_recover(&state);
    if ((ret != 0) || (state != TOF_FSM_STREAMING)) {
        s_last_error = (ret != 0) ? ret : -17;
        return -17;
    }
    s_streaming = true;
    s_cycle_ready = true;
    s_capture_armed = false;
    s_rx_stalled = false;
    return 0;
}

static int tof_restore_i2c(void)
{
    vl53l9_hw_config_t config;
    int ret = tof_manual_park();
    if (ret) return ret;
    uint32_t start = HAL_GetTick();
    uint8_t state;
    do {
        ret = tof_fsm_read_recover(&state);
        if (!ret && state == TOF_FSM_STANDBY) break;
        if (HAL_GetTick() - start >= 200U) return -18;
        HAL_Delay(2U);
    } while (true);
    ret = vl53l9_get_hw_config(&device[0], &config);
    if (ret) return ret;
    config.output_interface = VL53L9_OUTPUT_I3C;
    ret = vl53l9_set_hw_config(&device[0], config);
    if (!ret) ret = vl53l9_set_sync_mode(&device[0], VL53L9_SYNC_MANUAL);
    if (!ret) s_restore_i2c = false;
    return ret;
}

static void tof_abandon_csi(void)
{
    s_use_csi = false;
    s_restore_i2c = true;
    s_cycle_ready = false;
    s_i2c_last_capture_tick = 0U;
}

static void tof_fill_diag_padding(void)
{
    uint8_t *p = &s_frame_buffer[TOF_I2C_DIAG_OFFSET];

    memset(p, 0, TOF_I2C_DIAG_SIZE);
    diag_put_u32(p + 0U, TOF_I2C_DIAG_MAGIC);
    diag_put_u32(p + 4U, TOF_I2C_DIAG_VERSION);
    diag_put_u32(p + 8U, s_i2c_trig_ms);
    diag_put_u32(p + 12U, s_i2c_wait_ms);
    diag_put_u32(p + 16U, s_i2c_get_ms);
    diag_put_u32(p + 20U, s_i2c_capture_ms);
    diag_put_u32(p + 24U, s_i2c_parse_ms);
    diag_put_u32(p + 28U, s_i2c_prev_spi_ms);
    diag_put_u32(p + 32U, s_i2c_prev_post_ms);
    diag_put_u32(p + 36U, s_i2c_prev_cycle_ms);
    diag_put_u32(p + 40U, s_i2c_period_ms);
    diag_put_u32(p + 44U, HAL_RCC_GetPCLK1Freq());
    diag_put_u32(p + 48U, (uint32_t)VL53L9_BOARD_BUS_HANDLE->Instance->TIMINGR);
    diag_put_u32(p + 52U, (uint32_t)s_last_error);
#if APOLLO_VIDEO
    /* Last two bytes of the 58-byte DIAG gap, covered by DPT CRC32.
     * Images and legacy firmware leave these bytes zero. */
    _Static_assert(TOF_I2C_DIAG_SIZE == 58U, "L9 mode marker offset changed");
    p[56] = 'V';
    p[57] = s_use_csi ? 'C' : '2';
#endif
}

static bool tof_i2c_capture_frame(void)
{
    uint16_t raw_size = 0U;
    uint8_t ready = 0U;
    uint32_t wait_start;
    uint32_t phase_start;
    size_t data_size;
    size_t pad_size;
    int ret;

    ret = vl53l9_get_raw_buffer_size(2U, &raw_size);
    if ((ret != 0) || (raw_size != TOF_I2C_RAW_SIZE) ||
        (raw_size > sizeof(s_i2c_raw))) {
        s_last_error = (ret != 0) ? ret : -22;
        return false;
    }

    phase_start = HAL_GetTick();
    ret = vl53l9_trigger_frame_nowait(&device[0]);
    s_i2c_trig_ms = HAL_GetTick() - phase_start;
    if (ret != 0) {
        s_last_error = ret;
        return false;
    }

    wait_start = HAL_GetTick();
    for (;;) {
        ret = vl53l9_poll_frame(&device[0], &ready);
        if ((ret == 0) && (ready != 0U)) {
            break;
        }
        if ((HAL_GetTick() - wait_start) >= TOF_I2C_FRAME_READY_TIMEOUT_MS) {
            s_last_error = -30;
            return false;
        }
        HAL_Delay(2U);
    }
    s_i2c_wait_ms = HAL_GetTick() - wait_start;

    phase_start = HAL_GetTick();
#if TOF_FAST_VIDEO
    /* Manual trigger holds the frame until ACK. WATCH only consumes distance.
     * Keep the full metadata and never publish a partial read or failed ACK. */
    _Static_assert(VL53L9_STATUS_SIZE == sizeof(vl53l9_metadata_t), "status size");
    const uint16_t depth_bytes = TOF_DEPTH_PIXELS * 2U;
    ret = vl53l9_read(&device[0], VL53L9_REGADDR_FB_DEPTH, s_i2c_raw, depth_bytes);
    if (!ret) {
        ret = vl53l9_read(&device[0], VL53L9_REGBASE_SENSOR_STATUS,
                          s_i2c_raw + TOF_I2C_DATA_SIZE, VL53L9_STATUS_SIZE);
    }
    int ack = vl53l9_get_frame(&device[0], s_i2c_raw, 0U);
    if (!ret) ret = ack;
    memset(s_i2c_raw + depth_bytes, 0, TOF_I2C_DATA_SIZE - depth_bytes);
#else
    ret = vl53l9_get_frame(&device[0], s_i2c_raw, raw_size);
#endif
    s_i2c_get_ms = HAL_GetTick() - phase_start;
    if (ret != 0) {
        s_last_error = ret;
        return false;
    }

    /* I2C 原始帧 = 数据区(14742B) + 元数据(100B)；CSI/DPT 载荷 = 数据区 + 58B
     * 行填充 + 元数据，使下游按 100x149 布局解析时元数据仍在末尾。 */
    if ((raw_size <= sizeof(vl53l9_metadata_t)) ||
        (raw_size > TOF_CSI_FRAME_SIZE)) {
        s_last_error = -23;
        return false;
    }
    data_size = (size_t)raw_size - sizeof(vl53l9_metadata_t);
    pad_size = (size_t)TOF_CSI_FRAME_SIZE - (size_t)raw_size;
    memcpy(s_frame_buffer, s_i2c_raw, data_size);
    memset(&s_frame_buffer[data_size], 0, pad_size);
    memcpy(&s_frame_buffer[data_size + pad_size],
           &s_i2c_raw[data_size], sizeof(vl53l9_metadata_t));
    return true;
}
#endif

/* ------------------------------------------------------------------------- */
/* 对外接口                                                                   */
/* ------------------------------------------------------------------------- */

int tof_init(void)
{
    vl53l9_device_t *p_dev = &device[0];
    vl53l9_hw_config_t hw_config;
    vl53l9_profile_t *p_profile = &g_ranging_profiles[VL53L9_USECASE_AR_RANGE];
    int ret;

    s_last_error  = 0;
    s_frame_count = 0;
    s_streaming   = false;
    s_hw_ready    = false;
    s_link_started = false;
    s_capture_armed = false;
    s_cycle_ready = false;
    s_rx_stalled = false;
    s_last_status_tick = 0U;
    s_received_count = 0U;
    s_sensor_skipped = 0U;
    s_last_sensor_seq = 0U;
    s_spi_failed = 0U;
    s_timeout_count = 0U;
    s_abort_count = 0U;
    s_rearm_fail = 0U;
    s_last_i2c_recover_tick = 0U;
    s_i2c_recover_count = 0U;
    s_diag_begin_ms = 0U;
    s_diag_park_ms = 0U;
    s_diag_task_ms = 0U;
    tof_diag_window_reset();

    /* 占用板上 CSI mux，切到 VL53L9。返回值是切换前的占有者：
     * 非 BOARD_SENSOR_NONE 说明另一颗传感器正占着通路，本层当前选择直接抢。 */
    (void)board_csi_select(BOARD_SENSOR_TOF);

    /* 链路 bring-up：此时调度器还没启动，只做硬件与状态，不建互斥量 */
    ret = spi_link_init(&s_spi_link, &s_spi_bus);
    if (ret) { s_last_error = ret; return -9; }

    ret = frame_stream_init(&s_spi_stream, &s_spi_link, &g_dpt_codec, NULL,
                            s_spi_wire, sizeof(s_spi_wire), DPT_PAYLOAD_SIZE);
    if (ret) { s_last_error = ret; return -10; }

    /* 在复位/初始化 L9 之前就用 TIM3_CH4 输出 12.5MHz AP_CLK 到 PC9，
     * 确保传感器从上电起始终有稳定 XIN 时钟。 */
    tof_pc9_tim3_clock_enable();
    HAL_Delay(2U);

    platform_power_reset(0);

    ret = vl53l9_init(p_dev);
    if (ret) { s_last_error = ret; return -1; }

    /* OTP 标定数据：后处理管线必需 */
    ret = vl53l9_get_calib_data(p_dev, s_calib_data);
    if (ret) { s_last_error = ret; return -2; }

    /* 档位：同步方式、功耗、周期、上下文、binning、曝光 */
    ret = platform_set_profile(p_dev, p_profile);
    if (ret) { s_last_error = ret; return -3; }

    /* 配置传感器的 CSI2 输出接口 */
    ret = vl53l9_get_hw_config(p_dev, &hw_config);
    if (ret) { s_last_error = ret; return -4; }
#if TOF_USE_I2C_READBACK
    s_use_csi = TOF_FAST_VIDEO && APOLLO_L9_TRY_CSI;
    s_restore_i2c = false;
    hw_config.output_interface = s_use_csi ? VL53L9_OUTPUT_CSI2 : VL53L9_OUTPUT_I3C;
#else
    hw_config.output_interface            = VL53L9_OUTPUT_CSI2;
#endif
    hw_config.signaling_mode              = true;              /* 中断引脚 */
    hw_config.csi_data_rate               = VL53L9_BOARD_CSI_BITRATE;
    hw_config.csi_virtual_channel         = VL53L9_BOARD_CSI_VC;
    hw_config.csi_status_line_force_width = false;
    hw_config.csi_status_line_datatype    = VL53L9_BOARD_CSI_STATUS_DT;
    hw_config.csi_frame_datatype          = VL53L9_BOARD_CSI_FRAME_DT;
    hw_config.csi_frame_height            = TOF_CSI_FRAME_H;
    hw_config.csi_frame_width             = TOF_CSI_FRAME_W;
    ret = vl53l9_set_hw_config(p_dev, hw_config);
#if TOF_USE_I2C_READBACK
    if (ret && s_use_csi) {
        s_use_csi = false;
        hw_config.output_interface = VL53L9_OUTPUT_I3C;
        ret = vl53l9_set_hw_config(p_dev, hw_config);
    }
#endif
    if (ret) { s_last_error = ret; return -5; }

    /* 手动同步：每帧显式触发，避免传感器自由出流时 CSI 接收窗口错位。 */
    ret = vl53l9_set_sync_mode(p_dev, VL53L9_SYNC_MANUAL);
    if (ret) { s_last_error = ret; return -12; }

    /* 建好后处理管线（需在 vl53l9_init 之后、start 之前） */
    ret = postprocess_init(s_calib_data);
    if (ret) { s_last_error = ret; return -6; }

    /* 首次起流：CSI 模式重配 CSI/D-PHY；I2C 回读模式直接启动传感器。 */
#if TOF_USE_I2C_READBACK
    /* Arm CSI in the task, where failure can fall back without failing boot. */
    ret = s_use_csi ? 0 : tof_i2c_ensure_streaming();
#else
    ret = tof_manual_begin_frame();
#endif
    if (ret != 0) {
        return ret;
    }

    s_hw_ready = true;
    return 0;
}

int tof_task(void)
{
    vl53l9_frame_t frame;
    frame_meta_t meta;
    uint32_t task_start = HAL_GetTick();
    uint32_t capture_ms;
    uint32_t phase_start;
    int ret;
    int spi_ret = 0;

    if (!s_hw_ready) {
        return 0;
    }

    /* 互斥量必须在调度器启动后创建；首次进任务时补上，之后幂等 */
    if (!s_link_started) {
        ret = spi_link_start(&s_spi_link);
        if (ret) { s_last_error = ret; return -9; }
        s_link_started = true;
    }

#if TOF_USE_I2C_READBACK
    if (!s_use_csi) {
        if (s_restore_i2c) {
            ret = tof_restore_i2c();
            if (ret) {
                s_last_error = ret;
                tof_status_send_periodic();
                osDelay(TOF_RETRY_DELAY_MS);
                return ret;
            }
        }
        if (!s_cycle_ready) {
            uint32_t begin_start = HAL_GetTick();
            ret = tof_i2c_ensure_streaming();
            s_diag_begin_ms = HAL_GetTick() - begin_start;
            if (ret != 0) {
                ++s_rearm_fail;
                tof_status_send_periodic();
                osDelay(TOF_RETRY_DELAY_MS);
                return ret;
            }
        }

        if (!tof_i2c_capture_frame()) {
            ++s_timeout_count;
            s_cycle_ready = false;
            s_diag_task_ms = HAL_GetTick() - task_start;
            tof_status_send_periodic();
            osDelay(TOF_RETRY_DELAY_MS);
            return 0;
        }
        capture_ms = HAL_GetTick();
        s_capture_armed = false;
        s_rx_stalled = false;
    } else
#endif
    {
        ret = tof_capture_csi();
        if (ret) {
#if TOF_USE_I2C_READBACK
            tof_abandon_csi();
#endif
            s_diag_task_ms = HAL_GetTick() - task_start;
            tof_status_send_periodic();
            osDelay(TOF_RETRY_DELAY_MS);
            return ret == -30 ? 0 : ret;
        }
        capture_ms = HAL_GetTick();
    }
#if TOF_USE_I2C_READBACK
    s_diag_task_ms = HAL_GetTick() - task_start;
    {
        uint32_t capture_tick = HAL_GetTick();

        s_i2c_capture_ms = capture_tick - task_start;
        s_i2c_period_ms = (s_i2c_last_capture_tick != 0U) ?
                          (capture_tick - s_i2c_last_capture_tick) : 0U;
        s_i2c_last_capture_tick = capture_tick;
        s_i2c_cur_spi_ms = 0U;
        s_i2c_cur_post_ms = 0U;
    }

    phase_start = HAL_GetTick();
#endif
    ret = vl53l9_utils_parse_frame(s_frame_buffer, TOF_CSI_FRAME_SIZE, &frame);
#if TOF_USE_I2C_READBACK
    s_i2c_parse_ms = HAL_GetTick() - phase_start;
#endif
    if (ret || frame.p_metadata->binning != 2U ||
        frame.p_metadata->error_code != 0U ||
        (frame.p_metadata->error_status & VL53L9_REGFIELD_FW_ERROR) != 0U) {
#if TOF_USE_I2C_READBACK
        if (s_use_csi) tof_abandon_csi();
#endif
        s_last_error = ret ? ret : -100;
        tof_status_send_periodic();
        osDelay(TOF_RETRY_DELAY_MS);
        return -1;
    }

    uint32_t sequence = frame.p_metadata->frame_counter;
    if (s_received_count != 0U) {
        uint32_t delta = sequence - s_last_sensor_seq;
        if (delta > 1U && delta < 0x80000000U) {
            s_sensor_skipped += delta - 1U;
        }
    }
    s_last_sensor_seq = sequence;
    ++s_received_count;

    /* 发送失败不得阻止后处理；统计按传感器帧计数，而不是成功发送数 */
    if (((s_received_count - 1U) % TOF_SPI_EVERY_N) == 0U) {
        meta.sequence = sequence;
        meta.timestamp_ms = capture_ms;
        meta.format = DPT_FORMAT;
        meta.flags = 0U;
#if TOF_USE_I2C_READBACK
        tof_fill_diag_padding();
        phase_start = HAL_GetTick();
#endif
        spi_ret = frame_stream_send(&s_spi_stream, s_frame_buffer,
                                    TOF_CSI_FRAME_SIZE, &meta);
#if TOF_USE_I2C_READBACK
        s_i2c_cur_spi_ms = HAL_GetTick() - phase_start;
#endif
        if (spi_ret != 0) {
            ++s_spi_failed;
        }
    }

#if !TOF_FAST_VIDEO
#if TOF_USE_I2C_READBACK
    phase_start = HAL_GetTick();
#endif
    ret = postprocess_process_frame(&frame);
#if TOF_USE_I2C_READBACK
    s_i2c_cur_post_ms = HAL_GetTick() - phase_start;
#endif
    if (ret) {
        s_last_error = ret;
        tof_status_send_periodic();
        return -2;
    }

#endif
    ++s_frame_count;
#if !TOF_FAST_VIDEO
    if ((s_frame_count % TOF_DUMP_EVERY_N) == 0U) {
        memcpy(s_snapshot, postprocess_get_depth(), sizeof(s_snapshot));
        dump_send(s_frame_count);
    }
#endif

#if TOF_USE_I2C_READBACK
    s_i2c_prev_spi_ms = s_i2c_cur_spi_ms;
    s_i2c_prev_post_ms = s_i2c_cur_post_ms;
    s_i2c_prev_cycle_ms = HAL_GetTick() - task_start;
#endif
    tof_status_send_periodic();
#if TOF_FAST_VIDEO
    /* Leave room for the USB console during fast CSI acquisition. */
    if (s_use_csi) {
        uint32_t elapsed = HAL_GetTick() - task_start;
        if (elapsed < 50U) osDelay(((50U - elapsed) * osKernelGetTickFreq() + 999U) / 1000U);
    }
#endif
    if (spi_ret != 0) { s_last_error = spi_ret; return -4; }
    return 1;
}

int tof_stop(void)
{
    if (tof_manual_park() != 0) {
        return -1;
    }
    return 0;
}

int      tof_get_last_error(void)    { return s_last_error; }
uint32_t tof_get_dcmipp_error(void)  { return VL53L9_BOARD_DCMIPP_HANDLE->ErrorCode; }
uint32_t tof_get_frame_count(void)   { return s_frame_count; }
uint32_t tof_get_received_count(void){ return s_received_count; }
uint32_t tof_get_sensor_skipped(void){ return s_sensor_skipped; }
uint32_t tof_get_spi_failed(void)    { return s_spi_failed; }

const float *tof_get_depth(void)     { return TOF_FAST_VIDEO ? NULL : (const float *)postprocess_get_depth(); }
uint16_t     tof_get_resolution(void){ return postprocess_get_resolution(); }

#endif /* FEATURE_VL53L9 */
