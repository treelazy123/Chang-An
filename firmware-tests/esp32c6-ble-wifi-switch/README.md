# ESP32-C6 BLE/Wi-Fi 切换对照测试

独立 ESP-IDF 6.1 工程，使用 C6 的本地 SoftAP 和 BLE GATT。两种模式开机时都启动 Wi-Fi 与 BLE。用专门的 C6 测试板烧录，烧录会替换板上的应用。

| 模式 | 流程 |
| --- | --- |
| `switch` | 电脑连接 BLE 后，C6 关闭 SoftAP。电脑等 GATT 报告 AP 已停止，再写入切换请求。C6 留出 350 ms 供 ATT 写响应传输，主动结束 BLE 连接，然后重开 SoftAP。首次 Wi-Fi 业务读成功后维持 Wi-Fi。35 秒内没有 Wi-Fi 读成功时恢复 BLE 广播。 |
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

BLE 状态与 `http://192.168.4.1/status` 使用同一组字段。`boot` 用来核对两条链路是否来自当前这次启动。`seq` 每 250 ms 递增一次，`phase` 由脚本检查是否运行了对应模式。控制特征在 `switch` 模式确认热点已关闭后接受 `W`，在 `coexist` 模式接受 `D` 来主动结束 BLE 链路。

## 记录结果

- 电脑端 `wifi_ready_ms` 是从开始切换流程到收到第一条 Wi-Fi 状态的时间。`app_gap_ms` 是最后一条 BLE 状态到第一条 Wi-Fi 状态的间隔。`longest_gap_ms` 同时计入 Wi-Fi 建链期间的状态更新间隔。
- `skipped_sample_slots` 是切换边界上没读到的 250 ms 样本时段数。轮询本身也可能跨过样本时段，因此该数值用于对照采样连续性。
- C6 串口的 `t_ms` 可核对 `SWITCH_REQUEST_ACCEPTED`、`BLE_DISCONNECTED`、`AP_STARTED`、`PC_ASSOCIATED`、`PC_IP_ASSIGNED` 和 `FIRST_WIFI_RESPONSE`。C6 与电脑分别使用各自的单调时钟。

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
