/**
 *******************************************************************************
 * @file    vd55g1_stm32.c
 * @brief   VD55G1 平台适配层（L1）：厂商核心契约的 STM32 HAL 实现
 *
 * 职责：把 VD55G1_Ctx_t 的 10 个函数指针接到 Apollo 的 HAL/板级资源上，
 *       并提供 CSI Pipe1 的 RAW8->Y8 直通配置。整个文件只有薄薄一层，
 *       没有传感器寄存器知识（那是 L0 的），也没有引脚号/句柄名（那是 L2' 的）。
 *
 * 边界约定：
 *   1. 本文件不出现具体引脚号、外设句柄名、电气参数——一律取自 vd55g1_board.h；
 *   2. 本文件不 include CubeMX 生成的工程文件（main.h/gpio.h/stm32n6xx_it.h）；
 *      当前固件只启用一个传感器，本层接收 Pipe1 回调；
 *   3. 采集节奏、缓冲、上报属于 L3，见 Components/spi_link/Src/camera.c。
 *
 * 为什么不要 CMW：整包 CMW 假设自己的 BSP_I2C1_*、XSHUTDOWN(PA1)、
 * hi2c1 与 pipe 配置，与 Apollo 的 board_* 分层冲突；它带来的 write_array
 * 128 字节分块与配置默认值在这里各几十行就复现了（调研 §2）。
 *******************************************************************************
 */

#include "vd55g1_conf.h"

#if FEATURE_VD55G1

/* 硬件事实未确认前不许编译：防止拿推断的引脚去点硬件（见 vd55g1_conf.h）。 */
#if !VD55G1_BOARD_HW_CONFIRMED
#error "VD55G1 board facts are not confirmed: fill board_bus.h/board_csi.h cam0 rows, then set VD55G1_BOARD_HW_CONFIRMED=1"
#endif

#include "vd55g1_board.h"
#include "../Private/vd55g1_stm32.h"
#include "vd55g1.h"
#include "board_csi.h"


#include <stdarg.h>

#include <string.h>

/* ------------------------------------------------------------------------- */
/* 编译期查重                                                                  */
/* ------------------------------------------------------------------------- */

/* 控制面实际是 I2C：有人把 cam0 那行改成 SPI/I3C 时要在这里拦住，
 * 而不是运行时才发现根本没有对应的传输函数。用 _Static_assert 而非 #if：
 * BOARD_BUS_I2C 是枚举常量，#if 里会退化成 0。 */
_Static_assert(board_bus_kind(cam0) == BOARD_BUS_I2C,
               "vd55g1-port only implements an I2C control bus");
_Static_assert(board_csi_bitrate(cam0) == board_csi_bitrate(tof),
               "one D-PHY lane has one bitrate: cam0 and tof must agree");

/* ------------------------------------------------------------------------- */
/* 器件实例                                                                    */
/* ------------------------------------------------------------------------- */

static VD55G1_Ctx_t s_ctx;
static VD55G1_Config_t s_config;
static vd55g1_stm32_timing_t s_timing;
static volatile uint32_t s_frame_event;
static uint32_t s_last_error;
static int s_initialized;

/* I2C Mem 读写：16-bit 子地址，长度小端拼装与 CMW 版一致（vd55g1 寄存器按
 * little-endian 排列；model id 0x53354731 按 4 字节小端读回）。 */
static int i2c_read(uint16_t addr, uint8_t *buf, uint16_t len)
{
    if (HAL_I2C_Mem_Read(VD55G1_BOARD_BUS_HANDLE, VD55G1_BOARD_BUS_ADDR, addr,
                         I2C_MEMADD_SIZE_16BIT, buf, len,
                         VD55G1_BOARD_XFER_TIMEOUT) != HAL_OK) {
        s_last_error = 1;
        return -1;
    }
    return 0;
}

static int i2c_write(uint16_t addr, const uint8_t *buf, uint16_t len)
{
    if (HAL_I2C_Mem_Write(VD55G1_BOARD_BUS_HANDLE, VD55G1_BOARD_BUS_ADDR, addr,
                          I2C_MEMADD_SIZE_16BIT, (uint8_t *)buf, len,
                          VD55G1_BOARD_XFER_TIMEOUT) != HAL_OK) {
        s_last_error = 2;
        return -1;
    }
    return 0;
}

/* ---- VD55G1_Ctx_t 的 10 个回调 ------------------------------------------- */

static int cb_read8(struct VD55G1_Ctx *ctx, uint16_t addr, uint8_t *value)
{
    (void)ctx;
    return i2c_read(addr, value, 1);
}

static int cb_read16(struct VD55G1_Ctx *ctx, uint16_t addr, uint16_t *value)
{
    uint8_t b[2];
    int ret;
    (void)ctx;

    ret = i2c_read(addr, b, sizeof(b));
    if (ret) return ret;
    *value = (uint16_t)((b[1] << 8) | b[0]);
    return 0;
}

static int cb_read32(struct VD55G1_Ctx *ctx, uint16_t addr, uint32_t *value)
{
    uint8_t b[4];
    int ret;
    (void)ctx;

    ret = i2c_read(addr, b, sizeof(b));
    if (ret) return ret;
    *value = ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
             ((uint32_t)b[1] << 8)  | (uint32_t)b[0];
    return 0;
}

static int cb_write8(struct VD55G1_Ctx *ctx, uint16_t addr, uint8_t value)
{
    (void)ctx;
    return i2c_write(addr, &value, 1);
}

static int cb_write16(struct VD55G1_Ctx *ctx, uint16_t addr, uint16_t value)
{
    uint8_t b[2] = { (uint8_t)(value & 0xFF), (uint8_t)(value >> 8) };
    (void)ctx;
    return i2c_write(addr, b, sizeof(b));
}

static int cb_write32(struct VD55G1_Ctx *ctx, uint16_t addr, uint32_t value)
{
    uint8_t b[4] = {
        (uint8_t)(value & 0xFF),        (uint8_t)((value >> 8) & 0xFF),
        (uint8_t)((value >> 16) & 0xFF), (uint8_t)(value >> 24)
    };
    (void)ctx;
    return i2c_write(addr, b, sizeof(b));
}

/* patch 约 30 KB，按 128 字节分块——这是 CMW 适配层里真正值得保留的一点。 */
static int cb_write_array(struct VD55G1_Ctx *ctx, uint16_t addr,
                          uint8_t *data, int data_len)
{
    const uint16_t chunk = 128;
    int ret;
    (void)ctx;

    while (data_len > 0) {
        uint16_t n = (data_len < (int)chunk) ? (uint16_t)data_len : chunk;
        ret = i2c_write(addr, data, n);
        if (ret) return ret;
        addr += n;
        data += n;
        data_len -= n;
    }
    return 0;
}

static void cb_shutdown(struct VD55G1_Ctx *ctx, int value)
{
    (void)ctx;
    HAL_GPIO_WritePin(VD55G1_BOARD_RESET_PORT, VD55G1_BOARD_RESET_PIN,
                      value ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

static void cb_delay(struct VD55G1_Ctx *ctx, uint32_t ms)
{
    (void)ctx;
    HAL_Delay(ms);
}

static void cb_log(struct VD55G1_Ctx *ctx, int lvl, const char *fmt, va_list ap)
{
    (void)ctx;
    (void)lvl;
    (void)fmt;
    (void)ap;
}

static void attach_callbacks(void)
{
    s_ctx.shutdown_pin = cb_shutdown;
    s_ctx.read8  = cb_read8;  s_ctx.read16 = cb_read16;  s_ctx.read32 = cb_read32;
    s_ctx.write8 = cb_write8; s_ctx.write16 = cb_write16; s_ctx.write32 = cb_write32;
    s_ctx.write_array = cb_write_array;
    s_ctx.delay = cb_delay;
    s_ctx.log = cb_log;
    s_ctx.tick_ms = HAL_GetTick;
}

/* Only one sensor owns the HAL callback in each Appli build. */
void HAL_DCMIPP_PIPE_FrameEventCallback(DCMIPP_HandleTypeDef *handle, uint32_t pipe)
{
    if (handle != VD55G1_BOARD_DCMIPP_HANDLE || pipe != VD55G1_BOARD_CSI_PIPE) return;
    s_frame_event++;
}

/* ------------------------------------------------------------------------- */
/* 对外 API                                                                    */
/* ------------------------------------------------------------------------- */

static VD55G1_Res_t to_res(vd55g1_stm32_res_t res)
{
    switch (res) {
    case VD55G1_STM32_RES_QVGA_320_240: return VD55G1_RES_QVGA_320_240;
    case VD55G1_STM32_RES_VGA_640_480:  return VD55G1_RES_VGA_640_480;
    case VD55G1_STM32_RES_SXGA_800_600: return VD55G1_RES_SXGA_800_600;
    case VD55G1_STM32_RES_FULL_804_704: return VD55G1_RES_FULL_804_704;
    default: return VD55G1_RES_QVGA_320_240;
    }
}

static VD55G1_MirrorFlip_t to_flip(vd55g1_stm32_flip_t flip)
{
    switch (flip) {
    case VD55G1_STM32_FLIP_V:    return VD55G1_FLIP;
    case VD55G1_STM32_FLIP_H:    return VD55G1_MIRROR;
    case VD55G1_STM32_FLIP_BOTH: return VD55G1_MIRROR_FLIP;
    default: return VD55G1_MIRROR_FLIP_NONE;
    }
}

int vd55g1_stm32_init(uint32_t xin_hz, vd55g1_stm32_res_t res, int fps,
                      vd55g1_stm32_flip_t flip)
{
    int i;
    int ret;

    if (s_initialized) return 0;

    //挂接bsp函数
    attach_callbacks();
    memset(&s_config, 0, sizeof(s_config));
    s_config.ext_clock_freq_in_hz = (xin_hz != 0) ? (int)xin_hz : (int)VD55G1_BOARD_XIN_HZ;
    s_config.resolution = to_res(res);
    s_config.frame_rate = fps;
    s_config.flip_mirror_mode = to_flip(flip);
    s_config.patgen = VD55G1_PATGEN_DISABLE;
    s_config.flicker = VD55G1_FLICKER_FREE_NONE;
    s_config.out_itf.data_rate_in_mps = (int)VD55G1_BOARD_DEFAULT_DATARATE;
    s_config.out_itf.clock_lane_swap_enable = VD55G1_BOARD_DEFAULT_LANE_SWAP;
    s_config.out_itf.data_lane_swap_enable = VD55G1_BOARD_DEFAULT_LANE_SWAP;
    s_config.awu.is_enable = 0;
    for (i = 0; i < VD55G1_GPIO_NB; i++) {
        s_config.gpio_ctrl[i] = VD55G1_GPIO_GPIO_IN;
    }

    ret = VD55G1_Init(&s_ctx, &s_config);
    if (ret) {
        s_last_error = (uint32_t)ret;
        return ret;
    }

    s_frame_event = 0;
    s_initialized = 1;
    return 0;
}

int vd55g1_stm32_read_id(uint32_t *id)
{
    uint8_t b[4];

    if (!id || !s_initialized) return -1;
    if (i2c_read(0x0000, b, sizeof(b))) return -1;
    *id = ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
          ((uint32_t)b[1] << 8)  | (uint32_t)b[0];
    return (*id == VD55G1_BOARD_CHIP_ID) ? 0 : -1;
}

static int s_resume_enabled;

void vd55g1_stm32_set_resume_enabled(int enabled)
{
    s_resume_enabled = enabled;
}

int vd55g1_stm32_start(void)
{
    int ret;

    if (!s_initialized) return -1;
    ret = s_resume_enabled ? VD55G1_Resume(&s_ctx) : VD55G1_Start(&s_ctx);
    s_timing.start_done_tick_ms = HAL_GetTick();
    s_timing.setup_reused = s_ctx.setup_reused;
    s_timing.setup_ms = s_ctx.setup_ms;
    s_timing.stream_cmd_tick_ms = s_ctx.stream_cmd_tick_ms;
    if (ret) s_last_error = (uint32_t)ret;
    return ret;
}

void vd55g1_stm32_set_stop_poll_ms(uint32_t ms)
{
    s_ctx.stop_poll_ms = (ms == 2U) ? 2U : 0U;
}

int vd55g1_stm32_stop(void)
{
    if (!s_initialized) return 0;
    const uint32_t begin = HAL_GetTick();
    const int ret = VD55G1_Stop(&s_ctx);
    s_timing.stream_stop_ms = HAL_GetTick() - begin;
    s_timing.stop_ack_ms = s_ctx.stop_ack_ms;
    s_timing.stop_standby_ms = s_ctx.stop_standby_ms;
    return ret;
}

int vd55g1_stm32_deinit(void)
{
    if (!s_initialized) return 0;
    s_initialized = 0;
    return VD55G1_DeInit(&s_ctx);
}

int vd55g1_stm32_set_flip(vd55g1_stm32_flip_t flip)
{
    if (!s_initialized) return -1;
    return VD55G1_SetFlipMirrorMode(&s_ctx, to_flip(flip));
}

int vd55g1_stm32_set_brightness(int level)
{
    if (!s_initialized) return -1;
    return VD55G1_SetBrightnessLevel(&s_ctx, level);
}

int vd55g1_stm32_set_test_pattern(int mode)
{
    VD55G1_PatGen_t patgen;

    if (!s_initialized) return -1;
    switch (mode) {
    case 0: patgen = VD55G1_PATGEN_DISABLE;            break;
    case 1: patgen = VD55G1_PATGEN_DIAGONAL_GRAYSCALE; break;
    case 2: patgen = VD55G1_PATGEN_PSEUDO_RANDOM;      break;
    default: return -1;
    }

    /* patgen 只在 Setup 阶段写入且寄存器是 L0 私有的；用保存的配置重跑
     * Init 让新值生效。代价是一次 patch 上传，仅用于 bring-up。 */
    if (VD55G1_Stop(&s_ctx)) return -1;
    s_config.patgen = patgen;
    s_initialized = 0;

    /* 反查当前枚举值，避免重新 Init 时把分辨率/翻转悄悄改回默认。 */
    {
        vd55g1_stm32_res_t res = VD55G1_STM32_RES_FULL_804_704;
        vd55g1_stm32_flip_t flip = VD55G1_STM32_FLIP_NONE;

        switch (s_config.resolution) {
        case VD55G1_RES_QVGA_320_240: res = VD55G1_STM32_RES_QVGA_320_240; break;
        case VD55G1_RES_VGA_640_480:  res = VD55G1_STM32_RES_VGA_640_480;  break;
        case VD55G1_RES_SXGA_800_600: res = VD55G1_STM32_RES_SXGA_800_600; break;
        default: break;
        }
        switch (s_config.flip_mirror_mode) {
        case VD55G1_FLIP:         flip = VD55G1_STM32_FLIP_V;    break;
        case VD55G1_MIRROR:       flip = VD55G1_STM32_FLIP_H;    break;
        case VD55G1_MIRROR_FLIP:  flip = VD55G1_STM32_FLIP_BOTH; break;
        default: break;
        }
        return vd55g1_stm32_init((uint32_t)s_config.ext_clock_freq_in_hz,
                                 res, s_config.frame_rate, flip);
    }
}

int vd55g1_stm32_pipe_start(uint8_t *framebuf, uint32_t pitch,
                            uint32_t width, uint32_t height)
{
    DCMIPP_CSI_PIPE_ConfTypeDef csi_pipe = {0};
    DCMIPP_PipeConfTypeDef pipe = {0};
    (void)width;
    (void)height;

    if (!framebuf || pitch == 0) return -1;
    //TODO：2.  是否有必要在这里重新定义 还是用dcmipp.c 自动生成的
    /* CSI 侧：RAW8 / DTIDA，VC0。全局 PHY 速率与 lane 数已在 MX_DCMIPP_Init
     * 按 tof 的 1.0 Gbps / 1 lane 配好，两颗一致，这里不重复配置（改了会互相踩）。 */
    csi_pipe.DataTypeMode = DCMIPP_DTMODE_DTIDA;
    csi_pipe.DataTypeIDA  = VD55G1_BOARD_CSI_DT;
    csi_pipe.DataTypeIDB  = 0;
    if (HAL_DCMIPP_CSI_PIPE_SetConfig(VD55G1_BOARD_DCMIPP_HANDLE,
                                      VD55G1_BOARD_CSI_PIPE, &csi_pipe) != HAL_OK) {
        return -1;
    }

    /* 数据面直通：RAW8 -> MONO_Y8_G8_1，不开 ISP。
     * pitch 按照 32 字节对齐 */
    pipe.FrameRate        = DCMIPP_FRAME_RATE_ALL;
    pipe.PixelPackerFormat = DCMIPP_PIXEL_PACKER_FORMAT_MONO_Y8_G8_1;
    //TODO：1.  Y8 数据 就是黑白数据 请调研一下 现在的数据格式排布 确定最终格式
    pipe.PixelPipePitch   = (pitch + 31U) & ~31U;
    if (HAL_DCMIPP_PIPE_SetConfig(VD55G1_BOARD_DCMIPP_HANDLE,
                                  VD55G1_BOARD_CSI_PIPE, &pipe) != HAL_OK) {
        return -1;
    }

    s_frame_event = 0;
    board_csi_capture_arm(BOARD_SENSOR_CAM0);
    if (HAL_DCMIPP_CSI_PIPE_Start(VD55G1_BOARD_DCMIPP_HANDLE,
                                  VD55G1_BOARD_CSI_PIPE, VD55G1_BOARD_CSI_VC,
                                  (uint32_t)(uintptr_t)framebuf,
                                  DCMIPP_MODE_SNAPSHOT) != HAL_OK) {
        return -1;
    }
    return 0;
}

int vd55g1_stm32_pipe_stop(void)
{
    const uint32_t begin = HAL_GetTick();
    const HAL_StatusTypeDef ret = HAL_DCMIPP_CSI_PIPE_Stop(VD55G1_BOARD_DCMIPP_HANDLE,
                                                         VD55G1_BOARD_CSI_PIPE,
                                                         VD55G1_BOARD_CSI_VC);
    s_timing.pipe_stop_ms = HAL_GetTick() - begin;
    return (ret == HAL_OK) ? 0 : -1;
}

void vd55g1_stm32_get_timing(vd55g1_stm32_timing_t *out)
{
    *out = s_timing;
}

uint32_t vd55g1_stm32_last_error(void)
{
    return s_last_error;
}

int vd55g1_stm32_take_frame(void)
{
    if (!s_frame_event) return 0;
    s_frame_event--;
    return 1;
}

#endif /* FEATURE_VD55G1 */
