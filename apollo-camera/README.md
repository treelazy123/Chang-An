# apollo-camera — Apollo (STM32N6) 采集端

`apollo-camera` 是 L9 → Apollo → C6 深度图传输链路的 **Apollo 采集端**，代码取自
`apollo-power-deck`（一份已验证的深度图项目）的 `firmware/apollo`。

```text
VL53L9 (L9, ToF) --I²C 回读 (当前生效)-->  Apollo (STM32N657)  --SPI master-->  C6 (ESP32-C6)  --mesh/Wi-Fi--> 上位机/根节点
VL53L9 (L9, ToF) --MIPI CSI (零 HS 待排查)--> Apollo (STM32N657)
```

- **Apollo（本目录）**：当前通过 L9 控制接口 I²C 读回深度帧（`OUTPUT_IF=I3C`，400kHz 约 2 fps），
  重排为 100×149 DPT 载荷并封装成 DPT 帧，作为 SPI 主机发给 C6；MIPI CSI/DCMIPP 路径代码保留
  （`TOF_USE_I2C_READBACK=0` 可切回），仍受 D-PHY 零 HS 阻塞。
- **C6 端**：已融合进 mesh 固件，位于
  [`changan-mesh-system/firmware/components/apollo_link/`](../changan-mesh-system/firmware/components/apollo_link/)，
  作为 SPI 从机接收整帧，再把帧直接入队到 micro_uav 的图片上传路径
  （`mesh/v1/nodes/<id>/image` → 根 USB 隧道 → Jetson），不再经原案例的 Wi-Fi/UDP 回传。
- **链路状态、已确认事实、实验排除与验证流程**：见
  [`docs/l9-apollo-c6-link-status.md`](docs/l9-apollo-c6-link-status.md)（2026-12-21 合并原根目录
  `confirmed.md` 与 `problem.md`）。

## 目录

```text
FSBL/           # 第一阶段引导 (BootROM 拷进 SRAM2, 负责外部 NOR 与启动链)
Appli/          # 第二阶段应用 (采集 + SPI 发送, NOR 原地 XIP)
Components/
  tof/          # VL53L9 初始化、CSI 采集、缓冲复制、帧序号与时间
  spi_link/     # frame_stream(组织载荷) + dpt_codec(帧头/CRC) + spi_link(SPI 主机/CS/互斥)
Drivers/
  vl53l9/       # VL53L9 传感器驱动
  vl53l9-port/  # 传感器端口适配
  vl53l9-transform/  # 距离变换库
  board/        # 板级引脚与 SPI 速率上限检查
  STM32N6xx_HAL_Driver/ CMSIS/
Middlewares/    # FreeRTOS、CMSIS-RTOS、STM32_ExtMem_Manager
Secure_nsclib/  # 安全非安全库 (CMSE)
scripts/
  sync-build-hook.py  # 补齐 CDT 未识别的共享源文件, 编译前先跑
tools/
  FLASH-APOLLO.sh    # FSBL + Appli 一键签名烧录 (CLI, 读本目录 .env)
  flash_appli_gui.py # 原版 GUI 一键签名/烧录 (tkinter, 读本目录 .env)
  .env.example       # 烧录工具路径模板 (复制为 .env 后填本机路径, 不入库)
  loaders/           # 外部 Flash 加载器 STM32N6_MT25QU02_4S4S4S.stldr
  assets/            # GUI 图标
docs/            # SPI 帧流服务设计、VD55G1 移植研究、L9→Apollo→C6 链路状态与问题汇总
```

## 编译
脚本首个参数必须选 `VL5359`（L9，实际型号 `VL53L9`，也接受全称）或 `VD55G1`。漏填会显示用法并退出。

`./tools/FLASH-APOLLO.sh VD55G1 --image --build-only` 可编译 VD55G1 固件。此配置使用 Pipe1 采集 804×704 Y8，按 18 行分片，经 SPI 和 C6 USB 发送给 WATCH-APOLLO.sh。
省略模式参数等同于 `--image`。两个传感器都支持 `--image` 和 `--video`，两种模式互斥。默认同时编译 Appli 和 FSBL。
各模式共用 Debug 目录。`--no-build` 会核对 Appli ELF 中的型号和模式，旧版无标记固件需重新编译。
运行 `../changan-mesh-system/tools/WATCH-APOLLO.sh` 自动识别四种模式，视频默认弹窗，图片加 `--preview` 打开窗口。图片和录像分别保存在 `tools/images/` 和 `tools/videos/`，WATCH 指定的模式必须与固件匹配，否则报警退出。收到首个匹配的完整帧后才清理对应目录的旧 PNG 或旧 MP4。关闭视频窗口或停止 WATCH 会同时退出并保存本次录像。录像需要 FFmpeg 和 libx264rgb。详见[自动识别与录像](../changan-mesh-system/docs/image-upload.md#自动识别与录像)。

直接使用 CubeIDE 时，视频模式还需定义 `APOLLO_VIDEO=1`。给 Appli 定义 `APOLLO_SENSOR=APOLLO_SENSOR_VL53L9` 或 `APOLLO_SENSOR=APOLLO_SENSOR_VD55G1`。

`tools/FLASH-APOLLO.sh` 会先调用 CubeIDE headless build 自动编译 FSBL 与 Appli（无需手动打开
CubeIDE）。它分别导入 `Appli/`、`FSBL/` 两个子工程并 `cleanBuild Debug`，编译用 ST 官方
`gnu-tools-for-stm32` **14.3.1** 工具链（PATH 里的 10.3.1 不支持 `-fcyclomatic-complexity`）。
编译前会先跑 `scripts/sync-build-hook.py` 补齐 CDT 可能漏识别的共享源文件。

构建产物（不入库）在：

```text
FSBL/Debug/Apollo_base_FSBL.elf      # 用 AXISRAM2_fsbl.ld 链接, Reset≈0x3418xxxx
Appli/Debug/Apollo_base_Appli.elf    # 用 ROMxspi2.ld 链接, Reset≈0x70100401
```

headless build 启动器按 `环境变量 CUBEIDE` → `stm32cubeidec` → 常见安装目录自动探测，也可用
`--cubeide <path>` 显式指定。

## 烧录

签名与烧录工具全部在仓库内，不依赖仓库外目录。首次使用把 `tools/.env.example` 复制为
`tools/.env` 并填本机路径（`.env` 不入库）。`tools/FLASH-APOLLO.sh` 与
`tools/flash_appli_gui.py` 均已自包含。

```sh
./tools/FLASH-APOLLO.sh VL53L9 --image       # L9 深度图
./tools/FLASH-APOLLO.sh VL53L9 --video       # L9 伪彩深度视频
./tools/FLASH-APOLLO.sh VD55G1 --image       # 全分辨率灰度图
./tools/FLASH-APOLLO.sh VD55G1 --video       # 快速预览
./tools/FLASH-APOLLO.sh VD55G1 --video --h264  # 400×352 VENC 硬编码试验，使用新版 WATCH
./tools/FLASH-APOLLO.sh VL5359 --build-only   # 只编译出 .elf, 不签名不烧录
./tools/FLASH-APOLLO.sh VL5359 --sign-only    # 编译 + 签名, 不碰硬件
./tools/FLASH-APOLLO.sh VL5359 --no-build     # 跳过编译, 直接用已有 .elf 签名烧录

# 或用 GUI (仅标准库 tkinter, 无第三方依赖):
python3 tools/flash_appli_gui.py
```

流程：`编译 → elf → objcopy → 签名(0x400 头) → 擦 sector → 写 NOR → 校验`。
FSBL 写 `0x70000000`，Appli 写 `0x70100000`；Appli 擦除不会触碰 NOR 头部 64KB 的 FSBL 区。
烧完断电重上电，启动链为 BootROM → FSBL(SRAM2) → Appli(XIP@NOR 0x70100400)。

工具路径优先级：命令行参数 > 环境变量 > `tools/.env` > 默认目录自动探测。

## Apollo ↔ C6 SPI

| Apollo | C6 (mesh apollo_link) | 用途 |
| --- | --- | --- |
| PF15 | GPIO6 | SPI5 SCK |
| PF11 | GPIO7 | SPI5 MOSI |
| PA3  | GPIO4 | 软件 CS，低有效 |
| GND  | GND  | 共地 |

MISO 暂不连接。SPI 为 Mode 0、8 位、MSB First、软件 NSS，Apollo 阻塞式 HAL 发送，
分频 16，SCK 上限 6.25 MHz。C6 侧引脚/速率见
`changan-mesh-system/firmware/components/apollo_link/include/apollo_link.h`。

## DPT 帧（format 3）

每帧载荷 14900 字节，DPT 含帧头 + CRC 共 14918 字节，SPI 线上补齐为 14920 字节。
多字节整数字段小端，每次 CS 拉低覆盖整帧。

| 偏移 | 长度 | 内容 |
| --- | --- | --- |
| 0 | 1 | magic `0x01` |
| 1 | 1 | format `3` |
| 2 | 4 | sequence（传感器帧计数） |
| 6 | 4 | camera_ms（HAL 毫秒） |
| 10 | 4 | payload_len = 14900 |
| 14 | 14900 | 原始 CSI 载荷（I²C 回读模式下由 14742B 紧凑数据 + 58B 行填充 + 100B metadata 重排而成；padding 含 DIAG 阶段耗时块） |
| 14914 | 4 | CRC32/ISO-HDLC（覆盖前 14914 字节） |
| 14918 | 2 | SPI 传输专用零填充 |

三个实现对应：Apollo `Components/spi_link/Src/dpt_codec.c`、C6
`changan-mesh-system/firmware/components/apollo_link/apollo_link.c`、上位机
`depth_protocol.py`。改协议需三端同步。
