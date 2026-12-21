# VD55G1 移植到 Apollo_base 调研

> 基线：`feature/vl53l9-driver`，HEAD `68fa10e`（2026-11-01）
> 参考实现：`~/code/stm_projects/Apollo_cam_vl53l9/sensors/`、`~/Downloads/SoftwarePackage/Middlewares/STM32_MW_CAMERA/`、`STM32_MW_ISP/`
> 本文只做调研，不改代码。

## 0. 先看结论

VD55G1 的**厂商驱动本身很好搬**：`vd55g1.c/h` 不依赖 HAL、不依赖 RTOS，只通过一组函数指针访问 I2C/复位脚/delay/log。真正的工作量在四件事：

1. **板级事实**：摄像头接在 Apollo 的哪条 I2C、哪个复位脚、XCLK 从哪来、CSI mux 哪一路、电源时序——这些 `.ioc` 里现在都没有。
2. **DCMIPP 通道登记**：Apollo 当前只配了 `PIPE0 + VC0 + RAW8 + 1 Gbps`，是给 VL53L9 的；VD55G1 要么复用 Pipe0（切换时重配），要么按 `board_csi.h` 的设计加 Pipe1。
3. **分层适配**：按仓库现有的 L0/L1/L2/L2'/L3 规则，把 CMW 适配层换成一个薄的 `vd55g1_stm32.c`，比整包搬 CMW 更干净。
4. **ISP（可选）**：VD55G1 是**单色全局快门**，ISP 的 AWB/CCM/demosaic 对它没有意义；只有黑电平、坏点、对比度/gamma、AE/统计区域值得调。多数机器视觉场景建议先走 RAW8→Y8 直通，ISP 作为第二阶段可选项。

建议的里程碑与粗略工作量（不含硬件改板）：

| 阶段 | 内容 | 粗略人日 |
|---|---|---|
| M0 | 原理图核对 + `.ioc` 登记（I2C/DCMIPP Pipe1/GPIO/RIF） | 1–2 |
| M1 | I2C 通、读到 `0x53354731`，patch 上传成功，FSM 到 SW_STBY | 1–2 |
| M2 | 测试图（patgen）经 CSI 进 DCMIPP，能取到整帧 | 1–2 |
| M3 | 真实图像、分辨率/帧率/曝光/翻转，双缓冲与 cache 维护 | 2–4 |
| M4 | 与 VL53L9 的 mux/PHY/IRQ 共存与仲裁 | 1–2 |
| M5 | ISP 接入 + 单色调参（可选） | 3–10 |

---

## 1. VD55G1 是什么

| 项目 | 值 | 来源 |
|---|---|---|
| 分辨率 | 804 × 704，约 0.56 MP | `vd55g1.h:32-33`；CAM-55G1 data brief |
| 快门 / 色彩 | 全局快门 / **单色** | CAM-55G1 data brief |
| 输出 | RAW8、RAW10；驱动目前只实现 RAW8 | `vd55g1.c:513-537`；模块规格书 |
| CSI-2 | **1 data lane**，≤ 1.2 Gbps/lane | 模块规格书；`vd55g1.h:77-81` |
| 控制接口 | I2C Fast+ ≤ 1 MHz；也支持 I3C 12.5 MHz SDR | 模块规格书 |
| I2C 地址 | 默认 `0x20`（**含 R/W 位**，即 7-bit `0x10`） | 模块规格书；`cmw_io.h:31` |
| 外部时钟 | 6–27 MHz | 模块规格书 |
| 电源 | 2.8 V 模拟 / 1.15 V 数字核 / 1.8 V 或 1.2 V IO | 模块规格书 |
| 帧率 | 2–168 fps（驱动枚举） | `vd55g1.h:35-38` |
| 内置图像处理 | 自动曝光、自动暗校准、动态坏点、降噪、gamma、模拟/数字增益 | CAM-55G1 data brief |
| 其他 | AWU、背景移除、事件模式、crop/binning/subsampling、4 个 context、4 个 GPIO、温度传感器、测试图 | CAM-55G1 data brief |

两个容易踩的点：

- **必须每次上电上传固件 patch**。传感器只有 ROM，patch 以 C 数组编进固件，按 cut 版本选 `cut_1`（1.22）或 `cut_2`（2.2）。patch 上传失败或版本不匹配，FSM 不会进 SW_STBY。
- **I2C 地址的“位宽”**。ST 的 BSP 把 `0x20` 直接传给 `HAL_I2C_Mem_Read()`（`BSP/src/apollo.c:135-140`），HAL 的 `CR2.SADD` 要的是**含 R/W 位的 8-bit 地址**，所以 `0x20` 对应 7-bit `0x10`。`board_bus.h` 里现有 `0x52` 被注释成“7-bit”，实际也是 8-bit 形式（VL53L9 7-bit 是 `0x29`）。新加行时不要按“7-bit”字面值填。

---

## 2. 驱动由哪些组成

参考实现是四层，不是一个大文件：

| 层 | 文件 | 行数 | 职责 |
|---|---|---|---|
| L0 厂商核心 | `sensors/vd55g1/vd55g1.c` + `.h` | 1152 + 182 | 寄存器定义、启动、patch、模式/帧率/曝光/翻转/测试图/AWU；只通过 `VD55G1_Ctx_t` 的函数指针访问硬件 |
| L0 固件 | `vd55g1_patch_cut_1.c` / `cut_2.c` | 394 / 97 | 两个 cut 的 patch 字节数组，被 `vd55g1.c` 直接 `#include` |
| L1 适配 | `sensors/cmw_vd55g1.c` + `.h` | 431 + 51 | 把 `VD55G1_Ctx_t` 接到 CMW 的 I2C/GPIO/delay；填 `CMW_Sensor_if_t`；配置默认值（12 MHz、1.2 Gbps、lane swap=0、GPIO 输入、AWU 关） |
| CMW 中间件 | `cmw_camera.c/h`、`cmw_sensors_if.h`、`cmw_utils.c` | — | 通用传感器选择、DCMIPP pipe 的 crop/decimate/downsize/packer、CSI 配置、ISP helper 的通用外壳 |
| BSP/应用 | `cmw_io.h`、`BSP/src/apollo.c`、`main.c` | — | I2C 句柄/地址/复位脚宏、HAL I2C Mem 16-bit 读写、帧缓冲与 Pipe 启动 |

调用关系：

```
L3  camera task / camera_init
      │
      ▼
L1  vd55g1_stm32.c  ──  I2C 8/16/32、write_array、reset、delay、log
      │                 （如果用 ISP，还实现 ISP_AppliHelpers）
      ▼
L0  vd55g1.c + patch_cut_1/2.c  ──  纯寄存器序列
      │
      ▼
L2' board_bus.h / board_csi.h  ──  I2C 句柄与地址、复位脚、mux、Pipe/VC/DT/bitrate
      │
      ▼
CubeMX 生成物：i2c.c / dcmipp.c / gpio.c
```

**不建议整包搬 CMW。** 它带来的价值主要是三块：`write_array` 的 128 字节分块（`cmw_vd55g1.c:134-152`）、传感器配置默认值（`cmw_vd55g1.c:242-280`）、以及 ISP helper 的通用接口。前两块在 L1 里几十行就能复现；第三块直接实现 `ISP_AppliHelpersTypeDef` 更直观。CMW 的 `cmw_camera.c` 还会假设自己的 BSP、自己的 `XSHUTDOWN` 宏和自己的 pipe 配置，和 Apollo 的 `board_*` 分层会打架。

另外注意：`Apollo_cam_vl53l9` 里 **VD55G1 实际没有启用**（`USE_VD55G1_SENSOR` 未定义，`RegisterBusIO`/I2C 初始化被注释），它的价值是“代码参考”，不是“能跑的基线”。

---

## 3. 启动流程

以 `vd55g1.c` 的实现为准，分“上电/复位 → boot → setup → stream”四段。

### 3.1 上电与复位

1. 加上 2.8 V / 1.15 V / 1.8 V（或 1.2 V）电源，给 XCLK（6–27 MHz）。
2. `XSHUTDOWN` 拉低 10 ms，再拉高 10 ms（`vd55g1.c:1019-1022`）。
   - CMW 版本的上电序列是低 200 ms → 高 20 ms（`cmw_vd55g1.c:381-390`），更保守；板上电源建立慢时用这个。
   - 参考代码里还有“Disable MB1723 2V8”的板级注释，那是 DK 的电源开关，Apollo 要按自己的原理图处理。

### 3.2 Boot（`vd55g1.c:431-452`）

| 步骤 | 动作 | 寄存器/值 | 失败表现 |
|---|---|---|---|
| 1 | 等 FSM 进 READY_TO_BOOT | `0x001C == 0x01`，10 ms 轮询、500 ms 超时 | 一直 `0xFF`：I2C 不通/没时钟/复位时序错 |
| 2 | 读 model ID | `0x0000 == 0x53354731` | ID 错：地址错或 16-bit 子地址模式不对 |
| 3 | 读 revision | `0x0004`：`0x1010` = cut1，`0x2020` = cut2 | 未知 revision 直接拒绝 |
| 4 | 读 ROM revision | `0x0008` | 仅日志 |
| 5 | 写 patch 到 `0x2000` | 按 128 字节分块 burst write | 写入失败/长度错 |
| 6 | 触发 patch+boot | `0x0200 = 2`，轮询 `0x0200 == 0`（ACK） | 超时：patch 内容/长度不对 |
| 7 | 校验 patch 版本 | `0x0012`：cut1 应为 `0x0116`（1.22），cut2 应为 `0x0202`（2.2） | 版本不符：选错 patch 或写入截断 |
| 8 | 等 FSM 进 SW_STBY | `0x001C == 0x02` | 卡住：patch 未生效/供电不稳 |
| 9 | 配置 4 个 GPIO | `0x051D + i = 0x01`（输入） | 一般不影响出图 |

关键细节：

- patch 是**每次上电**都要做的，不是烧一次就完。
- `VD55G1_ApplyPatch()` 按 revision 二选一（`vd55g1.c:398-414`）；两个 patch 数组都编进固件，约 37 KB `.rodata`，注意 Appli 的 511 KB ROM 预算。
- I2C 建议跑 Fast+（≤1 MHz）；30 KB patch 在 400 kHz 下约 0.6–0.9 s，启动阶段要有心理准备，别被看门狗打断。

### 3.3 Start 时的 Setup（`vd55g1.c:761-790`）

顺序固定，不能随意调换（后面的算帧长依赖前面的行/帧寄存器）：

1. **时钟**：写外部时钟频率 `0x0220`，写 MIPI 数据率 `0x0224`；再由数据率反推像素时钟（`vd55g1.c:491-511`、`454-489`）。
2. **输出**：`0x030A = 8`（RAW8），`0x030C` 的 bit6/bit3 配数据/时钟 lane swap，`0x030F = 0x2A`（CSI-2 RAW8 data type）。
3. **尺寸**：`0x052E` 读写控制（binning），`0x0514/0x0516` X 起点/宽度，`0x0510/0x0512` Y 起点/高度。支持 804×704、800×600、640×480、320×240（320×240 是 640×480 再数字 2× binning）。
4. **行/帧长**：`0x0300` 行长度按宽度和 MIPI 速率算；`0x050C` 帧长按目标 fps 算，且不小于“高度 + 86 行消隐”。
5. **曝光**：`0x0372` 最大粗积分行数 = 帧长 − 10；`0x0500 = 0`（自动曝光）——**测试图模式下改为手动**。
6. **翻转/镜像**：`0x0302`。
7. **测试图**：`0x0304`（关 / 对角灰度 / 伪随机）。
8. **抗闪烁**：`0x0482`（关 / 50 Hz / 60 Hz）。

### 3.4 出流与停止

- 出流：`0x0201 = 1`，轮询 ACK，等 FSM `0x001C == 0x03`（`vd55g1.c:792-819`）。
- 停止：`0x0202 = 1`，轮询 ACK（`vd55g1.c:821-830`）。
- 任何一步失败，先读 `0x0010` ERROR_CODE（`display_error()`）。

---

## 4. 移植到 Apollo_base 要做的工作

### 4.1 先核对板级事实

这一节不确认，后面所有代码都是猜。

| 事实 | Apollo_base 现状 | 影响 / 建议 |
|---|---|---|
| 摄像头连接器 | `.ioc` 里没有摄像头，只有 tof 的 CSI | 需要原理图确认 1-lane 接线、lane 极性、连接器引脚 |
| I2C | 只开了 I2C2（PB10/PB11），给 VL53L9；timing `0x10C0ECFF`（`i2c.c:41`） | 确认摄像头是否也挂 I2C2。VD55G1 7-bit `0x10` 与 VL53L9 7-bit `0x29` 不冲突，可共总线；若是另一路，要在 `.ioc` 加 I2C 并补 RIF |
| 复位脚 | tof 用 PD5；摄像头复位脚未定义 | 确认摄像头 XSHUTDOWN/RSTN 的引脚与极性；不要沿用参考板的 PA1 |
| 电源 | DK 用 MB1723 2V8 开关；Apollo 未定义 | 确认 2.8 V/1.15 V/1.8 V 的使能脚与时序；上电稳定后再释放复位 |
| XCLK | **MCO2 = PLL4→IC20/64→MCO2/2 = 12.5 MHz**（`FSBL/Core/Src/main.c:245-246`） | **好消息**：VD55G1 接受 6–27 MHz，可以直接吃 12.5 MHz，把 `ext_clock_freq_in_hz` 填 `12500000`，不必改 MCO2。`board_csi.h:87-91` 里“两颗芯片要不同 XIN 就放不下”的冲突，对本颗芯片不成立；只需确认 MCO2 是否真的接到了摄像头连接器 |
| CSI mux | PF13 拉高 = tof（`board_csi.h:82-85`） | 摄像头应走另一路（低电平）；在 `board_csi.h/.c` 加 cam0 行 |
| D-PHY 速率 | tof 是 1.0 Gbps（`dcmipp.c:59`） | VD55G1 最高 1.2 Gbps。两条路：① 让 VD55G1 跑 **1.0 Gbps**，复用现有 `.ioc`；② 运行时切到 `BT_1200`（参考 demo 就是运行时覆盖）。建议先①，有信号完整性问题再② |
| Pipe/VC | 只有 `PIPE0 + VC0 + RAW8` | 建议加 **Pipe1**（主/ISP 管）给摄像头，VC0，DT RAW8；Pipe0 留给 tof。**先改 `.ioc` 再生成本表**，否则代码要 Pipe1 而硬件只配了 Pipe0，帧永远不来 |
| 帧缓冲 | tof 是 14.9 KB | 804×704 RAW8 = 566 KB；按 pitch 816 算是 574 KB。Appli RAM 1.5 MB，单缓冲放得下；双缓冲 1.15 MB 很紧。32 字节对齐、DCache invalidate |
| 中断 | CSI/DCMIPP 都是优先级 0，共用 handler | 两颗传感器共用 `CSI_IRQn`；帧回调必须按 pipe/VC 分流，别互相冒领 |
| RIF | DCMIPP/CSI 已配 SEC/PRIV；GPIO 已配属性 | 新 I2C/新 GPIO 要补 RIF；VL53L9 踩过的 RISUP SEC 位问题同样适用 |
| 日志 | Appli 没有 USART | 驱动的 log 回调先空着或走 ITM/SWO；不要为了调试引一个大 UART 依赖 |

### 4.2 `.ioc` 改动清单

按 `board_csi.h` 文件头的规则，**先改 `.ioc`，再改板级表**：

1. **DCMIPP**：新增 Pipe1（`VP_DCMIPP_VS_PIPE1`），`DataTypeIDA = DCMIPP_DT_RAW8`，VC0，`PixelPackerFormat = MONO_Y8_G8_1`，pitch 816，`FrameRate = ALL`。
2. **CSI**：1 data lane，`PHYSICAL_DATA_LANES`，PHY 先保持 `BT_1000`（与 tof 一致）；若选 1.2 Gbps 再改 `BT_1200`。
3. **I2C**：如果摄像头不在 I2C2，加对应 I2C 实例；地址不进 `.ioc`，运行时填。
4. **GPIO**：摄像头复位/电源使能；PF13 已有；若用摄像头中断，加 EXTI（注意 EXTI 线号 = 引脚号）。
5. **RIF**：新 IP 的 RISUP/RIMU 属性；GPIO 的 `HAL_GPIO_ConfigPinAttributes`。
6. **时钟**：DCMIPP 已是 320 MHz（IC17/5），CSI 20 MHz（IC18/80），够 804×704@168；ISP 全开时的吞吐要实测。
7. **重新生成后**：按仓库已知的“重生成附带伤害”恢复本地补丁——HAL DCMIPP 的 CCFR 补丁、xspi 链接脚本注释、dcmipp.c 的三处参数、sfdp case-0 等。恢复时点名 `git restore`，不要整树回滚。

### 4.3 软件分层落地

建议目录（与 vl53l9-port 对称）：

```
Drivers/vd55g1/                         L0：vd55g1.c/h + patch_cut_1/2.c
Drivers/vd55g1-port/Inc/vd55g1_conf.h   功能开关（默认 0/1 自己定）
Drivers/vd55g1-port/Inc/vd55g1_board.h  L2：全部宏别名到 board_*
Drivers/vd55g1-port/Src/vd55g1_stm32.c  L1：I2C/reset/delay/log/CSI/（可选 ISP helper）
Drivers/board/Inc/board_bus.h           加 cam0 的 I2C/复位/中断行
Drivers/board/Inc/board_csi.h           加 cam0 的 Pipe/VC/DT/bitrate/mux 行
Drivers/board/Src/board_csi.c           s_routes[] 加一行
Components/camera/                      L3：camera_init / camera_task / 模式与曝光
Appli/Core/Src/main.c                   调度器启动前 camera_init()
Appli/Core/Src/app_freertos.c           挂 cameraTask
```

L1 要实现的回调（`VD55G1_Ctx_t`，`vd55g1.h:147-167`）：

- `read8/read16/read32`、`write8/write16/write32`：HAL I2C Mem，16-bit 子地址。
- `write_array`：按 128 字节分块。
- `shutdown_pin`、`delay`、`log`。
- 配置：`ext_clock_freq_in_hz = board_xin_hz(cam0)`（12.5 MHz）、分辨率、fps、`data_rate_in_mps`（先 1000）、lane swap=0、4 个 GPIO 输入、AWU 关。

两个建议：

- **加 `_Static_assert`**：cam0 与 tof 的 Pipe/IRQ/EXTI 不能相同。`board_csi.h` 的注释已经提示了这一点，但还没落地。
- **给 mux 加“占用/释放”语义**：现在的 `board_csi_select()` 只写 GPIO + 记 owner，没有互斥。两颗芯片真并行时，需要“选路 + 一帧传输”的临界区；更现实的做法是**同一时刻只允许一颗出流**，切换时 stop 另一颗、重配 PHY/Pipe、等 D-PHY 锁定。

### 4.4 DCMIPP 与缓冲

最小可用配置：

- Pipe1，VC0，`DCMIPP_DT_RAW8`，1 lane，physical mapping，pitch 816，`MONO_Y8_G8_1`。
- 缓冲 574,464 B，`__attribute__((aligned(32)))`，放 RAM；每帧后 `SCB_InvalidateDCache_by_Addr`。
- 804×704@1.0 Gbps：像素率 125 Mpix/s，理论约 220 fps，传感器上限 168 fps，带宽够。
- 如果走 ISP：Pipe1 输入 RAW8，ISP 输出 Y8 或 RGB；统计/帧回调按 ISP 中间件的约定接。

### 4.5 与 VL53L9 共存

- **mux 互斥**：PF13 只有一根，两个传感器不能同时出流。建议在 L3 明确“当前占用者”，切换时先 stop 对方。
- **PHY 速率是全局的**：一条 lane 一个 `PHYBitrate`。最省事是让 VD55G1 跑 1.0 Gbps；否则每次切换都要 `HAL_DCMIPP_CSI_SetConfig()` 改速率并等 D-PHY 锁定。
- **Pipe/VC 分开**：tof 用 Pipe0，camera 用 Pipe1；这样两套 crop/pitch/packer 不用来回改。
- **IRQ 共用**：`CSI_IRQn` 只有一个；帧回调里先看 pipe/VC 再分发给对应事件。
- **I2C 地址**：`0x10`（7-bit）与 `0x29`（VL53L9 7-bit）不冲突；共总线没问题，但地址表要按 8-bit/7-bit 的约定写清楚。

### 4.6 上板 bring-up 顺序

1. **I2C 通**：读 `0x0000`，期望 `0x53354731`。读不到先查地址（0x20/0x10）、16-bit 子地址、上拉、供电、XCLK。
2. **复位与 FSM**：拉低/拉高复位，轮询 `0x001C` 到 `0x01`。
3. **patch**：上传、`0x0200=2`、校验 `0x0012`、等 `0x001C=0x02`。失败先读 `0x0010`。
4. **测试图**：打开对角灰度 patgen，起 DCMIPP Pipe1，抓整帧。这一步能同时验证 lane 数、PHY 速率、极性、pitch、packer——**不要一上来就接镜头**。
5. **真实图像**：关 patgen，确认帧率、曝光、翻转、画面无撕裂/错位。
6. **模式**：804×704 / 800×600 / 640×480 / 320×240 逐个过；检查每档的 crop 与 pitch。
7. **性能**：统计帧间隔、DCMIPP overrun、cache invalidate 后的数据一致性；必要时改双缓冲或降帧率。
8. **共存**：与 tof 交替切换，确认 mux/PHY/Pipe 重配后两边都能恢复。

### 4.7 风险清单

| 风险 | 现象 | 处理 |
|---|---|---|
| 选错 cut 的 patch | FSM 卡在 boot，`0x0012` 版本不符 | 读 `0x0004` 再选 patch；不要硬编码 |
| I2C 地址位宽搞错 | 全 `0xFF` / 全 `0x00` | 记住 HAL 要 8-bit：`0x20` = 7-bit `0x10` |
| 复位/电源时序太短 | 偶发 boot 失败 | 用 200 ms/20 ms 的保守序列；等电源稳定 |
| PHY 速率不匹配 | 无帧、D-PHY 不锁 | 传感器与 DCMIPP 的 bitrate 必须成对；先统一 1.0 Gbps |
| Pipe 没在 `.ioc` 里 | 代码要 Pipe1，硬件只配了 Pipe0，永远等帧超时 | 先改 `.ioc`，再改板级表 |
| pitch 不对 | 图像斜/错位/尾部垃圾 | pitch 按 16 对齐：804→816 |
| cache 不一致 | 帧缓冲看起来“半新半旧” | 32 字节对齐 + invalidate；确认 MSCR 的 cache 声明 |
| 双缓冲放不下 | 链接溢出/踩栈 | 单缓冲 574 KB；双缓冲 1.15 MB 要重新算预算 |
| 重生成抹掉本地补丁 | 编译/链接行为突然变化 | 重生成后按清单 `git restore` 点名恢复 |
| 两边同时等帧 | 任务互相冒领/超时 | 按 pipe/VC 分发事件；mux 互斥 |

---

## 5. STM32N6 的 ISP 是什么样的

### 5.1 硬件：ISP 在 DCMIPP 里，不是独立外设

STM32N6 没有一个叫 “ISP” 的独立外设。图像处理在 **DCMIPP**（Digital Camera Interface Pixel Pipeline）里，DCMIPP 有三个 pipe：

- **Pipe0**：dump，适合 RAW 快照/小分辨率。
- **Pipe1**：主 pipe，**ISP 处理链在这里**。
- **Pipe2**：ancillary，辅助尺寸/第二路。

Pipe1 的处理块（按数据流顺序）：

| 块 | 作用 | 可调参数 |
|---|---|---|
| Stat removal | 去掉传感器嵌入的统计行 | `nbHeadLines`（0–7）、`nbValidLines`（≤4094） |
| Bad pixel removal | 坏点替换 | 强度 0–7；另有动态算法阈值 |
| Black level | 黑电平减法 | `BLCR/BLCG/BLCB`，**只有 8-bit（0–255）** |
| ISP decimation | 1/2、1/4、1/8 降采样 | 因子 |
| Demosaic | RAW Bayer→RGB | Bayer 类型（RGGB/GRBG/GBRG/BGGR/**MONO**）；peak/lineV/lineH/edge 八档（0,3,4,6,8,12,16,24） |
| Exposure / ISP gain | 每通道数字增益（也是 AWB 的执行器） | 每通道 shift 0–7 + multiplier 0–127 |
| Color conversion | 3×3 CCM + offset | 系数、输出 clamp |
| Contrast | 9 点亮度 LUT | `LUM_0…LUM_256`，每点 0–31 |
| Gamma | 固定曲线 | **只有 enable，没有参数** |
| Downsize | 独立的缩小 | 比例 |
| Statistics | 3 个统计模块（均值/直方图） | 区域 4–4094 px |
| YUV + packer | 输出格式 | RGB888/565/ARGB8888、YUV444/422/420、MONO Y8 |

**它没有的东西**（和手机 ISP 的重要区别）：

- 没有镜头阴影校正（LSC）；
- 没有锐化、没有 3D 降噪、没有饱和度/色调控制；
- 没有静态坏点表（只有在线坏点替换）；
- gamma 曲线不可调；
- 黑电平只有 8-bit 精度；
- ISP 只在 Pipe1 上，Pipe0/Pipe2 不能各跑一套 ISP；
- demosaic 前 RAW 宽度上限 2688，超了中间件会自动插 decimation；
- 处理是行级/on-the-fly，没有中间帧缓冲，只有目标缓冲。

输入：RAW8/10/12/14 或并口；输出：RGB/YUV/MONO。统计：AE 用的亮度直方图在 black level 之前取，AWB 用的 RGB 均值在 demosaic 之后取；AE 的目标亮度是 **56**（预 gamma，gamma 2.2 后约 128）。

### 5.2 软件：ISP Library + evision + IQTune

ST 的 `STM32_MW_ISP` 由四部分组成：

1. **ISP 核心/服务**（`isp_core.c`、`isp_services.c`）：把上面这些块写进 DCMIPP，管理统计和 pipe 回调。
2. **算法**（`isp_algo.c` + `evision` 静态库）：AE（ST-AE）和 AWB 跑在 Cortex-M55 上，不在硬件里。
3. **IQ 参数**（`isp_param_conf/*.h`）：每个传感器一份 C 头，定义 `ISP_IQParamTypeDef`，由 IQTune 导出。
4. **USB CDC + 命令解析**：IQTune 桌面工具通过 USB 连目标，实时改参数、抓 RAW/ISP 帧、量 sensor delay、导出头文件。

集成顺序（参考 IMX335 的写法）：

1. 填 `ISP_AppliHelpersTypeDef`：`GetSensorInfo`、`Set/GetSensorGain`、`Set/GetSensorExposure` 必填；`StartPreview/StopPreview/DumpFrame` 可选。
2. `ISP_Init(hIsp, &hDcmipp, instance, &helpers, ISP_IQParamCacheInit_xxx)`。
3. 配 CSI + Pipe1，`ISP_Start()`，开始采集。
4. Pipe1 的 VSYNC 回调里 `ISP_IncMainFrameId()` + `ISP_GatherStatistics()`；Frame 回调里处理 dump/ancillary。
5. 主循环/定时器里 `ISP_BackgroundProcess()`，跑 AE/AWB 并写回传感器增益/曝光。
6. 运行时可用 `ISP_SetExposureTarget`、`ISP_SetAECState`、`ISP_SetWBRefMode`、`ISP_SetStatArea`。

### 5.3 对 VD55G1（单色）意味着什么

VD55G1 是单色传感器，且**传感器内部已经有**自动曝光、暗校准、动态坏点、降噪、gamma、模拟/数字增益。这带来三个直接结论：

1. **AWB、CCM、demosaic 全部无意义**。ISP 要么把 demosaic 设成 `MONO`（中间件会跳过 AWB），要么干脆绕过 ISP。
2. **不要“双 gamma / 双降噪 / 双坏点”**。先确认传感器默认的 gamma、DarkCal、DPC、NR 是开是关，再决定 ISP 对应块开不开。单色 + 机器视觉，常见做法是 **RAW8→Y8 直通**，只在需要统一亮度/对比度时才开 ISP 的 black level + contrast + gamma。
3. **AE 只能有一个环**。传感器自己有 `EXP_MODE_AUTO`（`0x0500=0`）；ISP 的 ST-AE 需要 `SetSensorGain/SetSensorExposure`，而当前 `vd55g1.c` **没有暴露增益/曝光 API**（只有 brightness/AWU/flicker）。所以：
   - 方案 A（推荐）：用传感器内部 AE，ISP 的 AEC 关掉；
   - 方案 B：把传感器设成手动曝光，自己在 L1 里加 `SetExposure/SetGain` 寄存器访问，再交给 ISP 的 ST-AE。
   两条路不要同时开。

另外，`CMW_VD55G1_GetSensorInfo()` 目前只填了 width/height（`cmw_vd55g1.c:179-191`）；如果接 ISP，必须补 `name`、`bayer_pattern = MONO`、`color_depth = 8`、增益/曝光 min/max，否则 `ISP_Init` 会失败或 AE 被夹死。

---

## 6. ISP 调参：调什么、按什么原则、为什么

### 6.1 调参的目的

不是“让画面好看”，而是让图像**可重复、可比较、可被下游算法消费**：

- 亮度/对比度在不同光照下稳定（AE 不振荡、不闪烁）；
- 黑是黑、灰是灰，没有偏色/发灰；
- 不削顶、不压暗，保留动态范围；
- 边缘没有明显伪色/拉链，噪声不放大；
- 同一套参数在相同光照/相同模组上结果一致。

对机器视觉/NPU 来说，**稳定性比“讨喜”重要**；对单色 VD55G1，**色彩相关项全部不适用**。

### 6.2 参数表

| 块 | 参数 | 物理作用 | 调的目的 | 怎么调 |
|---|---|---|---|---|
| Stat removal | head/valid lines | 去掉嵌入统计行 | 避免假行/错位 | 按传感器输出格式填；没有就关 |
| Bad pixel | strength 0–7、阈值 | 替换热/死点 | 去椒盐但不吃纹理 | 暗帧/平场统计“移除数”，升到 plataeu 后退一档 |
| Black level | BLCR/G/B 0–255 | 减光学黑电平 | 真黑、正确 WB 比例、正确 CCM | 盖镜头/遮光拍，读暗区均值；不同模拟增益下复核（会漂） |
| Demosaic | type、peak/lineV/lineH/edge | 插值缺失颜色 | 少拉链/伪色，保细节 | 西门子星/45° 边；单色设 MONO/关 |
| ISP gain / WB | 每通道 shift+multiplier | 白平衡/预增益 | 中性灰、不过曝 | 灰卡填满统计区，按色温逐档解 R/G、B/G |
| CCM | 3×3 + offset | 传感器光谱→sRGB | 颜色准确 | WB 固定后，用 24 色卡最小二乘；行和≈1；看 ΔE2000 |
| Contrast | 9 点 LUT 0–31 | 亮度分段增量 | 中间调形状 | 18% 灰落 118–128；别和 AE 目标打架 |
| Gamma | 仅 enable | 固定 2.2 曲线 | 感知编码 | 不能调；确认不要和传感器 gamma 叠加 |
| Statistics | 区域 X0/Y0/W/H、3 个模块 | AE/AWB 的取样区 | 避开天空/饱和区 | 中心加权或全画面；和 AE 一起调 |
| AEC | enable、EV、抗闪烁、sensorDelay | 自动曝光 | 稳定、不闪 | 18% 灰为目标；量 sensor delay；50/60 Hz |
| AWB | enable、最多 5 个 profile | 逐光照白平衡 | 不同色温下中性 | 每个光照单独做；和 CCM 成对 |
| Sensor | gain/exposure min/max、Bayer、位深 | helper 约束 | 防止 AE 夹死 | 从 datasheet/驱动填 |

### 6.3 顺序与原则

推荐顺序（前一步不稳，后一步白调）：

1. **传感器/光学先固定**：对焦、镜头、IR-cut、光源稳定；确认黑电平 pedestal。
2. **Stat removal**（如果有嵌入行）。
3. **Bad pixel**：先静态强度，再动态阈值；暗帧上做。
4. **Black level**：盖镜头/遮光，读暗区；不同增益下复核。**这一步错了，后面 WB/CCM 全是错的。**
5. **Demosaic**（彩色）：西门子星/45° 边，先保细节再加抑制。
6. **WB**（彩色）：灰卡，逐色温；先中性，再谈色彩。
7. **CCM**（彩色）：WB 固定后，24 色卡最小二乘；行和归一，避免整体偏亮。
8. **Contrast/Gamma**：中间调；gamma 固定，只用 contrast LUT 做微调；调完回看 AE 目标。
9. **AE**：目标亮度、EV、抗闪烁、sensor delay；用实际场景做阶跃/渐变测试。
10. **统计区域**：和 AE/AWB 一起定；最后用真实场景回归。

原则：

- **在 RAW 上调，不在 8-bit 预览/JPEG 上调**；拍摄时手动曝光、关 AEC/AWB/gamma。
- **一次只改一个块**；这些块是级联的，先改后面会掩盖前面的问题。
- **逐光照**（AWB/CCM 成对），不是一套参数打天下；ST 的 profile 最多 5 档。
- **不削顶**：任何通道饱和都会让 WB/CCM 拟合失真；18% 灰放中间，留高光余量。
- **客观指标 + 目视**：ΔE2000、灰卡中性度、直方图削顶比例、噪声 σ；最后一定看真实场景。
- **知道硬件不能做什么**：没有 LSC/锐化/降噪/饱和度；这些只能靠镜头、传感器或下游，不要指望 ISP 参数“调出来”。
- **单色传感器只调亮度链路**：black level、DPC、contrast、gamma、AE/统计；AWB/CCM/demosaic 全关。

### 6.4 常见坑

- 在过曝/欠曝的图上调 WB/CCM → 参数随增益漂移，换场景就崩。
- 调 CCM 时 AEC/AWB 还开着 → 拟合的是“算法动过的图”，不是传感器。
- 把 8-bit 预览当 RAW 用 → 黑电平/噪声/饱和度全被压缩过。
- 黑电平没调 → 黑发灰、暗部偏色，误判成“白平衡问题”。
- 行和没归一 → 整体变亮/变暗，CCM 看起来“有效”其实是增益。
- 指望 ISP 锐化/降噪 → N6 没有；过度 USM 会把色噪和光晕放大给 NPU。
- 一套参数通吃所有色温 → AWB profile 是按色温插值的，不覆盖就会偏。
- 把“单模块调参”当“逐台校准” → 没有 LSC/逐模组校准槽，模组间差异不会被补偿。
- 双 gamma：传感器已开 gamma，ISP 再开 → 画面发灰、对比度拉不回来。

### 6.5 对 VD55G1 的具体建议

- **第一版不要接 ISP**：RAW8 → DCMIPP Pipe1 → `MONO_Y8_G8_1`，先把链路、帧率、曝光跑通。单色图对 ISP 的依赖远小于彩色。
- 若需要统一亮度/对比度：只开 **black level + contrast**，gamma 视传感器默认而定；AWB/CCM/demosaic 关。
- **AE 用传感器内部的**（`EXP_MODE_AUTO`），不要同时开 ISP ST-AE；如果将来要用 ISP AE，先在 L1 增加 `SetExposure/SetGain` 并确认寄存器语义。
- 坏点/降噪传感器已经做了；ISP 的 DPC 只在明显热点时开，强度从低往高试。
- 机器视觉/测量类应用：保持线性、别开 gamma/contrast；显示类应用再谈“好看”。
- 如果后面要上彩色传感器（VD66GY/IMX335），再按 6.3 的完整顺序做逐光照调参；VD55G1 这套单色参数不能直接复用。

---

## 7. 建议的落地顺序

1. **M0 板级核对**：连接器、I2C、复位、电源、XCLK、mux、lane 极性。产出一张和 `board_csi.h`/`board_bus.h` 对应的表。
2. **M1 控制面**：`.ioc` 加 I2C/Pipe1/GPIO/RIF → L1 适配 → 读到 ID、patch 成功、FSM 到 SW_STBY。
3. **M2 数据面**：patgen → CSI → DCMIPP Pipe1 → Y8 缓冲；先小分辨率（640×480）降低风险，再上 804×704。
4. **M3 采集**：真实图像、帧率、曝光、翻转、模式切换、cache/双缓冲。
5. **M4 共存**：与 VL53L9 的 mux/PHY/Pipe/IRQ 仲裁；补 `_Static_assert` 与 README。
6. **M5 ISP（可选）**：先单色最小集（BLC/contrast），再决定是否引入 ST-AE/IQTune。

---

## 8. 需要确认的问题

1. Apollo 板上摄像头连接器的具体型号/引脚：CSI 1 lane 接的是 D0 还是 D1？lane 极性是否反？XCLK 是否接 MCO2/PC9？
2. 摄像头挂在哪条 I2C？与 VL53L9 共 I2C2 还是独立？上拉和电平（1.8 V）是否匹配？
3. 摄像头复位/电源使能的引脚、极性、时序？2.8 V/1.15 V/1.8 V 是否由板上 PMIC 统一控制？
4. PF13 mux 的另一路是否就是摄像头？电平定义是否与 tof 相反？
5. 产品目标：只要 Y8 原始图，还是需要 ISP 处理后的亮度/对比度？是否需要自动曝光？这决定 M5 做不做。
6. 帧率/分辨率目标：804×704 全分辨率需要多少 fps？这决定选 1.0 Gbps 还是 1.2 Gbps。
7. 帧缓冲放内部 RAM 还是外部 HyperRAM？是否需要双缓冲/零拷贝给 NPU？
8. 是否允许改 `.ioc` 并重新生成？如果团队对重生成有顾虑，需要先把本地补丁清单固定下来。

---

## 9. 参考

- [VD55G1 datasheet (ST)](https://www.st.com/resource/en/datasheet/vd55g1.pdf)
- [UM3224 — How to integrate and configure the VD55G1 sensor](https://www.st.com/resource/en/user_manual/um3224-how-to-integrate-and-configure-the-vd55g1-sensor-stmicroelectronics.pdf)
- [CAM-55G1 data brief（0.56 MP 单色、1 lane、6–27 MHz）](https://lv.mouser.com/pdfDocs/cam-55g1.pdf)
- [ST VD55G1 Linux driver（寄存器/上电序列的另一份参考）](https://github.com/STMicroelectronics/vd55g1-linux-driver)
- [AN6211 — Introduction to DCMIPP pixel pipeline](https://www.st.com/resource/en/application_note/an6211-introduction-to-digital-camera-interface-pixel-pipeline-for-stm32-mcus-stmicroelectronics.pdf)
- [ST wiki — ISP category](https://wiki.st.com/stm32mcu/wiki/Category:ISP)
- [ST wiki — How to tune ISP using STM32 ISP IQTune](https://wiki.st.com/stm32mcu/wiki/ISP:How_to_tune_ISP_using_the_STM32_ISP_IQTune)
- [ST wiki — STM32 ISP IQTune application](https://wiki.st.com/stm32mcu/wiki/ISP:STM32_ISP_IQTune:_application_for_sensor_image_quality_tuning)
- [x-cube-isp（DCMIPP_ISP 参考工程）](https://github.com/STMicroelectronics/x-cube-isp)
- [stm32-mw-isp](https://github.com/STMicroelectronics/stm32-mw-isp)

本地参考代码：

- `~/code/stm_projects/Apollo_cam_vl53l9/sensors/vd55g1/`（L0 + patch）
- `~/code/stm_projects/Apollo_cam_vl53l9/sensors/cmw_vd55g1.c`（L1/CMW 适配）
- `~/Downloads/SoftwarePackage/Middlewares/STM32_MW_CAMERA/`（CMW 原包）
- `~/Downloads/SoftwarePackage/Middlewares/STM32_MW_ISP/`（ISP 中间件 + IQ 模板）
- `~/code/stm_projects/Apollo_cam_vl53l9/STM32_ISP_Library/`（另一份 ISP + evision + IQ 参数）
