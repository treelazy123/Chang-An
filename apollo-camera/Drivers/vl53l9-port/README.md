# VL53L9 在 Apollo_base 里的落地状态与外设配置表

> 当前实机链路状态（I²C 回读兜底约 2 fps、MIPI CSI/D-PHY 零 HS 排查结论、I²C Timing 与 HAL 最终补丁）
> 见 [`../../docs/l9-apollo-c6-link-status.md`](../../docs/l9-apollo-c6-link-status.md)；本文件是 Apollo_base 移植配置参考，其中 I²C2 Timing、PHY 补丁与 12.5MHz 时钟等为历史基线，实机最终配置以 `docs/l9-apollo-c6-link-status.md` 为准。

本目录是 VL53L9 的 **L2 板级绑定层**。这份 README 干一件事：把"要让驱动真跑起来，
`.ioc` 里该点哪些外设、每个框填什么值"写清楚，值全部来自
`Apollo_vl53l9_inFSBL`（已在 Apollo 板上出过帧的 fork）和 ST 官方
`stm32n6570-dk-0.6.0` 参考工程，标了来源，不确定的标"推理/未测"。

## 0. 当前分支状态（先对齐事实）

| 项 | 状态 | 怎么验的 |
|---|---|---|
| 驱动代码 | 已在仓库：`Drivers/vl53l9`、`vl53l9-transform`、`vl53l9-port`、`Components/tof` | `ls` |
| `Apollo_base.ioc` | **未改动**，与 main 分支逐字节一致 | `git log main..HEAD -- Apollo_base.ioc` 为空 |
| 功能开关 `FEATURE_VL53L9` | 由编译型号决定 | `board_sensor.h` |
| 关态下 FSBL 行为 | 与 main 一致：XSPI2 → ExtMem → `BOOT_Application()` 全部执行 | `main.c` 生成区未动 |
| CubeIDE 能否索引驱动 | 能：21 个 `.c` 用 base 自己的 22 条 include 路径做 `-fsyntax-only`，0 error | 见下面 §9 的验证记录 |

开关打开的两个前置条件写在 `Inc/vl53l9_conf.h` 头上，简言之：
**先按本表把 `.ioc` 配好并 Generate Code，再把 0 改成 1**；顺序反过来会得到
`undefined reference to HAL_I2C_...`，因为 HAL 那三个模块的 `.c` 还不存在。

## 1. 要在 FSBL 目标里新增的 IP

`.ioc` 当前：`FSBL.IPs=CORTEX_M55_FSBL,GPDMA1:I,HDP,HPDMA1:I,LINKEDLIST,RCC,GPIO:I,NVIC:I,EXTMEM_MANAGER,XSPIM,XSPI2`

目标：在**不动 EXTMEM_MANAGER / XSPIM / XSPI2** 的前提下追加：

| # | IP | 加它的目的 | 谁在用 |
|---|---|---|---|
| 1 | `I2C2` | 传感器控制通路（寄存器读写、OTP 标定、start/stop） | `vl53l9_stm32.c` 的收发 |
| 2 | `CSI` | MIPI D-PHY 收流 | 帧数据入口 |
| 3 | `DCMIPP` | 把 CSI 流落成内存里的帧 | `platform_start_csi_pipe()` |
| 4 | `UART7` | 采集结果上报 PC | `tof.c` 的 `dump_send()` |
| 5 | `RIF` | 把 DCMIPP/CSI 定成安全外设 | 见 §6 |
| 6 | `GPIO`（已有，加引脚） | XSHUT / INT / CSI mux | `vl53l9_board.h` |

fork 的 `.ioc` 里这 5 个是把 `EXTMEM_MANAGER,XSPIM,XSPI2` **替换**掉的（实测
fork 的 FSBL 生成码里 `BOOT_Application` 出现 0 次、ExtMem 目标文件 0 个，base 是 9 个）。
**照抄 fork 的 `FSBL.IPs` 会直接毁掉引导链，只能做加法。**

## 2. 引脚（Pinout & Configuration → 双击引脚）

| 引脚 | 信号 | 模式/参数 | 用途 | 来源 |
|---|---|---|---|---|
| PB10 | `I2C2_SCL` | AF4，`GPIO_MODE_AF_OD`，NOPULL，LOW | 传感器时钟线 | fork `i2c.c` + `.ioc` |
| PB11 | `I2C2_SDA` | AF4，`GPIO_MODE_AF_OD`，NOPULL，LOW | 传感器数据线 | 同上 |
| PD5 | `GPIO_Output` | PP，NOPULL，LOW，上电初值 **RESET** | XSHUT/NRST 硬复位 | fork `gpio.c` |
| PD0 | `GPXTI0` → `GPIO_EXTI0` | `GPIO_MODE_IT_FALLING`，NOPULL | TOF_INT，见 §8 的坑 | fork `gpio.c` |
| PF13 | `GPIO_Output` | PP，NOPULL，LOW，上电初值 **RESET** | CSI mux：拉高切到 VL53L9 | fork `gpio.c` |
| PB4 (NJTRST) | `UART7_TX` | AF10，`GPIO_MODE_AF_PP`，NOPULL，LOW | 上报 | fork `usart.c` |
| PA3 | `UART7_RX` | AF8，`GPIO_MODE_AF_PP`，NOPULL，LOW | 上报（RX 其实没用到的话可留） | fork `usart.c` |
| PC9 | `RCC_MCO_2` | AF0，`GPIO_MODE_AF_PP`，NOPULL，LOW | 给传感器供 12.5 MHz 参考时钟 | fork `gpio.c` |
| CSI_CKP/CKN/D0P/D0N/D1P/D1N | `CSI_*` | 专用 MIPI pad，不占 GPIO 端口，无需 AF | 数据 lane0 + 时钟 lane | fork `.ioc` |
| CSI_REXT | `CSI_REXT` | 专用 pad，板上要接基准电阻 | D-PHY 尾电流定标 | fork `.ioc` |

PB4 那一行要留意：它是 **NJTRST**。Apollo 板用 SWD（SWDIO/SWCLK 两根线）调试不受影响；
谁改用 5 线 JTAG，这个脚就被占用，UART7 发送会挂。

## 3. 时钟树：要动的格

CubeMX 的 Clock Configuration 面板里，base 现状与目标值（Hz）：

| 项 | base 现状 | 目标值 | 依据 |
|---|---|---|---|
| PLL4 状态 | **已 ON**（HSI，M=1，N=25，P1=P2=1 → 1600 M），本轮重生成带进来的 | 保持 ON，参数不动 | fork `main.c` 与 base 现值逐项相同 |
| IC17 | 未配置（`.ioc` 无 `IC17Div` 键，生成码里也没有 IC17 赋值） | PLL4 / **5** = **320 MHz** | fork `dcmipp.c` MspInit |
| DCMIPP 内核时钟 | `RCC_DCMIPPCLKSOURCE_PCLK5` = 100 MHz | `RCC_DCMIPPCLKSOURCE_IC17` = **320 MHz** | fork `dcmipp.c`；100 MHz 吃不下 1 Gbps × 1 lane |
| IC18（CSI PHY 参考时钟） | `RCC_ICCLKSOURCE_PLL4` / **1** = 1600 MHz（本轮按缺省写的） | PLL1 / **80** = **20 MHz**（不是 fork `.ioc` 里的 64，见 §8.2） | fork 生成码 `dcmipp.c` |
| IC20 | 未配置 | PLL1 / **64** = 25 MHz | fork `main.c` |
| MCO2 源 / 分频 | `RCC_MCO2SOURCE_HSI` / `MCODIV_1` → PC9 出 **64 MHz** | `RCC_MCO2SOURCE_IC20`，`MCODIV_2` → **12.5 MHz** | fork `main.c`；改前先确认 PC9 板上还接了什么 |
| `RCC_HSIDiv_VALUE` | 无此键 | 64 MHz（HSI 不分频，`RCC_HSI_DIV1`） | 两边代码都是 DIV1 |

12.5 MHz 这个数同时写死在 `vl53l9_board.h` 的 `VL53L9_BOARD_EXT_CLOCK_HZ`，
传感器内部时序按它算；MCO2 一改就必须同步改那里。

## 4. 时钟树：不要动的格（引导依赖）

| 项 | base 现值 | 为什么不能动 |
|---|---|---|
| SYSCLK 源 | `RCC_SYSCLKSOURCE_IC2_IC6_IC11` | fork 把它换成了 HSI，那是它的工程；base 的 400 MHz DDR/AXI 域依赖 IC2/IC6/IC11 |
| IC2/IC6/IC11 分频 | 8 / 4 / 4 | 同上，动了 XSPI 时序和 ExtMem 配置就对不上 |
| CPUCLK | IC1 = PLL1/2 = 800 MHz | 两边一致，无需动 |
| AHB / APB1..5 | 100 MHz（fork 是 32 MHz） | **保持 base 的 100 MHz**。不要为了抄 fork 把总线降速，引导与 flash 时序按 100 MHz 调过 |
| XSPI2 | `XSPI2Freq_Value=100000000` | NorFlash 就在 XSPI2 上，改了直接启动失败 |

代价：base 的 PCLK1 是 100 MHz，fork 是 32 MHz，**所有按 PCLK 算出来的寄存器值都不能照抄**。
本表里受影响的是 I2C2.Timing（§7）和 UART 波特率分频（CubeMX 自动重算，无影响）。

## 5. DCMIPP / CSI 参数

`.ioc` 面板（fork 实测键值）：

| 键 | 值 |
|---|---|
| `VP_DCMIPP_CSI.Mode` | `SerialInterface` |
| `VP_DCMIPP_VS_PIPE0.Mode` | `Pipe 0` |
| `DCMIPP.DataTypeIDAPIPE0` | `DCMIPP_DT_RAW8` |
| `DCMIPP.DataTypeIDBPIPE0` | `DCMIPP_DT_RAW8` |
| `DCMIPP.DCMIPP_CSI_DATA_TYPE_FORMAT0` | `DCMIPP_CSI_DT_BPP8` |
| `DCMIPP.PHYBitratePIPE0` | `DCMIPP_CSI_PHY_BT_1000`（1 Gbps，与传感器侧 `csi_data_rate` 必须一致） |

生成码里还有三个数在 fork 的 `.ioc` **没有对应键**，但 ST DK 的 `.ioc` 有，建议一并填：

| 键 | DK 值 | fork 生成码值 | 说明 |
|---|---|---|---|
| `DCMIPP.DataTypeModePIPE0` | `DCMIPP_DTMODE_DTIDA` | 同 | 按 Data Type ID 匹配才收这一路 |
| `DCMIPP.PixelPipeFormatPIPE0` | `MONO_Y8_G8_1` | 同 | 单字节打包 |
| `DCMIPP.PixelPipePitchPIPE0` | `112` | 同 | 一行字节数，与 100×148 帧配合 |

虚拟通道：`HAL_DCMIPP_CSI_SetVCConfig(&hdcmipp, 0U, DCMIPP_CSI_DT_BPP8)` → VC0，
和 `vl53l9_board.h` 的 `VL53L9_BOARD_CSI_VC = DCMIPP_VIRTUAL_CHANNEL0` 是一对。

## 6. NVIC

| 中断 | 使能 | 抢占/子优先级 | base 现状 |
|---|---|---|---|
| `EXTI0_IRQn` | 是 | 0 / 0 | 要加 |
| `DCMIPP_IRQn` | 是 | 0 / 0 | 要加（帧完成事件走它） |
| `CSI_IRQn` | 是 | 0 / 0 | 要加（D-PHY/CSI 错误） |
| `SysTick_IRQn` | — | 15 / 0 | 已有，别改优先级：`HAL_Delay` 靠它 |
| `NVIC.PriorityGroup` | `NVIC_PRIORITYGROUP_4` | | fork 值，base 同为 4 |

fork 的 `stm32n6xx_it.c` 里三个 ISR 都只是转发（`HAL_GPIO_EXTI_IRQHandler` /
`HAL_DCMIPP_IRQHandler` / `HAL_DCMIPP_CSI_IRQHandler`），CubeMX 会自己生成，
驱动侧靠 HAL 的 weak 回调接住，**不需要在 it.c 里写任何代码**。

## 7. I2C2.Timing：全表里唯一不能照抄的值

fork：`I2C2.Timing=0x00707CBB`，内核时钟 = PCLK1 = 32 MHz。
拆开（`PRESC[31:28] SCLDEL[27:24] SDADEL[23:20] SCLH[19:8] SCLL[7:0]`）：
PRESC=0，SCLDEL=0，SDADEL=7，SCLH=124，SCLL=187 →
tPRESC=31.25 ns，周期 ≈ (124+1+187+1+0+7)×31.25 ns ≈ **10 µs，即 ~100 kHz**。

base 的 PCLK1 = 100 MHz，tPRESC 变 10 ns，同一个 0x00707CBB 会变成 ≈312 kHz，
SCL 反而变快且 SCLDEL=0 在 100 MHz 下不满足建立时间 → **不能照抄**。

| 方案 | 值 | 状态 |
|---|---|---|
| A：PRESC 抬到 2（tPRESC=30 ns），其余字段保留 | `0x20707CBB` → ≈104 kHz | 推理，未上板 |
| B：在 CubeMX 里把 I2C Speed Mode 选 Standard/100 kHz，读它算出来的 Timing | 以工具为准 | **推荐**，与 §3 的时钟一起校准 |

参考：ST DK 用 200 MHz PCLK1 跑 `I2C_Fast_Plus`，Timing=`0x00902787`。VL53L9 手册允许到
400 kHz FM，fork 用 100 kHz 是保守值，没必要为了提速改。

## 8. 三个已知的不一致，照抄之前要看

### 8.1 HAL DCMIPP 的 CCFR 本地改动
fork 未提交的 `stm32n6xx_hal_dcmipp.c` 改动，把 `HAL_DCMIPP_CSI_SetConfig()` 里两处
`0x0C << CSI_PFCR_CCFR_Pos` 改成 `0x20`。补丁已存档在 `patches/`。
**动机与因果未验证**（不知道它是"必要"还是"当初试出来的巧合"）。
`.ioc` 配上外设后 CubeMX 会用原厂未打补丁的 `.c` 覆盖，届时先按原样测一次出帧，
再决定是打补丁、还是把这两行寄存器写入挪进 L2 适配层。**不要在拿到板上数据前先写进代码。**

### 8.2 IC18 的分频：`.ioc` 说 64，生成码说 80
fork 的 git 历史里 `a3150af` 是 `IC18Div=80`（20 MHz），`a3f5cf8` 把 `.ioc` 改成 64（25 MHz），
但 `dcmipp.c` 没重新生成、仍是 80。**板上跑通的是 80/20 MHz。** 在 Apollo_base 里填 IC18
分频时按 80 填，别按 fork 的 `.ioc`。

### 8.3 PD0 的边沿：驱动侧接错了边，不是 fork 配错（2026-10-26 晚更正）

先前本节写的是"fork 配 FALLING、我们只有 RISING 回调，所以 fork 的配置是坏的"——**结论反了**。
按官方 DK 对齐后（实测三处证据）：

- DK `.ioc`：INT 脚 `PF6/PQ0` 都是 `GPIO_ModeDefaultEXTI=GPIO_MODE_IT_FALLING`
  （`vl53l9-stm32n6570-dk.ioc:626,911`）
- DK 的接口层实现的是 `HAL_GPIO_EXTI_Falling_Callback()`（`interface/platform/platform_utils.c:402`）
- fork 里那两份驱动本身就不一致：`Drivers/vl53l9/port/Src/vl53l9_stm32.c:518` 是 **Falling**
  （DK 血统，`ext_clock=16000000UL /* 12.5 MHz on flex shield */`），
  `FSBL/Drivers/vl53l9/port/Src/vl53l9_stm32.c:490` 是 **Rising**（`ext_clock=12500000UL`）。
  我们 L2 的 `vl53l9_stm32.c:499` 抄的是后者。

所以 `GPIO_MODE_IT_FALLING` 是对的，要改的是我们自己的文件：把 `HAL_GPIO_EXTI_Rising_Callback`
改成 `..._Falling_Callback`（`vl53l9_stm32.c:14` 的注释同步改）。
`HAL_GPIO_EXTI_IRQHandler()` 先查 RTSR 再查 FTSR（`stm32n6xx_hal_gpio.c:678-690` 实测），
只配 FALLING 时 Rising 回调永远不会被调用 → 现在的状态是 INT 事件**静默丢弃**：
不报错、不崩，只是 `PLATFORM_GPIO_IT_EVT` 永不置位。
`tof_task()` 仍出帧，因为它等的是 `PLATFORM_CAM_PIPE_FRAME_EVT`。

## 9. 明确不要从 fork 搬的东西

| fork 的做法 | 为什么不能搬 |
|---|---|
| `FSBL.IPs` 用 I2C2/CSI/DCMIPP/RIF/UART7 **替换**掉 EXTMEM_MANAGER/XSPIM/XSPI2 | 引导链没了；fork 的 `BOOT_Application()` 出现 0 次 |
| `SYSCLK = HSI`，总线 32 MHz | base 的 100 MHz AHB/APB 与 XSPI 时序是配套的 |
| `.ld` 加 `AXISRAM1 0x34000000/624K`、把 `.bss` 搬过去 | base FSBL 的 RAM 是 `0x341C0000/256K`；`tof.c` 一个文件要 50315 B 缓冲（实测），先预算够再动 |
| `_Min_Heap_Size 0x200 → 0x2000`、`_Min_Stack_Size 0x800 → 0x18000` | 同上，属于内存布局改动，和外设配置是两件事 |
| `ProjectManager.HeapSize/StackSize` 的 FSBL 值 | 和 `.ld` 一起改才有意义，单改会不一致 |
| `Drivers/vl53l9-port/Inc/hal/` 这 5 个头 | 这是**索引脚手架**：`.ioc` 配上外设后 CubeMX 会把同名文件放进 `Drivers/STM32N6xx_HAL_Driver/`，届时删掉本目录（内容 1.4.0/1.4.1 逐字节一致，见 `Inc/hal/README.md`） |

验证记录（2026-10-26，本机 GCC 14.3.rel1）：
`arm-none-eabi-gcc -mcpu=cortex-m55 -mthumb -mcmse -DUSE_HAL_DRIVER -DSTM32N657xx -std=gnu11 -Os -Wall -fsyntax-only`
+ 从 `FSBL/.cproject` 解析出的 22 条 include 路径（全部指向 base 内部），
21 个 `.c`：**0 error**，1 个厂商文件的 `-Wchar-subscripts` 警告（`ratenorm.c`，与本次改动无关）。
开态（用只改一行开关的影子头，仓库文件未动）同样 0 error。

## 10. 传感器侧参数（不属于 CubeMX，已在代码里）

这些不在 `.ioc` 里填，`Components/tof/Src/tof.c:tof_init()` 已固化，列在这里是为了对照：

| 参数 | 值 |
|---|---|
| `output_interface` | `VL53L9_OUTPUT_CSI2` |
| `csi_data_rate` | 1 000 000 000（1 Gbps，必须 = `PHYBitratePIPE0`） |
| `csi_virtual_channel` | VC0（= `VL53L9_BOARD_CSI_VC`） |
| `csi_frame_datatype` / `status_line_datatype` | `0x2A` RAW8（= `DataTypeIDAPIPE0`） |
| `csi_frame_width × height` | 100 × 148（+1 状态行，帧字节数 14 900） |
| `signaling_mode` | true（用中断脚） |
| 档位 | `VL53L9_USECASE_AR_RANGE` |
| 上报 | 每 10 帧一帧，115200 8N1，帧格式见 `tof.c` 头注释 |

## 11. 2026-10-26 19:25 重生成之后的实测对照

动作：在 `.ioc` 的 **Appli** 目标里加了 `I2C2, CSI, DCMIPP`，GPIO 里把 PD0/PD5/PF13/PB10/PB11
设成 `PinAttribute=Appli`，RIF 里把这几个脚标了 `Secure=true, Cid=1`，`RIF.DCMIPP_CID_RIMU=1`。
Generate Code 产物：`Appli/Core/Src/{i2c.c,dcmipp.c,csi.c,gpio.c}` + `Inc/{i2c.h,dcmipp.h,csi.h}`，
HAL 侧新拷进 `stm32n6xx_hal_{i2c,i2c_ex,dcmipp,rif}.c/.h` 与 `ll_i2c.h`。

**先说结构性的一件事**：外设落在了 Appli，而驱动的 20 个 linkedResources、9 条 include
路径、`tof_init()` 钩子全在 **FSBL** 工程里。`MX_DCMIPP_Init()`/`MX_I2C2_Init()` 生成在
`Appli/Core/Src`，FSBL 既看不到也编不进。所以"把参数改对"之前要先定：
相机这条链**归 Appli（非安全，FreeRTOS 侧跑采集）**还是**归 FSBL（安全侧，当前分支的接线）**。
下面两张表对两种归属都成立，差别只在你去哪个工程的 `Core/Src` 里改。

### 11.1 外设初始化参数：base 现值 vs inFSBL 值 vs 判定

| 参数 | base 现值（生成码） | inFSBL 值 | 判定 | 不改会怎样 |
|---|---|---|---|---|
| I2C2.Timing | `0x10C0ECFF` | `0x00707CBB` | **不改** | 两个值内核时钟不同（base PCLK1=100 M / fork 32 M），但换算出的 SCL 都是 ≈100 kHz（base 99 kHz，fork 100 kHz，按公式算，未上板） |
| I2C2 其余（7bit、OwnAddr 0、GeneralCall/Nostretch disable、模拟滤波 ENABLE、数字滤波 0） | 同 | 同 | 不改 | — |
| I2C2 引脚（PB10/11，AF4，`AF_OD`，NOPULL，LOW） | 同 | 同 | 不改 | — |
| I2C2 时钟源 | `RCC_I2C2CLKSOURCE_PCLK1` | 同 | 不改 | — |
| DCMIPP `DataTypeIDA/IDB` | `DCMIPP_DT_YUV420_8` | `DCMIPP_DT_RAW8` | **必改** | `DataTypeMode=DTIDA` 下按 DT 匹配收包，传感器发的是 0x2A RAW8 → 一行都收不到 |
| DCMIPP `PHYBitrate` | `DCMIPP_CSI_PHY_BT_80` | `DCMIPP_CSI_PHY_BT_1000` | **必改** | 传感器侧 `csi_data_rate=1 Gbps`，D-PHY 按 80 Mbps 采样 → 位错/无同步 |
| DCMIPP `PixelPipePitch` | `10` | `112` | **必改** | 一行 10 字节 vs 100×148 帧 → 截断 |
| DCMIPP `PixelPackerFormat` | `RGB888_YUV444_1` | `MONO_Y8_G8_1` | **必改** | 打包宽度按 3 字节/像素算，深度图错位 |
| DCMIPP `SetVCConfig(vc, dt)` | `(0U, DCMIPP_CSI_DT_BPP6)` | `(0U, DCMIPP_CSI_DT_BPP8)` | **必改** | VC0 的数据型别设成 6 bpp，RAW8 流不被接受 |
| DCMIPP `DataTypeMode` / `NumberOfLanes` / `DataLaneMapping` / `FrameRate` | `DTIDA` / `ONE_DATA_LANE` / `PHYSICAL` / `ALL` | 同 | 不改 | — |
| DCMIPP 内核时钟 | `RCC_DCMIPPCLKSOURCE_PCLK5` = 100 MHz | `RCC_DCMIPPCLKSOURCE_IC17` = 320 MHz | **必改** | 1 lane × 1 Gbps = 125 B/clk 需求 vs 100 MHz 管道 → 溢出/丢帧（数量级判断，未实测） |
| IC18（CSI PHY 参考） | PLL4 / **1** = 1600 MHz | PLL1 / **80** = 20 MHz | **必改** | D-PHY 参考时钟超出规格，DLL 锁不住 |
| MCO2 | `RCC_MCO2SOURCE_HSI` / `MCODIV_1` = 64 MHz | `RCC_MCO2SOURCE_IC20`(25 M) / `MCODIV_2` = 12.5 MHz | **必改** | 传感器参考时钟差 5.12 倍，内部时序全错（`VL53L9_BOARD_EXT_CLOCK_HZ` 也按 12.5 M 写死） |
| PD5（XSHUT）/ PF13（CSI mux） | PP，NOPULL，LOW，初值 RESET | 同 | 不改 | — |
| PD0 EXTI 边沿 | `GPIO_MODE_IT_RISING` | `GPIO_MODE_IT_FALLING` | **base 这个才对** | 驱动只实现 `HAL_GPIO_EXTI_Rising_Callback`（见 §8.3）；fork 的 FALLING 反而是坏的 |
| PD0 的 `HAL_EXTI_ConfigLineAttributes(EXTI_LINE_0, EXTI_LINE_SEC)` | **无** | 有（`gpio.c`） | **要加**（若引脚保持 SEC） | 非安全侧 EXTI 线属性未设，中断可能被 RIF 挡住 |
| NVIC：`EXTI0_IRQn` / `DCMIPP_IRQn` / `CSI_IRQn` | **三个都没使能**（`dcmipp.c`/`gpio.c` 里 `HAL_NVIC_*` 计数 0；`stm32n6xx_it.c` 无这三个 handler） | 三个都 ENABLE，优先级 0/0，handler 转发 | **必加** | `platform_wait_for_event(PLATFORM_CAM_PIPE_FRAME_EVT)` 永远等不到，`tof_task()` 每 1 s 超时一次 |
| UART7 / `huart7` | **整个 IP 不存在**（`Appli.IPs` 无 UART7，无 `usart.c`，`HAL_UART_MODULE_ENABLED` 仍注释） | `UART7` 115200 8N1，TX=PB4(AF10)，RX=PA3(AF8)，PCLK1 | **要么加，要么先把上报换成别的出口** | `tof.c` 的 `dump_send()` 无定义引用，链接失败 |
| RIF RIMC（DCMIPP 主设备） | `RIF_ATTRIBUTE_SEC \| RIF_ATTRIBUTE_NPRIV`，CID 1 | `SEC \| PRIV`，CID 1 | **取决于访问方** | 若采集代码在非特权域跑，NPRIV/PRIV 选错会 BusFault |
| RIF RISUP（DCMIPP 从设备） | **未设**（无 `RIF.RISUP.*` 键，也无 Lock） | `SEC\|PRIV` + `Lock` | 归 Appli 就**别锁**；归 FSBL 才补 | 一旦 SEC\|PRIV+Lock，非安全侧到复位前都访问不了 DCMIPP |
| GPIO 引脚 RIF 属性 | PB10/PB11/PD0/PD5/PF13 = `SEC\|NPRIV`（`Secure=true`） | 同 | **与归属矛盾，必查** | 引脚设成 Secure，却由非安全的 Appli 去 `HAL_GPIO_Init`：写不动 pad 配置（推理，需板上验证）。要么改 NS，要么让这些初始化留在安全侧 |
| `HAL_PWREx_EnableVddIO4()` | 现在 FSBL **和** Appli 的 `HAL_MspInit` 里都有 | 只有 FSBL 侧有 | 记下，别重复开 | VDDIO4 电源域由谁拉起会影响上电顺序 |
| SAU 区域 | `.ioc` 里 `SAU.` 键 **0 条** | —（fork 不涉此） | **未验证项** | 非安全侧要访问 DCMIPP/CSI/I2C2 地址窗口，SAU/IDAU 必须先放行；现在看不到配置证据 |

顺带：脚手架可以收掉一半——CubeMX 这次装进 `Drivers/STM32N6xx_HAL_Driver/Inc` 的
`stm32n6xx_hal_i2c.h / _i2c_ex.h / _dcmipp.h` 与我在 `Inc/hal/` 里的副本
**逐字节相同（`cmp` 实测）**，这三个可以从脚手架删掉；`_uart.h / _uart_ex.h` 仍只有
脚手架里有（UART7 没配），先留着。

### 11.2 inFSBL 需要的时钟：源 → 目的 → 频率

| # | 起点（源） | 中间级 | 终点（目的） | 频率 | base 现在 |
|---|---|---|---|---|---|
| 1 | HSI | `RCC_HSI_DIV1` | 所有 PLL 的参考 | 64 MHz | 64 MHz ✓ |
| 2 | HSI 64 M | PLL1：M=1，N=25，P1=1 | PLL1 输出 | **1600 MHz** | 1600 MHz ✓ |
| 3 | PLL1 1600 M | IC1 ÷2 | CPUCLK（M55） | 800 MHz | 800 MHz ✓ |
| 4 | PLL1 1600 M | IC2 ÷8 → HCLK ÷2 | AHB1234 / APB1..5 | base 100 MHz / fork 32 MHz | 100 MHz（fork 走 HSI 64 M 当 SYSCLK，得 32 M） |
| 5 | PLL1 1600 M | IC18 ÷80 | **CSI PHY 参考时钟**（D-PHY DLL） | **20 MHz** | ✗ 现在是 PLL4÷1 = 1600 MHz |
| 6 | PLL1 1600 M | IC20 ÷64 → MCO2 ÷2 | **PC9 → VL53L9 XIN** | **12.5 MHz** | ✗ 现在 MCO2 = HSI÷1 = 64 MHz |
| 7 | HSI 64 M | （PLL1 之前）→ MCO2 备选 | 同上引脚 | 64 MHz（现状） | 见 #6 |
| 8 | HSI 64 M | PLL4：M=1，N=25，P1=1 | PLL4 输出 | **1600 MHz** | 1600 MHz ✓（本轮才被打开） |
| 9 | PLL4 1600 M | IC17 ÷5 | **DCMIPP 内核时钟** | **320 MHz** | ✗ 现在 DCMIPP 走 PCLK5 = 100 MHz，IC17 未配 |
| 10 | APB1（PCLK1） | — | **I2C2 内核时钟** | fork 32 MHz / base 100 MHz | 100 MHz（Timing 已按它换算，OK） |
| 11 | APB1（PCLK1） | — | **UART7 内核时钟**（115200 由 BRR 分频得出） | fork 32 MHz / base 100 MHz | ✗ UART7 不存在 |
| 12 | 传感器 CSI 引脚 | D-PHY lane0 + CK lane | DCMIPP 串行输入 | **1 Gbps/lane**（`PHYBitrate=BT_1000`） | ✗ 现在 80 Mbps |
| 13 | DCMIPP 内部 | PIPE0 像素时钟 = 内核时钟 ÷ 打包宽度 | 写入内存的帧 | 320 MHz 域，112 B/行 | ✗ 100 MHz 域，10 B/行 |

链路 #5/#6/#9/#12 是"必须动"的四条，#10 已自动对好，其余（IC1/IC2/IC6/IC11、XSPI2）
属引导依赖，别动（§4）。

## 12. 第二轮重生成后的对照（2026-10-26 晚，相机参数已进 Appli）

§11 那张表里的"必改"项，这一轮基本都被 CubeMX 自己改对了。本节是**当前工作区实测**，
数据来自：`Apollo_base.ioc`、`Appli/Core/Src/{dcmipp,gpio,i2c,main,stm32n6xx_it}.c`、
`FSBL/Core/Src/main.c`、fork 同路径文件、以及官方 DK
`~/Downloads/stm32n6570-dk-0.6.0/`（`platform/vl53l9-stm32n6570-dk.ioc` +
`platform/FSBL/Core/Src/{main,stm32n6xx_hal_msp}.c` + `interface/platform/platform_utils.c`）。
两边不一致时，**DK 列是官方答案**。

### 12.1 DCMIPP / CSI / MIPI 外设参数

| 项 | base（Appli 生成码） | inFSBL（fork） | DK 官方 | 判定 |
|---|---|---|---|---|
| `DataTypeMode` | `DTIDA` | `DTIDA` | `DTIDA` | 一致 |
| `DataTypeIDA` | `DT_RAW8` | `DT_RAW8` | `DT_RAW8` | 已改对 |
| `DataTypeIDB` | `0`（`.ioc` 写 RAW8） | `0` | `0` | 三方生成码都是 0，DTIDA 模式不用 IDB → 不用管 |
| `PHYBitrate` | `BT_1000` | `BT_1000` | `BT_1000`（手写码；`.ioc` 生成的 `MX_DCMIPP_Init` 反而是 `BT_80`） | 已改对 |
| `NumberOfLanes` / `DataLaneMapping` | `ONE_DATA_LANE` / `PHYSICAL` | 同 | 同 | 一致 |
| `PixelPipePitch` | `112` | `112` | `112` | 已改对 |
| `PixelPackerFormat` | `MONO_Y8_G8_1` | 同 | 同 | 已改对 |
| `SetVCConfig(VC0, dt)` | `BPP8` | `BPP8` | `BPP8` | 已改对 |
| `FrameRate` | `ALL` | `ALL` | `ALL` | 一致 |
| `PeriphClockSelection` | `DCMIPP\|CSI` | 同 | 同 | 一致 |
| DCMIPP 内核时钟 | `IC17` ← PLL4/5 = **320 MHz** | `IC17` ← PLL4/5 = 320 MHz | `IC17` ← **PLL3/3 = 333.3 MHz** | base 与 fork 同；DK 用 PLL3。两者都 ≥ 单 lane 1 Gbps 需求，**不动** |
| IC18（CSI PHY 参考） | PLL4 / **80** = 20 MHz | PLL1 / **80** = 20 MHz | PLL1 / 80（msp 里另有一处 PLL4/1 的旧块） | 频率相同，只是取 PLL4 还是 PLL1（都是 1600 M）→ **等价，不必改** |
| CSI 复位时序 | `CLK_ENABLE` → `FORCE_RESET` → `RELEASE_RESET` | 同 | 同 | 一致 |
| CSI 引脚（CK±/D0±/D1±/REXT） | 7 个都配，`PinAttribute=Appli` | 7 个都配，`PinAttribute=FSBL` | 类似（DK 板引脚不同） | 属性只体现归属；D1 未用但都占着 → 与 fork 一致，不改 |
| NVIC `DCMIPP_IRQn` / `CSI_IRQn` | 使能，0/0（`.ioc` 里是 `NVIC1.*`，Appli 上下文的键名带 1） | 使能，0/0 | DCMIPP 0/0，CSI **0x07/0** | 一致，无需改 |
| NVIC `EXTI0_IRQn` | 使能，0/0（`gpio.c:77-78`） | 使能，0/0 | 使能 0/0 | 一致 |
| `stm32n6xx_it.c` 三个 handler | `EXTI0` / `DCMIPP` / `CSI` 都有，且 `extern hdcmipp` 已生成 | 同 | 同 | 已补齐 |
| PD0 边沿 | `GPIO_MODE_IT_FALLING` | `IT_FALLING` | `IT_FALLING` | **base 现在对了**；要改的是我们驱动的回调名（见 §8.3 更正） |
| `HAL_EXTI_ConfigLineAttributes(EXTI_LINE_0, EXTI_LINE_SEC)` | **无** | 有（`gpio.c:87`） | 有（`main.c:1181`，另配 LINE_13/6） | **仍缺，要补**（USER CODE 区加一行） |
| RIF RIMC（DCMIPP master） | `SEC\|NPRIV`，CID 1 | `SEC\|PRIV`，CID 1 | `SEC\|PRIV`，CID 1 | **建议改 PRIV**（与 DK/fork 同）。NPRIV 时 DCMIPP 发起的访问按"安全非特权"判定 |
| RIF RISUP（DCMIPP/CSI slave） | **无**：`.ioc` 只有 `VP_RIF_VS_RIF1.Mode=RISUP`，无 `RIF.RISUP.*` 键，生成码里 `HAL_RIF_RISC_*` 计数 0 | `RISUP.DCMIPP.Lock=true,Privilege=true` + `RISC_SlaveConfigLock(DCMIPP)`、`(CSI)` | `RISUP.DCMIPP.Lock=true,Privilege=true` + `RISC_SlaveConfigLock(DCMIPP)` | **缺**。不锁=保持复位默认，功能上多半能跑；但与安全属性组合是未验证项 |
| GPIO 五脚 pad 属性 | PB10/PB11/PD0/PD5/PF13 = `SEC\|NPRIV`（`.ioc` `Secure=true,Cid=1,Appli=true`） | 同（fork 多一条 PA3） | 各脚 `SEC\|NPRIV` | **三方都是 SEC\|NPRIV**，先前"与归属矛盾"的担心可以撤销：Appli 就是 `CORTEX_M55_S`（安全核），写安全 pad 合法 |
| SAU 区域 | `.ioc` 有 `SAU.` 键 **0 条**（`Appli.IPs` 里挂了 SAU） | 同样无 | DK 的 `Appli.IPs` 有 SAU，`.ioc` 也 `SAU.` 0 条 | 三方一致 → 现状不是差异项；仍属**未验证**（相机跑在安全侧就不需要 NS 开窗） |
| UART7（日志出口，非相机但被 `tof.c` 依赖） | 不存在 | `UART7` 115200 8N1，PB4/AF10 + PA3/AF8 | DK 用 `USART1` | **要么加一个 UART，要么把上报出口换掉**，否则 `dump_send()` 无定义引用 |
| MCO2 / XIN | `MCO2SOURCE_IC20` + `MCODIV_2`，IC20=PLL4/64=25 M → **12.5 MHz**，写在 **FSBL** `main.c:247-248` | 同，IC20=PLL1/64 | DK 是 `MCO2 = HSI = 64 MHz`（模块自带时钟，DK 外层代码 `ext_clock=16 MHz`） | base 与 fork 一致 → 不改；但要和 `VL53L9_BOARD_EXT_CLOCK_HZ=12500000` 同批上板验证 |

### 12.2 相机链所需时钟：源 → 目的 → 频率（当前 base 实测）

| # | 源 | 中间级 | 目的 | 目标 | base 现在 | 谁在配 |
|---|---|---|---|---|---|---|
| 1 | HSI | `RCC_HSI_DIV1` | PLL1/PLL4 参考 | 64 MHz | 64 MHz ✓ | FSBL `SystemClock_Config` |
| 2 | HSI 64 M | PLL1 M1 N25 P1=P2=1 | PLL1 输出 | 1600 MHz | 1600 MHz ✓ | FSBL |
| 3 | HSI 64 M | PLL4 M1 N25 P1=P2=1 | PLL4 输出 | 1600 MHz | 1600 MHz ✓ | FSBL（`.ioc` 已 ON） |
| 4 | PLL1 | IC1 ÷2 | CPUCLK | 800 MHz | 800 MHz ✓ | FSBL |
| 5 | PLL1 | IC2 ÷8、IC6 ÷4、IC11 ÷4 | SYSCLK / AHB 100 M / APB1-5 100 M | base 值 | 100 MHz ✓ | FSBL（**别照 fork 改成 32 M**） |
| 6 | PLL4 | **IC17 ÷5** | **DCMIPP 内核** | 320 MHz | 320 MHz ✓ | Appli `HAL_DCMIPP_MspInit` |
| 7 | PLL4 | **IC18 ÷80** | **CSI PHY 参考（D-PHY DLL）** | 20 MHz | 20 MHz ✓（fork 走 PLL1÷80，等值） | Appli MspInit |
| 8 | PLL4 | **IC20 ÷64** → MCO2 ÷2 | **PC9 → VL53L9 XIN** | 12.5 MHz | 12.5 MHz ✓ | FSBL `main.c:247-248` |
| 9 | 传感器 | D-PHY lane0 + CK lane → DCMIPP | 串行输入 | 1 Gbps/lane | `BT_1000` ✓ | Appli `MX_DCMIPP_Init` |
| 10 | PCLK1 100 M | — | I2C2 内核 | 100 MHz（Timing `0x10C0ECFF` ≈99 kHz） | ✓ 不改 | — |
| 11 | PCLK1 | — | UART7 内核 | 115200 需要 | ✗ UART7 不存在 | — |
| 12 | DCMIPP | PIPE0，112 B/行，`MONO_Y8_G8_1` | 帧写入内存 | 320 MHz 域 | ✓ | Appli |

### 12.3 这一轮真正的差异只剩 5 条

1. `HAL_EXTI_ConfigLineAttributes(EXTI_LINE_0, EXTI_LINE_SEC)` 缺 → 补（DK/fork 都有）。
2. RIMC DCMIPP 是 `NPRIV`，DK/fork 是 `PRIV` → 改成 PRIV。
3. RISUP（DCMIPP/CSI）完全没配、没锁 → 按 DK 补 `SEC|PRIV` + Lock。
4. 我们的 `vl53l9_stm32.c:499` 回调边沿（Rising）与新的 FALLING 配置不匹配 → 改文件，不改 `.ioc`。
5. UART7 不存在 → `tof.c` 的上报出口待定。

另外两条"归属"层面的事实，改代码前要先接受：
`Appli` 是 `CORTEX_M55_S`（安全应用 + FreeRTOS），相机链放它里面在安全模型上成立；
但驱动的 20 个 `linkedResources` / 9 条 include / `tof_init()` 钩子现在挂在 **FSBL**，
且 `FSBL/Core/Inc/stm32n6xx_hal_conf.h` 的 `HAL_I2C/DCMIPP/UART/RIF` 门控仍是注释状态（实测 42/52/70/83 行）。
所以按现状编译，FSBL 里根本编不出这些句柄——接线要跟着搬到 Appli。

本轮连带结果：`Appli/Core/Inc/stm32n6xx_hal_conf.h` 已由 CubeMX 打开
`HAL_DCMIPP_MODULE_ENABLED`(42) / `HAL_I2C_MODULE_ENABLED`(52) / `HAL_RIF_MODULE_ENABLED`(70)，
UART(83) 仍注释 → `Inc/hal/` 脚手架里 dcmipp/i2c/i2c_ex 三个头可以删（CubeMX 已装的同名文件与我副本 `cmp` 逐字节一致），
uart/uart_ex 两个先留；`vl53l9_hal_modules.h` 在 Appli 侧不再必要，但只要驱动还挂 FSBL 就仍需它。

## 13. 接线搬家：驱动整体从 FSBL 迁到 Appli（2026-10-26 晚，本轮改动）

§12.3 末尾那条"接线挂错工程"已经改掉。搬的是**接线**，不是代码：
`Drivers/vl53l9*`、`Components/tof` 里的文件一个都没动位置，改的是哪个子工程看得见它们。

| 载体 | 搬前 | 搬后（实测） |
|---|---|---|
| `FSBL/.project` linkedResources | 40 条（20 HAL/ExtMem + 20 vl53l9/tof） | **20 条**，驱动 0 |
| `Appli/.project` linkedResources | 27 条（HAL/ExtMem/FreeRTOS），驱动 0 | **47 条**，其中驱动 20 |
| `.cproject` 驱动 include（10 条 × 4 处列表） | FSBL 有、Appli 无 | Appli 有（4 个列表 × 10 = 40 条 `listOptionValue`），FSBL 0 |
| `.cproject` 的 `Defaults` 串 | FSBL 内含驱动路径 | 同步搬到 Appli；两处（Debug/Release 各 assembler+compiler 共 4 个字段） |
| `sourceEntries` | 两侧都只有 Core/Middlewares/Drivers(+RTOS2) | Appli 追加 `Components`（2 处），FSBL 撤掉 |
| `tof_init()` / 采集循环钩子 | FSBL `main.c` 的 USER CODE 2 + while(1) | Appli `main.c` USER CODE 2 调 `tof_init()`，采集循环改成 `tofTask` 线程 |
| `MEMSYSCTL->MSCR` cache 声明 | FSBL USER CODE 1 | Appli USER CODE 1（同样在 `SCB_EnableICache()` 之前） |
| `makefile.targets` | FSBL 列 40 个对象、Appli 列 27 | 由 `scripts/sync-build-hook.py` 再生：FSBL 20、Appli 47 |

### 13.1 为什么 FSBL 的 hal_conf 不是"手工补门"而是"把需求搬走"

`FSBL/Core/Inc/stm32n6xx_hal_conf.h` 的 I2C/DCMIPP/UART 门（实测 42/52/83 行注释态）是 CubeMX
按 `.ioc` 生成的；FSBL 的 `.ioc` 归属里只有引导链（XSPI2/EXTMEM），所以它**永远不该**有这些门。
手工解注释的结果是下一次 Generate Code 抹掉、且两台机器编出两套 HAL 可见集合。
搬家之后 FSBL 一个都不需要 → 门保持注释即正确状态，实测 FSBL 生效门只剩
`XSPI/GPIO/EXTI/DMA/RCC/PWR/CORTEX` 七个（86-95 行）。

### 13.2 采集循环为什么必须变成线程

Appli 的 `main()` 在 `USER CODE 2` 之后是
`osKernelInitialize() → MX_FREERTOS_Init() → osKernelStart()`（实测 `Appli/Core/Src/main.c:104-109`），
`osKernelStart()` 不返回 → FSBL 那种在 `USER CODE` 里 `while(1){tof_task();}` 的写法在 Appli 永远执行不到。
所以：`tof_init()` 留在 `USER CODE 2`（调度器未起，`HAL_Delay()` 可用），
`tof_task()` 循环搬进 `app_freertos.c` 的 `tofTask`（`osPriorityHigh`、栈 512×4 B）。
高优先级的理由是实测的：`vl53l9_stm32.c:419 platform_wait_for_event()` 是**自旋等帧**
（`while(!(plt_evt & platform_evt) && !_timeout_expire(...)){}`），没有阻塞点。

**未测**：FreeRTOS 堆 `configTOTAL_HEAP_SIZE = 8192`（实测 `FreeRTOSConfig.h:76`），
`tofTask` 2048 B + defaultTask 512 B + idle 512 B + 三个 TCB ≈ 3.5 KB，账面够，
但没上板验证过 `osThreadNew` 返回非 NULL。若失败，第一选择是把栈降到 256×4，
而不是动 heap（heap 大小 CubeMX 管辖）。

### 13.3 §12.3 那 5 条差异的落地情况

| # | 差异 | 本轮 |
|---|---|---|
| 1 | `HAL_EXTI_ConfigLineAttributes(EXTI_LINE_0, EXTI_LINE_SEC)` 缺 | **未做**，改动落在 `gpio.c` 生成区，需要先进 `.ioc` 或写 USER CODE 区 |
| 2 | RIMC DCMIPP 是 `NPRIV`，DK/fork 是 `PRIV` | **未做**，同上（`main.c` 生成区） |
| 3 | RISUP 未配未锁 | **未做** |
| 4 | 驱动回调接的是 Rising 边，板子是 FALLING | **已改**：`vl53l9_stm32.c` 现在 Rising/Falling 都接到同一个 helper（置位是幂等 OR），实测开态 map 里 `HAL_GPIO_EXTI_Falling_Callback` 有定义 |
| 5 | UART7 不存在 → `dump_send()` 链接期挂 | **已改**：`vl53l9_board.h` 新增 `VL53L9_BOARD_LOG_UART_ENABLE`（默认 0），关闭态连组包缓冲 `s_dump_buf` 与 CRC 一起不生成 |

### 13.4 两态构建实测（headless `make -C <proj>/Debug`，GCC 14.3.rel1）

| 状态 | 目标 | text | data | bss | 结论 |
|---|---|---|---|---|---|
| `FEATURE_VL53L9=0` | FSBL | 61416 | 12 | 3268 | 与搬家前基线逐字节同级，未受影响 |
| `FEATURE_VL53L9=0` | Appli | 34744 | 16 | 13784 | 与基线一致；ELF 内 `vl53l9` 符号 **0** |
| `FEATURE_VL53L9=1` | Appli | 124124 | 2392 | 129088 | 链接通过；`tof_init`/`StartTofTask`/`hdcmipp`/`hi2c2`/`vl53l9_start` 全部有定义 |

增量 = **+89380 B text / +2376 B data / +115304 B bss**。
关态构建 0 error、新增 0 warning；开态剩 2 条 warning，都在厂商层
（`tnr.c:135` -Wdangling-pointer、`ratenorm.c:682` -Wchar-subscripts），不是我们的改动。

**一个要接受的副作用（实测）**：`FEATURE_VL53L9=0` 时 `makefile.targets` 仍会把 20 个
驱动源编成 `.o`（钩子只看 `.project`，不看宏）。其中 L1/L3（`vl53l9_stm32.c`、`tof.c`、
`postprocess_csi.c`）体是 0 字节 —— 它们整个文件包在 `#if` 里；但 **L0 厂商层没有开关**，
实测 17 个 `.o` 共约 77 KB text 被编出来，靠链接期 `--gc-sections` 全部丢弃，
所以镜像没变大。代价是关态白花编译时间，且"关态不变大"这件事依赖 gc-sections。
可选处置：让生成器读 `vl53l9_conf.h` 的开关值，关态时干脆不把 L0 挂进 HOOK_WANTED
（代价：每次拨开关要重跑生成器）；或者接受现状。**当前选择：接受**，因为不动厂商文件是硬约束。

### 13.5 仍未证的点

- CubeMX 下一次 Generate Code 会不会**保留**我们手写的 20 条 `linkedResources`。
  本轮 `Appli/.project` 被 CubeMX 重写过一次，重写后的文件里没有手写条目 ——
  但那批条目当时还挂在 FSBL，所以这既不能证明会保留、也不能证明会丢。
  对照实验：先提交当前 `Appli/.project`，在 CubeMX 里改一个无关项再重新生成，
  然后 `git diff Appli/.project` 看 20 条驱动 link 还在不在。
- `.cproject` 的 `Defaults` 串（`revA.1.0.6`）由 IDE 的 "Manage Project Inputs" 维护，
  我按 ` || ` 分隔规则手工同步了。IDE 第一次打开工程时会不会把它当成"输入与设置不符"
  并回写，需要在 CubeIDE 里打开一次再看 `git diff`。

## 14. 第三层落地：Drivers/board/ 板级仲裁层（2026-10-27，route B）

§13 的架构讨论里定下的一条：PF13 这类**不属于任何一颗芯片**的事实，不能同时住在
两份芯片私有头里。本轮把它做成了一层，并且**只做了仲裁，没做调度**——
mux 现在只有一个持有者，切换要显式请求。

### 14.1 结论先行的数字（headless `make -C <proj>/Debug all`，GCC 14.3.rel1，全量重编）

| 状态 | 目标 | route B 前 text/data/bss | route B 后 text/data/bss | Δ |
|---|---|---|---|---|
| `FEATURE_VL53L9=0` | Appli | 34744 / 16 / 13784 | **34744 / 16 / 13784** | 0 / 0 / 0 |
| `FEATURE_VL53L9=0` | FSBL | 61416 / 12 / 3268 | **61416 / 12 / 3268** | 0 / 0 / 0 |
| `FEATURE_VL53L9=1` | Appli | 124124 / 2392 / 129088 | **124268 / 2400 / 129088** | **+144 / +8 / 0** |

两件事值得单独记：

1. **关态一个字节都没涨**，和 §13.4 里"板层不受开关控制，关态基线会上移"的预期相反。
   实测原因：`board_csi.o` 确实进了链接（在 `USER_OBJS` 里），但没有任何符号引用它，
   `-Wl,--gc-sections` 把它整块丢掉——`.map` 的 *Discarded input sections* 段里
   `board_csi.o` 命中 **141** 条，ELF 上 `arm-none-eabi-nm | grep board_csi` 命中 **0**。
   所以"关态不变大"这条依赖仍然只有 gc-sections 一个支点，和 §13.4 的结论一致。
2. 开态 **+144 B text / +8 B data**（`board_csi_select` 的代码 + `s_routes` 常量表）。
   `board_csi_owner()` 在 ELF 里**不存在**——目前没人调用它，同样被 gc-sections 丢了。
   这不是 bug，但要清楚：它是留给"抢占可见"这一步的接口，一旦 tof 之外有第二颗传感器
   来问归属，它才会真的进镜像。

两态各 2 条 warning，仍是厂商层那两条（`tnr.c:135` -Wdangling-pointer、
`ratenorm.c:682` -Wchar-subscripts），与本轮改动无关。FSBL 的 `.map` 里 `board_csi` 命中 0，
确认板层没有被拉回引导镜像。

### 14.2 分层现在长这样

```
L3 用例        Components/tof/            tof_init()/tof_task() —— 发起 board_csi_select(tof)
L2 芯片绑定    vl53l9-port/Inc/           vl53l9_board.h —— 只剩 #define VL53L9_BOARD_x board_y(tof)
L2' 板级仲裁   Drivers/board/Inc|Src/     board_csi.h(数据面) board_bus.h(控制面) board_csi.c(mux 唯一持有者)
L1 适配        vl53l9-port/Src/           vl53l9_stm32.c —— 只认 device[].xshut/intr 这些结构体字段
L0 厂商        Drivers/vl53l9{,-transform}/
```

拆分的判据写在 `Drivers/board/README.md`：**这根线是为传像素服务，还是为
"把命令送进去、把事件捞出来"服务**。前者进 `board_csi.h`，后者进 `board_bus.h`。

本轮新增的两行表项是照着这把尺子挪的，之前留在 `vl53l9_board.h` 里其实不成立：

- `BOARD_CSI_BITRATE_tof = 1000000000UL`（D-PHY 线速率）。**整条 lane 只有一个速率**，
  两颗芯片速率要求不同时限不下第二行——这是本表最硬的冲突。
  实测出处 `Appli/Core/Src/dcmipp.c:59` 的 `DCMIPP_CSI_PHY_BT_1000`，
  上溯 `.ioc:45` 的 `DCMIPP.PHYBitratePIPE0=DCMIPP_CSI_PHY_BT_1000`。
  原先这个 1 Gbps 写死在 `tof.c` 的 `hw_config.csi_data_rate` 字面量里（现 170 行取自板表），`.ioc` 与它没有任何机械联系。
- `BOARD_CSI_IRQn_tof = CSI_IRQn`。SoC 侧只有一个 CSI 实例，两颗传感器**共用同一个中断**，
  所以它是板级事实；将来分流要按 VC，而不是按"谁的驱动先注册"。

留在 L2 没挪走的，是确实没人抢的：`VDDA/VDDIO`（模组自身供电）、
`XFER_TIMEOUT`（驱动侧行为选择）、`BUS_TYPE` 的 CSI 半边（VL53L9 自己的能力声明）、
平台名。`huart7` 是明写的**过渡期例外**——它现在的类型可见性还得靠
`vl53l9_hal_modules.h` 兜底，而板层按纪律不开 HAL 门，所以不能把它的 extern 搬过来。

### 14.3 三处纪律，各买什么

| 改动 | 买到的性质 | 实测证据 |
|---|---|---|
| `tof.c` 里原来的 `HAL_GPIO_WritePin(GPIOF, GPIO_PIN_13, SET)` → `board_csi_select(BOARD_SENSOR_TOF)` | 全仓库只有 `board_csi.c` 能碰 mux；第二颗芯片要抢通路时，冲突点从"两份头各写一次 GPIO"收敛成一个函数 | `grep -n HAL_GPIO_WritePin Components/tof/Src/tof.c` 命中 **0**；`vl53l9_stm32.c` 里剩下的 6 处都只写 `device[].xshut/intr`，引脚身份来自板表 |
| `vl53l9_board.h` 里 12 个宏改成向 `board_csi.h`/`board_bus.h` 取值 | 芯片层不再有板级常量；换板只动一张表 | L1/L2/L3 的**代码行**里 `GPIOF\|GPIO_PIN_13\|DCMIPP_PIPE\|0x52\|1000000000\|12500000\|hi2c2` 硬编码命中 **0**（`PD5`/`GPIO_PIN_0` 等字样只剩行尾注释，那是给人读的） |
| `vl53l9_stm32.c:55` 加 `_Static_assert(board_bus_kind(tof) == BOARD_BUS_I2C, ...)` | 有人把控制面改成 SPI/I3C 时在编译期拦下，而不是运行时发现没有对应传输原语 | 关态/开态均 0 error 通过；用 `_Static_assert` 而非 `#if`，因为 `BOARD_BUS_I2C` 是枚举常量，`#if` 里会退化成 0 |

`board_csi_select()` 返回**切换前的占有者**而不是 `void`，是为了让"抢占"在调用点
变成看得见的事件；当前 `tof.c` 选择忽略它（只有一颗传感器，忽略是安全的）。

### 14.4 构建接线与一个必须知道的 IDE 行为

- `Appli/.project`：新增 1 条 linkedResource，`Drivers/board/board_csi.c` →
  `PARENT-1-PROJECT_LOC/Drivers/board/Src/board_csi.c`（与既有 20 条同格式，`type=1`）。
- `Appli/.cproject`：4 个 include 列表各加 `../../Drivers/board/Inc`，
  两行 `Defaults`（`revA.1.0.6`）的 field10/field11 同步；XML 解析通过。
- `python3 scripts/sync-build-hook.py` → `Appli/makefile.targets` 的 `HOOK_WANTED`
  由 47 项变 **48** 项。

**实测到的 IDE 行为（重要）**：改了 `.cproject` 的 include 列表之后，
`Appli/Debug/*/subdir.mk` 里的编译命令行**不会**自动出现 `-I../../Drivers/board/Inc`
（关态构建日志里 `heap_4.c` 那条命令的 `-I` 末尾仍停在 `-I../../Components/tof/Inc`）。
本轮能编过，靠的是钩子注入的
`export C_INCLUDE_PATH := ../../Drivers/board/Inc`（`Appli/makefile.targets:114`，
现在只剩这一条，说明其余路径 IDE 都已经认识了）。
推论：**新增源文件或新增 include 路径后不要期待 Debug/ 自己跟上**——
要么重跑生成器，要么在 IDE 里 Project→Clean 让它重写 subdir.mk。
CubeIDE 是否会在下一次 Clean 时把 `board/Inc` 补进 `-I`，本轮未验证。

### 14.5 本轮没做、下一颗立项时必须做

1. `board_csi_select()` **没有互斥**。两颗传感器并行时会互相切走通路，
   现在只是"抢"变成可见的，还没变成被禁止的。升级路径：`osMutexId` 包住 select，
   或者改成"占用即拒绝"（返回旧占有者非空就直接失败）。
2. 表项去重。建议加 `_Static_assert` 比对不同行的 `mux_pin`/`addr`/`int_pin`，
   把"两颗芯片撞同一根 EXTI 线"从运行时提前到编译期。现在只靠 README 的口头纪律。
3. `huart7` 与 `VL53L9_BOARD_LOG_UART_*` 应在 CubeMX 真的配出 USART 后搬进
   `board_bus.h`，改名 `BOARD_LOG_UART_*`。
4. 第二颗传感器立项时，**先改 `.ioc`（DCMIPP 要 Pipe 1、lane 速率要协商）再生成本表**。
   只改表不改 `.ioc` 的后果不是报错，是那一帧永远不来（`tof_task()` 走超时分支）。




