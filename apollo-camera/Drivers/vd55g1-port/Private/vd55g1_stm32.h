/**
 *******************************************************************************
 * @file    vd55g1_stm32.h
 * @brief   VD55G1 平台适配层对外接口（L1）
 *
 * 这是 L3 用例层唯一需要 include 的本驱动头文件。L0 的 vd55g1.h 只在
 * vd55g1_stm32.c 内部使用，用例层不直接碰 VD55G1_Ctx_t 的寄存器级 API。
 *
 * 返回码沿用 L0：0 成功，非 0 失败（具体错误码由 L0 定义）。
 *******************************************************************************
 */

#ifndef VD55G1_STM32_H
#define VD55G1_STM32_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VD55G1_STM32_RES_QVGA_320_240 = 0,
    VD55G1_STM32_RES_VGA_640_480,
    VD55G1_STM32_RES_SXGA_800_600,
    VD55G1_STM32_RES_FULL_804_704,
} vd55g1_stm32_res_t;

typedef enum {
    VD55G1_STM32_FLIP_NONE = 0,
    VD55G1_STM32_FLIP_V,
    VD55G1_STM32_FLIP_H,
    VD55G1_STM32_FLIP_BOTH,
} vd55g1_stm32_flip_t;

/** @brief 上电、复位、patch 上传、FSM 到 SW_STBY。成功后传感器处于 IDLE。
 *  @note 内部用 HAL_Delay，须在调度器启动前调用（同 tof_init）。 */
int vd55g1_stm32_init(uint32_t xin_hz, vd55g1_stm32_res_t res, int fps,
                      vd55g1_stm32_flip_t flip);

/** @brief 读 model ID（0x0000），bring-up 第一步；期望 VD55G1_BOARD_CHIP_ID */
int vd55g1_stm32_read_id(uint32_t *id);

/** @brief 配置输出寄存器并起流（VD55G1_Start：Setup + StartStreaming） */
int vd55g1_stm32_start(void);

/* Test opt-in: allow reusing sensor configuration on subsequent starts. */
void vd55g1_stm32_set_resume_enabled(int enabled);
/* Test opt-in: 2 requests fast stop polling; any other value restores 10 ms. */
void vd55g1_stm32_set_stop_poll_ms(uint32_t ms);

/** @brief 停流（VD55G1_Stop） */
int vd55g1_stm32_stop(void);

typedef struct {
    int setup_reused;
    uint32_t setup_ms;
    uint32_t stream_cmd_tick_ms;
    uint32_t start_done_tick_ms;
    uint32_t pipe_stop_ms;
    uint32_t stream_stop_ms;
    uint32_t stop_ack_ms;      /* UINT32_MAX if not reached */
    uint32_t stop_standby_ms;  /* UINT32_MAX if not reached */
} vd55g1_stm32_timing_t;

/* Read after a successful start and the ensuing stop. Ticks use HAL_GetTick. */
void vd55g1_stm32_get_timing(vd55g1_stm32_timing_t *out);

/** @brief 掉电（VD55G1_DeInit：拉低复位） */
int vd55g1_stm32_deinit(void);

/** @brief 运行时翻转，不重新 boot */
int vd55g1_stm32_set_flip(vd55g1_stm32_flip_t flip);

/** @brief 亮度档 0–100（传感器内部 ISP 的 brightness，非曝光寄存器） */
int vd55g1_stm32_set_brightness(int level);

/** @brief 打开/关闭测试图（bring-up 用：0 关 / 1 对角灰度 / 2 伪随机）
 *  @note patgen 寄存器是 L0 私有的，只在 Init 时写入；本函数会用保存的配置
 *        重新跑一遍 Init（含 patch 上传，约 0.6–0.9 s），不要在运行中频繁调用。 */
int vd55g1_stm32_set_test_pattern(int mode);

/** @brief 配置并启动 DCMIPP Pipe1（RAW8 -> MONO_Y8_G8_1），framebuf 需 32 字节对齐 */
int vd55g1_stm32_pipe_start(uint8_t *framebuf, uint32_t pitch, uint32_t width, uint32_t height);

/** @brief 停掉 DCMIPP Pipe1 */
int vd55g1_stm32_pipe_stop(void);

/** @brief 本层最后的错误码，供失败时打印（0 表示无错误） */
uint32_t vd55g1_stm32_last_error(void);

/** @brief 查询一帧就绪标志并清除（由 L3 采集循环轮询；见 camera.c） */
int vd55g1_stm32_take_frame(void);

#ifdef __cplusplus
}
#endif

#endif /* VD55G1_STM32_H */
