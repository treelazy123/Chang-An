# Apollo（VL53L9 → STM32N657 → ESP32-C6）链路状态与结论

> 目标：打通 VL53L9 → Apollo（STM32N657）→ ESP32-C6 深度图链路，并经 mesh 上传主机落盘。
> 本文记录当前实现、已确认结论、MIPI 阻塞、硬件接线、验证流程与约束。

## 1. 当前状态

### 1.1 端到端链路

`VL53L9 → Apollo(STM32N657) → C6 micro-001 → C6 uav-001 → S31 ugv-001 → S31 ugv-root → 本地 WSL 主机（充当 Jetson）`

- 当前工作路径：L9 `OUTPUT_IF=I3C`，Apollo 通过 I²C 回读原始帧并重排为 14900 B DPT 载荷，经 SPI5 送 C6；C6 过滤诊断帧后按 8192 B 分 2 块、QoS0 上传。
- 主机 `runtime/ugv-root/received/micro-001/` 持续生成 14918 B `depth-*.dpt`，并自动渲染同名 216×168 PNG 与 `latest.png`，约 2 帧/s。
- Host 栈由 `tools/START-JETSON.sh` 启动；`/api/v1/health` 返回 `broker_connected=true`。S31 root 数据口挂回 WSL 后桥接稳定 `OPEN channel=0/1/2`。

### 1.2 30 分钟长稳验收

连续 30 分钟串口与主机同步观察已完成：

- **Availability**：无复位/panic/OOM/串口错误；健康检查 60/60 通过。
- **C6 内存**：`heap_min=21576`、`heap_free_min=45680`、`heap_largest_min=16896`。
- **上传完整性**：`queued_max=1`、`drop_oldest=0`、`alloc_fail=0`；`IMG_STAT done` 904→4364；`bad_len=0`、`bad_crc=0`。
- **帧率与耗时**：Apollo 状态帧率均值 2.91（2.6–3.0，含每秒诊断帧）；`IMG_DONE bytes=14918 chunks=2`，`stream_ms` 典型 14–20 ms、均值 14.7 ms、最大 124 ms。
- **主机落盘**：`.dpt`/`.png` 数量一致，30 分钟新增 3476 对，观察结束时 3814 对（75.9 MB）；`latest.png` 更新 3473 次、最大陈旧 0.62 s、无空/坏样本。
- **seq 连续性**：`last_seq` 由 5082 递增至 9440；无设备复位或重启。
- **host 回归**：255 项测试全部通过（激活 ESP-IDF 6.1、`NO_PROXY=127.0.0.1,localhost`）。

### 1.3 已知边界与剩余事项

- **MIPI CSI/D-PHY 未打通**：受“不能修改硬件”约束，保留软件代码，当前稳定使用 I²C 回读约 2 帧/s 路径；仅在未来需要时继续纯软件单变量排查。
- **断线丢帧**：QoS0 + 1 槽队列在断线或主机重启时丢失在途/排队帧，已确认属正常行为，不实现重传/持久化。
- **可选参数核对**：`CAB_DIST_SCALE` 6 步 AR_RANGE 应为 `0x02AB0800`（当前 `0x01000800`）；`CAB_ALGO_SCALE.amb_att=0x04` 当前未见显式写入，不影响现行链路。
- **代码收尾**：工作区仍有未提交改动，需确认后再 review/commit。

### 1.4 错误码速查（`last_error`）

| 错误码 | 含义 |
|---|---|
| -1 / -2 | `vl53l9_init()` / `get_calib_data()` 或解析失败 |
| -3 / -4 / -5 | profile / hw_config 读或写失败 |
| -6 / -7 / -8 / -9 / -10 | postprocess / CSI pipe / L9 start / SPI link / frame stream 初始化失败 |
| -11 / -12 | `DCMIPP_ReinitCSI()` / 设置 `SYNC_MANUAL` 失败 |
| -14 / -15 / -30 | FSM 非 STREAMING / trigger 被拒 / 等待帧事件超时 |
| -17 / -18 | start 后 FSM 非 STREAMING / I²C stop→standby 确认失败 |
| -20 / -21 | CSI 帧错误 / `P0DCCNTR` 字节数不等于预期 |
| -22 / -23 / -100 | I²C raw 长度或 metadata 校验失败 |
| 其他负值 | 驱动/HAL 原始错误码 |

## 2. 当前实现与关键位置

### 2.1 Apollo / L9

- **I²C 回读主路径**：`TOF_USE_I2C_READBACK=1`、`hw_config.output_interface=VL53L9_OUTPUT_I3C`；`tof_i2c_capture_frame()` 触发后轮询 `FRAME_READY`（1000 ms），`vl53l9_get_frame()` 读回 14842 B 原始数据（14742 B 数据 + 100 B metadata），重排为 14900 B DPT 布局（数据 + 58 B 行填充 + metadata）。
- **I2C2 配置**：PB10/PB11 `GPIO_MODE_AF_OD + GPIO_PULLUP`；`Timing=0x00C07781`（400 kHz Fast Mode）。保留 `MX_I2C2_Recover()`（SWRST → bit-bang 9 SCL + STOP → 恢复 AF4 → 重新初始化）；`tof_ensure_stream()`/FSM 读失败时限速恢复（≥1000 ms）。
- **DIAG 块**：在 DPT padding 区写 14×u32（magic `DIAG`、version、trig/wait/get/capture/parse/prev_spi/prev_post/prev_cycle/period_ms、pclk1_hz、timingr、last_error），随真实帧带出阶段耗时，无需改 C6。
- **时钟**：PC9 输出 12.5 MHz AP_CLK（Appli 用 TIM3_CH4 AF2 PWM，FSBL 用 IC20/MCO2），L9 `EXT_CLOCK=12500000` 回读匹配。
- **稳健修复**：读失败先判返回码再判帧/FSM，避免 `s_streaming=false` 永久停流；首读 SYSTEM_FSM 失败时跳过其余 L9 读；手动逐帧 `SYNC_MANUAL`/`trigger_frame_nowait`/`tof_manual_park` 超时强制 abort；状态帧 68/105 words（1 Hz）。
- **保留的 CSI 分支**：`TOF_USE_I2C_READBACK=0` 时恢复 DCMIPP/CSI 逻辑；HAL 已修复 CCFR 0x28、PEN 末尾释放、两次 PHY 写 0xE3、PTCR1 整字写清 TDI、PFCR CCFR 掩码、MspInit reset/sleep disable 等。

### 2.2 C6（micro-001）

- `apollo_link.c`：修复 5 s 转储相位锁定（真实帧到达即转储，无真实帧才 5 s 回退）；USB-Serial/JTAG 改为中断驱动，RX 512 B / TX 8 KB ring，每片 768 B base64、取消 40 ms 间隔。
- `apollo_link_frame_is_diag()` 过滤每秒状态/诊断帧；`APOLLO_FRAME_COUNT=2`，USB 转储缓冲仅在 USB 连接时分配。
- `image_upload`：队列 1 槽，队满丢最旧；`IMAGE_CHUNK=8192`、`IMAGE_JSON_MAX=12288`、MQTT `buffer.out_size=12288`；图片块 QoS0；MQTT 未就绪不入队（`offline_skip`），断线释放当前帧并清队列，初始化前要求最大连续空闲块 ≥24 KB。
- 内存优化：`esp32c6.defaults` 将 `MBEDTLS_SSL_IN/OUT_CONTENT_LEN` 降为 8192；USB-Serial/JTAG TX ring 16384→8192；实测 `heap_min` 从 8636 提升至 21576–21964。
- 观测：`STATUS node=... heap= heap_min=...`、`apollo_link: STAT frames= fps= bad_len= bad_crc= last_seq=...`、`IMG_STAT done= queued= drop_oldest= alloc_fail= diag_skip= offline_skip= heap_free= heap_largest=`、`IMG_DONE id= bytes= chunks= stream_ms=...`。

### 2.3 主机与诊断工具

- `host/src/changan_ugv/nodes/image_sink.py` + `depth_render.py`：按 `(node_id, image_id)` 重组；`.dpt` 写盘后校验 CRC、渲染 216×168 深度 PNG、原子更新 `latest.png`；非法 DPT 保留原文件；图片总容量上限 256 MiB，旧文件先删。
- `tools/WATCH-APOLLO.sh` 直接监听 C6 USB-Serial/JTAG。图片模式在终端显示帧率、落盘速率和数字距离网格，首次收到完整图片后清理旧 PNG，随后保存 432×336 深度图到 `apollo-camera/tools/images/vl53l9_*.png`。视频模式仅在点击「保存并关闭」时写入最终 MP4。点击 × 或按 Ctrl+C 丢弃本次录像，历史 MP4 保留。详见[自动识别与录像](../../changan-mesh-system/docs/image-upload.md#自动识别与录像)。
- `tools/dpt_decode.py`：离线校验、解析 DIAG、导出 PNG/PGM/RAW。
- `FLASH-APOLLO.sh`：`--sign-only` 编译签名；`--no-build` 烧录（BOOT1=1 烧录后 BOOT0=0/BOOT1=0 断电重上电）。

### 2.4 关键文件

| 位置 | 作用 |
|---|---|
| `apollo-camera/Components/tof/Src/tof.c:59` | `TOF_USE_I2C_READBACK` 开关、I²C 回读、DIAG、状态帧 |
| `apollo-camera/Appli/Core/Src/i2c.c:41` | I2C2 400 kHz Timing |
| `apollo-camera/Appli/Core/Src/i2c.c:102` | PB10/PB11 AF_OD + 内部上拉 |
| `apollo-camera/Drivers/STM32N6xx_HAL_Driver/Src/stm32n6xx_hal_dcmipp.c` | CSI/D-PHY 初始化与修复 |
| `changan-mesh-system/firmware/components/apollo_link/apollo_link.c` | SPI5 收帧、USB 串口转储、诊断帧判断 |
| `changan-mesh-system/firmware/configs/targets/esp32c6.defaults` | C6 TLS 8 KB content 等内存配置 |
| `changan-mesh-system/host/src/changan_ugv/nodes/image_sink.py` | 图片重组、落盘、PNG/latest.png、清理 |

## 3. L9 控制面与实测参数

### 3.1 I²C 提速结果

PB10/PB11 加上内部上拉后，I²C 逐档提速（L9 规格上限 400 kHz）：

| Timing | 名义速率 | `period_ms` | `get_ms` |
|---|---|---|---|
| `0x00C07781` | 400 kHz | 508 | 407 |
| `0x00C0A6A6` | 300 kHz | 627 | 519 |
| `0x10C0ECFF` | 100 kHz | 1505 | 1395 |
| `0x30C0ECFF` | 50 kHz | 2841 | 2717 |
| `0x90C0ECFF` | 20 kHz（无内部上拉时有效约 3 kHz） | 6852 | 6684 |

各档 CRC 正确、`last_error=0`；当前固定 400 kHz。

### 3.2 L9 运行态回读

- 控制面：I2C2 `READY/Err=0/recover=0`；patch 8856 B 写入/校验通过；OTP 标定、profile（AR_RANGE、LONG、AUTONOMOUS/MANUAL、30 fps、binning=2、曝光约 8 ms）正常。
- `hw_config`：CSI 分支 `OUTPUT_IF=CSI2`，I²C 分支 `OUTPUT_IF=I3C`（0x0484）；CSI 帧 100×148、VC=0、FRAME/ISL DT=0x2A、RATE=0x3B9ACA00（1 Gbps）。
- 实测：`FSM=3(streaming)`、`CMD_ERR=0`、`FRAME_COUNTER` 递增、`ERR_CODE=0`、`ERR_STATUS=0`、`POWER=0`、`SIG=1`、`EXT_CLOCK=12500000`、`VDDIO=1`、`VDDA=1`、`CUR_WH=54×42`、`PERIOD=33333`、`LDD_ERR=0`、`read_fail=0`。
- 注意：`CUR_WH=54×42` 是 binning2 后深度分辨率，CSI 帧 100×148 正确；`FRAME_READY` 在 CSI 输出模式恒为 0，不能用作 CSI 出帧判据，应看 `FRAME_COUNTER`/INTR/CSI IRQ。

### 3.3 寄存器与时钟确认

- FSBL：PLL4=PLL_ON=1600 MHz；`IC18CFGR` 当前为 PLL4/80=20 MHz（`0x304F0000`）；`IC20CFGR` 为 PLL4/64=25 MHz，MCO2/2=12.5 MHz；`DIVENR=0x000B0423` 使能 IC17/18/20。
- `PFCR.CCFR = RoundUp((F_cfg−17)×4)`；IC18=20 MHz 对应 0x0C 或 0x28 两种写法均已实测，零 HS 不由此决定。`PFCR.DLD=1` 表示外部 sensor 为 TX，不能改 0。
- 当前 CSI 静态寄存器：`CR=1`、`PCR=7`、`IER0=0x58211100`、`IER1=0x1F`、`PRCR=2`、`LMCFGR=0x43210100`、`VC0CFGR1=0x201`、`P0CFSCR=0x2A`、`P0CFCTCR=0xC`、`ERR1/2=0`、`P0DCCNTR=0`。
- 状态寄存器（`SR1`）：`0x24180000` 表示 clock lane 离开 stop（`STOPCLF=0`）、`ACTCLF=0`、`ULPNCLF=0`、data lane0 在 stop（`STOPDL0F=1`）、无 ERR/SOF/EOF、frame=0。

## 4. MIPI CSI/D-PHY 未打通（受硬件约束保留）

### 4.1 已确认现象

- L9 侧正常：`FSM=3`、约 30 fps、`CMD_ERR=0`、`ERR_CODE/STATUS=0`、`OUT=0(csi2)`、`CSI=100×148`、`VC=0`、`DT=0x2A`、`RATE=1 Gbps`、`EXT_CLOCK=12500000`、`CSI2_ISL=0x2A2A`、`LDD_ERR=0`。
- MCU 侧：CSI `SR1=0x24180000`，`ACTCLF/ACTDL0F/SYNCDL0F=0`，`ERR1/2=0`，`P0DCCNTR=0`，frame=0；无 IRQ/SOF/EOF。
- 1 s 高速采样：`SR1_or=0x74180000`、`state_chg=4687`，clock lane 起流后约 27 ms 离开 stop 并保持；data lane `STOPDL0F` 约 2343 次/秒（约 78 次/帧，符合 CSI 行包节奏）；`ACTCLF/ACTDL0F/SYNCDL0F` 精确为 0。
- 判读：L9 按帧发 CSI 包且 LP 通路（L9→U14→L2→MCU PHY）到达 MCU；接收 PHY 从未进入 HS active/CDR lock，故障域为 MCU D-PHY HS 接收/CDR 与物理 lane/PHY 适配。

### 4.2 已排除

- L9 控制面、patch/profile/hw_config、INTR、LP 通路多次实测一致；`SR1` bit30=0 指向 RX 判为 ULPS 类状态，但不能单独证明物理 P/N 反接。
- 软件单变量排除：CCFR 0x0C/0x28、IC18 20/40 MHz、PHY 0xE2/0xE3、PTCR1 整字写、PEN 顺序、MspInit reset/sleep、APB5EN、降速 1G/500M/250M、autonomous/manual 触发、每帧 stop/ReinitCSI/start。
- 主板符号级与 L2 ECMF4-40A100N10 数据手册确认 J4→U14→L2→MCU 无 P/N 交叉；`PFCR.DLD=1` 正确；PHY test-interface 读回恒 0（成功配置也常如此），无写入成功的正证据但也不能单独判失败。
- 子板 `J4 pin9/11/15/17 → VL53L9CX A5/A6/A8/A9` 的原理图/PCB 映射缺失，是唯一未核对的物理位置，目前未改硬件。

### 4.3 剩余纯软件候选（未来需要时）

- AP_CLK 源 MCO2 vs TIM3 单变量 A/B（当前 TIM3 12.5 MHz 已由 L9 `EXT_CLOCK` 与 30 fps 交叉佐证）。
- `tof_init()` 从 `main()` 调度器前移至 FreeRTOS 任务；与 Apollo_base 成功 manual 路径对齐。
- HAL/流程回退：PTCR1 写法（整字 vs SET_BIT）、去掉每帧 `DCMIPP_ReinitCSI()`/`board_csi_capture_arm()`、先 `vl53l9_start()` 后起 pipe、Pitch=100/CONTINUOUS。
- 状态帧扩展 GPIO/GPIOC/TIM3/RCC/RIF 寄存器；补齐 RIF 完整性核对（Apollo_base `SystemIsolation_Config` / Siana `bsp_config_risaf`）。
- 参考结论：Linux `stm32-csi.c`、Siana STL9（同 HAL 两次 0xE3、IC18=40 MHz）与 Apollo_base manual 成功路径（`stop_active → board_csi_select → DCMIPP_ReinitCSI → start/restart → trigger`，约 28 ms/周期）均表明 HAL 可用；当前本板差异主要剩 MCO2/TIM3、初始化时机与 RIF/状态可观测性。
- 硬件参考：若未来允许改线，仅两对差分线各 2 种极性组合，先单独交换 clock pair（J4 pin15↔17），再交换 data pair；每次改线前后完整断电，仅观察 `SR1/ERR1/ERR2/P0DCC/evt_or/frame`。当前不执行。

## 5. 硬件与接线

- **J4 pinout（已逐线复核）**：电源 pin3=+1V2、pin6=+1V8、pin14/16/18/20/22=DC3V3；地 pin1/4/7/13/19/24/25/29/30；控制 pin5=XSHUT_1V8、pin8=SYNC_IN_1V8、pin10=INTR_1V8、pin12=AP_CLK_1V8、pin26=SCL_1V8、pin28=SDA_1V8；MIPI pin9=DATA2P、pin11=DATA2N、pin15=CLK_P、pin17=CLK_N；pin2/21/23/27=NC。
- **MCU/L2/U14**：U14 TS5MP646 Port B 接 L9，PF13(CSI_SEL) 拉高选 Port B，OE 由 R55 10k 下拉使能；L2 ECMF4-40A100N10 为直通配对（pin1↔10=D1+、2↔9=D1−、4↔7=D2+、5↔6=D2−）；MCU P5/R5/P6/R6=CSI_CKN/CKP/D0N/D0P；CSI_REXT 为 R10=200 Ω 到地。
- **VL53L9CX 芯片引脚**：A5=DATA_P、A6=DATA_N、A8=CLK_P、A9=CLK_N、E6/E7=AVDD、B1=VBAT_LDD、D1=VBAT_RX、B12=XSHUT、D12=SYNC_IN、E11=AP_CLK、A11=SCL、A12=SDA、A10=INTR。
- **型号/评估板**：本项目为 VL53L9CX（dToF 3D LiDAR）；ST 官方 STEVAL-VL53L9 为 22-pin FFC，与当前 J4 30-pin DF17 不是同一接口；Siana STL9 是第三方 30-pin J200 模块，仅作参考。
- XSHUT/INTR/SYNC 经 U13 电平转换；AP_CLK 由 MCU PC9 输出 12.5 MHz（FSBL MCO2 或 Appli TIM3 PWM）。

## 6. 验证流程

1. Apollo 编译签名：`cd /home/kkcjy/workstation/Chang-An/apollo-camera && ./tools/FLASH-APOLLO.sh VL5359 --sign-only`。
2. 烧录：BOOT1=1 → `./tools/FLASH-APOLLO.sh VL5359 --no-build` → BOOT0=0/BOOT1=0 → 断电重上电。
3. 观察：`cd /home/kkcjy/workstation/Chang-An/changan-mesh-system && ./tools/WATCH-APOLLO.sh --no-ascii --no-clear`；首次出现状态帧前需等 patch 写入完成（慢速 I²C 可能数十秒），真实帧约 0.5 s/帧并写入 `apollo-camera/tools/images`。WATCH 未运行时该目录不会更新，正常主机落盘看 `runtime/ugv-root/received/micro-001/latest.png`。
4. 离线解码：`python3 changan-mesh-system/tools/dpt_decode.py <file.dpt>`，可加 `--png/--pgm/--raw`；WATCH 自测 `bash tools/WATCH-APOLLO.sh --selftest`。
5. Host 全量测试：激活 ESP-IDF 6.1 后 `NO_PROXY=127.0.0.1,localhost uv run --locked python tools/run_tests.py`（255 tests OK）。

## 7. 约束与注意

- 当前不允许修改硬件，无示波器/逻辑分析仪/万用表；MIPI 物理测量、换件或极性交换均暂不执行。
- 未经明确要求不自行编译/烧录 C6 或 S31，不主动 `git add`/commit；保留已注册身份/密钥/证书，不覆盖 secrets，不擦除 NVS。
- 不主动重启生产服务；本地主机栈当前由 `tools/START-JETSON.sh` 运行，不要重复启动。
- 读取 C6 串口时避免默认 DTR/RTS 打开导致复位；诊断可用 WATCH 或 `port=None; dtr=rts=False` 方式，优先通过主机 `latest.png` 与 `runtime/ugv-root/received/micro-001/` 判断链路。
- 每轮修改/验证后同步更新本文件；接口字段以 `image_upload.h`/`image_sink.py` 为准。
