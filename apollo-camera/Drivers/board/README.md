# `Drivers/board/` —— 板级仲裁层（L2'）

一句话：**不属于任何一颗芯片的硬件事实住在这里**。

## 为什么要有这一层

搬 VL53L9 之前，`vl53l9_board.h` 是"唯一允许出现引脚号/句柄名/电气参数"的地方。
这个约束在只有一颗芯片时是对的，两颗就破在**共享资源**上：

| 资源 | 冲突形式 | 表现 |
|---|---|---|
| PF13 CSI mux | 两份 `*_board.h` 各自决定同一根线的电平 | 谁后初始化谁赢；运行中换源 → 数据串台 |
| DCMIPP PIPE / VC | 两颗芯片都申请 PIPE0 | 不报错，只有一路的帧永远不来（等帧超时） |
| D-PHY 线速率 | 一条 lane 只有一个 `PHYBitrate`，两颗要求不同（tof 1 Gbps，摄像头可能 500 Mbps） | **限不下第二行**：必须协商，或各自走不同 lane/时钟域 |
| CSI 中断号 | SoC 侧只有一个 CSI 实例，`CSI_IRQn` 只有一个 | 两颗共用同一个 handler，不分 VC 就互相冒领 |
| I2C 地址 | 两颗都写 `0x52` | 总线仲裁失败，读回全 0xFF 或全 0 |
| EXTI 线 | EXTI 线号 = **引脚号**（PD0 与 PC0 都是 EXTI0） | 中断进了别人的回调 |
| MCO2/XIN | MCO2 只有一个源一个分频 | 第二颗要的频率放不下 |

按"改它之前要不要看原理图"这条分层判据，这些都不是芯片属性而是**板属性**，
所以不能继续寄存在芯片私有头里。

## 目录与分工

```
Drivers/board/Inc/board_csi.h   数据面：CSI mux、DCMIPP PIPE/VC/DataType/线速率/中断号、传感器参考时钟
Drivers/board/Inc/board_bus.h   控制面：I2C 句柄与地址表、复位脚、中断脚与 EXTI 线
Drivers/board/Src/board_csi.c   mux 的唯一持有者（select / owner）
```

依赖方向：`L3 用例 → L2 芯片绑定(*_board.h) → L2' 本层 → CubeMX 生成物`，
`L1 适配` 经 L2 取值。芯片侧不许跳过本层直接写 `GPIOF`/`GPIO_PIN_13`/`DCMIPP_PIPE0`/`0x52`。

**本层已落地（2026-10-27）**：`Drivers/vl53l9-port/Inc/vl53l9_board.h` 现在是**纯别名层**，
12 个宏全部向本表取值，`VL53L9_BOARD_CSI_MUX_*` 两个宏被**删除**而不是别名——
留别名等于留写 GPIO 的后门。用例层 `Components/tof/Src/tof.c` 改为调用
`board_csi_select(BOARD_SENSOR_TOF)`（允许 L3 → L2' 向下调用）。
逐字节实测数字见 `Drivers/vl53l9-port/README.md` §14.1。

## 两种键，别混

- **行键（文本）**：现在是 `tof`。所有表项靠 `##` 拼接，`board_csi_pipe(tof)` 展开成
  `BOARD_CSI_PIPE_tof`，是编译期常量，可以进静态初始化列表。
  芯片层的别名就建立在它上面：`#define VL53L9_BOARD_CSI_PIPE board_csi_pipe(tof)`。
  **但它不能可靠地用于 `#if`**：`DCMIPP_PIPE0`、`BOARD_BUS_I2C` 这些值是枚举常量，
  预处理器不认识枚举，`#if` 里它们一律退化成 0，比较结果看着"通过"实则无意义。
  要做条件检查就用 `_Static_assert`（`vl53l9_stm32.c:55` 就是这么写的）。
- **`board_sensor_t`（运行期枚举）**：只给要记状态、要防抢占的函数用（`board_csi_select`）。

新增一颗芯片 = **四处**，且每处漏了都会在编译期或初始化处暴露：
1. `board_csi.h`：加一行 `BOARD_CSI_*_cam0`，并在 `board_sensor_t` 里加 `BOARD_SENSOR_CAM0`；
2. `board_bus.h`：加 `BOARD_BUS_*_cam0` / `BOARD_RESET_*_cam0` / `BOARD_INT_*_cam0`；
3. `board_csi.c`：`s_routes[]` 加一行 designated initializer；
4. `.ioc`：DCMIPP 加 PIPE1 / VC1 / DataTypeID，GPIO 加新脚，NVIC 加 EXTI 线 ——
   **这一步必须最先做**，因为本表只是 `.ioc` 的镜像（详见 `board_csi.h` 文件头）。

## 本层的两条纪律

1. **不开 HAL 模块门**。`vl53l9_hal_modules.h` 那种 `#ifndef HAL_xxx_MODULE_ENABLED`
   兜底属于过渡脚手架；板级层再开一次门，就没人能判断某个工程的 HAL 可见集合从哪来。
   因此本层只能在 CubeMX 已打开 I2C/DCMIPP 的工程里用（实测 Appli 42/52 行已开），
   **FSBL 不许 include 它**。
2. **不受 `FEATURE_VL53L9` 控制**。仲裁者在"一颗都没开"时也必须存在，
   否则开关又退化成芯片私有事实的搬运工。实测代价为 0：关态无人引用它，
   `--gc-sections` 整块丢弃（数字见 `Drivers/vl53l9-port/README.md` §14.1）。

## 还没做、但要留在这里的东西

- `board_csi_select()` 目前只写 GPIO + 记占有者，**没有互斥**。两颗芯片真并行时，
  需要的是"选路 + 一整帧传输"的临界区，不是单条 GPIO 写；那时应升级为
  持有 mutex 并在 mux 切换后强制重同步被抢占的那一路（`vl53l9_stop`/`start`）。
- 日志串口 `huart7` 的 extern 暂时留在 `vl53l9_board.h`，原因写在 `board_bus.h` 文件头。
- 编译期查重（同一 PIPE / 同一 EXTI 线被两颗占用）现在只能靠人看表。
  下一颗落地时值得加一组 `_Static_assert`：
  `BOARD_CSI_PIPE_tof != BOARD_CSI_PIPE_cam0`、`BOARD_INT_PIN_tof != BOARD_INT_PIN_cam0`。
