# ESP32-C6 BLE/Wi-Fi 切换对照测试

独立 ESP-IDF 6.1 工程，使用 C6 的本地 SoftAP 和 BLE GATT。两种模式开机时都启动 Wi-Fi 与 BLE。用专门的 C6 测试板烧录，烧录会替换板上的应用。

| 模式 | 流程 |
| --- | --- |
| `switch` | 电脑连接 BLE 后，C6 关闭 SoftAP。电脑等 GATT 报告 AP 已停止，再写入 `W`。收到 ATT 写响应后，电脑用无需响应的写命令 `G` 执行切换。C6 收到 `G` 后主动断开 BLE，再重开 SoftAP。首次 Wi-Fi 业务读成功后维持 Wi-Fi。35 秒内没有 Wi-Fi 读成功时恢复 BLE 广播。 |
| `coexist` | 电脑连接 BLE 后，C6 保持 SoftAP 在线。电脑边读 GATT 边连接 Wi-Fi。收到同一块 C6 的首条 HTTP 状态后，结束 BLE 侧的采样。 |

## 编译和烧录

在 ESP-IDF 6.1 PowerShell 中，从本目录运行。用实际串口替换 `COMx`。

```powershell
# 模式 1
idf.py -B build/switch -D SDKCONFIG=build/switch/sdkconfig -p COMx flash monitor

# 模式 2
idf.py -B build/coexist -D SDKCONFIG=build/coexist/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;coexist.defaults" -p COMx flash monitor
```

## 电脑端

1. 在有互联网的情况下，从本目录运行 `uv run --script measure.py --help`。首次运行会为脚本准备独立的 Python 环境并缓存 Bleak。
2. Windows 电脑先保存热点 `C6-Switch-Test` 的 Wi-Fi 配置，密码为 `c6-switch-test`。可在 C6 开机且尚未连接 BLE 时手动连一次。
3. 将该热点配置设为手动连接，断开它，再运行对应模式。脚本会切换电脑的 Wi-Fi 连接，结束后可在 Windows 中切回原网络。

```powershell
netsh wlan set profileparameter name="C6-Switch-Test" connectionmode=manual
netsh wlan disconnect

uv run --offline --script measure.py switch
uv run --offline --script measure.py coexist
```

根据已烧录的模式选一条 `measure.py` 命令。电脑有多个 WLAN 接口时可用 `--interface` 指定，配置文件名不同时用 `--profile`。每轮前复位 C6，并让电脑断开测试热点。使用同一块板、同一台电脑和相同位置做对照。

由脚本扫描并连接 GATT。Windows「添加设备」走系统配对流程，这块测试固件上的状态和控制特征供免配对读取及写入。
排查时可用 `uv run --offline --script measure.py switch --ble-only` 读取一次状态。使用共存固件时将 `switch` 改为 `coexist`。
`switch` 下 C6 仍会在 BLE 连接时暂时关热点，脚本读完断开后 C6 会恢复热点和广播。
电脑端依次打印 `PC_BLE_FOUND`、`PC_BLE_CONNECT_AND_DISCOVER`、`PC_GATT_STATUS_READ` 和 `PC_BLE_STATUS`。

BLE 状态与 `http://192.168.4.1/status` 使用同一组字段。`boot` 用来核对两条链路是否来自当前这次启动。`seq` 每 250 ms 递增一次，`phase` 由脚本检查是否运行了对应模式。控制特征在 `switch` 模式先接受 `W`，再接受 `G`。在 `coexist` 模式接受 `D` 来主动结束 BLE 链路。运行新版 `switch` 测试前需用当前源码重新构建、烧录该模式。

## 记录结果

- 电脑端 `wifi_ready_ms` 是从开始切换流程到收到第一条 Wi-Fi 状态的时间。`app_gap_ms` 是最后一条 BLE 状态到第一条 Wi-Fi 状态的间隔。`longest_gap_ms` 同时计入 Wi-Fi 建链期间的状态更新间隔。
- `skipped_sample_slots` 是切换边界上没读到的 250 ms 样本时段数。轮询本身也可能跨过样本时段，因此该数值用于对照采样连续性。
- C6 串口的 `t_ms` 可核对 `SWITCH_REQUEST_ACCEPTED`、`SWITCH_COMMIT_RECEIVED`、`BLE_DISCONNECTED`、`AP_STARTED`、`PC_ASSOCIATED`、`PC_IP_ASSIGNED` 和 `FIRST_WIFI_RESPONSE`。C6 与电脑分别使用各自的单调时钟。

## 两种模式各测 50 次

1. 确认上面的两个构建目录都已有固件，电脑已保存手动连接的测试热点，测试 C6 的串口具备自动复位功能。先关闭占用该串口的 monitor。
2. 联网时运行一次 `uv run --script batch.py --help`，缓存脚本、Bleak 和 esptool 的依赖。
3. 在本目录运行下列命令，把 `COMx` 换成**专用测试板**的串口。`WLAN` 可换成实际无线接口名。脚本会每种模式烧录一次，并在每轮前断开该 WLAN 接口和复位测试板。

```powershell
uv run --offline --script batch.py --port COMx --interface WLAN
```

脚本默认每种模式做 50 次。排查共存模式时，可用 `--mode coexist --count 10` 只测该模式。附近有多块同名板时加 `--ble-address` 指定测试板的蓝牙地址。
共存批测需要重编共存固件以支持 `D`。电脑在首条有效 Wi-Fi 响应后发出断开命令，并等待 Windows 和 C6 串口各自确认断开，再留 1 秒给 Windows 释放会话。上述清理时间位于测量区间之外。断开未确认会记录对应错误。
每次运行在 `results/` 下新建目录。每轮保存 C6 串口和电脑日志，`trials.csv` 保留全部结果及失败原因，`summary.json` 汇总各模式的成功数、失败数和成功样本的最小值、中位数、P95、最大值。发生单轮失败时继续测下一轮。
测试结束后，测试板保留共存固件。确认测试结果后，电脑可手动切回原网络。

## 无损故障切换验收设计

验收场景使用 C6 的单射频共存模式。以 **BLE 承载、Wi-Fi 备用**为首个方向。故障注入前，两条链路都已建立连接并通过业务探测，电脑只通过 BLE 接收正式业务数据。Wi-Fi 已关联、取得 IP，并保持到同一块 C6 的应用会话可用。使用 `failover.py` 执行故障切换，前面的 `batch.py` 用于计划切换对照。

### 执行单轮

先重新构建并烧录 `coexist` 固件，让电脑连上 `C6-Switch-Test` 热点。可提前联网运行一次 `uv run --script failover.py --help` 缓存依赖。

```powershell
# 业务接管，看到提示后按回车立即切到 Wi-Fi
uv run --offline --script failover.py --fault manual

# 软件冒烟，C6 收到命令后断开 BLE 链路
uv run --offline --script failover.py --fault gatt

# 接口中断，用管理员 PowerShell 操作已确认的独立 BLE 适配器
uv run --offline --script failover.py --fault adapter --device-id '在此填入设备实例 ID'
```

运行时保持 Wi-Fi 在线。脚本先验证 Wi-Fi 上的业务端点与 BLE 来自同一次启动，启动 500 条消息的试验流，等收到前 20 条连续 BLE 消息后注入故障。`gatt` 触发 C6 正常终止 BLE 连接。`adapter` 在电脑侧禁用适配器，并在结束时重新启用。两类结果在 `summary.json` 中带有注入方式。接口禁用命令发出时记为保守的计时起点。

单轮输出到 `results/failover-*`。`events.jsonl` 只保存 C6 发给电脑的业务报文，每条 BLE 通知或 Wi-Fi 补传响应占一行。BLE 行附有原始十六进制数据和报文中携带的 RSSI。切换判定和计时写入 `diagnostics.jsonl`。`summary.json` 给出源序号核对结果、重复、失序、首次 Wi-Fi 恢复时间、恢复连续交付时间及两个阈值的判定。

先看 `timeline.txt` 里的中文时间线。0 ms 是故障标记，负数表示标记前发生的事件。对已有测试目录可运行 `uv run --offline --script failover.py --read-results results/批次名` 生成时间线。

Wi-Fi 补齐缺口并恢复连续交付后，电脑通过 Wi-Fi 请求 C6 停止本轮 BLE 业务通知。C6 确认后，时间线显示「C6 确认停止 BLE 业务通知」，诊断日志记录 `ble_stream_stopped`。已提交到蓝牙协议栈的通知仍可能迟到。后续业务从 Wi-Fi 读取，下一轮启动后重新通过 BLE 发送。

终端在 Wi-Fi 备用链路就绪和收到首批 Wi-Fi 业务数据时打印 RSSI，单位为 dBm。读数由 C6 的 SoftAP 测得，表示电脑发往 C6 的 Wi-Fi 信号强度。Wi-Fi 业务响应的 `payload.wifi_rssi_dbm` 随报文写入 `events.jsonl`。

### 数据、故障和切换流程

| 阶段 | 操作与记录 |
| --- | --- |
| 建链 | 电脑确认 BLE 状态流和 Wi-Fi 探测均可用，核对两端返回相同的 C6 启动 ID。界面显示当前承载与备用就绪状态。备用链路只传探测和应答。 |
| 稳态发送 | C6 连续生成带 `run_id`、递增 `seq` 和生成时间的消息。开发起点可设为每 20 ms 一条，验收频率和负载采用双方确认的业务配置。发送端记录每条生成的消息，保留短期重放缓冲。 |
| 注入故障 | 现场关闭电脑的独立蓝牙适配器，使 BLE 中断，同时保持 Wi-Fi 可用。可再做一组 BLE 侧定向衰减。注入时刻由控制程序记录，衰减试验用故障装置的实际动作信号标记。 |
| 自动切换 | 电脑观察接口断开事件及业务心跳。事件丢失时，可用连续缺少业务消息触发切换，具体超时按业务频率和实测抖动设定。故障注入控制与链路检测各自运行，保证检测过程参与计时。 |
| 恢复业务 | 电脑通过已就绪的 Wi-Fi 发送最后连续收到的序号。C6 从下一个序号补发缓冲中尚未确认的消息，再继续发送新消息。接收端按 `run_id + seq` 去重，保留乱序和重传日志。 |
| 结束核对 | 故障后继续发送一段时间。待约定的重排和补传窗口结束，用 C6 的源消息清单核对电脑收到的消息，记录缺失、重复、乱序及恢复连续交付的时刻。 |

若验收也覆盖 **Wi-Fi 承载、BLE 备用**，按同样流程另跑一组，在电脑侧关闭 Wi-Fi 接口。两种方向分别统计。关闭 C6 共用的射频会同时影响两条链路，适用于验证整机无线失效，无法模拟单条主链路故障。

### 渐进衰减与 RSSI 提前切换

C6 用 NimBLE 的 `ble_gap_conn_rssi()` 读取当前连接的 RSSI，并将采样值和采样时间随状态上报。试验初值为每 **50 ms** 采样，连续 **3 次有效样本 ≤ −75 dBm** 才触发 Wi-Fi 接管。门槛和采样条件由测试配置控制。读数不可用时继续依靠业务心跳和断开事件检测。

保持 Wi-Fi 备用会话已就绪。触发后电脑把最后连续收到的序号发给 C6，由 Wi-Fi 补齐缺口并接管。BLE 突然失联时走断开或心跳超时路径。每轮只执行一次接管，下一轮开始前恢复 BLE 的初始信号条件。

#### 准备测试环境

1. 在 ESP-IDF 6.1 PowerShell 中进入本目录，用实际串口替换 `COMx`，烧录带 RSSI 遥测的共存固件。

   ```powershell
   idf.py -B build/coexist -D SDKCONFIG=build/coexist/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;coexist.defaults" -p COMx flash monitor
   ```

2. 在另一窗口提前用 `uv run --script failover.py --help` 缓存依赖。让 Windows 连接 `C6-Switch-Test`，确认 `http://192.168.4.1/status` 可读。关闭其他正在连接 C6 的 BLE 工具，留出测试用的单个 BLE 连接。
3. 准备能逐步衰减 **BLE 接收侧** 的设备或布置，例如独立蓝牙适配器配合可调衰减。试验中保持 Wi-Fi 备用端点可达。遮挡 C6 或移动整台电脑可能同时削弱两条链路，此时应记录为双链路衰减场景。

#### 跑通一轮

1. 先用 `uv run --offline --script failover.py --fault gatt` 做冒烟。观察 `trigger=disconnect` 或 `heartbeat`，并核对 `missing=[]` 和 `lossless=true`。
2. 恢复 BLE 的初始信号，运行下面的 RSSI 试验。默认生成 1500 条、每 20 ms 一条，名义时长约 30 秒。可用 `--samples 3000` 延长到约 60 秒。

   ```powershell
   uv run --offline --script failover.py --fault rssi --rssi-dbm -75 --rssi-samples 3
   ```

3. 终端提示开始监测 RSSI 后，按预定步骤增加 BLE 衰减。脚本持续检测连续低样本。等终端显示已切到 Wi-Fi 后，保持衰减和 Wi-Fi 连接，直到脚本完成源序号核对。
4. 以 `summary.json` 的 `trigger=rssi` 确认 RSSI 触发。若是 `disconnect` 或 `heartbeat`，表示断开或心跳超时先触发，可用于验证兜底。想验证一次短暂跌落是否会误切，可让 RSSI 快速跨过阈值后恢复，并检查 `diagnostics.jsonl` 中的有效低样本数和有无切换事件。

要测人工标记衰减开始到恢复的耗时，在 RSSI 命令中加 `--mark-attenuation`，先恢复信号，按 Enter 后再开始衰减。默认自动监测时没有人工衰减起点，`timing_valid` 为 `false`，此时 `recovery_ms` 从开始监测算起。按 Enter 时 RSSI 已达到阈值、读数无效或 BLE 已出现心跳空窗时，人工标记也会记为无效。

#### 重复、统计与判定

固定板子和电脑的位置，保持电脑连接 `C6-Switch-Test`。在 BLE 信号接近 −85 dBm 的位置可运行以下命令。脚本默认测 50 轮，连续 5 个有效低样本时触发 RSSI 切换，轮间等 2 秒。先试跑时可加 `--count 3`。

```powershell
uv run --offline --script batch_rssi.py
```

批次存于 `results/rssi-batch-*`。每个 `trial-*` 目录保留单轮原始日志，批次 `summary.json` 在每轮结束后更新，记录触发次数、无损核对、备用与接管时 Wi-Fi RSSI，以及各组无损样本的时延中位数、P95 和最大值。批次中的 200 ms 计数从判定切换到恢复连续交付，适用于比较接管表现。物理故障到恢复仍需独立记录故障起点。测试窗口内未触发的轮次记为 `no_trigger`。

- 固定板子、电脑、Wi-Fi 信道、负载和衰减步骤。用 `--rssi-dbm -70`、`-75`、`-80` 分组重复。每组先试跑 10 轮。对正常信号保持组记录是否误切，对渐进衰减组记录是否抢在断开前启用 Wi-Fi，再用突然关闭 BLE 适配器检验兜底。
- 在 `events.jsonl` 的 BLE 报文里查看 `payload.sample_id` 和 `payload.rssi_dbm`。在 `diagnostics.jsonl` 中核对 `rssi_threshold_met`、`first_backup_message` 和 `continuous_delivery_recovered` 的顺序。一个 RSSI 样本会随多条业务消息带出，脚本只将同一采样编号计一次。漏过采样编号、高于阈值或无效读数会重新计算连续低样本数。
- `handoff_ms` 从电脑收到本轮最后一条 BLE 业务报文计到收到首条包含本轮业务数据的 Wi-Fi 报文，用于对照 **≤400 ms / ≤200 ms**。切换判定后迟到的 BLE 报文在首条 Wi-Fi 报文之前到达时也计入。`app_gap_ms` 从业务层接受的最后一条 BLE 报文开始计时，可反映业务更新空窗。`threshold_to_recovery_ms` 从满足 RSSI 阈值算到恢复连续交付。`lossless=true` 要求完整源序号核对成功。需要精确测故障注入到恢复时间时，使用能向计时端输出实际动作信号的衰减装置。

### 计时口径与判定

用接收电脑的同一个单调时钟记录以下事件。程序触发关闭接口时，以发出关闭命令前的时刻作为保守起点，同时记录关闭确认，便于单独量化系统命令时间。带外故障装置通过有线事件接入同一计时端。

| 指标 | 起止点与判定 |
| --- | --- |
| 故障检测耗时 | 故障注入 → 程序判定主链路不可用。 |
| 备用链路接管耗时 | 故障注入 → 接收端首次从备用链路收到本轮有效业务消息。 |
| **链路切换时延** | 电脑收到最后一条本轮 BLE 业务报文 → 收到第一条包含本轮业务数据的 Wi-Fi 报文。两个时刻使用电脑单调时钟。 |
| 无损连续交付恢复耗时 | 故障注入 → 接收端通过备用链路补齐故障前后的缺口并恢复连续交付。若首条备用消息比预期序号靠后，仍继续计时。 |
| 最终丢失数 | 补传窗口结束后，C6 实际生成且接收端尚未收到的唯一序号数量。无损要求为 **0**。同时报告补传数、重复数和最长业务更新间隔。 |

按**链路切换时延**对照 **≤400 ms** 和 **≤200 ms**，同时要求源序号核对成功。两种阈值分别报告通过轮次、成功率、P50、P95 和最大值。故障未触发、备用无法接管或补传超时都要保留原始记录并注明判定。

### 批测和现场交付

- 单板直连先做 10 轮冒烟验证，再以每个指定方向和负载 50 轮为起点。正式试验继续用实际业务拓扑和负载，确认主备均能到达同一业务端点。轮次之间先恢复并复核两条链路就绪。
- 现场界面显示当前承载、备用就绪、最新连续序号、故障和接管时间、补传进度及最终缺失数。日志保存故障注入、检测、切换决策、首条备用消息和恢复连续交付等事件。
- 交付切换策略源码、逐条消息数据集、逐轮切换事件日志及无损切换报告。计划切换批次保留为对照，故障注入结果单独按上述阈值判定。
