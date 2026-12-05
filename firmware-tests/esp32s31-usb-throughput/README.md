# ESP32-S31 与 Jetson USB 吞吐测试

这个独立 ESP-IDF 工程测量 Korvo-1 与 Jetson 之间的 USB-OTG CDC-ACM 吞吐。默认每个方向持续至少 30 秒，每轮传输并校验 64 MiB。测试使用 16 KiB 数据块，包含 USB 驱动和 Jetson 端脚本的开销。测试路径里没有 Mesh、MQTT 或磁盘读写。

以下每组命令均从 Chang-An 仓库根目录开始。

## 构建和烧录

先停止占用 USB 数据口的 `changan-bridge.service` 或手动运行的 `ugv-serial-bridge`。在 Jetson 上加载 ESP-IDF v6.1 的 `export.sh`，用板上的 **USB-C UART** 烧录。示例使用 `/dev/ttyUSB0`，以实际 UART 设备为准。

```bash
cd firmware-tests/esp32s31-usb-throughput
idf.py --preview build
idf.py --preview -p /dev/ttyUSB0 flash
```

烧录会覆盖当前网关应用。项目使用与 S31 网关相同的 16 MiB Flash 和分区布局。使用 `flash`，保留已有 NVS。

## 测速

让板子正常启动，将板上的 **USB-A OTG** 口连到 Jetson。运行 `ls /dev/serial/by-id/`，确认测速固件的设备名包含 `S31-USB-TEST`。在 `changan-mesh-system` 中运行脚本，以复用已锁定的 `pyserial` 依赖。

```bash
cd changan-mesh-system
uv run --locked python ../firmware-tests/esp32s31-usb-throughput/measure.py \
  --port /dev/serial/by-id/usb-Espressif_Chang-An_S31_USB_Throughput_S31-USB-TEST-if00
```

如果串口报 `Permission denied` 且账号已加入 `dialout`，可在当前终端运行 `newgrp dialout` 后重试。

- 加 `--seconds 60` 可延长为每个方向至少 60 秒。达到设定时间后先完成当前轮次再停止。输出包括校验通过的数据总量、平均吞吐量及各轮速度范围。两个方向都按 Jetson 端实际耗时计算，包含握手和重试。
- 加 `--mib 8` 可按固定数据量快速试跑。此模式下，下载按 Jetson 端耗时计算，上传按 S31 端接收和校验耗时计算。
- 加 `--direction download` 可只测 S31 → Jetson。加 `--direction upload` 可只测 Jetson → S31。

下载时 Jetson 每次请求 512 KiB，将应答、数据和结束记录一次读完。如果结束记录完整但数据校验失败，脚本会重试该批次，最多再试两次。若中途拔线或取消，按板上的 RST 再重试。

## 恢复网关固件

在已加载 ESP-IDF 的 Jetson 终端里，仍使用 UART 烧录口。

```bash
cd changan-mesh-system
uv run --locked python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 --port /dev/ttyUSB0 flash
```
