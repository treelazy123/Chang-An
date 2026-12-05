# 固件与设备身份

唯一固件工程位于firmware，使用ESP-IDF 6.1.x与ESP32-C6。角色是ugv_root、ugv、uav、
micro_uav，固定层级1/2/3/4。控制传输固定为mqtt_serial，构建配置版本为3。
根节点ID与后台ugv_id统一为ugv-root，设备清单位于config/nodes.json。

## UAV 与 Micro UAV 的 BLE 状态试验

在 `changan-mesh-system` 根目录运行以下命令。用试验父 UAV 已登记的节点 ID 和串口替换 `uav-001` 和 `COMx`。
`--ble-status` 支持 UAV 和 Micro UAV，使用独立的构建目录。测试 Micro 时使用 `--role micro_uav --node-id micro-001`。
90 秒租约试验要求授权服务和试验链路各节点使用同一版本。

```powershell
uv run --locked python tools/lab.py --role uav --node-id uav-001 --ble-status --dry-run build
uv run --locked python tools/lab.py --role uav --node-id uav-001 --ble-status --port COMx flash
```

手机用 nRF Connect 扫描并连接对应的节点，例如 `ChangAn-UAV-001`。服务 UUID 为 `a95fd9e0-8134-466a-bd19-8d044dc53610`，
只读特征 UUID 为 `a95fd9e0-8134-466a-bd19-8d044dc53611`。使用可读完整特征值的客户端，按 UTF-8 查看 JSON。
特征使用 MCI 的 `v/service/method/nodeId/params` 结构，`Mesh_Node.Ntf_LocalStatus` 是 BLE 专用的本机状态。
客户端主动读取，固件按现有状态采样周期刷新快照。一条连接占用一个名额，附近客户端可以免配对读取。

```json
{"v":1,"service":"Mesh_Node","method":"Ntf_LocalStatus","nodeId":"uav-001","params":{"role":"uav","level":3,"apEnabled":true,"parentConnected":true,"associatedChildren":1}}
```

`level` 是 Mesh 实际层级。`associatedChildren` 统计直接关联到本机 SoftAP 的客户端，仅在 AP 开启且成功读取关联列表时提供。
STA-only 的 Micro 省略该字段。仅有一块真实子节点参与时，在 UAV 上按以下顺序验收。

1. 手机连到 UAV 并反复读取，确认 Micro 关联后计数从 `0` 变为 `1`，断开后回到 `0`，再次关联后恢复为 `1`。
   AP 驱动可能需要时间判定断开，状态快照在下一轮采样更新，默认周期为 5 秒。用 UAV 的 `AP_JOIN` 和 `AP_LEAVE` 日志核对关联时间。
2. 保持同一父 UAV 和同一子节点，比较 BLE 关闭、仅广播、连接空闲和连接后每秒读取一次四种条件。
   记录 Micro 的父节点验签、重连和 MQTT 就绪时间，并检查 UAV 和 Micro 是否出现 `PARENT_LEASE_LOST` 或新增断链。

## Wi-Fi 广播名称

SoftAP 名称取自登记的节点 ID，例如 `ChangAn-UGV-ROOT`、`ChangAn-UGV-001`、`ChangAn-UAV-001`。
SSID 超过 32 字节或 BLE 广播名超过 26 字节时，保留名称前段并加上根据节点 ID 计算的后缀。
试验链路上的父子节点需配套更新，因为父节点广播和子节点按验签身份生成的候选 SSID 必须一致。
已有固定或优先父节点策略继续按已保存的父节点 ID 与 BSSID 匹配。

## 身份

根C6是透明网关，没有MQTT客户端证书。普通UGV/UAV/Micro各有独立证书，CN、Client ID、
node_id一致。后台身份controller-001，Broker服务名ugv-broker.lab；IP地址不代表身份。

已有secrets必须保留。查看登记：`uv run --locked python tools/provision_mqtt.py --list`。
新设备使用现有CA增量登记，例如：

```powershell
uv run --locked python tools/provision_mqtt.py --role ugv --node-id ugv-002 --ugv-id ugv-root
uv run --locked python tools/provision_mqtt.py --role uav --node-id uav-002 --ugv-id ugv-root
```

首次CA初始化仅用于空环境；有凭据时禁止重新初始化。登记不自动重启Broker。

## 用户构建与烧录

在仓库根目录执行配置预览，不启动IDF、不打开串口：

```powershell
uv run --locked python tools/lab.py --role ugv_root --node-id ugv-root --dry-run
uv run --locked python tools/lab.py --role ugv --node-id ugv-001 --dry-run
uv run --locked python tools/lab.py --role uav --node-id uav-001 --dry-run
uv run --locked python tools/lab.py --role micro_uav --node-id micro-001 --dry-run
uv run --locked python tools/verify_builds.py
```

实际编译和烧录由用户在ESP-IDF环境执行，例如：

```powershell
python tools/lab.py --role ugv_root --node-id ugv-root build
python tools/lab.py --role ugv_root --node-id ugv-root --port COM_ROOT flash
```

其他板将role/node-id/port替换为对应实物。每个node使用独立build/mqtt_serial/nodes目录。
缓存不符合架构版本3、角色、节点ID或管理root时明确拒绝，不能复用错误缓存烧录。

AP网段也属于设备构建配置：`config/nodes.json`的`ap_subnet`生成
`CONFIG_APP_SOFTAP_SUBNET`。中继节点的网段在同一清单中不得重复，STA地址继续由父AP的DHCP分配。
Micro是STA-only叶子，清单为`ap_subnet: null`，构建值为0，不占用AP网段。

| 节点 | 预留AP地址（/24） |
| --- | --- |
| ugv-root | 192.168.5.1 |
| ugv-001 | 192.168.6.1 |
| ugv-002 | 192.168.7.1（预留，待登记证书及授权） |
| uav-001 | 192.168.8.1 |
| uav-002 | 192.168.9.1 |
| micro-001 | 无AP，仅STA |
| micro-002 | 无AP，仅STA |

旧固件不执行该规划，需逐台重新构建、烧录（先根与UGV，再UAV，最后Micro）。
仅修改清单或重启后台不会改变板上的AP地址。首次更新为每台设备加`--reset-config`。
Micro连接uav-001时获取192.168.8.x，连接uav-002时获取192.168.9.x；默认由Mesh自动选择；指定父节点见[运行手册](operations.md#parent-selection)。
Micro启动日志应出现`AP_DISABLED`，工作模式为STA，关闭DHCP服务，遥测中`ap_enabled=false`，不报告AP地址。
车机网络表的AP地址与关联客户端显示“不适用（STA）”。
启动日志`AP_ADDRESS_PLAN`应与清单一致，`ADDR`及遥测应上报同一实际AP地址。
若出现`AP_SUBNET_OVERLAP`，修正父子节点的规划并重启，不能靠关闭检查维持连接。
手动重配后也不要擦除NVS或重新签发证书。ugv-002目前仅预留地址，未生成证书；
设备到位后运行`uv run --locked python tools/provision_mqtt.py --role ugv --node-id ugv-002 --ugv-id ugv-root`，
再通过后台授权接入。新增中继设备登记从192.168.10.0/24起保留未占用网段，Micro不分配AP网段；
禁用或撤销不会释放地址。旧自定义清单缺少`ap_subnet`时，用该设备的登记命令增量补齐，
复用现有证书和私钥；只读查询与dry-run不自动修改清单。

从旧架构升级时，同一设备的缓存可能仍是版本2，且管理节点仍为ugv-001。为该设备首次
重新构建时加一次`--reset-config`，例如：

```powershell
python tools/lab.py --role ugv --node-id ugv-001 --reset-config build
python tools/lab.py --role ugv --node-id ugv-001 --port COM5 flash
```

COM5仅为示例，必须按实物确认。工具将原sdkconfig备份为同目录的
sdkconfig.before-reset-时间戳，按当前默认配置重新生成，校验通过后执行请求的动作。
自定义menuconfig设置需要从备份核对后重新设置。节点ID或角色不一致仍拒绝重置；
证书、私钥、运行数据和设备NVS不受配置重置影响。可加`--dry-run`预览差异，不改文件。

根板原生USB保留给MUX1，UART0输出日志。用户编译后检查分区、Flash容量、堆/栈和NVS。
NVS记录包含已有格式读取，保持已记录任务不被擦除；固件升级不自动清空NVS。
