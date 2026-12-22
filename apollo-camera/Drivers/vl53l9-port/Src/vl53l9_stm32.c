/**
 *******************************************************************************
 * @file    vl53l9_stm32.c
 * @brief   VL53L9 平台适配层（L1）：厂商核心契约的 STM32 HAL 实现
 *
 * 职责：实现 L0 厂商核心要求的寄存器访问（vl53l9_read 与 vl53l9_write 系列）
 *       及 interface.h 定义的 platform_* 契约。
 *
 * 边界约定（违反任一条都会重新耦合驱动与工程）：
 *   1. 本文件不出现具体引脚号、外设句柄名、电气参数——一律取自
 *      vl53l9_board.h（L2）。
 *   2. 本文件不 include CubeMX 生成的工程文件（main.h / gpio.h /
 *      stm32n6xx_it.h）。EXTI0 与 CSI 的 IRQHandler 由 .ioc 生成，经 HAL
 *      weak 回调（HAL_GPIO_EXTI_Rising_Callback / HAL_DCMIPP_*_Callback）
 *      分发至此，stm32n6xx_it.c 无需增改。
 *   3. 用例逻辑（采帧节奏、后处理、上报）不属于本层，见 Components/tof。
 *******************************************************************************
 */

#include "vl53l9_conf.h"

#if FEATURE_VL53L9

#include "vl53l9_board.h"
#include "interface.h"
#include "vl53l9_device.h"
#include "vl53l9_platform.h"
#include "vl53l9.h"
#include "vl53l9_reg.h"
#include <string.h>

/* ------------------------------------------------------------------------- */
/* 器件实例（全部字段取自板级绑定）                                            */
/* ------------------------------------------------------------------------- */

vl53l9_device_t device[NB_DEVICES] = {
    {
        .bus        = VL53L9_BOARD_BUS_HANDLE,
        .bus_type   = VL53L9_BOARD_BUS_TYPE,
        .address    = VL53L9_BOARD_I2C_ADDR,
        .vdda       = VL53L9_BOARD_VDDA,
        .vddio      = VL53L9_BOARD_VDDIO,
        .ext_clock  = VL53L9_BOARD_EXT_CLOCK_HZ,
        .intr       = { .pin = VL53L9_BOARD_INT_PIN,  .port = VL53L9_BOARD_INT_PORT },
        .xshut      = { .pin = VL53L9_BOARD_XSHUT_PIN, .port = VL53L9_BOARD_XSHUT_PORT },
    },
};

/* 控制面用哪种总线是**板级分配**（board_bus.h 的 KIND 行），不是芯片属性。
 * 本适配层只实现了 I2C 读写原语，所以有人把 tof 那行改成 SPI/I3C 时，
 * 要在编译期就拦住，而不是等到运行时发现根本没有对应的传输函数。
 * 用 _Static_assert 而不是 #if：BOARD_BUS_I2C 是枚举常量，#if 里会退化成 0。 */
_Static_assert(board_bus_kind(tof) == BOARD_BUS_I2C,
               "vl53l9-port only implements an I2C control bus; add the xfer ops first");

/* ------------------------------------------------------------------------- */
/* 平台事件标志                                                               */
/* ------------------------------------------------------------------------- */

volatile platform_event_t platform_evt;

/* ------------------------------------------------------------------------- */
/* 测距档位（profile）                                                        */
/* ------------------------------------------------------------------------- */

#define USEC_PER_SEC           (1000000U)
#define FPS_TO_FRAME_PERIOD(x) ((uint32_t)((1.0f / (float)(x)) * USEC_PER_SEC))

vl53l9_profile_t g_ranging_profiles[VL53L9_NB_USECASES] = {
    {
        .id = VL53L9_USECASE_AR_RANGE,
        .sync = VL53L9_SYNC_AUTONOMOUS,
        .power = VL53L9_POWER_REGULAR,
        .context = VL53L9_CONTEXT_LONG,
        .frame_period_us = FPS_TO_FRAME_PERIOD(30),
        .binning = 2,
        .exposure_ms = 8,
    },
    {
        .id = VL53L9_USECASE_AR_PRECISION,
        .sync = VL53L9_SYNC_AUTONOMOUS,
        .power = VL53L9_POWER_REGULAR,
        .context = VL53L9_CONTEXT_SHORT,
        .frame_period_us = FPS_TO_FRAME_PERIOD(30),
        .binning = 2,
        .exposure_ms = 10,
    },
    {
        .id = VL53L9_USECASE_AF_RANGE,
        .sync = VL53L9_SYNC_AUTONOMOUS,
        .power = VL53L9_POWER_REGULAR,
        .context = VL53L9_CONTEXT_LONG,
        .frame_period_us = FPS_TO_FRAME_PERIOD(30),
        .binning = 4,
        .exposure_ms = 4,
    },
    {
        .id = VL53L9_USECASE_AF,
        .sync = VL53L9_SYNC_AUTONOMOUS,
        .power = VL53L9_POWER_REGULAR,
        .context = VL53L9_CONTEXT_SHORT,
        .frame_period_us = FPS_TO_FRAME_PERIOD(30),
        .binning = 4,
        .exposure_ms = 5,
    },
};

int platform_set_profile(vl53l9_device_t *p_dev, vl53l9_profile_t *p_profile)
{
    int ret;

    ret = vl53l9_set_sync_mode(p_dev, p_profile->sync);
    if (ret) return ret;
    ret = vl53l9_set_power_mode(p_dev, p_profile->power);
    if (ret) return ret;
    ret = vl53l9_set_frame_period(p_dev, p_profile->frame_period_us);
    if (ret) return ret;
    ret = vl53l9_set_context(p_dev, p_profile->context);
    if (ret) return ret;
    ret = vl53l9_set_binning(p_dev, p_profile->context, p_profile->binning);
    if (ret) return ret;
    ret = vl53l9_set_exposure(p_dev, p_profile->context, p_profile->exposure_ms);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* 寄存器访问通路（I2C）                                                      */
/* ------------------------------------------------------------------------- */

int vl53l9_read(void *const p_dev, uint16_t address, uint8_t *p_values, uint32_t size)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL || p_values == NULL || size == 0) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Read(p_device->bus, p_device->address, address,
                         I2C_MEMADD_SIZE_16BIT, p_values, size,
                         VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_read8(void *const p_dev, uint16_t address, uint8_t *p_value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL || p_value == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Read(p_device->bus, p_device->address, address,
                         I2C_MEMADD_SIZE_16BIT, p_value, sizeof(*p_value),
                         VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_read16(void *const p_dev, uint16_t address, uint16_t *p_value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL || p_value == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Read(p_device->bus, p_device->address, address,
                         I2C_MEMADD_SIZE_16BIT, (uint8_t *)p_value,
                         sizeof(*p_value), VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_read32(void *const p_dev, uint16_t address, uint32_t *p_value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL || p_value == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Read(p_device->bus, p_device->address, address,
                         I2C_MEMADD_SIZE_16BIT, (uint8_t *)p_value,
                         sizeof(*p_value), VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_read_async(void *const p_dev, uint16_t address, volatile uint8_t *p_values, uint32_t size)
{
    (void)p_dev;
    (void)address;
    (void)p_values;
    (void)size;
    /* 异步读只对 I3C 有意义；CSI 输出通路下不使用 */
    return VL53L9_ERROR_PLATFORM;
}

int vl53l9_write(void *const p_dev, uint16_t address, uint8_t *p_values, uint32_t size)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL || p_values == NULL || size == 0) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Write(p_device->bus, p_device->address, address,
                          I2C_MEMADD_SIZE_16BIT, p_values, size,
                          VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_write8(void *const p_dev, uint16_t address, uint8_t value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Write(p_device->bus, p_device->address, address,
                          I2C_MEMADD_SIZE_16BIT, &value, sizeof(value),
                          VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_write16(void *const p_dev, uint16_t address, uint16_t value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Write(p_device->bus, p_device->address, address,
                          I2C_MEMADD_SIZE_16BIT, (uint8_t *)&value,
                          sizeof(value), VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_write32(void *const p_dev, uint16_t address, uint32_t value)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;

    if (p_device == NULL) {
        return VL53L9_ERROR_INVALID_PARAM;
    }

    if (HAL_I2C_Mem_Write(p_device->bus, p_device->address, address,
                          I2C_MEMADD_SIZE_16BIT, (uint8_t *)&value,
                          sizeof(value), VL53L9_BOARD_XFER_TIMEOUT) != HAL_OK) {
        return VL53L9_ERROR_PLATFORM;
    }
    return VL53L9_ERROR_NONE;
}

int vl53l9_wait_ms(void *const p_dev, uint32_t delay_ms)
{
    (void)p_dev;
    HAL_Delay(delay_ms);
    return VL53L9_ERROR_NONE;
}

int vl53l9_get_config_vddio(void *const p_dev, vl53l9_vddio_t *voltage)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;
    *voltage = p_device->vddio;
    return VL53L9_ERROR_NONE;
}

int vl53l9_get_config_vdda(void *const p_dev, vl53l9_vdda_t *voltage)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;
    *voltage = p_device->vdda;
    return VL53L9_ERROR_NONE;
}

int vl53l9_get_config_ext_clock(void *const p_dev, uint32_t *ext_clock)
{
    vl53l9_device_t *p_device = (vl53l9_device_t *)p_dev;
    *ext_clock = p_device->ext_clock;
    return VL53L9_ERROR_NONE;
}

/* ------------------------------------------------------------------------- */
/* 平台工具                                                                   */
/* ------------------------------------------------------------------------- */

int platform_get_version(platform_version_t *version)
{
    version->interface = (_version_t){ .major = INTERFACE_MAJOR, .minor = INTERFACE_MINOR, .patch = INTERFACE_PATCH };
    version->firmware  = (_version_t){ .major = 0, .minor = 6, .patch = 0 };
    version->driver    = (_version_t){ .major = VL53L9_CORE_MAJOR, .minor = VL53L9_CORE_MINOR, .patch = VL53L9_CORE_PATCH };
    strncpy(version->board_name, VL53L9_BOARD_NAME, BOARD_NAME_STR_SIZE);
    return 0;
}

int platform_set_device_address(uint8_t id, uint8_t address)
{
    if (device[id].bus_type == PLATFORM_BUS_I2C) {
        device[id].address = (uint8_t)(address & 0xFEU);
        return 0;
    }
    return -1;
}

int platform_power_reset(uint8_t id)
{
    HAL_GPIO_WritePin((GPIO_TypeDef *)device[id].xshut.port, device[id].xshut.pin, GPIO_PIN_RESET);
    HAL_Delay(VL53L9_BOARD_XSHUT_PULSE_MS);
    HAL_GPIO_WritePin((GPIO_TypeDef *)device[id].xshut.port, device[id].xshut.pin, GPIO_PIN_SET);
    HAL_Delay(VL53L9_BOARD_XSHUT_PULSE_MS);
    return 0;
}

int platform_power_enable(uint8_t id)
{
    HAL_GPIO_WritePin((GPIO_TypeDef *)device[id].xshut.port, device[id].xshut.pin, GPIO_PIN_SET);
    HAL_Delay(VL53L9_BOARD_XSHUT_PULSE_MS);
    return 0;
}

int platform_power_disable(uint8_t id)
{
    HAL_GPIO_WritePin((GPIO_TypeDef *)device[id].xshut.port, device[id].xshut.pin, GPIO_PIN_RESET);
    HAL_Delay(VL53L9_BOARD_XSHUT_PULSE_MS);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CSI pipe 管理                                                              */
/* ------------------------------------------------------------------------- */

int platform_reset_csi_pipe(void)
{
    if (HAL_OK != DCMIPP_ReinitCSI()) {
        return -1;
    }
    return 0;
}

int platform_start_csi_pipe(uint8_t *buff_csi)
{
    /* 清掉上一帧残留的 SOF 标志，避免新 snapshot 先被旧事件唤醒。 */
    board_csi_capture_arm(BOARD_SENSOR_TOF);

    /* Snapshot：收满一帧即停，任务处理完私有副本后再重挂。
     * 这样阻塞式 SPI 发送期间 DMA 不会覆写正在读的缓冲。 */
    if (HAL_OK != HAL_DCMIPP_CSI_PIPE_Start(VL53L9_BOARD_DCMIPP_HANDLE, VL53L9_BOARD_CSI_PIPE,
                                            VL53L9_BOARD_CSI_VC,
                                            (uint32_t)buff_csi, DCMIPP_MODE_SNAPSHOT)) {
        return -1;
    }
    return 0;
}

int platform_stop_csi_pipe(void)
{
    if (HAL_OK != HAL_DCMIPP_CSI_PIPE_Stop(VL53L9_BOARD_DCMIPP_HANDLE, VL53L9_BOARD_CSI_PIPE,
                                           VL53L9_BOARD_CSI_VC)) {
        return -1;
    }
    return 0;
}

/* 本路 pipe 此刻是否占着一次采集（CMSR1.P0CPTACT）。
 * HAL_DCMIPP_CSI_PIPE_Stop() 死等这个位归零；空挂的 pipe 永远等不到。 */
int platform_csi_pipe_busy(void)
{
    const DCMIPP_HandleTypeDef *p_dcmipp = VL53L9_BOARD_DCMIPP_HANDLE;

    if (VL53L9_BOARD_CSI_PIPE != DCMIPP_PIPE0) {
        return -1;
    }
    return ((p_dcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P0CPTACT) != 0U) ? 1 : 0;
}

/* 强制解挂 snapshot pipe：撤捕获请求 → 关 pipe 使能与中断 → 复位 HAL 软件状态。
 * HAL_DCMIPP_CSI_PIPE_Stop() 在空挂时会超时返回 HAL_ERROR 且不更新 PipeState，
 * Pipe0 会永久停在 BUSY，后续 DCMIPP_ReinitCSI() 的前置检查全部被拒。 */
#define VL53L9_PIPE_ABORT_WAIT_MS (20U)

int platform_abort_csi_pipe(void)
{
    DCMIPP_HandleTypeDef *p_dcmipp = VL53L9_BOARD_DCMIPP_HANDLE;
    uint32_t tickstart = HAL_GetTick();

    if (VL53L9_BOARD_CSI_PIPE != DCMIPP_PIPE0) {
        return -1;
    }

    CLEAR_BIT(p_dcmipp->Instance->P0FCTCR, DCMIPP_P0FCTCR_CPTREQ);
    while ((p_dcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P0CPTACT) != 0U) {
        if ((HAL_GetTick() - tickstart) > VL53L9_PIPE_ABORT_WAIT_MS) {
            break;
        }
    }
    CLEAR_BIT(p_dcmipp->Instance->P0FSCR, DCMIPP_P0FSCR_PIPEN);
    __HAL_DCMIPP_DISABLE_IT(p_dcmipp, DCMIPP_IT_PIPE0_FRAME | DCMIPP_IT_PIPE0_VSYNC |
                                        DCMIPP_IT_PIPE0_LINE | DCMIPP_IT_PIPE0_LIMIT |
                                        DCMIPP_IT_PIPE0_OVR);
    p_dcmipp->PipeState[VL53L9_BOARD_CSI_PIPE] = HAL_DCMIPP_PIPE_STATE_READY;
    if (p_dcmipp->State == HAL_DCMIPP_STATE_ERROR || p_dcmipp->State == HAL_DCMIPP_STATE_BUSY)
    {
        p_dcmipp->State = HAL_DCMIPP_STATE_READY;
    }
    return 0;
}

/* 只读状态快照（UM3683 Table 7/8/16/17 的寄存器地址）。 */
int platform_probe_status(uint8_t id, platform_status_t *p_status)
{
    vl53l9_device_t *p_device;
    uint8_t byte = 0U;
    uint16_t word = 0U;
    uint32_t dword = 0U;
    int ret;
    int err = 0;

    if (p_status == NULL || id >= NB_DEVICES) {
        return -1;
    }
    p_device = &device[id];

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_SYSTEM_FSM, &byte);
    if (ret) { err = ret; }
    p_status->fsm = byte;

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_COMMAND_ERROR, &byte);
    if (ret) { err = ret; }
    p_status->cmd_error = byte;

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_FRAME_READY, &byte);
    if (ret) { err = ret; }
    p_status->frame_ready = (uint8_t)(byte & VL53L9_REGFIELD_FRAME_READY);

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_SYNCHRO, &byte);
    if (ret) { err = ret; }
    p_status->sync_mode = (uint8_t)(byte & 0x3U);

    ret = vl53l9_read16(p_device, VL53L9_REGADDR_ERROR_CODE, &word);
    if (ret) { err = ret; }
    p_status->error_code = word;

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_ERROR_STATUS, &byte);
    if (ret) { err = ret; }
    p_status->error_status = byte;

    ret = vl53l9_read32(p_device, VL53L9_REGADDR_FRAME_COUNTER, &dword);
    if (ret) { err = ret; }
    p_status->frame_counter = dword;

    ret = vl53l9_read8(p_device, VL53L9_REGADDR_FRAME_SIGNALING_MODE, &byte);
    if (ret) { err = ret; }
    p_status->signaling = (uint8_t)(byte & 0x1U);

    p_status->intr_level = (uint8_t)HAL_GPIO_ReadPin((GPIO_TypeDef *)p_device->intr.port,
                                                    p_device->intr.pin);
    return err ? -1 : 0;
}

/* ------------------------------------------------------------------------- */
/* 事件管理                                                                   */
/* ------------------------------------------------------------------------- */

int platform_enable_event(platform_event_t plt_evt)
{
    switch (plt_evt) {
    case PLATFORM_GPIO_IT_EVT:
        platform_evt &= ~PLATFORM_GPIO_IT_EVT;
        HAL_NVIC_EnableIRQ(VL53L9_BOARD_INT_IRQn);
        break;
    case PLATFORM_CAM_PIPE_FRAME_EVT:
        platform_evt &= ~PLATFORM_CAM_PIPE_FRAME_EVT;
        HAL_NVIC_EnableIRQ(VL53L9_BOARD_CSI_IRQn);
        break;
    default:
        return -1;
    }
    return 0;
}

int platform_disable_event(platform_event_t plt_evt)
{
    switch (plt_evt) {
    case PLATFORM_GPIO_IT_EVT:
        HAL_NVIC_DisableIRQ(VL53L9_BOARD_INT_IRQn);
        platform_evt &= ~PLATFORM_GPIO_IT_EVT;
        break;
    case PLATFORM_CAM_PIPE_FRAME_EVT:
        HAL_NVIC_DisableIRQ(VL53L9_BOARD_CSI_IRQn);
        platform_evt &= ~PLATFORM_CAM_PIPE_FRAME_EVT;
        break;
    default:
        return -1;
    }
    return 0;
}

int platform_acknowledge_event(platform_event_t plt_evt)
{
    switch (plt_evt) {
    case PLATFORM_GPIO_IT_EVT:
        platform_evt &= ~PLATFORM_GPIO_IT_EVT;
        break;
    case PLATFORM_CAM_PIPE_FRAME_EVT:
        platform_evt &= ~PLATFORM_CAM_PIPE_FRAME_EVT;
        break;
    default:
        return -1;
    }
    return 0;
}

static int _timeout_expire(uint32_t to_start, uint32_t to_value)
{
    uint32_t current = HAL_GetTick();
    return current >= to_start ? (current - to_start) >= to_value
                               : (current + (0xffffffff - to_start) + 1) >= to_value;
}

int platform_wait_for_event(platform_event_t plt_evt, uint32_t to_ms)
{
    uint32_t to_start = HAL_GetTick();

    while (!(plt_evt & platform_evt) && !_timeout_expire(to_start, to_ms)) {
    }

    if (!(plt_evt & platform_evt)) {
        return -1;
    }
    return 0;
}

int platform_get_event_status(platform_event_t plt_evt, bool *active)
{
    *active = (platform_evt & plt_evt) ? true : false;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 性能计时（DWT 周期计数器）                                                  */
/* ------------------------------------------------------------------------- */

int platform_profiler_enable(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    return 0;
}

int platform_profiler_disable(void)
{
    return 0;
}

uint32_t platform_profiler_get_timestamp(void)
{
    return DWT->CYCCNT;
}

uint32_t platform_profiler_convert_to_us(uint32_t timestamp)
{
    uint32_t tick_per_1us = SystemCoreClock / 1000000U;
    return timestamp / tick_per_1us;
}

/* ------------------------------------------------------------------------- */
/* GPIO 控制                                                                  */
/* ------------------------------------------------------------------------- */

int platform_ctrl_gpio(platform_gpio_t gpio, platform_gpio_state_t state)
{
    switch (state) {
    case PLATFORM_GPIO_STATE_RESET:
        HAL_GPIO_WritePin(gpio.port, gpio.pin, GPIO_PIN_RESET);
        break;
    case PLATFORM_GPIO_STATE_SET:
        HAL_GPIO_WritePin(gpio.port, gpio.pin, GPIO_PIN_SET);
        break;
    case PLATFORM_GPIO_STATE_TOGGLE:
        HAL_GPIO_TogglePin(gpio.port, gpio.pin);
        break;
    default:
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* HAL weak 回调：这是驱动获取中断的唯一入口，base 的 it.c 因此无需改动         */
/* ------------------------------------------------------------------------- */

void HAL_DCMIPP_PIPE_FrameEventCallback(DCMIPP_HandleTypeDef *phdcmipp, uint32_t Pipe)
{
    (void)phdcmipp;
    if (Pipe == VL53L9_BOARD_CSI_PIPE) {
        platform_evt |= PLATFORM_CAM_PIPE_FRAME_EVT;
    }
}

/* 帧就绪中断的实际分发由 HAL_GPIO_EXTI_IRQHandler() 按 EXTI 的边沿状态位决定
 * （实测 stm32n6xx_hal_gpio.c:676-690：先查 Rising 置位再查 Falling 置位，
 * 分别调 HAL_GPIO_EXTI_Rising_Callback / HAL_GPIO_EXTI_Falling_Callback）。
 * 本板 PD0 在 CubeMX 里配的是 GPIO_MODE_IT_FALLING（实测 Appli/Core/Src/gpio.c:58），
 * 所以只有 Falling 那份回调会被调用；此前本文件只实现 Rising，开态下
 * PLATFORM_GPIO_IT_EVT 永远置不起来，tof_task() 每帧都耗满 1 s 超时。
 * 两个边沿都接进同一个 helper：置位是幂等的 OR，多接一份不会重复计数，
 * 却能让 .ioc 将来改成 RISING_FALLING 时不必回来动驱动。 */
static void tof_irq_arrived(uint16_t GPIO_Pin)
{
    for (int i = 0; i < NB_DEVICES; i++) {
        if (GPIO_Pin == device[i].intr.pin) {
            platform_evt |= PLATFORM_GPIO_IT_EVT;
        }
    }
}

void HAL_GPIO_EXTI_Falling_Callback(uint16_t GPIO_Pin)
{
    tof_irq_arrived(GPIO_Pin);
}

void HAL_GPIO_EXTI_Rising_Callback(uint16_t GPIO_Pin)
{
    tof_irq_arrived(GPIO_Pin);
}

#endif /* FEATURE_VL53L9 */
