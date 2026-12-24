/**
 *******************************************************************************
 * @file    board_csi.h
 * @brief   板上"串行数据通路"资源的唯一分配表（L2' 层，板级仲裁者，Apollo 拥有）
 *
 * 这一层存在的唯一理由：**有些硬件事实不属于任何一颗芯片**。
 * 举一个已经存在的具体冲突：板上 CSI mux 只有 PF13 一根选择线，VL53L9 用
 * `VL53L9_BOARD_CSI_MUX_PIN` 声明它"拉高 = 通 tof"；第二颗摄像头接 mux 的另一路，
 * 它同样要知道 PF13，于是同一个引脚的电平被两份芯片私有头各自决定一次 ——
 * 谁后初始化谁赢，编译期完全看不出来。
 *
 * 分层规则（和 §13 README 一致）：
 *   L0 厂商码  ->  L1 适配(vl53l9_stm32.c)  ->  L2 芯片绑定(vl53l9_board.h)
 *                                                      ↓
 *                                          L2' 板级仲裁(board_*.h/.c)
 *                                                      ↓
 *                                          CubeMX 生成的外设与句柄
 * 芯片侧**只能问本层要**，不许自己写 GPIOF/GPIO_PIN_13/DCMIPP_PIPE0/0x52。
 *
 * 两种键，各司其职：
 *   - 行键是**预处理期的文本**（现在是 `tof`），所有表项靠它拼接，零运行开销，
 *     芯片侧的 `#define VL53L9_BOARD_xxx board_xxx(tof)` 就是用它；
 *   - `board_sensor_t` 是**运行期下标**，只给 `board_csi_select()` 这类要记状态、
 *     要防抢占的函数用。两处都只在本文件写一次。
 *
 * 与 `.ioc` 的关系（**必读**）：本表的 DCMIPP 行是 `.ioc` 的镜像，不是它的替代。
 * 实测 `Appli/Core/Src/dcmipp.c:55/69/73` 用的是 `DCMIPP_PIPE0` + VC0 +
 * `DCMIPP_DT_RAW8`，来源是 `.ioc` 的 `DCMIPP.DataTypeIDAPIPE0`、
 * `DCMIPP.DCMIPP_CSI_DATA_TYPE_FORMAT0`、`Mcu.Pin19=VP_DCMIPP_VS_PIPE0`。
 * 只改本表不改 `.ioc` = 代码要求 PIPE1 而硬件只配了 PIPE0，DCMIPP 不会报错，
 * 只是那一帧永远不来（等帧超时）。所以**第二颗立项时，先改 `.ioc` 再生成本表**。
 *******************************************************************************
 */

#ifndef BOARD_CSI_H
#define BOARD_CSI_H

/* 只引 CubeMX 管辖的 HAL 总头：门控（HAL_DCMIPP/HAL_I2C）由 stm32n6xx_hal_conf.h
 * 决定。本层**不**打开任何模块门——那是 vl53l9_hal_modules.h 那种过渡脚手架的
 * 做法，板级层如果也越权开门，就没人能判断某个工程的 HAL 可见集合从哪来。 */
#include "stm32n6xx_hal.h"

/* ------------------------------------------------------------------------- */
/* CubeMX 生成的数据通路句柄（定义在 Appli/Core/Src/dcmipp.c）                 */
/* ------------------------------------------------------------------------- */

extern DCMIPP_HandleTypeDef hdcmipp;

/* 定义在 Appli/Core/Src/dcmipp.c：硬复位 CSI 时钟域并重配 D-PHY/VC0。
 * 切路或救援重挂前必须先调用，否则 D-PHY 可能停在异常态收不到 HS。 */
HAL_StatusTypeDef DCMIPP_ReinitCSI(void);

/* ------------------------------------------------------------------------- */
/* 运行期身份                                                                */
/* ------------------------------------------------------------------------- */

typedef enum {
    BOARD_SENSOR_NONE = -1,
    BOARD_SENSOR_TOF  = 0,   /*!< VL53L9 ToF，行键 tof */
    BOARD_SENSOR_CAM0,
    BOARD_SENSOR_COUNT
} board_sensor_t;

/* ------------------------------------------------------------------------- */
/* 通路分配表：一行一颗芯片                                                   */
/* ------------------------------------------------------------------------- */

/* ---- VL53L9（行键 tof）实测来源：见文件头与 Drivers/vl53l9-port/README.md §12 -- */
#define BOARD_CSI_DCMIPP_tof        (&hdcmipp)            /*!< 数据进哪个 DCMIPP 实例 */
#define BOARD_CSI_PIPE_tof          DCMIPP_PIPE0          /*!< dcmipp.c:69，.ioc: Mcu.Pin19=VP_DCMIPP_VS_PIPE0 */
#define BOARD_CSI_VC_tof            DCMIPP_VIRTUAL_CHANNEL0 /*!< dcmipp.c:73 */
#define BOARD_CSI_VC_ID_tof         (0U)                  /*!< HAL 里的 VC 序号 */
#define BOARD_CSI_DT_tof            DCMIPP_DT_RAW8        /*!< dcmipp.c:55，.ioc:42 DataTypeIDAPIPE0 */
#define BOARD_CSI_STATUS_DT_tof     (0x2AU)               /*!< UM3683 ISL/status line DT，需与 Pipe0 的 RAW8 一致 */
#define BOARD_CSI_FRAME_DT_tof      (0x2AU)               /*!< UM3683 option1 frame DT = RAW8 */

/* D-PHY 线速率。**整条 lane 只有一个速率**，两颗芯片的速率要求不同时必须协商，
 * 放不下第二行——这是本表里最硬的一条冲突。
 * 实测 `Appli/Core/Src/dcmipp.c:59` 是 `DCMIPP_CSI_PHY_BT_1000`，
 * 来自 `.ioc:45` 的 `DCMIPP.PHYBitratePIPE0=DCMIPP_CSI_PHY_BT_1000`。
 * 只改本表不改 .ioc，传感器会按 1 Gbps 出流而 D-PHY 仍按别速率采样 → 收不到帧。 */
#define BOARD_CSI_BITRATE_tof       (1000000000UL)        /*!< bps/lane，与 .ioc 的 BT_1000 成对 */

/* CSI 帧中断号：SoC 侧只有一个 CSI 实例，两颗传感器**共用同一个 IRQ**，
 * 因此它是板级事实而不是芯片事实。 */
#define BOARD_CSI_IRQn_tof          CSI_IRQn

/* PF13 拉高 = mux 切到 VL53L9（板级走线事实，与 .ioc 的 GPIOF13 输出配置成对） */
#define BOARD_CSI_MUX_PORT_tof      GPIOF
#define BOARD_CSI_MUX_PIN_tof       GPIO_PIN_13
#define BOARD_CSI_MUX_LEVEL_tof     GPIO_PIN_SET

/* 传感器参考时钟出口：IC20<-PLL4/64 -> MCO2 -> PC9 -> VL53L9 XIN，实测 12.5 MHz。
 * 由 **FSBL** 的 SystemClock_Config() 配置（Appli 不调 SystemClock_Config，继承之）。
 * 冲突预警：MCO2 只有一个源、一个分频，两颗芯片要不同的 XIN 频率时这里放不下，
 * 必须先决定谁用 MCO2、谁改用自己的有源晶振。 */
#define BOARD_XIN_HZ_tof            (12500000UL)

/* Apollo VD55G1 */
#define BOARD_CSI_DCMIPP_cam0       (&hdcmipp)
#define BOARD_CSI_PIPE_cam0         DCMIPP_PIPE1
#define BOARD_CSI_VC_cam0           DCMIPP_VIRTUAL_CHANNEL0
#define BOARD_CSI_VC_ID_cam0        (0U)
#define BOARD_CSI_DT_cam0           DCMIPP_DT_RAW8
#define BOARD_CSI_STATUS_DT_cam0    (0x2AU)          /*!< RAW8 的 BPP8 编码 */
#define BOARD_CSI_BITRATE_cam0      (1000000000UL)   /*!< bps/lane，与 tof 同为 1 Gbps */
#define BOARD_CSI_IRQn_cam0         CSI_IRQn         /*!< 与 tof 共用，回调按 pipe 分流 */
#define BOARD_CSI_MUX_PORT_cam0     GPIOF
#define BOARD_CSI_MUX_PIN_cam0      GPIO_PIN_13
#define BOARD_CSI_MUX_LEVEL_cam0    GPIO_PIN_RESET
#define BOARD_XIN_HZ_cam0           (12000000UL)

/* ------------------------------------------------------------------------- */
/* 行键访问器（编译期常量，可用于初始化列表与 #if）                            */
/* ------------------------------------------------------------------------- */

#define _board_concat(a, b)  a##b
#define _board_paste(a, b)   _board_concat(a, b)

#define board_csi_dcmipp(k)         _board_paste(BOARD_CSI_DCMIPP_, k)
#define board_csi_pipe(k)           _board_paste(BOARD_CSI_PIPE_, k)
#define board_csi_vc(k)             _board_paste(BOARD_CSI_VC_, k)
#define board_csi_vc_id(k)          _board_paste(BOARD_CSI_VC_ID_, k)
#define board_csi_dt(k)             _board_paste(BOARD_CSI_DT_, k)
#define board_csi_status_dt(k)      _board_paste(BOARD_CSI_STATUS_DT_, k)
#define board_csi_frame_dt(k)       _board_paste(BOARD_CSI_FRAME_DT_, k)
#define board_csi_bitrate(k)        _board_paste(BOARD_CSI_BITRATE_, k)
#define board_csi_irqn(k)           _board_paste(BOARD_CSI_IRQn_, k)
#define board_csi_mux_port(k)       _board_paste(BOARD_CSI_MUX_PORT_, k)
#define board_csi_mux_pin(k)        _board_paste(BOARD_CSI_MUX_PIN_, k)
#define board_csi_mux_level(k)      _board_paste(BOARD_CSI_MUX_LEVEL_, k)
#define board_xin_hz(k)             _board_paste(BOARD_XIN_HZ_, k)

/* ------------------------------------------------------------------------- */
/* 独占访问：只有本层能碰 mux                                                 */
/* ------------------------------------------------------------------------- */

/**
 * @brief 把板上 CSI mux 切到指定传感器
 * @param who 目标传感器
 * @retval board_sensor_t 切换前的占有者；BOARD_SENSOR_NONE 表示之前没人占用
 *
 * 设计意图：返回旧占有者而不是 void，是为了让"抢占"在调用点变成**看得见**的事件。
 * tof 与摄像头同时跑时，任何一次 select 都会让另一路的数据立刻失效；调用方拿到
 * 旧值之后可以选择重同步、报错、或者升级为互斥（见 README 的"下一步"）。
 * 幂等：重复 select 同一颗只写一次 GPIO。
 */
board_sensor_t board_csi_select(board_sensor_t who);

/** @brief 当前占用 CSI mux 的传感器（从未切换过时返回 BOARD_SENSOR_NONE） */
board_sensor_t board_csi_owner(void);

/** @brief 起一次 snapshot 前清掉上一帧残留的 SOF 标志（关中断下完成） */
void board_csi_capture_arm(board_sensor_t who);

#endif /* BOARD_CSI_H */
