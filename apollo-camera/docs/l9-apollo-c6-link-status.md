# Apollo（VL53L9 → STM32N657 → ESP32-C6）问题、已确认结论与进展汇总

> 总目标：打通 VL53L9（L9）→ Apollo（STM32N657）→ ESP32-C6 深度图传输链路。
> 本文件由仓库根目录原 `confirmed.md` 与 `problem.md` 合并而来（2026-12-21），统一归档**已确认事实、已排除假设、实验记录、当前实现、当前阻塞、验证流程与后续计划**。
> 最后更新：2026-12-21（I²C 回读 400kHz 实测约 2.0 fps，WATCH 实机落盘深度 PNG；C6 串口转储提速 / 相位锁定修复源码已改，未编译/未烧录。）

---

## 1. 当前状态一句话

- **端到端首帧已打通（软件兜底路径）**：L9 `OUTPUT_IF=I3C(1)`，Apollo 通过控制接口 I²C 读回 14842B 原始帧并重排为 14900B DPT 载荷，经 SPI5 → C6 → WATCH 校验/渲染/落盘 PNG 全链路正常；2026-12-21 03:06 起实测 `seq=1/3/...` CRC 正确、2268/2268 非零。之后通过 PB10/PB11 内部上拉 + I²C 逐档提速，帧周期从 **45.6 s → 6.85 s → 2.84 s → 1.51 s → 0.63 s → 0.508 s（约 2.0 fps，400kHz）**。
- **MIPI CSI/D-PHY 路径仍未打通**：L9 控制面、CS 出流、LP 信号通路均正常，但接收 PHY 从未进入 HS active/CDR lock（`ACTCLF/ACTDL0F/SYNCDL0F=0`、`ERR=0`、`P0DCCNTR=0`、frame=0）。已通过单变量排除 CCFR、IC18、PHY 0xE2/0xE3、PTCR1、PEN 顺序、降速 500M/250M、APB5EN、MspInit reset 等软件因素；剩下首要嫌疑是子板/连接器物理 P/N 极性或 PHY 适配，当前用户约束“不能修改任何硬件，只能通过软件操作”，因此以 I²C 回读作为当前工作通路，CSI 代码保留在 `TOF_USE_I2C_READBACK=0` 分支。
- **当前 Apollo 源码状态**：`TOF_USE_I2C_READBACK=1`、`SYNC_MANUAL`、`output_interface=VL53L9_OUTPUT_I3C`、I2C2 `GPIO_PULLUP` + `Timing=0x00C07781`（400kHz）；HAL 保留 CCFR `0x28`、两次 `0xE3`、PTCR1 整字写清 TDI、PEN 末尾释放、PFCR CCFR 掩码修正；状态帧/窗口诊断/WATCH/dpt_decode 均已配套。
- **C6 侧状态**：`apollo_link.c` 已修复“5s 转储相位锁定状态帧”问题，并改为 USB-Serial/JTAG 中断驱动 + 16KB TX ring + 768B base64 分片取消 40ms 等待；按用户约束未自行编译/烧录 C6，待用户重新构建烧录后验证连续落盘接近 2 fps。

### 1.1 快速上手：关键代码/配置位置

| 文件/位置 | 当前内容 | 说明 |
|---|---|---|
| `apollo-camera/Components/tof/Src/tof.c:59` | `#define TOF_USE_I2C_READBACK (1)` | 置 0 切回 CSI/DCMIPP 路径（保留原逻辑） |
| `apollo-camera/Components/tof/Src/tof.c` | `hw_config.output_interface = VL53L9_OUTPUT_I3C`（I²C 分支）/ `VL53L9_OUTPUT_CSI2`（CSI 分支） | 位于 `tof_init()` |
| `apollo-camera/Components/tof/Src/tof.c` | `tof_i2c_ensure_streaming()`、`tof_i2c_capture_frame()`、`tof_i2c_fill_diag_padding()` | I²C 回读、重排与 DIAG 块 |
| `apollo-camera/Components/tof/Src/tof.c` | `tof_manual_park()`、`tof_manual_begin_frame()`、`tof_manual_trigger_and_wait()`、`tof_task()` | 手动逐帧/CSI 分支与任务入口 |
| `apollo-camera/Appli/Core/Src/i2c.c:41` | `hi2c2.Init.Timing = 0x00C07781`（400kHz） | 可回退 300kHz `0x00C0A6A6` / 100kHz `0x10C0ECFF` / 50kHz `0x30C0ECFF` |
| `apollo-camera/Appli/Core/Src/i2c.c:102` | PB10/PB11 `Mode=GPIO_MODE_AF_OD`、`Pull=GPIO_PULLUP` | 内部上拉是 I²C 满速关键 |
| `apollo-camera/Drivers/STM32N6xx_HAL_Driver/Src/stm32n6xx_hal_dcmipp.c:711-753` | PEN 开复位→PHY 写 0x08/0xE4/0xE3/0xE3→PFCR `CCFR=0x28`/HSFR/DLD→PCR→末尾 `PRCR.PEN=1`→PMCR=0 | CSI/D-PHY 初始化 |
| 同上 `:8184-8206` | `DCMIPP_CSI_WritePHYReg()` 两处 `WRITE_REG(PTCR1, ...)` 整字写 | 清 TDI 残留 |
| `apollo-camera/Appli/Core/Src/dcmipp.c` | IC18 分频 80（PLL4/80=20MHz）、CSI PHY 1Gbps/1 lane/VC0/RAW8 | CSI 分支配置，当前 `TOF_USE_I2C_READBACK=1` 下不参与收帧 |
| `changan-mesh-system/tools/WATCH-APOLLO-LINK.sh` | 状态帧解析、DPT 解码、PNG 落盘、数字距离图、`--selftest` | 实机监视与离线自测 |
| `changan-mesh-system/tools/dpt_decode.py` | DPT 校验、bit15 mask、DIAG 解析 | 抓包后离线分析 |
| `changan-mesh-system/firmware/components/apollo_link/apollo_link.c` | 相位锁定修复、USB-Serial/JTAG 中断驱动/16KB ring/768B 分片 | 源码已改，**未编译/未烧录** |
| `apollo-camera/tools/figures/` | WATCH 落盘 PNG 目录（启动清空） | 文件名 `depth_YYYYMMDD_HHMMSS_mmm.png` |

### 1.2 待办与下一步（集中清单）
1. **P0 验证 C6 串口转储改动**：按用户约束由用户重新编译烧录 C6；验证 WATCH 落盘速率接近 2 张/s、连续帧 CRC 正常、无丢行/乱序，且不影响 SPI 接收与图片上传。
2. **连续采集/长稳验证**：400kHz I²C 连续运行帧率约 2 fps 是否稳定；超时/丢帧/错误恢复、CPU/内存、状态帧与 DPT 上报是否稳定；确认 400kHz 为 L9 手册上限（再提速只能从协议/分块/异步/降低分辨率等方向评估，默认不再改）。
3. **MIPI CSI/D-PHY（仅在未来需要时）**：当前用户约束“不能修改任何硬件”，故硬件改线/转接板不执行。纯软件剩余单变量：MCO2 vs TIM3、`tof_init()` 调度器前 vs FreeRTOS 任务、RIF 完整性、状态帧扩展（GPIO/GPIOC/TIM3/RCC/RIF）、PTCR1/ReinitCSI 流程回退；纯文档：核对子板原理图/PCB pin9/11/15/17→A5/A6/A8/A9 映射。
4. **参数后续核对**：`CAB_DIST_SCALE` 在 6 步 AR_RANGE 应写 0x02AB0800（当前 0x01000800），`CAB_ALGO_SCALE.amb_att=0x04` 当前未见显式写入；不影响当前首帧/帧率，后续确认。
5. **后续阶段**：mesh 向根节点/UGV 转发热力图（如需）；后处理/渲染进一步验证。

### 1.3 错误码速查（`tof_init()` / `tof_task()` / 状态 `last_error`）

| 错误码 | 含义 |
|---|---|
| -1 | `vl53l9_init()` 失败（或 `tof_manual_park()`/解析失败） |
| -2 | `vl53l9_get_calib_data()` 失败（或后处理/解析失败） |
| -3 | `platform_set_profile()` 失败 |
| -4 | `vl53l9_get_hw_config()` 失败（或最终 SPI 发送失败） |
| -5 | `vl53l9_set_hw_config()` 失败 |
| -6 | `postprocess_init()` 失败 |
| -7 | `platform_start_csi_pipe()` 失败 |
| -8 | `vl53l9_start()` 失败 |
| -9 | `spi_link_init()`/`spi_link_start()` 失败 |
| -10 | `frame_stream_init()` 失败 |
| -11 | `DCMIPP_ReinitCSI()` 失败 |
| -12 | `vl53l9_set_sync_mode(SYNC_MANUAL)` 失败 |
| -14 | 触发/重试时 FSM 非 STREAMING |
| -15 | trigger 被拒（`COMMAND_ERROR != 0`） |
| -17 | start 后 FSM 非 STREAMING |
| -18 | `tof_i2c_ensure_streaming()` stop/standby 确认失败 |
| -20 | CSI 帧错误（`ErrorCode` 非 CECC 或 `SR0` 包错误） |
| -21 | CSI `P0DCCNTR` 字节数不等于 `TOF_CSI_FRAME_SIZE` |
| -22 | I²C raw buffer size 与预期 `TOF_I2C_RAW_SIZE` 不符 |
| -23 | I²C `raw_size` 范围异常（<=metadata 或 >CSI 帧大小） |
| -30 | 等待 `CAM_PIPE_FRAME_EVT` 或 `FRAME_READY` 超时 |
| -100 | 解析后的 metadata 校验失败（binning/error_code/error_status） |
| 其他负值 | 驱动/HAL 返回的原始错误码（写入 `s_last_error`） |

---

## 2. 当前保留的功能与稳健修复

### 2.1 L9 / 控制面
- `tof_pc9_tim3_clock_enable()`：TIM3_CH4 AF2 PWM 在 PC9 输出 12.5MHz AP_CLK（50% 占空比，必须在 L9 上电/复位/init 前）。
- `vl53l9_init()`/calib/profile/hw_config：保留 `DSS_DEFAULT_INIT_LUT=3` 与 `CAB_DIST_SCALE` 写入；CSI2 输出 100×148、VC0、FRAME DT=0x2A、ISL DT=0x2A、1Gbps、binning2；I²C 模式下 `hw_config.output_interface = VL53L9_OUTPUT_I3C`。
- I2C2：PB10/PB11 `GPIO_MODE_AF_OD` + **内部上拉 `GPIO_PULLUP`**；`hi2c2.Init.Timing = 0x00C07781`（400kHz Fast Mode，PRESC=0、SCLDEL=0xC、SDADEL=0、SCLH=119、SCLL=129，tLOW=1.30µs/tHIGH=1.20µs）。保留 `MX_I2C2_Recover()`（SWRST → bit-bang 9 SCL + STOP → 恢复 AF4 → 重新 `HAL_I2C_Init`）并在 `tof_ensure_stream()`/FSM 读失败时限速（≥1000ms）调用。
- `vl53l9_stm32.c`：保留 `platform_set_device_address`（`&0xFEU`）、`board_csi_capture_arm`、平台事件/EXTI 回调；删除平台层空覆盖与实验诊断累加。
- 手动逐帧：`vl53l9_set_sync_mode(VL53L9_SYNC_MANUAL)`；`tof_manual_park()`/`tof_manual_begin_frame()` 每帧停 L9/关事件/关闭或强制 abort snapshot pipe → `DCMIPP_ReinitCSI()` → enable 双事件 → `platform_start_csi_pipe()` → 首次 10ms D-PHY 等待 → `vl53l9_start()` → 回读 FSM==3 → `vl53l9_trigger_frame_nowait()`/等 `CAM_PIPE_FRAME_EVT` 60ms×2 → 超时标 `s_rx_stalled` 强制 abort；(CSI 分支使用，`TOF_USE_I2C_READBACK=0` 时启用）。
- I²C 回读（当前生效路径）：
  - `tof_i2c_ensure_streaming()`：必要时 stop→确认 standby→start→确认 FSM=streaming。
  - `tof_i2c_capture_frame()`：`vl53l9_trigger_frame_nowait()` → 轮询 `vl53l9_poll_frame()` 等 `FRAME_READY`（超时 1000ms）→ `vl53l9_get_frame(&device[0], s_i2c_raw, 14842)` 读回整帧 → 把 I²C 紧凑布局（数据 14742B + metadata 100B）重排为现有 DPT 100×149 布局（数据 14742B + 58B 行填充 + metadata 100B，总 14900B）。
  - 在 DPT padding 区（`s_frame_buffer[14742..14800)`）写入 14×u32 `DIAG` 块（magic `0x47414944`="DIAG"、version=1、trig_ms、wait_ms、get_ms、capture_ms、parse_ms、prev_spi_ms、prev_post_ms、prev_cycle_ms、period_ms、pclk1_hz、timingr、last_error），不改 C6 即可随真实帧带出阶段耗时；有 `_Static_assert` 检查填充区 56–64B。
  - 开关 `TOF_USE_I2C_READBACK (1)`：置 0 可恢复 CSI/DCMIPP 路径，原逻辑保留。

### 2.2 CSI / DCMIPP（当前置于 I²C 回读分支之后，保留供后续 MIPI 打通）
- `stm32n6xx_hal_dcmipp.c` 当前修复：
  - `HAL_DCMIPP_CSI_SetConfig`：恢复 ST 官方 HAL/Siana/Linux 一致的 D-PHY 初始化顺序——先 `CLEAR_BIT(PRCR, PEN)` 复位、清 PCR、PTCR0.TCKEN 脉冲、PFCR/CCFR=0x28（当前与 Apollo_base/ST 上游一致；0x0C 已实测排除），再写 PHY 内部寄存器 0x08/0xE4/0xE3/0xE3，配置 PFCR/CCFR/HSFR/DLD 与 PCR lane+NPWRDOWN，最后 `SET_BIT(PRCR, PEN)` 释放复位、PMCR=0。
  - 首处 `MODIFY_REG(PFCR, CSI_PFCR_HSFR | CSI_PFCR_CCFR, ...)` 已修正原掩码漏掉 `CSI_PFCR_CCFR` 的问题。
  - `DCMIPP_CSI_WritePHYReg`：两处 `WRITE_REG(PTCR1, ...)` 整字写清残留 TDI；第二次 PHY 写为 `0xE3`（与 Apollo_base/ST HAL 一致，不再回退为 0xE2）。
- `HAL_DCMIPP_MspInit`：保留 CSI cfgclk 20MHz 配置、DCMIPP/CSI sleep disable、DCMIPP force/release reset。
- `Appli/Core/Src/main.c`：保留 `RCC->BUSENSR = RCC_BUSENR_APB5EN; (void)RCC->BUSENR;`。
- `FSBL`：恢复 VDDIO4 VMEN/等待 RDY/清 VRSEL 序列与 `IC20` 先于 `MCOConfig` 的配置顺序。
- `board_csi.c/.h`：保留 `board_csi_capture_arm`（关中断清 SOF 标志，重新挂 pipe 前调用）和 route `vc` 字段；ISL/status DT 保持 0x2A 与 Pipe0 RAW8 一致。

### 2.3 抓帧 / 上报
- `tof_task()`（I²C 模式）：首帧先 `spi_link_start`；调用 `tof_i2c_capture_frame()`（必要时 `tof_i2c_ensure_streaming()`），捕获成功后把 `s_frame_buffer` 交给原 `vl53l9_utils_parse_frame()` → `frame_stream_send()`（SPI5→C6）→ `postprocess_process_frame()`；帧计数、状态帧、dump、C6 `frames_ok/bad_len/bad_crc` 统计全部复用原链路。
- `tof_status_fill()`：精简 68 words（272B）状态帧（magic `0x53544154`，C6 640B compact dump 足够）；后续版本扩展到 105 words（`words[68..104]` 为手动触发等待窗口诊断，420B 仍在 C6 640B/158 words compact dump 内）：
  - 运行状态/超时/flags/最近错误/事件/pins；flags bit4 为 `cycle_ready`、bit5 为手动同步模式；
  - L9 FSM/命令/错误码/帧计数/同步/输出接口/CSI 宽高/VC/DT/速率/读失败掩码；
  - 帧计数/接收/跳过/sequence/SPI 失败/tick；
  - DCMIPP State/Error/Pipe0/CMCR/CMSR1/2/CMIER/P0 寄存器（含 `P0DCCNTR`）；
  - CSI CR/PCR/SR0/SR1/IER0/1/PRCR/PFCR/PMCR/PTCR0/1/PTSR/ERR1/2/LMCFGR/VC0CFGR1；
  - NVIC CSI/DCMIPP 状态；
  - abort/rearm_fail/i2c_recover 计数；
  - L9 回读 EXT_CLOCK/VDDIO/VDDA/INTR_OUT/CSI2_ISL；
  - 窗口诊断：`trig_rc/tries/wait/win/trig/begin/park/task_ms`、`fcnt[bef/aft/last/dmax]`、`cmd_err[bef/aft/or/last]`、`fsm`、`fr_or`、`err_or`、`intr` 初末/边沿/低采样、`evt_or`、`SR1_or/SR1_last/SR0_or/ERR1_or/ERR2_or/CMSR1_or/CMSR2_or/dcm_err_or/P0DCC`。
- `tof_init()` 失败码：-1..-12（L9 init/calib/profile/hw_config/manual sync/postprocess/CSI pipe/start/spi/frame/Reinit/begin_frame）；触发失败分类 -14（FSM 非 streaming）、-15（CMD_REJECTED）、-30（超时）。
- `tof_stop()`：复用 `tof_manual_park()`，停传感器、关事件、安全停/强制 abort pipe。

### 2.4 WATCH / 工具
- `changan-mesh-system/tools/WATCH-APOLLO-LINK.sh`：
  - 删除旧实验 probe/阶段/错误名表和历史传感器诊断显示；`parse_status_diag` 兼容 68/105 words；保留 DPT/compact dump 解码、PIN/电源/SPI 状态、精简 L9/DCMIPP/CSI/L9 回读/恢复计数、窗口诊断显示；`--selftest` 已重写并通过。
  - 启动时清空并创建 `apollo-camera/tools/figures`（仅 `main()` 执行；`--selftest` 不触碰）。
  - 从 `DPT_B64_END` 重组出完整、CRC 正确且容器有效的真实深度帧后，用标准库 `zlib`+`struct` 自写 PNG 编码器（无 Pillow）按 54×42、bit15 mask、`row h-1-y` 垂直翻转、近红黄远蓝黑色阶放大 8 倍（432×336 RGB）落盘，文件名 `depth_YYYYMMDD_HHMMSS_mmm.png`（本地时间到毫秒，不含 seq）；状态帧/紧凑诊断帧不保存。
  - 终端显示落盘图片速率（10s 滑动窗口）、累计张数、最新文件名、链路实际帧率（真实帧 seq 增量/时间 → C6 STAT 非状态 `last_seq` 增量/时间 → DIAG `period_ms`）。
  - 距离显示为数字网格：4×4 块内非零像素平均值（mm，右对齐，宽度随最大值自动 3/4 位），全 0 块显示 `-`，保持垂直翻转；图例 `距离数值图 (mm, 4×4 非零均值, 范围 lo..hi, - = 无效, 已垂直翻转)`。
- `changan-mesh-system/tools/dpt_decode.py`：支持解析显示 padding 中 DIAG 块（`--summary` 输出 `diag : ...`）；distance 按 `& 0x7FFF` 处理；`--selftest` 通过。

### 2.5 C6（`apollo_link.c`，源码已改，未编译/未烧录）
- 修复 5s 转储相位锁定：记录 `s_last_real_frame_ms`/`s_have_real_frame`，最近 2s 内有真实深度帧时状态帧不占用转储槽位（`(!compact || !real_recent)`），下一个真实帧立即转储；无真实帧时仍按 5s 回退转储状态诊断帧。
- 提高 USB-Serial/JTAG 转储速度：`apollo_link_start()` 中 `usb_serial_jtag_driver_install()`（RX 512B、TX 16KB ring）+ `usb_serial_jtag_vfs_use_driver()`，替代默认 no_driver 忙等 SPI FIFO；真实帧到达即转储、取消 5s 限制；分片 192B→768B（约 1024 base64 字符/行），删除 40ms 分片间等待；新增 `usb_write_all()`/`dump_write_line()` 连续写完整帧。预计 2fps 约 41KB/s，在 16KB TX ring 下可跟上 508ms 周期；WATCH 端 PNG 渲染约 0.08s，足以处理 2fps。
- 按用户约束（未经明确要求不自行 build/flash C6）本次未编译、未烧录；待用户重建烧录后验证落盘接近 2 张/s、连续帧 CRC 正常、无丢行/乱序。

---

## 3. 当前阻塞：MIPI CSI/D-PHY 零 HS/零帧

### 3.1 现象与证据
- **L9 侧（已实测）**：`FSM=3 streaming`、`CMD_ERR=0`、`FRAME_COUNTER` 稳定递增、`ERR_CODE=0`、`ERR_STATUS=0`、`OUT=0(csi2)`、`CSI=100x148`、`VC=0`、`DT=0x2A`、`RATE=1Gbps`、`EXT_CLOCK=12500000`、`VDDIO=1`、`VDDA=1`、`INTR_OUT_MODE=1`、`CSI2_ISL=0x2A2A`（0x0465/0x0466 两个 16-bit 读回均为 0x2A，不是异常）、`CUR_WH=54x42`、`PERIOD=33333`、`LDD_ERR=0`；约 30.0fps。
- **MCU 侧（已实测）**：`CSI SR1=0x24180000`（稳态/窗口末）：bit29 `ULPNACTF`/bit26 `ULPNDL1F`/bit20 `ULPNDL0F`/bit19 `STOPDL0F`=1；bit31 `ACTCLF`/bit30 `ULPNCLF`(`RxUlpsClkNot`)/bit28 `STOPCLF`=0；bit16 `ACTDL0F`/bit17 `SYNCDL0F`/bit18 `SKCALDL0F`=0。即 clock lane 离开 stop（`STOPCLF=0`）但从未 HS active/CDR lock（`ACTCLF=0`），bit30=0 的 active-low 语义指向 RX 判为 ULPS 类状态；data lane0 在 stop；`ERR1/ERR2=0`、`P0DCCNTR=0`、无 IRQ/SOF/EOF、frame=0。
- **实验 12（1s 高速采样）**：`SR1_or=0x74180000`，`state_chg=4687`，`stopcl_f=1/rise=0`（约起流后 27ms 1→0 后保持），`ulpncl_f` 约晚 0.33ms 1→0 后保持，`stopdl0_f=stopdl0_r=2343` 均匀覆盖 28–995ms（平均 low≈6.45 样本≈2.4µs，符合 30fps×约 78 行包/帧），`actcl/actdl0/syncdl0` 精确为 0，`ERR1/2_or=0`，PHY 回读全 0。
- **fast 采样手动窗口（实验 16）**：触发被 L9 接受（`trig_rc=0`、`cmd_err` 全程 0）、`FRAME_COUNTER` 0→1→2、`FSM` 保持 3、INTR 两次触发 4 次边沿、低采样 645/77159（约 1ms 总低电平）、`evt_or=0x1`（仅 GPIO_IT，无 `0x10` CAM_PIPE_FRAME_EVT）；`SR1_or=0x74180000`、`SR1_last=0x24180000`、`ERR=0`、`CMSR1_or=0x3`、`P0DCC=0`。
- **判读**：L9 确实按帧发 CSI 包，LP 信号通路（L9→U14→L2→MCU PHY）到达 MCU；接收 PHY 的 HS 接收/CDR 从未激活，故障域为 MCU D-PHY HS 接收/CDR 与物理 lane/PHY 适配，而非 L9 控制/出图或下游链路。

### 3.2 已排除/已确认（详见第 8 节实验表）
- L9 控制面、patch、profile、hw_config、INTR、LP 通路由实验 5–18 多次实测一致。
- 软件配置修正（CCFR 0x0C/0x28、IC18=20MHz、TDI 整字写、0xE2/0xE3、MspInit reset/sleep、APB5EN、PEN 顺序、HAL 重配与起停流、500M/250M 降速）均未使 HS 激活。
- `PFCR.DLD=1` 正确（ST 论坛技术版主确认表示外部 sensor 为 TX，RM0486 文字描述有误，不可改 0）；`LMCFGR=0x43210100` 高位为复位常量，非异常。
- PHY test-interface 写后读回恒 0（ST 社区成功配置也常有 PTSR=0），无法软件确认内部寄存器是否生效。
- 主板原理图/数据手册核对：J4→U14→L2→MCU 符号级与 ECMF4-40A100N10 内部配对均无 P/N 交叉（见第 4 节）。
- **clock lane P/N 反接只是未证实假说**：SR1 bit30=0 指向 ULPS 类状态，不能单独证明实际反接；U14/L2/MCU 已核对无交叉，若反接只能来自子板/PCB/连接器/模块排线；J4 pin9/11/15/17→VL53L9CX A5/A6/A8/A9 子板映射仍缺原理图/PCB/netlist。

### 3.3 无硬件仪器约束下的验证边界与已执行情况
- 用户没有任何示波器/逻辑分析仪/万用表设备；硬件电气测量仅作为将来有仪表时的可选项，当前不作为阻塞条件。Apollo 完整断电 10 秒重上电（BOOT0=0/BOOT1=0）只用于恢复 SWD 探测后停掉的运行态，不是仪器验证步骤。
- 纯软件单变量 A/B 计划及状态：
  1. ~~MANUAL + 逐帧触发~~ ✅ 已实现（`SYNC_MANUAL` + `vl53l9_trigger_frame_nowait()`/等 `CAM_PIPE_FRAME_EVT` 60ms×2 + `GPIO_IT_EVT` enable/清除）；仍零帧。
  2. ~~每帧 stop/restart + `DCMIPP_ReinitCSI()` + `platform_start_csi_pipe()` + trigger~~ ✅ 已实现并烧录实测（2026-12-20 21:19）：manual 路径执行但 `last_error=-30`、仍零帧。
  3. **AP_CLK 源 A/B（MCO2 vs TIM3）**：未做；需单变量恢复 FSBL MCO2 12.5MHz、去掉 `tof_pc9_tim3_clock_enable()` 对 PC9 的 TIM3 覆盖。注意当前 FSBL 为 IC20 先于 MCOConfig，旧 73d3673 为 MCOConfig 先于 IC20，顺序作为第二个子变量分别记录。已有间接证据：L9 能退出 POWER_OFF/进入 STREAMING 且 `EXT_CLOCK=12500000` 与约 30fps 交叉证明 TIM3 12.5MHz 实际正确。
  4. **初始化时机 A/B**：未做；把 `tof_init()` 从 `main()` 调度器前移至 FreeRTOS 任务（对齐 Apollo_base 成功路径）。
  5. **HAL 补丁/流程单变量回退**：PEN 已恢复“先复位、最后释放”、PFCR CCFR 掩码已修正、CCFR 0x28 已实测排除、第二次 0xE3 已对齐 Apollo_base；剩余为 PTCR1 写法（整字 vs SET_BIT）、去掉 `DCMIPP_ReinitCSI()`/`board_csi_capture_arm()`，以及 Siana 风格先 `vl53l9_start()` 后起 pipe、Pitch=100/CONTINUOUS。
  6. **状态帧纯软件可见性扩展**：未做（当前 68/105 words，余量可在 words[68..]/[105..] 增加 GPIOF IDR/ODR/MODER、GPIOC MODER/AFR/OSPEEDR、TIM3 CR1/ARR/PSC/CCR4、RCC MISCENR/CCIPR5/CFGR1/CFGR2/DIVENR、相关 RIF 属性，并同步 WATCH/`--selftest`）。
  7. **RIF 完整性核对**：未完成；逐项对照 Apollo_base `SystemIsolation_Config`/Siana `bsp_config_risaf`，确认 DCMIPP AXI master CID1 写 `0x34000a20` 缓冲、CSI/DMA 内存权限与 lock；当前已有 CSI/DCMIPP RIF、RIMC DCMIPP 与 USER 区 CSI 属性，仍需排除遗漏的 slave/master 项；全工程 grep 无 RISAF 配置。
  8. **子板原理图/连接器映射核对（纯文档）**：未完成；确认 J4 pin9/11/15/17→VL53L9CX A5/A6/A8/A9 的 P/N 网络定义；主板 J4→U14→L2→MCU 已按符号与 L2 数据手册核对无交叉。
- **L9 可读状态中没有 CSI TX/D-PHY 状态寄存器**：UM3683 Table 2 UI 窗口只有 `SYSTEM_FSM`/`FRAME_COUNTER`/`INTR`/`ERROR_CODE`/`ERROR_STATUS`/`LDD_STATUS`/`LDD_ERROR_STATUS_n` 等；无 CSI2 TX 状态、D-PHY lock、lane 电气状态或 VBAT 回读。CSI TX/时钟相关固件告警仅 `ERROR_CODE` 0x0901–0x0904、0x1009，当前均为 0，只能说明 L9 固件未报错，不能证明 HS 物理信号已发出。`0xD000` HW registers 窗口未公开位图，不能猜未公开寄存器下结论。
- **12.5MHz vs 12MHz**：DS14879 §2.11 要求 AP_CLK 6–27MHz、±100ppm、jitter<200ps、与 IOVDD 同电平；12MHz 与 12.5MHz 都合法，关键是 `EXT_CLOCK` 写入值等于实际时钟。当前 TIM3=200MHz、ARR=0xF→12.5MHz，`EXT_CLOCK=12500000` 匹配。
- **VBAT_RX/VBAT_LDD**：DS14879 §2.10.1/§3.1 说明 streaming 需要 VBAT_RX（SPAD boost）与 VBAT_LDD（VCSEL boost）在 2.8–4.8V，应用层无需配置；无独立 VBAT 状态读回，仅能间接看 `ERROR_STATUS`/LDD error，当前均为 0；J4 已核对提供 1V2/1V8/3V3 三路（pin3/pin6/DC3V3），实际电压未测且当前不要求测量。
- **MCU 侧现象解释边界**：`SR1=0x24180000` 表示 clock lane 离开 stop、`ACTCLF=0`、`ULPNCLF=0`（active-low 指向 ULPS 类状态）、`STOPDL0F=1`、无 ERR/SOF/EOF；MIPI D-PHY 中 clock lane 离开 stop 可能是 HS 时钟、LP-01/HS request 或被 RX 判为 LP-10/ULPS。只能推断“L9 至少改变了 clock lane LP 状态，但 MCU 未锁到有效 HS/CDR”，无法单凭寄存器判定 L9 未输出 HS、接收侧未锁、还是极性/电气问题。
- **将来有仪表时的可选测量（当前不要求）**：示波器/逻辑分析仪触发 L9 `INTR` 下降沿，测 A8/A9 `CLK_P/N`、A5/A6 `DATA_P/N` 与 E11 `AP_CLK`，在 U14 公共端/L2 靠 MCU 侧测 CSI_CLKP/N、CSI_D0P/N，并测 B1 `VBAT_LDD`/D1 `VBAT_RX`、AVDD/DVDD/IOVDD；有条件时换 L9 模块/排线/U14/L2 件对照。
- 接线穷举与极性“标记”方案因当前用户“不能修改任何硬件”约束暂不执行，保留在第 15 节供参考。

---

## 4. 硬件与接线（已核对/已确认）

### 4.1 Apollo J4 与主板链路
- L9 位于 J4，经 TS5MP646（U14）Port B 接 MCU CSI；`PF13`(CSI_SEL) 拉高选 Port B，与 `board_csi_select(TOF)` 一致；U14 OE 由 R55 10k 下拉使能。
- **J4 pinout（高分辨率原理图逐线复核，2026-12-21 最终修正）**：
  - 电源：`pin3=+1V2`、`pin6=+1V8`、`pin14/16/18/20/22=DC3V3`；
  - 地：`pin1/4/7/13/19/24/25/29/30=GND`；
  - 控制/接口：`pin5=XSHUT_1V8`、`pin8=SYNC_IN_1V8`、`pin10=INTR_1V8`、`pin12=AP_CLK_1V8`、`pin26=I2C_SCL_1V8`、`pin28=I2C_SDA_1V8`；
  - MIPI：`pin9=DATA2P`、`pin11=DATA2N`、`pin15=VL53L9_CLK_P`、`pin17=VL53L9_CLK_N`；
  - 空脚：`pin2/21/23/27=NC`。
  - 旧记录“右列 pin1/3/... 共地、无 +1V2”错误：pin3 实际是 +1V2；J4 提供 1V2/1V8/3V3 三路覆盖 VL53L9CX 的 DVDD/IOVDD/AVDD+VBAT 供电域，子板是否另有本地稳压仍待子板原理图确认。
- **MCU/L2/U14 线路复核**：L2 ECMF4-40A100N10 的 TO_IC 侧 pin10/9=DATA0P/N、pin7/6=CLKP/N（去 MCU），TO_CONNECTOR 侧 pin1/2→U14 E6/E5(D1P/D1N)、pin4/5→U14 F6/F5(CLKP/CLKN)；U14 Port A E4/E3=DATA1P/N、F4/F3=VD55G1_CLK_P/N；Port B E2/E1=DATA2P/N、F2/F1=VL53L9_CLK_P/N；SEL A6=CSI_SEL(PF13)，OE_N A5 经 R55 10k 下拉；MCU P5/R5/P6/R6=CSI_CKN/CKP/D0N/D0P；CSI_REXT 为 R10=200Ω 到地。主板原理图符号级无 P/N 交叉。
- **L2 数据手册（DS13913 Rev 4 Table 4，ECMF4-40A100N10 μQFN-10L）**：pin1↔10=D1+、pin2↔9=D1−、pin4↔7=D2+、pin5↔6=D2−、pin3/8=GND，直通配对，与主板符号连接一致，不构成 P/N 交叉；ST 社区说明器件内部对 +/− 对称，仅要求同端口同极性配对。
- **VL53L9CX 芯片引脚（DS14879 Table 6 + Siana STL9 原理图 page5 均确认）**：A5=DATA_P、A6=DATA_N、A8=CLK_P、A9=CLK_N；E6/E7=AVDD，B1=VBAT_LDD，D1=VBAT_RX，B12=XSHUT，D12=SYNC_IN，E11=AP_CLK，A11=SCL，A12=SDA，A10=INTR。旧摘要曾误记 A5/A4/A3/A2，已作废。
- **子板内部映射缺失**：J4 pin9/11/15/17 → VL53L9CX A5/A6/A8/A9 的子板原理图/PCB/netlist 当前找不到（`~/code/stm_projects/Apollo_cam_vl53l9` 不是硬件目录；`Apollo_base/docs` 只有 l9-csi-switch-flow 等 5 个文档）；STL9 J200 30-pin 是 Siana 模块自身定义，与当前 J4 不同，不能直接套用。这是目前唯一未核对的物理 P/N 交叉位置（纯文档核对）。
- AP_CLK：由 MCU PC9 输出 12.5MHz（FSBL 配 MCO2：IC20←PLL4/64=25MHz→MCO2/2=12.5MHz；Appli 另配 TIM3_CH4 AF2 PWM 12.5MHz，TIM3=200MHz、ARR=0xF/PSC=0 → 200MHz/16=12.5MHz 精确）；PC9 约 50% 高电平；L9 `EXT_CLOCK=12500000` 回读一致。AP_CLK 在 J4 pin12/U13 后的实际波形/抖动/幅值尚未实测。
- XSHUT/INTR/SYNC 经 U13 电平转换。

### 4.2 L9 型号与评估板归属（2026-12-21 核对）
- **L9 型号**：ST 产品页 `https://www.st.com.cn/zh/imaging-and-photonics-solutions/vl53l9cx.html` 对应 **VL53L9CX**（dToF 3D LiDAR 模块，Optical LGA 12.1×5.1×4.5 mm，MIPI CSI + I3C/I²C，1.2 V/3.3 V 供电域）；本项目传感器即此型号。
- **ST 官方评估板（UM3655）**：STEVAL-VL53L9 使用 **22-pin 0.5 mm FFC J1**（Hirose FH12A-22S-0.5SH(55)）：pin2/3=MIPI_D0_N/P、pin5/6=MIPI_D1_N/P、pin8/9=MIPI_CLK_N/P，其余为 3V3、SYNC、INTR、XSHUT、AP_CLK、SCL、SDA、GND；板上由 flex 的 3V3 本地生成 2V8/1V8/1V2。面向 ST N6570DK CN14 / NUCLEO-N657X0 CN6，**与 Apollo J4 的 30-pin DF17 板上连接器不是同一接口，引脚号不可直接套用。**
- **Siana STL9 归属更正**：`/tmp/stl9sch/stl9.pdf` 标题栏为 `SIANA Systems / STL9.Module.Hw`，是第三方 30-pin J200 模块原理图，**不是 ST 官方评估板**；此前写成“ST 官方 STL9 评估板”已更正。其 J200 引脚定义（pin15=L9.CLK_N、pin17=L9.CLK_P、pin3/5 数据）与 Apollo J4 不同，只能作为极性旁证，不能据此判定 Apollo 所用子板。
- J4 `pin9/11/15/17`→VL53L9CX `A5/A6/A8/A9` 的 P/N 对应仍需子板原理图/PCB 或最小可逆接线 A/B 确认（当前硬件改动受限）。

---

## 5. L9 控制面（已确认正常，多次实测）

- I2C2 通信正常（历史 TIMINGR=0x90C0ECFF 约 20kHz 时 State=READY、Err=0、recover=0；2026-12-21 起内部上拉 + 400kHz 稳定）。
- `vl53l9_init()` 补丁写入/校验通过（8856B 补丁；历史上 10kHz 慢速 I²C 下启动初始化耗时约 30–40s 后才有正常 0x5D000001 状态帧，期间只有 0x5A000004 等启动诊断帧；400kHz 下 patch 传输时间明显缩短，但仍应以 WATCH 出现状态帧为准，首次采样过早不代表启动失败）。
- OTP 标定读取正常；profile 设置：AR_RANGE、LONG、AUTONOMOUS 或 MANUAL、30fps、binning=2、曝光约 8ms。
- hw_config：OUTPUT_IF=CSI2(0)（MIPI 分支）或 I3C(1)（当前 I²C 回读分支，0x0484）；FRAME_SIGNALING_MODE=1、CSI 帧 100×148、VC=0、FRAME_DT=0x2A、RATE=0x3B9ACA00（1Gbps）。
- 运行态回读（实验 5–18 多次一致）：
  - `FSM=3(streaming)`、`CMD_ERR=0`、`FRAME_COUNTER` 稳定递增（AUTONOMOUS 约 30fps；手动模式触发后 0→1→2 每周期）、`INTR` 边沿出现。
  - `ERR_CODE=0`、`ERR_STATUS=0`、`POWER=0`、`OUT=0(csi2)`/`1(i3c)`、`SIG=1`、`CSI=100x148`、`VC=0`、`DT=0x2A`、`RATE=0x3B9ACA00`、`EXT_CLOCK=12500000`、`VDDIO=1`、`VDDA=1`、`INTR_OUT_MODE=1`、`CSI2_ISL=0x2A2A`。
  - `CSI2_ISL=0x2A2A` 是 16-bit 读 0x0465/0x0466（ISL/status DT 与 FRAME DT 均为 0x2A），与 `BOARD_CSI_STATUS_DT_tof=0x2A` 一致；UM3683 建议 ISL DT=0x12，但当前 DCMIPP VC0 ALLDT=1 且零 HS 发生在数据包解析之前，暂不作为零 HS 根因。
  - `CUR_WH=54x42`（binning2 后深度分辨率，不等于 CSI 帧 100×148；UM3683 自洽，**不是错误**）、`PERIOD=33333`、`STATIC=0x12`、`AMB=0x04`、`DYN=0x6890(STEP_NUMBER=6, BINNING=2, DSS_MODE=1)`、`CROP_DSS=0`、`CROP_XY=0`（偶发 0xFFFFFF00）、`TEMP=0x002B002D`、`LDD_ERR=0`、`SSCG(0,0,0)`、`read_fail=0`。
  - `_is_valid_csi_config()`：`FRAME_SIZE_BINNING_2=54*42=2268`，expected=2268*6=13608，CSI 100*148=14800≥13608 通过。
  - `FRAME_READY` 在 CSI 输出模式下本来就一直为 0（I3C 就绪位），不能作为是否出帧的判断依据；出帧证据看 `FRAME_COUNTER`、INTR、CSI/DCMIPP IRQ。
- 本地 `vl53l9_stm32.c` profile 表与 Siana 一致；本地 `vl53l9.c` 的 OUTPUT_IF/FRAME_SIGNALING_MODE/INTR_OUTPUT_MODE/CSI2_DATA_RATE/VC/ISL/FRAME_DT/FRAME_H/FRAME_W 写入与 Siana 逻辑一致。
- `vl53l9_trigger_frame()` 的 `SYNCHRO` 用局部 `uint8_t` + `VL53L9_REGFIELD_SYNCHRO` 掩码比较，消除枚举高字节未初始化潜在 UB；新增 `vl53l9_trigger_frame_nowait()` 只写 `COMMAND=TRIGGER_NEXT_FRAME` 即返回，不轮询 COMMAND 清零。
- 已知后续参数项（不影响零 HS/首帧）：`CAB_DIST_SCALE` 在 6 步 AR_RANGE 应写 0x02AB0800（当前写 0x01000800 对应 7 步 precision）；`CAB_ALGO_SCALE.amb_att=0x04` 当前未见显式写入；`DEFAULT_INIT_LUT=3`、`TREE_LIMIT=656`、`AMB_WEIGHT=12` 已写。

---

## 6. 时钟树（已确认；实验 9 修正 IC18/CCFR 旧结论）

- FSBL `SystemClock_Config()`：HSI、PLL1=PLL4=PLL_ON（HSI/1×25/1/1=1600MHz）。
- `PLL4CFGR1=0x00101900` 解码：DIVN=25（bits[19:8]）、DIVM=1（bits[25:20]）、SEL=0(HSI)（bits[30:28]）→ PLL4=1600MHz，正确。
- `IC17CFGR=0x30040000`（SEL=3=PLL4，INT=4→/5→320MHz）；`IC20CFGR=0x303F0000`（SEL=3=PLL4，/64→25MHz，MCO2 /2→12.5MHz）。
- **IC18/CCFR 关键事实（RM0486 §40.6.1 + RCC Table 72 + Linux ST `stm32-csi.c` + Synopsys D-PHY 多源交叉）**：
  - `PFCR.CCFR = RoundUp((F_cfg − 17) × 4)`，F_cfg 为 configuration clock 频率（MHz）；0x28 解码为 27MHz，0x0C 解码为 20MHz，40MHz 应得 0x5C（放不进 6-bit 字段 0x3F）。
  - RM0486 RCC Table 72：CSIPHY 内核时钟 `ic18_ck` 最大 **20 MHz**；IC17 DCMIPP kernel max 333MHz（AN6211/RM），本机 IC17=320MHz、IC18=20MHz 合法。
  - 旧 ST HAL 原版写 `CCFR=0x0C`（20MHz），旧 fork 补丁 `stm32n6xx_hal_dcmipp.CCFR.patch` 改为 `0x20`（25MHz）；`Apollo_base.ioc` 为 `RCC.IC18Div=80`、`IC18Freq_VALUE=20000000`。
  - 实验 4 把 IC18 改为 PLL4/40=40MHz 时超 20MHz 上限且 CCFR 仍为 0x28（27MHz），从未匹配；实验 4“IC18 20 vs 40MHz 不是根因”的结论无效（非有效单变量）。
  - 实验 9 已改为 IC18=PLL4/80=20MHz、两处 `CCFR=0x0C`；实测回读 `IC18CFGR=0x304F0000`、`PFCR=0x00010A0C` 均正确，但零 HS 依旧。后续 2026-12-21 又将 CCFR 改回 0x28（实测 `PFCR=0x00010A28`）仍排除。
- `RCC->DIVENR=0x000B0423`：IC17EN(bit16)、IC18EN(bit17)、IC20EN(bit19) 均已置位（CMSIS 位定义 ICnEN 在 bit n-1）。
- PC9 实测 12.5MHz + L9 `EXT_CLOCK=12500000` 交叉证实 PLL4/IC20/MCO2 链路工作；PLL4 已就绪。
- 时钟/PWR 其他回读：CCIPR5=0x16F0、MISCENR=0x40、PWR_SVMCR1=0x100、SVMCR3=0x00101310、VDDIO4CCCR=0x287；TIM3 200MHz、ARR/PSC=0xF、CCR4=8、APCLK_ACTIVE=1。
- Apollo_base 对照：其 IC18=PLL1(1600MHz)/80=20MHz 或 Siana PLL1/40=40MHz；本机 PLL4/80 频率等价；Apollo_base 第二次 PHY 写 0xE3、PTCR1 用 SET_BIT、CCFR=0x28。

---

## 7. CSI/DCMIPP 寄存器与状态（已确认）

- CSI 寄存器回读与 HAL `HAL_DCMIPP_CSI_SetConfig` 一致：
  - 实验 1–8：`PFCR=0x00010A28`（CCFR=0x28、HSFR=0x0A、DLD=1）；实验 9–12：`PFCR=0x00010A0C`（CCFR=0x0C=20MHz）；2026-12-21 CCFR 改回 0x28 实测 `PFCR=0x00010A28`，仍零 HS。
  - `CR=1`、`PCR=7`(NPWRDOWN|CLEN|DL0EN)、`IER0=0x58211100`、`IER1=0x1F`、`PRCR=2`、`LMCFGR=0x43210100`（LANENB=1、DL0MAP=1、DL1MAP=2）、`VC0CFGR1=0x201`、`P0CFSCR=0x2A`、`P0CFCTCR=0xC`、`ERR1=0`、`ERR2=0`。
  - `PFCR.DLD=1` 经 ST 论坛技术版主确认表示外部 sensor 为 TX（RM0486 文字描述有误），不可改 DLD=0；已排除该候选。
  - `LMCFGR=0x43210100` 高位为复位常量，不是异常；`CSI2_ISL=0x2A2A` 正常（见第 5 节）。
  - `P0DCCNTR=0`、frame=0、recv=0、skip=0；NVIC CSI/DCMIPP en=1、pend=0、act=0（manual park 后快照 CSI en=0 是停流状态）；无任何 CSI/DCMIPP IRQ/SOF/EOF。
  - `PTCR1=0xCC` 是 HAL PHY 写序列最后一次写 0xE3（0x01CC 低字节）的残留，证明 PHY 写路径确实执行过。
  - 实验 11 实测 PHY test-interface 回读 `0x08=0x00(exp 0x38)`、`0xE4=0x00(exp 0x11)`、`0xE3=0x00(exp 0x01)`、`0xE2=0x00(exp 0xCC)` 全 0；ST 社区成功配置中 PTSR 也可能为 0，故不能单独判写入失败，但也没有写入成功的正证据。方案 A 对 0xE2 写/读 0xA5、0x5A、0xCC 与 0x08 写/读 0x38 仍全 0。
  - 实验 11 实测 200ms 高速采样（起流成功后紧循环）：`n=709824`、`SR1_or=0x74180000`、`ERR1_or=0`、`ERR2_or=0`、`actcl=0`、`actdl0=0`、`syncdl0=0`、`rise_actcl=0`、`stopdl0=65535`（饱和）、`stopcl=65535`（饱和）。
    - 精确计数 `actcl/actdl0/syncdl0/rise_actcl` 为 0：约 6 个 30fps 帧周期内，接收 PHY 从未进入 ACTCLF/ACTDL0F/SYNCDL0F。
    - `SR1_or` 相较稳态 `0x24180000` 多出 bit30 ULPNCLF、bit28 STOPCLF，说明 clock lane 在窗口内出现过 STOP/ULP-not 状态变化。
    - 16-bit 饱和计数无法判断 data lane 是否短暂离开 stop；实验 12 改用 32-bit 不饱和计数与边沿/时间戳。
  - 实验 11 前后代码核对：`DCMIPP_CSI_WritePHYReg()` 三阶段完整且与 Linux `stm32-csi.c` 一致（仅 0xE3/0xE2 次序：Linux 先 0xE2 后 0xE3，本地现为两次 0xE3 对齐 Apollo_base/ST HAL）；`CR=1` 与 `SR0.VC0STATEF=1` 对应 HAL VCxSTART 命令位自动清除语义，并非起流遗漏；RM §40.6.1 的顺序（先 `PRCR.PEN=1` 后写内部寄存器）与本地/HAL/Linux 顺序不同，已在实验 13 提前 PEN 试过仍零 HS。
  - 实验 12 实测（2026-12-19 18:11 WATCH LIVE，1s 高速采样，words[91..109]）：`n=2693696`、`SR1_or=0x74180000`、`ERR1_or=0`、`ERR2_or=0`、`state_chg=4687`；高样本 `stopcl=72774`(2.70%)、`stopdl0=2679179`(99.46%)、`actcl=0`、`actdl0=0`、`syncdl0=0`、`ulpncl=73672`(2.73%)、`ulpnact=2693696`、`ulpndl0=2693696`；边沿 `stopcl_f=1 stopcl_r=0`、`stopdl0_f=2343 stopdl0_r=2343`、`actcl_r=0`；`dl_fall_ms(first=28 last=995)`。PHY 内部回读仍全 0（0x08/0xE4/0xE3/0xE2）。其余 L9 控制面、CSI/DCMIPP 静态寄存器与实验 10+11 一致，仍零帧（P0DCCNTR=0、frame=0）。
    - 判读：clock lane 在采样起点后约 27ms `STOPCLF` 1→0 并保持 0（仅一次下降，连续 HS clock 模式），`ULPNCLF` 约晚 0.33ms 也 1→0 后保持 0（PHY 把 LP-00 判为 ULPS）；data lane `STOPDL0F` 1s 内 2343 次离开/回到 stop，均匀覆盖 28–995ms，平均 low ≈(2693696-2679179)/2343≈6.45 样本≈2.4µs，符合 30fps×约 78 行包/帧的 CSI 行包节奏。**结论：L9 CSI 发包与 LP 信号通路（含 U14/L2/走线）正常并到达 MCU PHY，但接收 PHY 的 HS 接收/CDR 从未激活（ACTCLF/ACTDL0F/SYNCDL0F 精确为 0、无 ERR）**；结合 PHY 内部寄存器回读全 0，首要嫌疑是 PHY 内部寄存器写入/初始化未生效（当前 HAL 在 `PRCR.PEN=0` 复位状态下写内部寄存器，RM0486 §40.6.1 要求先 `PEN=1`），实验 13 单变量验证。另 ST 社区同症状帖修复为“CSI 全局中断 + DCMIPP RIF enable”，但其待修/工作状态 `ULPNCLF=1`，本地 `ULPNCLF` 变 0 显示 PHY 未识别出 HS 差分。
  - 方案 A 实测（2026-12-19 18:49 WATCH LIVE，仍零帧）：PHY 自检 `E2<-A5 读=0x00`、`E2<-5A 读=0x00`、`E2<-CC 读=0x00`、`0x08<-38 读=0x00`；normal `0x08/0xE4/0xE3/0xE2` 全 0；`rb_match(1G/500/250/restore)=1/1/1/1`；1G/500M/250M 三档均 `SR1_or=0x74180000`、`ERR=0/0`、`stopcl_f=1/stopcl_r=0/actcl_r=0/actdl0_r=0`、`sync_r=0`、`occ_hs actcl=0% actdl0=0% sync=0% stopcl=2%`、`pipe_rc=0`、`rc(stop/cfg/reinit/start)=0`；`stopdl0` 边沿 2093/2237/3038（f=rise），`dl_ms` 28-995/28-995/29-996；恢复 1G `rc=0/0/0 pipe_rc=0 rb=Y pipe_ok=1 start_ok=1 armed=1 fsm=3 streaming=1 capture_armed=1`；18:51 复核 `FRAME_COUNTER` 136→2338→2517 递增、`timeout#84 tick=122937`、仍零帧。
- `CSI_SR1=0x24180000` 位解码（RM0486/RM0506 §40.9.15、CMSIS `stm32n657xx.h`）：
  - bit29 `ULPNACTF`=`UlpsactiveNotC`、bit26 `ULPNDL1F`、bit20 `ULPNDL0F`、bit19 `STOPDL0F` 均为 1；
  - bit31 `ACTCLF`=`RxClkactiveHs`、bit30 `ULPNCLF`=`RxUlpsClkNot`、bit28 `STOPCLF`=`StopStateC` 均为 0；
  - bit16 `ACTDL0F`、bit17 `SYNCDL0F`、bit18 `SKCALDL0F`、bit23 `SYNCDL1F` 均为 0。
  - 判读：clock lane 已离开 stop（`STOPCLF=0`），但 `ACTCLF=0`，从未进入 HS active/CDR lock；`ULPNCLF` 是 active-low 命名（`RxUlpsClkNot`，0 语义指向 clock lane 处于 ULPS 类状态，而不是“既不在 stop 也不在 ULPS”），即 RX 把起流后的 clock lane 状态判为 ULPS；data lane0 处于 stop（`STOPDL0F=1`）且无 HS/SoT；ERR1/2=0。该位语义仍不足以单独证明实际差分 P/N 反接，P/N 反接是尚未证实的假说（见第 3 节）。
  - 阶段诊断 s2=0x10080000（bit28 STOPCLF + bit19 STOPDL0F），s4 偶发 0x40000000/0x41040000，s6=0x10080000，其余 0；轮询 61 次各状态寄存器恒定。
  - `SR0=0x20000` = bit17 VC0STATEF（非错误）。
- DCMIPP：`State=2 Err=0 Pipe0=2 CMCR=1 CMSR1=3 CMSR2=0 CMIER=0x8620 P0FCTCR=0xC P0FSCR=0x8000002A P0PPM0AR1=0x34000A20 P0SR=0`。
- 1Gbps 下每帧 readout 约 500µs（30fps 占空 ~1.5%），1ms 轮询可能漏瞬态 HS；但整轮运行无 SOF/EOF/IRQ/P0DCCNTR 非零，证明从未有任何完整包被接收。
- L9 无 CSI/D-PHY 错误告警（ERR_CODE=0、ERR_STATUS=0）。

---

## 8. 已完成的单变量实验与排除结论

| 实验 | 改动（严格单变量） | 实测结果 | 结论/排除 |
|---|---|---|---|
| CCFR 镜像 | 两处 CCFR=0x28（改前既有改动） | PFCR 确认写入 CCFR=0x28/HSFR=0x0A/DLD=1；仍零 HS/帧 | 单独改 CCFR 无效 |
| 实验 1 | 恢复 HAL `DCMIPP_CSI_WritePHYReg()` 原版写法 + 第二次 0xE2 改回 0xE3 | 仍零 HS/帧；`PTCR1=0xCC` 证明写序列执行 | HAL PHY 写序列实现不是根因（注：实验 1 同时改两处，0xE2 缺失的单独影响由实验 7 重测） |
| 实验 2 | 删除 `tof_init()` 中 4 次手动 PHY 回读 | 仍零 HS/帧；PHY 回读全 0 不可靠 | 手动回读不是根因 |
| 实验 3 | 删除 init 开头 `platform_reset_csi_pipe()` / `DCMIPP_ReinitCSI()` | 保留至后续实验，仍零 HS/帧 | 首次 init 前 ReinitCSI 不是根因 |
| 实验 4 | IC18 由 PLL4/80=20MHz 改为 PLL4/40=40MHz（对齐 Siana） | 仍零 HS/帧，其余逐项一致 | **结论已修正**：当时 CCFR 恒为 0x28（27MHz），20/40MHz 都不匹配，且 40MHz 超 20MHz 上限，不是有效单变量，不能排除 IC18/CCFR |
| 实验 5 | 手动 SYNC 改为 AUTONOMOUS 连续出流 | FRAME_COUNTER≈30fps 递增、INTR 边沿、无错误码；CSI 仍零 HS/帧；运行一段时间后 L9 I2C 全部读失败（read_fail=0x1FFFFF，21 条 100ms 超时），FSM/FRAME_COUNTER 归 0 | AUTONOMOUS 不是根因；暴露并已修复两个软件缺陷：I2C 无恢复、读失败导致 `s_streaming=false` 永久停流 |
| 实验 6 | `HAL_DCMIPP_MspInit` 补 DCMIPP/CSI CLK_SLEEP_DISABLE、DCMIPP+CSI FORCE/RELEASE_RESET | 仍零 HS/帧，与之前逐项一致 | reset/sleep disable 差异不是根因 |
| 实验 7 | HAL 第二次 PHY 写地址 0xE3→0xE2（D-PHY DLL 低字节） | 仍零 HS/帧，`SR1=0x24180000`、ERR1/2=0、无 IRQ/SOF、P0DCCNTR=0、frame=0 | 0xE2 修正即使必要也不是当前零 HS 的根因（或 PHY 写入路径存在更早阻塞） |
| 实验 8 | Appli main 开头 `RCC->BUSENSR = RCC_BUSENR_APB5EN`（开 APB5 总线时钟） | `BUSENR_PRE=0x000009FB`(APB5EN 原为 0)、`BUSENR_NOW=0x000019FB`(APB5EN=1 生效)、`CFGR1_PRE=0x33330000`；仍零 HS/帧 | 仅缺 APB5 总线时钟不是根因；该修复保留 |
| 实验 9 | `dcmipp.c` IC18 分频 40→80（PLL4/80=20MHz，符合 RM0486 Table 72 上限）+ HAL 两处 `PFCR.CCFR` 0x28→0x0C（按 `(20-17)×4=0x0C`） | 已烧录实测：`IC18CFGR=0x304F0000`、`PFCR=0x00010A0C` 均已生效；`SR1=0x24180000` 不变、`ACTCLF=0`、ERR1/2=0、无 IRQ/SOF、`P0DCCNTR=0`、frame=0，仍零 HS/帧 | CCFR/IC18 配置修正已落地，但不是当前零 HS 的充分根因（仅此仍不锁 CDR） |
| 实验 10 | 修 `DCMIPP_CSI_WritePHYReg()` 的 TDI 残留：两处 `SET_BIT(PTCR1, ...)` 改为整字 `WRITE_REG`（“Place 0x00” 清 TDI；LSB 写不保留高位），对齐 RM0486 PTCR1 字段语义和 Linux ST 驱动写法 | 已烧录实测：仍零 HS/帧；L9 控制面正常（FSM=3、FRAME_COUNTER 递增、ERR_CODE/STATUS=0），CSI 静态 `SR1=0x24180000`、ERR1/2=0、无 IRQ/SOF/EOF、`P0DCCNTR=0`、frame=0 | TDI 残留修复本身不足以解决零 HS（实验 11 同时接入 PHY 回读与高速采样） |
| 实验 11 | 纯软件分层可观测诊断（与实验 10 同一镜像）：A) `tof_init()` 起流前调用已有但从未调用的 `tof_csi_read_phy_reg()` 回读 0x08/0xE4/0xE3/0xE2 → `s_phy_rb_pack` → words[110]（WATCH `PHY寄存器回读`）；B) `vl53l9_start()` 后 200ms 紧循环采样 `CSI->SR1/ERR1/ERR2`，统计 ACTCLF/ACTDL0F/SYNCDL0F/STOPDL0F/STOPCLF 命中次数与 ACTCLF 上升沿 → words[91..97]（WATCH `高速采样`） | 已烧录实测：PHY 回读全 0（0x08/0xE4/0xE3/0xE2 均 0x00）；高速采样 `n=709824`、`SR1_or=0x74180000`、`ERR1_or=0`、`ERR2_or=0`、`actcl=0`、`actdl0=0`、`syncdl0=0`、`rise_actcl=0`、`stopdl0=65535`（饱和）、`stopcl=65535`（饱和）；仍零帧（`P0DCCNTR=0`） | 1) 200ms/约 6 个帧周期内接收 PHY 从未出现 ACTCLF/ACTDL0F/SYNCDL0F 且无 ERR → 不是 1ms 轮询漏掉短促 HS；2) `SR1_or` 多出 bit30 ULPNCLF/bit28 STOPCLF 说明 clock lane 在窗口内离开/进入过 stop；3) 16-bit 饱和计数无法判断数据 lane 是否每帧短暂离开 stop，需要实验 12 的 32-bit/边沿/时间戳增强采样；4) PHY 回读全 0 不能单独判写入失败（PTSR 不可靠），但无正证据 |
| 实验 12 | 纯诊断增强：1s 紧循环 32-bit 不饱和计数 + 状态边沿翻转 + 数据 lane STOP 下降沿首次/末次毫秒时间戳（words[91..109]，WATCH `高速采样` 已更新且 `--selftest` 通过），不改 PHY 行为 | 已烧录实测（18:11 WATCH LIVE）：`n=2693696`、`SR1_or=0x74180000`、`state_chg=4687`、`stopcl_hi=72774/fall=1/rise=0`、`stopdl0_hi=2679179/fall=rise=2343`、`actcl_hi=actdl0_hi=syncdl0_hi=0`、`actcl_r=0`、`dl_fall_ms(first=28 last=995)`、`ERR1/2_or=0`、PHY 回读全 0；仍零帧 | 证明 L9 在按帧发 CSI 包且 LP 通路正常（clock lane 连续离开 stop，data lane 约 78 次/帧 LP 脉冲），故障域为 MCU D-PHY HS 接收/CDR 未激活；后续优先做纯软件单变量对照（MANUAL 触发/每帧 reset、MCO2 vs TIM3、GPIO_IT_EVT 等，见第 3.3 节） |
| 方案 A（含实验 13 PEN 提前） | 一次固件内自动诊断：① PHY test-interface 对 0xE2 写/读 0xA5、0x5A、恢复 0xCC，对 0x08 写/读 0x38 + normal 回读；② 1G/500M/250M 三档停流、`DCMIPP_ReinitCSIWithBitrate(BT_1000/BT_500/BT_250)`、L9 `CSI2_DATA_RATE` 写/回读校验、起 pipe/起流、1s 采样 SR1/ERR1/ERR2/边沿/占用率/dl 时间戳；③ 恢复 1G 起流。结果 words[91..128]，WATCH 已同步且 `--selftest` 通过 | 已烧录实测（2026-12-19 18:49 WATCH LIVE，仍零帧）：PHY 自检 `E2<-A5 读=0x00`、`E2<-5A 读=0x00`、`E2<-CC 读=0x00`、`0x08<-38 读=0x00`；normal `0x08/0xE4/0xE3/0xE2` 全 0；`rb_match(1G/500/250/restore)=1/1/1/1`；1G/500M/250M 三档均 `SR1_or=0x74180000`、`ERR=0/0`、`stopcl_f=1/stopcl_r=0/actcl_r=0/actdl0_r=0`、`sync_r=0`、`occ_hs actcl=0% actdl0=0% sync=0% stopcl=2%`、`pipe_rc=0`、`rc(stop/cfg/reinit/start)=0`；`stopdl0` 边沿 2093/2237/3038（f=rise），`dl_ms` 28-995/28-995/29-996；恢复 1G `rc=0/0/0 pipe_rc=0 rb=Y pipe_ok=1 start_ok=1 armed=1 fsm=3 streaming=1 capture_armed=1`；18:51 复核 `FRAME_COUNTER` 136→2338→2517 递增、`timeout#84 tick=122937`、仍零帧 | 1) L9 速率控制面与 HAL 重配/起停流均正常；2) 降速到 500M/250M 仍无 HS，排除“仅 1Gbps 速率档位/频段”作为可解根因；3) data lane LP 包节奏正常（边沿随包期变长而增多），说明 LP 通路仍在；4) PHY test-interface 写后读回恒 0（与 ST 社区 PTSR 恒 0 一致，不能确认内部寄存器写入）；5) 现有代码内的速率/PHY 配置单变量已尽量覆盖，但尚未做“成功记录的 manual 逐帧触发/CSI reset”与当前 autonomous 的对照；后续按第 3.3 节做纯软件单变量 A/B（无硬件仪器约束） |
| 实验 13 | HAL `PRCR.PEN=1` 提前，已合并进方案 A 并随方案 A 实际烧录验证 | 三档与恢复过程中 HAL 重配均 rc=0，但三档仍无 HS；无法单独判定 PEN 顺序本身对内部寄存器写入的影响 | 后于 2026-12-20 按 ST 官方 HAL/Siana/Linux 基线恢复 PEN 末尾释放；仍零 HS |
| 手动逐帧 + HAL 修正（2026-12-20 21:19） | `SYNC_MANUAL` + 每帧 stop/ReinitCSI/start/snapshot/trigger（60ms×2）+ `GPIO_IT_EVT` enable/清除；HAL 恢复 PEN 末尾顺序、修正 PFCR CCFR 掩码 | 烧录实测：`SYNC=1(manual)`、周期约 719ms、`FRAME_COUNTER=2`、`CMD_ERR=0`、`last_error=-30`、`abort` 每周期 +1、`rearm_fail=0`、`i2c_recover=0`、`P0DCCNTR=0`、frame=0；park 后快照 `FSM=2 standby`、`SR1=0x64100000` | manual/恢复路径稳定但等待窗口内无 `CAM_PIPE_FRAME_EVT`、仍零帧；park 后快照不能作为 streaming 窗口证据，需窗口内诊断 |
| 窗口诊断增强（2026-12-20 22:21/22:44） | 等待窗口 5ms/fast 采样 L9+CSI+DCMIPP、触发后检查 `COMMAND_ERROR`、状态帧 68→105 words；新增 `vl53l9_trigger_frame_nowait()`，窗口内无 I2C fast 采样 + 窗口末一次 sensor 读 | 22:21 版：`trig_rc=0 tries=2 wait=140ms win=643ms trig=61ms begin=198ms park=60ms task=901ms fcnt[0→1→2] cmd_err=0 fsm=3->3 evt_or=0x1 intr=1->1 edges=0 low=0/4 SR1_or=0x24180000 ERR=0 P0DCC=0`；22:44 版：`trig_rc=0 tries=2 wait=120ms win=443ms trig=44ms begin=194ms park=59ms task=696ms fcnt[0→1→2] cmd_err=0 fsm=3->3 intr edges=4 low=645/77159 evt_or=0x1 SR1_or=0x74180000 SR1_last=0x24180000 SR0_or=0x20000 ERR1/2=0 CMSR1_or=0x3 P0DCC=0` | 证明 trigger 被接受、FRAME_COUNTER 递增、INTR 产生脉冲；窗口内 clock lane 离开 stop 后被 RX 判 ULPS、从未 HS active；数据 lane 回 stop；仍无 CSI 帧/SOF/EOF/错误。22:21 中 trig 阻塞导致漏采 INTR，22:44 nowait+fast 修正 |
| 100kHz I²C 失败（22:23 版，`GPIO_NOPULL`） | `i2c.c` Timing 0x90C0ECFF→0x10C0ECFF | 启动后 22:31 C6 停在旧帧，22:42 重新烧录后 C6 帧=0、CS/SCK/MOSI 全无活动；Apollo `tof_init()` 在调度器前、L9 I2C 初始化失败/超时阻塞或进 Error_Handler | 排除当时方案；原因是 `GPIO_NOPULL` 下物理上升沿过慢（`vl53l9_board.h` 记录约 240–270µs），不是 TIMINGR 本身；恢复 0x90C0ECFF 并后续用 `GPIO_PULLUP` 重新验证成功 |
| CCFR 0x28 复测（2026-12-21 02:38） | HAL 两处 CCFR 0x0C→0x28，其余不变 | `PFCR=0x00010A28` 确认生效；`SR1_or=0x74180000/SR1_last=0x24180000/SR0_or=0x20000`、`P0DCC=0/0`、`evt_or=0x1`、`last_error=-30` 与 0x0C 完全相同 | CCFR 不是根因 |
| 第二次 PHY 写 0xE2→0xE3 | 对齐 Apollo_base/ST HAL 连续两次 0xE3；后核对 Apollo_base 相同，当前源码与之一致 | 代码保留，后续 I²C 回读兜底成为主路径；未单独再以该变量完成 CSI 对比 | 不再回退为 0xE2 |
| I²C 回读首帧（2026-12-21 03:06–03:08） | `TOF_USE_I2C_READBACK=1`、`OUTPUT_IF=I3C`、`get_frame` 读 14842B 重排 14900B DPT | C6 收到 `seq=1`、`seq=3`，均 `CRC ✅ 54x42`、`bad_len=0 bad_crc=0`、`sync=manual power=regular context=long error=0`；温度 29/37°C；距离 `min=169 avg=437 max=1117` 与 `min=100 avg=453 max=1012`，均 `非零 2268/2268`；两帧间隔约 85s | 证明 L9 出图/精度数据、Apollo 驱动/后处理/DPT 重排、SPI5→C6、C6 CRC 与 WATCH 渲染全部正常；剩余 MIPI CSI/D-PHY 物理或适配问题 |
| I²C 回读提速（2026-12-21 13:42–14:38） | ① PB10/PB11 `GPIO_NOPULL→GPIO_PULLUP`（TIMINGR 0x90C0ECFF 不变）；② Timing 0x90C0ECFF→0x30C0ECFF（50kHz）；③ →0x10C0ECFF（100kHz）；④ 跳过 200kHz 直接 →0x00C0A6A6（300kHz）；⑤ →0x00C07781（400kHz） | ① seq=5 `period_ms=6852 get_ms=6684`；② seq=7 `period_ms=2841 get_ms=2717 timingr=0x30C0ECFF`；③ seq=13 `period_ms=1505 get_ms=1395 timingr=0x10C0ECFF`；④ seq=208 `period_ms=627 get_ms=519 timingr=0x00C0A6A6`；⑤ seq=65 `period_ms=508 get_ms=407 timingr=0x00C07781`；各档 CRC OK、`last_error=0` | 内部上拉把有效速率从约 3kHz 恢复到名义频率，400kHz（L9 规格上限）稳定，累计约 90 倍；当前保留 400kHz |
| WATCH PNG 落盘（2026-12-21 14:38） | WATCH 新增 PNG 编码/落盘/速率显示，文件名本地时间戳不含 seq | 实机生成 `depth_20261221_143818_168.png`、`depth_20261221_143823_779.png`；终端显示落盘速率与链路实际约 1.96 张/s | 实机落盘验证通过；C6 提速后预期接近 2 张/s |
| C6 串口转储修复（源码，未烧录） | 相位锁定修复 + USB-Serial/JTAG 中断驱动/16KB ring/768B chunk/取消 40ms | 未编译/未烧录 | 待用户构建烧录后验证 |

补充：
- 实验 5 中 `i2c_recover`/`tof_ensure_stream()` 修复加入后，实验 6–8 实测 I2C 未再挂死（I2C2 READY、Err=0、i2c_recover=0）。
- 实验 5/6/7/8 期间 L9 控制面与 CSI/DCMIPP 寄存器读数均逐项一致，问题稳定复现。
- 2026-12-20 22:21/22:44/100kHz/CCFR/0xE3 等版本构建签名均通过（0 errors / 4–9 warnings，详见第 14 节历史记录）；2026-12-21 13:42 起为 9 warnings（既有警告）。

---

## 9. 外部资料交叉核对与参考对照

### 9.1 外部资料（只读参考，不作金标准）
- **Linux ST `stm32-csi.c`**：PHY 重配顺序与本地 HAL 基本一致（PRCR=0、PCR=0、PTCR0.TCKEN 脉冲并 udelay(1)、PTCR0=0、PFCR=CCFR+HSFR、写 0x08/0xE4/0xE3/0xE2、PFCR|=DLD、PCR=lanes|CLEN、PCR|=NPWRDOWN、PRCR=PEN、PMCR=0）；Linux 顺序是 0xE2 后 0xE3，本地现为两次 0xE3 对齐 Apollo_base/ST HAL；Linux 无 PHY 读函数，`PTSR` 仅定义未用。
- **Synopsys DW D-PHY test interface 读协议（Linux `dw-dphy-rx` 补丁）**：`testclk=0/testen=0 → testen=1 → testclk=1 → testdin=0 → testclk=0(锁存) → testen=0 → testdin=addr>>8 → testclk=1 → testclk=0 → testen=1 → testclk=1 → testdin=addr&0xff → testclk=0 → testen=0 → 读 TEST_OUT(8b)`。本地 `tof_csi_read_phy_reg()` 与该时序基本吻合，只是此前是死代码从未被调用；实验 11 已接入。
- **ST 社区同症状帖（“STM32N6 CSI-2: No frame lock”，2026-06，已解决）**：症状为 `CSI_SR1.ACTCLF` 恒 0、ERR1/ERR2=0、SOF 从不置位、示波器确认 HS clock 到 pads 且 LP→HS 正常（`SR1=0x76101000`，按位 `STOPCLF=1`、`ULPNCLF=1`、`ACTCLF=0`）；最终答案作者补开 CSI 全局中断与 DCMIPP 的 RIF enable 后 frame lock。帖中还提到 `PTSR` 长期为 0（成功配置也如此），以及实测 ECMF240A100N6 共模滤波器后 LP-11≈1.11V、HS 共模≈190mV、HS 差分≈140mVpp；另有人提醒共模电感曾导致 LP 电平损坏。本地对照：NVIC CSI/DCMIPP en=1、IER0=0x58211100/IER1=0x1F、RIF RIMC_ATTR9=0x310、RISC SEC2/PRIV2/LOCK2=0x30000000 已核对；本地实验 12 `ULPNCLF` 在起流后由 1→0（PHY 把 LP-00 判为 ULPS），与该帖 `ULPNCLF=1` 不同，指向本地 PHY 未识别出 HS 差分；无 RISAF 配置事实保留（grep 全工程无 RISAF）。
- **可工作的 STM32N6570-DK 参考（韩文博客）**：成功寄存器 `CR=0x1`、`LMCFGR=0x43210200`、`PCR=0x0000000F`(lane0+lane1)、`PFCR=0x00010D28`（HSFR=0x0D、CCFR=0x28、DLD=1）、`PRCR=0x2`、`PMCR=0x0`、`PTSR=0`、`VC0CFGR1=0x00000301`；IC17=300MHz、IC18=20MHz（`IC18CFGR=0x003B0000`）、PLL1=1200MHz HSI；要点是 DCMIPP 时钟/管道必须活着、`HAL_DCMIPP_CSI_PIPE_Start()` 才真正拉流、RIF/CSI 全局中断/pipe 启动是常见坑。该参考 IC18=20MHz 但 CCFR=0x28 仍成功，说明 CCFR 并非唯一卡点；且 PFCR=0x00010D28 确认 DLD=1 在接收方向可用。
- **本地 HAL 与原厂版本对照**：`/tmp/hal_dcmipp_upstream.c` 与本地原始一致（两处 CCFR=0x28、0xE3 写两次、WritePHYReg 用 SET_BIT）；`/tmp/hal_dcmipp_latest.c` 仅把第二个 0xE3 改为 0xE2，仍 CCFR=0x28 且 SET_BIT；本地补丁为 CCFR 0x0C/0x28（最终 0x28）、TDI 整字写、PEN 顺序恢复、PFCR CCFR 掩码修正。

### 9.2 参考对照（Siana STL9 BSP，只读参考 `/tmp/siana_stl9`，未入库）
- Siana 是独立可工作的 VL53L9→CSI→STM32N6→DCMIPP 参考；其 HAL 与本仓库几乎一致（仅宏名 PWRDOWN/NPWRDOWN 同 bit0、`P0FCTCR` MODIFY/|= 差异），说明 HAL 版本本身可用。
- **Siana HAL 实际同样两次写 0xE3**（即使用原版缺陷代码）；因此不能以“Siana HAL 差异”作为回退 0xE2 的依据。
- Siana 配置：binning2、LONG、AUTONOMOUS、8ms、30fps、12MHz ext_clock、csi_data_rate=1e9、VC0、frame DT=0x2A、**ISL DT 也=0x2A**、100x148、BT_1000、ONE_DATA_LANE、RAW8/BPP8/MONO_Y8_G8_1。
- Siana 的 IC18=PLL1(1600MHz)/40=40MHz，IC17=PLL2(1000MHz)/3=333MHz；Pipe pitch=`CAPTURE_FRAME_WIDTH=100`；`DCMIPP_MspInit` 含 reset/sleep disable、NVIC 优先级 7。
  - 注意：Siana 使用旧 HAL 同样写 `CCFR=0x28`（且其 HAL 同为两次写 0xE3），与 IC18=40MHz 存在 CCFR/上限不匹配；因此 Siana 的时钟配置不能盲从（其驱动版本与硬件条件可能不同）。
- Siana 初始化顺序：`DCMIPP_CSI_SetConfig → SetVCConfig → CSI_PIPE_SetConfig → PIPE_SetConfig → vl53l9_probe()`（内部 init/calib/profile/transform/set_hw_config/`vl53l9_start`）→ 最后 `HAL_DCMIPP_CSI_PIPE_DoubleBufferStart(..., CONTINUOUS)`；即先让 L9 起流、后启 DCMIPP 连续捕获。
- Siana `bsp_config_risaf()`：RIMC masters（DMA2D/DCMIPP/NPU/SDMMC1/2/VENC）= CID1 SEC|PRIV；RISC 配置 GPDMA1/HPDMA1/CSI/DMA2D/DCMIPP/I2C1/2/4/JPEG/NPU/SDMMC1/2/SPI3/5/TIM2/3/USART1/2/VENC/WWDG/XSPI1/2 全部 SEC|PRIV，**不加 lock**。`bsp_system_fixes()` 写 `RCC->BUSENSR=0xFFFFFFFF; RCC->CFGR1=0;`（CFGR1=0 未采用，因可能影响系统时钟配置）。

### 9.3 73d3673 / Apollo_base / apollo-power-deck 对照边界（2026-12-20 复核）
- `73d3673` 默认构建 `SENSOR_TEST_ENABLE=0`，`tof_init()` 调 `tof_init_mode(false)` 走 AUTONOMOUS；用户烧录的默认旧版因此和当前一样是 autonomous，不能默认当作 manual 成功对照。
- `Apollo_base` `73d3673` commit message 与 `docs/l9-csi-switch-flow.html` 的“40 轮长测 L9 帧 40/40、中断延迟 28ms、相机侧 40/40、recover/rescue=0”对应的是 `tof_init_manual()` / `SENSOR_TEST_MODE_L9_MANUAL_ROUNDTRIP` 路径；Apollo_base HEAD `Components/sensor_stream` 的已知成功路径同样是 manual trigger + 每帧 `stop_active()→board_csi_select→DCMIPP_ReinitCSI()→start/restart→vl53l9_trigger_frame()`，且 `tof_rx_open()` 提前 enable `CAM_PIPE_FRAME_EVT` 与 `GPIO_IT_EVT`。该路径单次周期约 28ms = CSI 硬复位 2ms + attach 0.65ms + 触发 3.4ms + 传感器出帧 21.9ms。
- 成功路径 AP_CLK 来自 FSBL `MCO2`（PC9 AF0）；当前 Appli 改用 `TIM3_CH4` PWM 并在 `tof_pc9_tim3_clock_enable()` 开头关闭 MCO2，**MCO2 vs TIM3 尚未做单变量 A/B**。
- `/home/kkcjy/workstation/apollo-power-deck` 是 2026-11-21 从较早 Apollo_base 整理的快照（AUTONOMOUS persistent-pipe、无状态帧/ReinitCSI/TIM3），其 `tools/PowerDeck_CSI_GUI/VALIDATION.md` 明确写着尚未烧录/连接真实 Apollo 验证；**不是硬件成功对照**。
- 当前 `apollo-camera` 与成功 manual 路径的结构差异：AUTONOMOUS vs MANUAL（已切 manual）、无每帧 CSI 硬复位/停流-起流（已实现）、无 `GPIO_IT_EVT` enable/清除/等待（已实现）、无逐帧 `vl53l9_trigger_frame`（已实现）、初始化在 `main()` 调度器前而非 FreeRTOS 任务中、AP_CLK 用 TIM3 而非 MCO2，以及 HAL 补丁组合（当前已大部分对齐 Apollo_base：CCFR 0x28、0xE3、PEN 末尾、PFCR 掩码修正、PTCR1 整字写）。
- Apollo_base `Drivers/vl53l9-port/README.md` 与 `docs/l9-csi-switch-flow.html` 记录同一套 L9/CSI 采集及 L9⇄VD55G1 切换实测通过（40/40 无掉帧）；`git show 73d3673` 与当前 Apollo_base 的 `stm32n6xx_hal_dcmipp.c` 两处 `CSI_PFCR.CCFR` 均为 `0x28U`（与 ST 上游 HAL 一致，Zephyr 镜像源码亦为 `0x28`）。
- 推断边界：若 Apollo_base 实测与本板/L9 子板为同一硬件，则物理 clock lane P/N 反接假说不成立（同硬件已出过帧），应优先修复软件配置差异；若其测试在其它硬件批次完成，则仍需子板原理图核对。L2 数据手册已确认直通，主板无交叉。

---

## 10. 已确认的软件缺陷与修复（落地记录）

- I2C2 挂死无恢复 → 已加 `MX_I2C2_Recover()`（SWRST → PB10/PB11 开漏 bit-bang 9 SCL + STOP → 恢复 AF4 → 重新 `HAL_I2C_Init` + 滤波），并在 `tof_ensure_stream()` 中 ≥1000ms 限速调用。
- 读失败导致 `s_streaming=false` 永久停流 → `tof_capture_raw()` 已改为先判 `ret != 0` 再判帧/FSM；STANDBY 时会 rearm pipe + `vl53l9_start()` 并回读确认。
- `s_streaming` 状态维护与 `tof_ensure_stream()` 保留；68/105-word 状态帧包含运行状态、L9 关键寄存器、DCMIPP/CSI 寄存器、NVIC、恢复计数与 L9 回读，WATCH 解析与 `--selftest` 通过。
- 首读 SYSTEM_FSM 失败时跳过其余 L9 I2C 读，置 fail_mask=0xFFFFFFFF/0x1FFFFF，避免拖死总线。
- 手动逐帧：`tof_manual_park()`/`tof_manual_begin_frame()`/`tof_manual_trigger_and_wait()`/`tof_status_send_periodic()`；成功帧后下一轮重新起流；超时置 `s_rx_stalled` 强制 abort pipe 避免 HAL stop 阻塞；状态帧 1Hz 节流；flags bit4=`cycle_ready`、bit5=手动模式；`tof_stop()` 复用 park。
- 触发等待窗口诊断：`tof_diag_sample_fast()`（无 I2C 高频读 INTR/platform_evt/CSI/DCMIPP）+ `tof_diag_sample_sensor()`（窗口末一次 I2C 读 L9）；`vl53l9_trigger_frame_nowait()`；状态帧 68→105 words；WATCH `parse_status_diag` 兼容 68/105。
- 2026-12-19 清理了实验用一次性诊断（方案 A 三档循环、PHY test-interface 自检、1s 高速采样、阶段标记、旧 probe 帧、TIM3/MUX/慢速 I2C 诊断显示、`g_tof_diag_*` 等），详见第 13 节；后续手动逐帧诊断（窗口诊断）为功能性保留。
- 2026-12-21 新增 I²C 回读路径、DIAG 块、PB10/PB11 内部上拉、Timing 逐档提速；WATCH PNG 落盘与数字网格；C6 转储修复/提速。

---

## 11. 标准验证流程（新版本需执行一次）

1. 编译签名：`cd /home/kkcjy/workstation/Chang-An/apollo-camera && ./tools/FLASH-APOLLO.sh --sign-only`（2026-12-21 14:34 已通过：0 errors / 9 warnings；Appli 170400B / appli_sign 171424B；FSBL 61984B / fsbl_sign 63008B；警告均为既有第三方/板级代码）。
2. 烧录：置 BOOT1=1 → `./tools/FLASH-APOLLO.sh --no-build` → 切回 BOOT0=0/BOOT1=0 → 断电重上电。
3. 监视：`cd /home/kkcjy/workstation/Chang-An/changan-mesh-system && timeout 40 ./tools/WATCH-APOLLO-LINK.sh --no-ascii --no-clear`（以 WATCH 出现 `0x5D000001` 状态帧为准，冷启动需等待 patch 写入/初始化完成；C6 约每 5s 刷新诊断 dump；I²C 回读模式下真实帧约 0.5s/帧并落盘 PNG 到 `apollo-camera/tools/figures`）。
4. 抓帧/解码：用 WATCH 的串口 DPT_B64 重组保存为 `.dpt`（或已有落盘 `.dpt`），运行 `python3 changan-mesh-system/tools/dpt_decode.py <file.dpt>` 校验 CRC/距离/`diag` 字段（`period_ms/get_ms/timingr/last_error`），可用 `--png/--pgm/--raw` 导出（仓库内无独立 `capture_dpt.py`）。
5. 本地自测：`bash tools/WATCH-APOLLO-LINK.sh --selftest`（当前输出 `WATCH selftest: OK`）。

---

## 12. 当前工作区与镜像状态

- 当前仓库 HEAD 为本地单提交（`feat: 打通 VL53L9→Apollo→C6 深度链路并归档状态文档`），已包含 Apollo 采集端、I²C 回读、C6 `apollo_link`、WATCH/`dpt_decode.py` 与本状态文档（原根目录 `confirmed.md`/`problem.md` 及 `apollo-camera/problem.md` 已合并迁移），工作区干净；该提交尚未推送。
- `vl53l9_reg.h`、FSBL 等无残留实验改动；FSBL 当前为 IC20 配置先于 MCOConfig；Apollo 成功路径参考见 `Apollo_base` HEAD `sensor_stream` 与 `73d3673` 手动触发记录（仅作参考，不盲从）。
- 备份镜像：`/tmp/appli_sign_100k.bin`、`/tmp/appli_sign_200k.bin`、`/tmp/appli_sign_300k.bin` 及对应 `fsbl_sign_*.bin`；当前镜像为 400kHz 版本（`Appli 170400B / appli_sign 171424B`、FSBL `61984B / fsbl_sign 63008B`，Reset=0x70104b2d / 0x341814ed，护栏通过）。
- 历史实测：2026-12-19 19:08 autonomous 精简版；2026-12-20 11:22 旧状态帧复测；21:19 手动逐帧 + HAL 修正；22:21 窗口诊断；22:44 nowait+fast；2026-12-21 03:06 I²C 回读首帧；13:52/13:55/14:00/14:09/14:38 I²C 20k/50k/100k/300k/400k 各档。
- 当前改动已合并为本地单提交（未推送）；未修改/编译/烧录 C6 固件；`/tmp/siana_stl9`、`/tmp/apollo73wt`、`/tmp/apollo_old_73d3673`、`/tmp/stl9sch` 等外部只读参考未混入仓库。

---

## 13. 实验杂项清理记录（2026-12-19 19:03）

- **清理目标**：保留面向最终目标的功能实现与稳健修复，删除为实验 7–13 和方案 A 临时加入的诊断/循环/测试脚手架；不改 C6 固件。
- **Apollo 删除的实验代码**：
  - `tof.c` 整体精简（后续又加入 I²C 回读与手动窗口诊断）：删除方案 A 三档速率循环、PHY test-interface 自检、1s SR1/ERR 高速采样与边沿/占用率统计、`tof_probe_send`/`tof_probe_set_xshut`、阶段化诊断变量、TIM3/MCO2/慢速 I2C probe 实验路径；保留 `tof_ensure_stream()`、`tof_start_capture()`、每帧 rearm/校验/发送/后处理与状态帧。
  - `tof.h` 删除 probe API；`dcmipp.c/.h` 删除 `DCMIPP_ReinitCSIWithBitrate()`，`DCMIPP_ReinitCSI()` 固定 `BT_1000`；`board_csi.c/.h` 删除 WithBitrate 版本，保留 `board_csi_capture_arm` 和 route `vc`；`stm32n6xx_it.c` 删除所有 `g_tof_diag_*` 与 IRQ 诊断采样，只保留 HAL handler；`vl53l9_stm32.c` 删除诊断全局/空 HAL 覆盖/回调实验累加；`main.c` 删除实验全局量（保留 APB5EN 写）；`vl53l9_reg.h` 删除工作区临时诊断寄存器宏；`vl53l9_board.h` 注释恢复 0x2A；FSBL 保留 VDDIO4 序列与 `IC20` 先配置、`MCO2` 后配置（2026-12-20 复核当前 FSBL main.c 顺序，区别于旧 73d3673 的 MCOConfig 先于 IC_CONFIG）；`stm32n6xx_hal_dcmipp.c` 仅保留功能性修复并整理注释。
- **WATCH 删除**：`TOF_PROBE_STAGES`、`TOF_INIT_ERRORS`、`TOF_DRIVER_ERRORS`、`HAL_STATUS_NAMES`、`parse_probe_diag`、旧 probe 诊断解析/显示大块及历史传感器诊断显示；`parse_status_diag` 改为 68-word 布局（后兼容 105 words），`run_selftest` 按新布局重写（full 与 640B compact dump 均测）。
- **保留的功能性修复（已确认必要/正确）**：
  - TIM3/PC9 12.5MHz AP_CLK 配置（L9 上电/init 前必需）；
  - `MX_I2C2_Recover()` + `tof_ensure_stream()` 限速恢复；
  - `board_csi_capture_arm` 清 SOF 与 route `vc`；
  - DCMIPP HAL 修复（CCFR 0x28、PEN 末尾、两次 0xE3、PTCR1 整字写清 TDI、PFCR CCFR 掩码修正、MspInit reset/sleep disable）；
  - L9 驱动 `DSS_DEFAULT_INIT_LUT=3` 与 `CAB_DIST_SCALE` 写入；
  - APB5EN、FSBL VDDIO4/IC20 顺序、ISL/status DT=0x2A、`platform_set_device_address` 的 `&0xFEU`。
- **验证结果**：清理后 2026-12-19 19:08 重新烧录实测（WATCH LIVE）证明精简固件启动、C6 接收 `0x5D000001`、状态帧链路正常；当时仍零帧/无 HS。后续手动逐帧与 I²C 回读版本各自实测见第 8 节。

---

## 14. 2026-12-20 ~ 2026-12-21 关键实测与诊断记录（时间线）

- **2026-12-20 10:51 复测**：C6 `apollo_link: STAT frames=0 fps=0.0 ... PIN samples=27087 cs_low=0 ...`，WATCH `Apollo SPI: 🔴 无帧`；ST-Link HotPlug 读到 `PC=0xEFFFFFFE`（lockup），SWD 探测后 Apollo 停 SPI；完整断电 10s 重上电恢复运行态，非硬件仪器验证。
- **2026-12-20 11:22–11:30 复测**：Apollo 恢复 `0x5D000001` 约 1fps、错误=0；L9 `FSM=3`、`FRAME_COUNTER=32914`、约 30.0fps、`EXT_CLOCK=12500000` 交叉证明 TIM3/PC9 12.5MHz 正确；CSI 仍 `SR1=0x24180000`、零帧；SWD `mode=UR` 可读 Device ID=0x486 但 AP 访问失败；结论边界同第 3 节。
- **2026-12-20 21:06 手动逐帧 + HAL 修正构建**：`./tools/FLASH-APOLLO.sh --sign-only` 成功，0 errors / 4 warnings；Appli 171200B / appli_sign 172224B（Reset=0x7010466d），FSBL 61984B / fsbl_sign 63008B（Reset=0x341814ed）。
- **2026-12-20 21:19 烧录实测**：manual 路径执行（`超时#9 tick=40494`→`#17 tick=46249`，约 719ms/周期；`SYNC=1`、`FRAME_COUNTER=2`、`CMD_ERR=0`、`last_error=-30`、`abort=9→17`、`rearm_fail=0`、`i2c_recover=0`），park 后快照 `FSM=2 standby`、`SR1=0x64100000`、零帧。
- **2026-12-20 21:27 窗口诊断增强构建**：0 errors/4 warnings；Appli 173728B / appli_sign 174752B（Reset=0x701050c5）。
- **2026-12-20 22:21 烧录实测**：`错误=6 (长度=6 CRC=0)`；`trig_rc=0 tries=2 wait=140ms win=643ms trig=61ms begin=198ms park=60ms task=901ms fcnt[0→1→2] cmd_err=0 fsm=3->3 evt_or=0x1 intr=1->1 edges=0 low=0/4`；`SR1_or=0x24180000`、`ERR=0`、`P0DCC=0`；暴露 I2C 10kHz 下 trig_ms=61ms 与 5ms 采样过粗。
- **2026-12-20 22:23 100kHz 试验**：`0x10C0ECFF` 无内部上拉冷启动失败；22:42 重新烧录后 C6 帧=0、无 SPI；已回退 `0x90C0ECFF`。
- **2026-12-20 22:44 nowait + fast 采样版本**：构建 0 errors/4 warnings；Appli 173664B / appli_sign 174688B（Reset=0x7010509d）。
- **2026-12-20 23:09 实测**：冷启动后首次 WATCH 空结果因 patch 慢速初始化需数十秒；23:09 恢复 LIVE、`帧=61`、`tick=105681`；`trig_rc=0 tries=2 wait=120ms win=443ms trig=44ms begin=194ms park=59ms task=696ms fcnt[0→1→2] cmd_err=0 fsm=3->3 intr edges=4 low=645/77159 evt_or=0x1`；`SR1_or=0x74180000 SR1_last=0x24180000 SR0_or=0x20000 ERR=0 P0DCC=0`；clock lane 离开 stop 被判 ULPS、从未 HS active。
- **2026-12-21 00:51 CCFR 0x28 单变量构建**：0 errors/4 warnings；Appli 173664B / appli_sign 174688B（Reset=0x7010509d）。
- **2026-12-21 02:38 实测**：`PFCR=0x00010A28`、`SR1=0x24180000`、零帧；CCFR 排除。
- **2026-12-21 02:39 第二次 0xE3 单变量构建**：0 errors/4 warnings；Appli 173664B、FSBL 61984B。
- **2026-12-21 03:01 I²C 回读兜底构建**：0 errors / 9 warnings；Appli 169760B / appli_sign 170784B（Reset=0x701048f9）。
- **2026-12-21 03:06–03:08 实测首帧**：`seq=1/3`、`CRC ✅ 54x42`、`bad_len=0 bad_crc=0`、`error=0`；温度 29/37°C；距离 169/437/1117 与 100/453/1012；2268/2268 非零；两帧约 85s。
- **2026-12-21 13:31–13:34 深度图解析（seq=827）**：`/tmp/depth_frame.dpt` 14918B，`dpt_decode.py` 校验全 OK（magic 0x01、format 3、payload 14900、CRC 匹配 0x90611f40、`camera_ms=37717534`、`frame_counter=827`、`temperature=37°C`、binning=2 54×42）；**bit15 是 flag 不是距离**：93 个像素 bit15=1（原始 u16 33711–33824），mask `v & 0x7FFF` 后 `min=67 max=1167 avg=504.5948`，93 个 flag 像素 mask 后 943–1056；**行序**：UM3683 3DMD 首字节左下角、按行从底到顶，显示需 `row h-1-y` 垂直翻转，已生成 `depth_seq827.png`（540×420，10×，近红黄远蓝）；**帧率修正**：seq=1→827约 10.48h，平均约 **45.6s/帧**（非 85s），C6 日志 `STAT frames=1652→1654`、`DPT_B64` 5.03s→8.21s（约 3.2s dump，约 6.4KB/s），后处理约 0.5s；**I²C 速度**：0x90C0ECFF 名义 20kHz、14842B 理想约 6.7s，实测约 337µs/bit（有效约 3kHz），与 NTS0102/开漏 240–270µs 上升沿吻合。
- **2026-12-21 13:42 内部上拉 + DIAG 构建**：0 errors/9 warnings；Appli 170400B / appli_sign 171424B（Reset=0x70104b2d）。
- **2026-12-21 13:52 内部上拉实测（seq=5）**：`period_ms=6852 get_ms=6684 trig_ms=6 wait_ms=18 capture_ms=6708 parse_ms=0 prev_spi_ms=20 prev_post_ms=42 pclk1_hz=100000000 timingr=2428562687 last_error=0`；较 45600ms 提升约 6.7 倍；距离 mask 后 `min=79 max=4538 avg=570.83`，109 像素 bit15=1。
- **2026-12-21 13:55 50kHz 实测（seq=7）**：`period_ms=2841 get_ms=2717 timingr=817949951(0x30C0ECFF)`；14:00 100kHz 实测（seq=13）：`period_ms=1505 get_ms=1395 timingr=281079039(0x10C0ECFF)`；14:09 300kHz 实测（seq=208）：`period_ms=627 get_ms=519 timingr=12625574(0x00C0A6A6)`；14:38 400kHz 实测（seq=65）：`period_ms=508 get_ms=407 timingr=12613505(0x00C07781)`；各档 CRC OK、`last_error=0`；期间残留 WATCH 进程占用 ttyACM1 曾导致抓包超时（非固件问题）。
- **2026-12-21 WATCH 增强**：PNG 落盘（标准库 PNG，432×336 RGB，8 倍放大，bit15 mask，垂直翻转，本地时间戳命名不含 seq）；启动清空 figures；实时落盘速率与链路速率；ASCII 热力图→数字距离网格（4×4 非零均值，`-` 无效，垂直翻转）；`--selftest` OK，pty 注入 `/tmp/depth_frame_300k.dpt` 端到端测试通过，实机生成 `depth_20261221_143818_168.png`、`depth_20261221_143823_779.png`。
- **2026-12-21 C6 发现**：300kHz 周期 627ms、状态帧约每 2 周期一次，C6 `5s` 转储定时 8×627≈5016ms 回到同相位，若初始命中状态帧则永远只转储 `0x5D000001`；真实帧 `STAT last_seq` 仍 858→874 递增。源码已加 `s_last_real_frame_ms`/`s_have_real_frame` 修复并提速串口转储（见 2.5），未编译/未烧录。

---

## 15. 历史参考方案（当前因“不能修改硬件”约束暂不执行）

### 15.1 接线组合穷举（仅 MIPI 两对差分线）
- 只有两对 MIPI 差分线存在 P/N 极性两种接法：clock `J4 pin15/17→A8/A9`、data `J4 pin9/11→A5/A6`，合计 2×2=4 种：①clock 直连+data 直连（当前默认）；②clock 反接+data 直连；③clock 直连+data 反接；④clock 反接+data 反接。
- 不能纯软件穷举：`stm32n657xx.h` 中 CSI `PCR` 只有 NPWRDOWN/CLEN/DL0EN/DL1EN，`PFCR` 只有 CCFR/HSFR/DLD，`LMCFGR` 只有 LANENB/DL0MAP/DL1MAP；DCMIPP SWAPBITS/SWAPCYCLES 是像素重组，不是 D-PHY 极性翻转。极性只能在硬件上单变量交换验证。
- 最省试验顺序：先只交换 clock pair（pin15↔pin17），保持 data 不动；若 `SR1` 出现 `ACTCLF`/HS 活动或错误位变化→clock 极性为主因；若仍无有效帧再保持 clock 交换单独交换 data pair；若交换 clock 后 `SR1` 仍完全相同（ULPS、ACTCLF=0、ERR=0）→恢复并单独交换 data；若仍完全无 HS，则 P/N 简单反接假说基本排除。每次交换前 Apollo 与 L9 完全断电，只动同一对差分线的两根，绝不动电源/地/单端控制线；每次改动后完整断电上电、等约 1 分钟冷启动再 WATCH。
- 安全边界与每步观察项：`SR1_or/SR1_last`、`ERR1/ERR2`、`SR0`、`P0DCC`、`evt_or`、`frame`。

### 15.2 极性“标记/读取”方案设计
- **结论：MIPI 线本身没有可读 ID/标记**。D-PHY 在 LP-11 stop 时 P/N 同为高电平，物理对称；CSI/DCMIPP 与 VL53L9CX 均无 lane polarity/swap 寄存器；只能靠 `CSI_SR1/SR0/ERR1/ERR2` + 收帧结果作为可读替代标记（当前组合 0 特征 `SR1_or=0x74180000`、`SR1_last=0x24180000`）。
- 方案 A（零硬件）：只做一次 clock pair 交换测试，用 WATCH 读取状态标记；如 clock 恢复 HS 但无帧，再交换 data pair。
- 方案 B（需要“可读取的接线标记”）：J4 转接板，两对差分线各经 MIPI 高速 SPDT/2:1 开关交叉接成 1 bit 直连/反接，丝印/DIP 开关或 Apollo 空闲 GPIO 作组合 ID；100Ω 差分、短走线、完整地回流，调试可把 L9 `CSI2_DATA_RATE` 降到 100Mbps（UM3683 下限）。
- 方案 C（后续硬件版本）：L9 子板加入板型/版本 ID（I²C EEPROM 或 ID 电阻/strap），固件开机读取校验；当前无此器件且固件无 PHY polarity invert。
- 建议顺序：先方案 A → 若不便改线或需反复验证再做方案 B。**当前用户明确约束不能修改任何硬件，只能通过软件操作，故以上方案暂不执行，仅保留。**

---

## 16. 约束与工具环境（已确认）

- C6 诊断 payload 固定 `APOLLO_DIAG_PAYLOAD_BYTES=640U`（160 words）；状态帧 68 words（后续 105 words）在 640B compact dump 内，无需改 C6 固件。
- Apollo 编译签名：`cd /home/kkcjy/workstation/Chang-An/apollo-camera && ./tools/FLASH-APOLLO.sh --sign-only`。
- 烧录流程：BOOT1=1 → `./tools/FLASH-APOLLO.sh --no-build` → BOOT0=0/BOOT1=0 断电重上电 → 在 `changan-mesh-system` 下 `timeout 40 ./tools/WATCH-APOLLO-LINK.sh --no-ascii --no-clear`（慢速 I²C 时 Apollo 启动约 30–60s 后才出 0x5D000001 状态帧；400kHz 下仍需等 patch 传输完成）。
- 未改/未编译 C6 固件；未执行 git add/commit；`/tmp/siana_stl9` 等外部只读参考未混入仓库。
- WATCH `--selftest` 已按 68/105-word 状态帧和 PNG 落盘重写并通过；合成用例数值仅用于解析/显示自测，不是硬件预期金标准（实际 L9 `CUR_WH=54×42`，`CSI=100x148`）。
- 协作约定：未经用户明确要求不主动 `git add`/commit；未经明确要求不自行编译/烧录 C6；当前不允许修改硬件且无硬件测试仪器；每轮修改/验证后同步更新本文件。
