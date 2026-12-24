/**
 *******************************************************************************
 * @file    board_csi.c
 * @brief   CSI mux 仲裁层（L2'）：板级传感器通路的唯一持有者
 *
 * 职责：封装 mux GPIO 写入，记录当前占有者，select 时返回切换前的占有者，
 *       为后续升级互斥保留接口。以独立 .c 而非宏实现：宏只能表达引脚与
 *       电平，无法表达"当前通路归谁"这一运行时状态。
 *
 * 本层不受 FEATURE_VL53L9 开关控制：仲裁者在未使能任何传感器时也须存在。
 * 关态下无符号引用本文件，链接期 --gc-sections 整块丢弃
 *******************************************************************************
 */

#include "board_csi.h"

/* 路由表：下标 = board_sensor_t，行键与 board_csi.h 的表一一对应。
 * 新增一颗芯片要在三处登记（board_csi.h 的表、board_sensor_t、这张表），
 * 少了任何一处都会在编译期或数组初始化处暴露，而不是等到运行时。 */
typedef struct {
    GPIO_TypeDef *mux_port;
    uint16_t      mux_pin;
    GPIO_PinState mux_level;
    uint32_t      vc;
    const char   *name;
} board_csi_route_t;

static const board_csi_route_t s_routes[BOARD_SENSOR_COUNT] = {
    [BOARD_SENSOR_CAM0] = {
        board_csi_mux_port(cam0), board_csi_mux_pin(cam0), board_csi_mux_level(cam0),
        board_csi_vc(cam0), "cam0",
    },
    [BOARD_SENSOR_TOF] = {
        board_csi_mux_port(tof),
        board_csi_mux_pin(tof),
        board_csi_mux_level(tof),
        board_csi_vc(tof),
        "tof",
    },
};

/* volatile：将来两个任务都可能读写它，先把编译器优化掉的余地关掉。
 * 真正的互斥不在这里做，理由见文件头。 */
static volatile board_sensor_t s_owner = BOARD_SENSOR_NONE;

board_sensor_t board_csi_select(board_sensor_t who)
{
    board_sensor_t prev = s_owner;

    if (who < 0 || who >= BOARD_SENSOR_COUNT) {
        return prev;                       /* 非法 id 不动硬件 */
    }

    /* 幂等：已经在这条路上就不重写 GPIO，避免抖动 */
    if (prev != who) {
        HAL_GPIO_WritePin(s_routes[who].mux_port, s_routes[who].mux_pin,
                          s_routes[who].mux_level);
        s_owner = who;
    }
    return prev;
}

board_sensor_t board_csi_owner(void)
{
    return s_owner;
}

void board_csi_capture_arm(board_sensor_t who)
{
    const uint32_t mask = __get_PRIMASK();

    if (who < 0 || who >= BOARD_SENSOR_COUNT) {
        return;
    }
    __disable_irq();
    __HAL_DCMIPP_CSI_CLEAR_FLAG(CSI, DCMIPP_CSI_FLAG_SOF0 << s_routes[who].vc);
    __set_PRIMASK(mask);
}
