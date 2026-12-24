# SU17 地面接收端 · ESP32-S31-Korvo-1 高速 USB

## 1. 连接方式

```text
高清云台 RTSP → SU17 → USB Serial/JTAG → C6 STA
                                         ↓ Wi-Fi UDP 5600 / 5601
                                   S31 SoftAP 192.168.4.1
                                         ↕ USB-OTG CDC-ACM
                                  电脑 SU17S31AP → 网页 8766
```

| 接口 | 用途 |
|---|---|
| USB-C UART（CP210x，本机曾为 COM13） | 烧录、供电及启动日志 |
| USB-C Power | 仅供电 |
| USB-A OTG（本机实测 COM17） | 高速图传与反向控制，固件使用设备模式 |

[乐鑫 Korvo-1 V1.1 手册](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s31/esp32-s31-korvo-1/user_guide.html)将 USB-A 标为可向外供电的 Host 口。使用已确认支持设备模式且避免 VBUS 供电冲突的连接方案，按板卡要求供电。**请勿使用普通 USB-A 双公头线连接两个供电口。** 修改固件无法改变板上供电接线。

S31 提供 2.4 GHz WPA2 热点，默认信道 6，最多一台 STA。电脑无需连接热点。已经运行三模式配对固件的 C6 和 SU17 无需更新，仅烧录 S31 并升级电脑端。首次配对或从更早的纯 FEC 版本升级时，再更新 C6 和 SU17。

## 2. 配对与编译

在这台电脑的 ESP-IDF 6.1 PowerShell 中，从工程根目录执行。普通 PowerShell 可先运行以下两行。

```powershell
Set-Location 'D:\Chang-An\firmware-tests\esp32c6-su17-usb-wifi'
powershell.exe -NoProfile -NoExit -ExecutionPolicy RemoteSigned -File "C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1"
```

在已加载 IDF 的子会话里运行以下命令。

```powershell
python .\s31\pair.py build s31
python -m serial.tools.list_ports -v
```

首次运行在 `s31/.local` 创建一组随机 SSID 和密码，之后自动复用。不要公开此目录或含凭据的固件，保留它以便以后单独更新一块板。C6 复用工程根目录下的固件代码，另建配对配置和编译目录。原电脑热点的 `sdkconfig` 和 `build` 不受影响。当前工程依赖同一仓库的 `changan-mesh-system/firmware/partitions.csv` 和 `changan-mesh-system/third_party/cherryusb`，没有运行 Mesh 协议。

如需更换信道，运行 `python .\s31\pair.py menuconfig s31`，从 **SU17 S31 access point** 选择信道，保存后重新烧录 S31。请保持两个目标的 SSID、密码和端口一致。脚本会检测配对冲突。

## 3. 逐块烧录

以下 COM 端口仅作示例。一次连接一块，确认设备后再执行相应命令。烧录会替换原有应用，包括可能已有的网关程序。使用匹配的开发板及分区布局，不执行整片擦除。若原固件依赖其他分区布局，请先保存有用数据和原固件。

1. Korvo‑1（16 MiB Flash）通过 USB‑C UART 烧录。将 COM13 改成 UART 对应的端口。
   ```powershell
   python .\s31\pair.py flash s31 -p COM13
   ```
2. C6 通过原生 USB Serial/JTAG 烧录。将 COM5 改成 C6 的端口。
   ```powershell
   python .\s31\pair.py flash c6 -p COM5
   ```

脚本会自动指定 ESP-IDF 的 `--preview`、配置文件和编译目录。不要在根目录直接用 `idf.py flash` 烧录这一对固件，那会选择旧的电脑热点配置。S31 产物在 `s31/build/su17_s31_ap.bin`，配对 C6 产物在 `s31/.local/air/su17_usb_wifi.bin`。

## 4. 运行

退出旧版监视器。在工程根目录使用装有 pyserial 的 Python，预览需要 FFmpeg。缺少 pyserial 时运行 `python -m pip install pyserial`。

```powershell
python -m serial.tools.list_ports -v
python .\pc\monitor.py --s31
```

监视器寻找 VID:PID 303A:4003、序列号 `SU17S31AP` 的数据口。若系统无法提供序列号，手动指定实际数据端口，例如 `python .\pc\monitor.py --s31 COM17`。不要填 CP210x 的烧录端口。掉线后每 2 秒尝试重连，自动模式可重新发现变化的 COM 号。

打开[实时监视器](http://127.0.0.1:8766/)和[链路历史](http://127.0.0.1:8766/history)。S31 每秒上报一次 USB 协商速度，HS 表示高速，FS 表示全速。状态由实际配置的 Bulk IN 端点最大包长判定，HS 为 512 B，FS 为 64 B。电脑打开虚拟串口时的 115200 是 CDC 线路编码参数，数据传输使用原生 USB Bulk。网页 UDP 速率表示收到的视频流量，不能用来推算 USB 峰值吞吐。

**SU17** 已在运行的发送程序可继续使用。如需恢复云台原始 H.264 分辨率和码率，停止之前的发送进程，去掉 `--uart`。例如保留 ARQ 模式可运行

```bash
ls -l /dev/serial/by-id/*Espressif*
python3 ~/su17/send.py --device /dev/ttyACM1 --mode arq
```

`--mode fec` 默认 6+2，`--mode normal` 保留序号但无应用层重传和冗余。原来的 `--uart` 仍是可选的机载 720p25 低码率转码参数，使用它时默认 FEC 6+1。电脑预览仍会缩放至宽 1280 像素。参见[在线切换与统计](../README.md#选择传输模式)。

## 5. 验收和故障定位

- 只连接 S31 时应看到 USB 状态。未出现数据口时检查 OTG 设备连接、板卡供电和驱动，关闭占用数据口的其他程序。若显示 FS，检查线材、集线器和电脑端口是否支持 USB 2.0 高速。
- C6 上电后应看到已关联、C6 地址、RSSI 和 RTT。启动 SU17 后应有视频及 SU17 RTT。两段 RTT 均含 USB 及排队处理时间。
- S31 丢弃包括主机未打开数据口时的包、队列满、排队超过 100 ms 以及 USB 提交失败。电脑 USB 跳过按重新同步时丢弃的字节累计。观察接通后计数的增量。
- 图传沿用 24 小时历史数据库 `pc/data/link-s31-5600.sqlite3`。CSV 新增 `s31_usb_speed`，旧数据留空。测试时同步观察原始和残余丢包率、C6 队列、S31 丢弃及 USB 跳过。

## 6. USB 协议

沿用[吞吐测试工程](../../esp32s31-usb-throughput/README.md)的 CherryUSB DWC2 HS 和 CDC-ACM 描述符结构。图传固件使用独立的 IN、OUT 缓冲区，电脑置 DTR 后开始上报。每次仅合并已经就绪的帧，最多 16 KiB，整包倍数的传输追加零长度包。测速工程的 DN01/UP01 握手只适用于测速固件。

S31 → 电脑使用大端 `S17U | 长度 u16 | CRC32 u32 | 类型 u8 | 来源 IPv4 | 来源端口 u16 | 原始数据`。长度与 CRC 覆盖类型起的全部内容。V 是视频端口，C 是控制端口，B 是 S31 本机状态 `S31B <关联标志> <累计丢弃> <HS或FS>`。电脑按长度与 CRC 重组，允许 USB 任意分片或一次收到多个完整帧。

电脑 → S31 按行发送三种固定格式的控制报文，前缀后跟空格，行尾为 LF。S31 从 5601 端口发给最近上报状态的 C6。C6 独立限速并转发到 SU17，探测另有本机回答。

| 前缀 | 参数（十六进制均小写） |
|---|---|
| `S17Q` | 8 位探测令牌 |
| `S17N` | 8 位会话号、8 位起始序号和 4 位缺包掩码连续拼接，最低位表示起始包 |
| `S17M` | 8 位会话号后紧跟 f、a 或 n，分别表示 FEC、ARQ、正常传输 |
