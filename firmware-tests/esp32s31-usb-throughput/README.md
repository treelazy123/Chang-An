# ESP32-S31 USB 吞吐测试

这个独立 ESP-IDF 工程测量 Korvo-1 的 USB-OTG CDC-ACM 吞吐。默认每个方向发送 64 MiB，接收端逐块校验，输出 MiB/s 和 Mb/s。测试使用 16 KiB 块，包含 USB 驱动和主机脚本的开销，测试路径里没有 Mesh、MQTT 或磁盘读写。

以下每组命令均从 Chang-An 仓库根目录开始。

## 构建和烧录

先退出占用 USB 数据口的 `ugv-serial-bridge`。打开 Espressif Installation Manager 提供的 **ESP-IDF v6.1 PowerShell**。用板上的 **USB-C UART** 烧录。`COM13` 是本机曾识别到的 UART 口号，以设备管理器为准。

```powershell
Set-Location '.\firmware-tests\esp32s31-usb-throughput'
idf.py --preview build
idf.py --preview -p COM13 flash
```

烧录会覆盖当前网关应用。项目使用与 S31 网关相同的 16 MiB Flash 和分区布局。使用 `flash`，保留已有 NVS。

## 测速

让板子正常启动，将板上的 **USB-A OTG** 口连到电脑。测速固件使用单独的 USB 设备序列号，Windows 可能分配新的 COM 号。在设备管理器确认后替换下面的 `COM15`。复用主工程已锁定的 `pyserial` 依赖。

```powershell
Set-Location '.\changan-mesh-system'
uv run --locked python ..\firmware-tests\esp32s31-usb-throughput\measure.py --port COM15
```

加 `--mib 8` 可快速试跑。加 `--direction download` 或 `--direction upload` 可单测一个方向。下载时电脑每次请求 512 KiB，将应答、数据和结束记录一次读完。如果结束记录完整但数据校验失败，脚本会重试该批次，最多再试两次。下载吞吐使用主机总耗时，包含握手和重试。上传用板端接收和校验耗时。若中途拔线或取消，按板上的 RST 再重试。

## 恢复网关固件

在已激活 ESP-IDF 的 PowerShell 里，仍使用 UART 烧录口。

```powershell
Set-Location '.\changan-mesh-system'
uv run --locked python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 --port COM13 flash
```
