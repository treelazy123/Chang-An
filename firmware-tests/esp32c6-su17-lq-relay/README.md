# 微型无人机经 SU17 和原装 LQ 回传数据

第一版只传合成计数值，用两块 ESP32-C6 验证短距 Wi-Fi、USB 和原装 LQ 三段。地面可以用接入 LQ 的 Jetson 或 Windows 电脑。本工程独立于原图传和 Mesh 固件，烧录测试程序会替换目标 C6 的应用。请用两块测试板，保留正在执行其他任务的板卡。

## 角色、节点与广播名

沿用 [ChangAn 的角色和节点命名](../../changan-mesh-system/docs/firmware.md)，每块板同时标注角色 `role` 和节点编号 `node_id`。

| 设备 | role | 默认 node_id | 本次链路中的工作 |
|---|---|---|---|
| 微型无人机 C6 | `micro_uav` | `micro-001` | STA，产生测试数据 |
| 普通无人机 C6 | `uav` | `uav-001` | SoftAP，接收后经 USB 交给 SU17 |
| 地面 Jetson | `ugv_root` | `ugv-root` | 主工程的根主机。这里仅在地面运行接收脚本，也可用 Windows 代测 |

默认热点是 `ChangAn-UAV-001`，由普通无人机的节点 ID 生成。微型机只连接该热点。台架的 WPA2 密码与 Mesh 独立，同时运行同名主网节点时请选用另一组空闲编号，避免连接同名热点。原测试版使用随机热点名，升级时要给两块 C6 同步更新本工程固件。

[tools/lab.py](tools/lab.py) 在仓库内默认只读 [config/nodes.json](../../changan-mesh-system/config/nodes.json)，校验角色、启用状态与所属根节点。也可用 `--inventory` 指定 schema 2 文件。单独复制工程且找不到清单时，仅检查编号格式。台架报文支持 `uav-NNN` 和 `micro-NNN` 三位数字编号。测试程序不登记身份，不加载主网证书，不改变 Mesh 层级、AP 子网配置或路由。

## 拓扑与接口

```text
微型机                   普通无人机 SU17                           地面
micro-001 (STA) ─ Wi-Fi ▶ uav-001 (SoftAP) ─ USB-C ──▶ Linux .88
  10 Hz     UDP 15600    另发 1 Hz 心跳    原生 CDC        │
                                                        │ UDP 15610
云台 .99 ──────────────────── 原有 RTSP ─────────────────┤
                                                        ▼
                                              原装 LQ 空端 ～～ LQ 地端 ──▶ Jetson / PC
                                                                           ├─ link.py
                                                                           └─ 原有地面站
```

- `micro-001` 只需供电，每 100 ms 产生一个 0～999 循环计数值。使用 DHCP 网关地址向 `uav-001` 发送。`uav-001` 提供独立 WPA2 热点，默认 192.168.4.1、单客户端、20 MHz，默认信道 6。
- `uav-001` 的原生 USB Serial/JTAG Type-C 口通过数据线接 SU17 的 USB 主机口。Linux 用 `/dev/serial/by-id/` 选择这块板，脚本检查 VID:PID 为 `303a:1001`。[乐鑫 USB Serial/JTAG 说明](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32c6/api-guides/usb-serial-jtag-console.html)介绍了这个接口。原 S31 的 3 Mbaud UART 参数在这里不适用。
- SU17 在应用层校验、计数，再单播给地面网卡。两个网段互相独立，无需启用 Linux IP 转发、NAT、ASDK、ROS 或更改默认路由。无需 S31。原地面站、飞控与 `rtsp://192.168.1.99:1234/test.sdp` 保留。图中两路业务共享 LQ，云台原流无需经过新 Python 进程。
- 本次实测 SU17 使用 `192.168.1.88`，地面电脑使用 `192.168.1.123`，接收 UDP 15610。更换地面主机或网卡后先确认实际 IP。可访问两个 IP 仍需单独验证机载端主动发出的 UDP。
- [阿木 LQ 产品资料](https://www.amovlab.com/news/detail?id=317)列有 2.4 GHz 设备。先核对实机的 LQ 型号、信道与带宽。如果也在 2.4 GHz，优先固定 C6 为与 LQ 频谱分离的 20 MHz 信道。举例，LQ 固定在信道 1、带宽 20 MHz 时可试 C6 信道 11。按实际允许的信道选取。两副天线在机身上尽量分开，保持 LQ 原配置，以原云台流开关做对照。

## 1. 先测 LQ，无需 C6

地面端和 SU17 各放一份 [link.py](link.py)，仅依赖 Python 3.8+ 标准库。地面程序独立运行，无需 Prometheus 解析测试报文。第一步可直接用当前能访问 .88 的 Windows 电脑。

**Windows 地面端** 在 PowerShell 中找出能访问 SU17 的网卡和源地址，记录 `SourceAddress`。如果用 Jetson 收包，在 Jetson 执行 `ip route get 192.168.1.88`，记录 `src`，把脚本复制到 Jetson 并用 `python3 link.py ground` 启动。

```powershell
Set-Location 'D:\Chang-An\firmware-tests\esp32c6-su17-lq-relay'
Test-NetConnection 192.168.1.88 -InformationLevel Detailed
scp .\link.py amov@192.168.1.88:~/link.py
python .\link.py ground
```

保持接收窗口运行。默认监听 UDP 15610，仅处理来自 192.168.1.88 的数据。多网卡时可加 `--bind 地面实际IP`。如需配置防火墙，范围限于 LQ 网卡、来源 192.168.1.88 和 UDP 15610。

**SU17 端** 将下方地址换成实际地面 `SourceAddress` 或 Jetson 的 `src`。先确认路由显示预期网卡和源地址。

```bash
GROUND=192.168.1.123
ip route get "$GROUND"
python3 ~/link.py probe --bind 192.168.1.88 --to "$GROUND" --count 100
```

- 约 11 秒后看 SU17 的 `sent / echo / unanswered / RTT_p95_ms` 和地面 `probe_rx / probe_gap`。100 发、100 收、100 回是短测理想结果。RTT 仅指 SU17 应用到地面应用的往返时间。
- 地面显示 `LQ_PROBE` 表示收到测试请求。测试结束未接入 C6 时显示 `NO_RELAY` 是正常的。若 `probe_rx` 增长但 `echo` 少，先查回程和超时。地面完全收不到，优先查目的 IP、.88 出口、主机防火墙与 LQ 透传策略。
- 工具只回显固定格式的探测请求，数据模式不发送控制命令。来源过滤和 CRC 只用于台架筛选与误码检测，真实业务需补充端到端身份认证和数据保护。

## 2. 烧录两块 C6

在 ESP-IDF 6.1 PowerShell 中进入本目录，确认这是两块 ESP32-C6，关闭可能自动占用串口的地面站或终端。交换板子后，使用下表对应关系。端口号可能改变，每次烧录前按 USB 序列号核对。已烧录好的两块板日常运行时无需重复烧录。

| 节点 | USB 序列号 | 本次烧录口 | 运行时连接 |
|---|---|---|---|
| `micro-001` | `90:DA:72:15:FA:8C` | COM5 | 供电即可，电脑可读取 USB 文本诊断 |
| `uav-001` | `AC:EB:E6:D9:D5:5C` | COM10 | 接 SU17，USB 传输二进制记录 |

```powershell
Set-Location 'D:\Chang-An\firmware-tests\esp32c6-su17-lq-relay'
python -m serial.tools.list_ports -v
python tools/lab.py --dry-run
python tools/lab.py build
python tools/lab.py --role micro_uav --node-id micro-001 --port COM5 flash
python tools/lab.py --role uav --node-id uav-001 --port COM10 flash
```

默认同时构建两块板，输出在 `build/lq_udp/nodes/<node_id>/`。初次构建在 `.local` 生成独立热点密码，升级后复用原密码。不要外发该目录或固件。调整信道可使用 `python tools/lab.py --role uav --node-id uav-001 --channel 11 --port COM10 flash`。旧入口 `pair.py flash micro` 和 `pair.py flash relay` 仍支持原串口参数，分别映射到 `micro_uav` 和 `uav`。旧目录 `build/micro` 和 `build/relay` 中的产物不再更新。

第二组节点示例。先用 `--dry-run` 查看双方的 `ssid` 是否一致，确认后再指定串口烧录。当前每个热点接入一台 STA。

```powershell
python tools/lab.py --role uav --node-id uav-002 --dry-run build
python tools/lab.py --role micro_uav --node-id micro-002 --parent-id uav-002 --dry-run build
```

## 3. 先查 USB，再查完整回传

停止占用同一 USB 口的旧 `send.py`、串口终端。只接 `uav-001`，执行以下命令。如果有多块 Espressif USB 设备，请按板上实际序列号选定。

```bash
ls -l /dev/serial/by-id/*Espressif*
# 本次接 SU17 的是尾号 5C 的 uav-001
DEV=/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_AC:EB:E6:D9:D5:5C-if00
python3 ~/link.py bridge --device "$DEV"
```

- 只接 `uav-001`，约 1 秒后应显示 `NO_MICRO_DATA sta=down` 和实际信道。若一直 `NO_RELAY`，检查 `uav-001` 角色、USB 口、权限和设备占用。插拔后重新确认设备并重启 bridge。
- 给 `micro-001` 上电，预期变为 `LIVE sta=up`，`micro_rx` 每秒增加约 10，`value` 循环变化。先确认 `usb_gap`、`usb_skip_B` 没有持续增加。
- 按 Ctrl+C 结束本地检查。确认地面 `ground` 仍在运行，在同一个 SU17 终端打开完整转发。

```bash
GROUND=192.168.1.123
python3 ~/link.py bridge --device "$DEV" --bind 192.168.1.88 --to "$GROUND"
```

地面应出现 `LIVE` 和 `micro_uav=micro-001 uav=uav-001`，`micro_rx` 每秒约增加 10，`lq_rx` 每秒约增加 11，后者包含中继状态。`micro-001` 断电时 `uav-001` 继续报心跳，约 2 秒后显示 `NO_MICRO_DATA`。`uav-001`、桥接进程或 LQ 中断，地面约 3 秒后显示 `NO_RELAY`，需对照 SU17 本地输出定位。`micro-001` 重新上电后自动重新关联，启动标识更新。

## 4. 如何定位丢包

### SU17 收到心跳，但显示 NO_MICRO_DATA

诊断版 `micro-001` 上电后通过原生 USB 输出启动信息和每秒一行的状态。插到 Windows 电脑时可在安装了 pyserial 的 PowerShell 里查看，按 Ctrl+] 退出。USB 输出使用非阻塞写入，独立供电时仍按 10 Hz 发包。

```powershell
python -m serial.tools.miniterm --dtr 0 --rts 0 COM5 115200
```

- `sta=down` 表示还未关联，查看 `attempts`、`disconnects` 和 `last_reason`。后者是最近一次断开的原因码。`connect=ESP_OK` 只表示驱动接受了连接请求。
- `sta=dhcp` 表示已关联，等待 IPv4 地址和网关。`sta=up` 时查看 `ch`、`rssi`、`ip` 和 `gw`，只有已关联时 RSSI 才有意义。
- `tx_ok` 统计本机成功提交给 UDP 的次数。`tx_drop` 统计首次获取 IP 后未能提交的次数。实际到达量请对照 SU17 的 `ap_ok` 与地面的 `micro_rx`。重新上电后，源计数会从头开始。
- 出现 `init_failed` 时记录失败的步骤和错误名。若烧录校验成功但 USB 长时间没有任何状态且 SU17 仍显示 `sta=down`，检查串口是否被占用，再松开 BOOT，将微型机 C6 单独完全断电 5 秒后重新供电。
- `usb_drop` 是中继板本次上电以来的累计值。SU17 未打开串口时，板上队列可能写满。打开串口、积压数据排空后，观察此值是否仍在增长。

### SU17 持续显示 NO_RELAY

先单独运行 `python3 ~/link.py bridge --device "$DEV"`。启动第一行可能早于首个心跳，观察约 5 秒。`uav-001` 即使没有关联微型机也会每秒发送一条心跳。SU17 本地没有收到有效数据时，先检查 USB 和接收板固件，修改地面 IP 不会触发 USB 心跳。

| SU17 本地字段 | 含义及检查 |
|---|---|
| `usb_state=NO_BYTES` | 脚本启动后还没有读到字节。核对 by-id 序列号、烧录角色及串口占用。 |
| `usb_state=STARTUP_ONLY` | 只在打开串口时读到了积压数据，之后没有新字节。启动快照单独计入 `usb_start_B`，检查下载提示，不转发。 |
| `usb_state=ROM_DOWNLOAD` | 读到了下载等待提示。松开 BOOT，短按 EN，等 USB 重新枚举后重新运行。 |
| `usb_state=NO_VALID_FRAME` | 读到字节但尚未得到有效 RHB1 或 RLY1，检查固件和串口输出。 |
| `usb_state=STALLED` | 曾有有效记录，最近 3 秒没有新记录。 |
| `usb_state=OK` | 近期收到有效记录。`usb_rx_B` 和 `usb_hb` 为启动快照之后累计读取的字节数和有效心跳条数。 |

### 各段计数

| 在哪里看 | 指标 | 含义 |
|---|---|---|
| SU17 | `sta / ch / ap_ok / ap_bad` | `uav-001` 的关联状态、信道、UDP 合法和无效报文累计数 |
| SU17 | `src_drop` | `micro-001` 已知的离线或本地发送失败累计值，随下一条成功数据带回 |
| SU17 | `usb_drop / usb_gap / usb_skip_B` | `uav-001` 写 USB 队列失败、到达 SU17 的 USB 记录序号缺口、重同步跳过字节 |
| SU17 | `micro_gap` | `micro-001` 到 SU17 的源序号缺口。USB 统计稳定且 `micro-001` 没有本地失败时，优先查第一跳 |
| SU17 | `lq_tx / send_fail` | 机载端尝试发送次数和本机套接字发送失败次数 |
| 地面 | `lq_gap / lq_late / lq_dup / bad` | 从 SU17 开始独立编号的丢失、乱序、重复及无效包。包含机载发送失败的影响 |
| 地面 | `micro_rx / micro_gap` | 来自 `micro-001` 的有效唯一数据量和整条链路的源序号缺口 |

地面看到的 USB 序号也受 LQ 丢包影响。定位 USB 请看 SU17 本机。各层计数不能相加。每个启动会话内，缺口率取 `gap / (rx + gap)`。仅统计首尾已见序号之间的缺口，晚到包可在 4096 个序号内补回。完全断流另看超时和恢复时间。不同轮次应重新启动地面和 SU17 脚本以独立记录。

## 5. 数据格式与验收建议

所有整数字段为网络大端，各层 CRC32 覆盖本层末尾校验字段之前的字节。测试报文独立于旧视频协议。

| 路段 | 长度 | 主要字段 |
|---|---:|---|
| `micro-001` → `uav-001` | 32 B | `MCR1`、节点号、计数值、启动 ID、序号、启动后毫秒数、源端丢弃、CRC32 |
| `uav-001` → SU17 | 52 B | `RLY1`、`uav-001` 启动 ID、USB 序号、写入失败数、原包、CRC32。每秒另有同长度 `RHB1` 状态，其末尾 12 个载荷字节存储普通无人机 ID，旧帧该区域为空时显示 `uav=-` |
| SU17 → 地面 | 68 B | `GND1`、进程会话 ID、LQ 序号、完整 USB 记录、CRC32 |
| LQ 单段探测 | 24 B | `LQT1 / LQA1`、会话 ID、序号、SU17 单调时钟纳秒数、CRC32 |

10 Hz 下，第一跳应用负载 320 B/s，USB 约 572 B/s，第二跳 UDP 有效载荷约 748 B/s，不含传输层和无线开销。按最新状态发送，不补发过期数据。节点启动后毫秒数不能直接与地面时间相减。

建议台架先做两组各 10 分钟，一组关闭原云台预览，另一组开启原云台预览，保持相同位置、天线、信道和速率。记录每组实际包数、缺口率、USB 错误、最长断流和重连耗时。单独测试 `micro-001` 断电恢复和桥接程序重启。可先把正常条件下源缺口率低于 1%、USB 无持续丢弃、原地面站无新增中断作为联调目标，具体按实测调整。

小包通过只能说明可达和低负载稳定。若后续接 H.264，先使用带序号的可调速模拟负载，逐级压测到目标视频码率及关键帧突发，比较双无线共机干扰、`uav-001` 向 SU17 的 USB 持续净吞吐，以及原云台播放时的 LQ 剩余带宽。视频应另开端口和限长队列，保留状态通道优先级。确认容量后再决定码率和分段 FEC。

## 本地自检

`python -m unittest -v` 测试角色与编号匹配、命令兼容、USB 拆包、CRC、重同步、计数、模拟桥接和 IPv4 回环。无需接板。硬件链路表现请以第 1～5 节实机测试为准。
