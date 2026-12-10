# 通用启动方案

两端各一套后台：Jetson 根节点后台（Mosquitto + UGV Service + USB 桥接），笔记本车机终端。
根 C6 通过 USB 接入 Jetson，叶子 C6 经 Mesh 上行；叶子图片最终写入 Jetson 仓库下的
`runtime/ugv-root/received/<节点ID>/`。

## 组件与部署位置

| 组件 | 位置 | 作用 |
| --- | --- | --- |
| Mosquitto | Jetson | 消息中转 |
| UGV Service | Jetson | 节点管理、任务调度、图片落盘 |
| USB 桥接 | Jetson | 根节点与 Jetson 之间的串口隧道 |
| 车机终端 | 笔记本 | 查看节点、下发任务 |
| 根节点（`ugv-root`） | 车上 | Mesh 网关；C6 或高速 S31（见 `docs/s31-root.md`） |
| 叶子 C6（如 `ugv-001`） | 车上 | 第 2 层执行节点与图片上传 |

部署文件：

| 内容 | 路径 |
| --- | --- |
| 根节点配置 | `/etc/changan/ugv-root.toml` |
| 凭据 | 仓库 `secrets/`（禁止重新生成或覆盖） |
| 运行数据 | 仓库 `runtime/ugv-root/` |
| 开机服务 | `mosquitto.service`、`changan-ugv.service`、`changan-bridge.service` |

## 一、Jetson 后台

### 配置

编辑 `/etc/changan/ugv-root.toml`，确认：

```toml
http_host = "<JETSON_IP>"
http_allowed_peers = ["<LAPTOP_IP>", "127.0.0.1", "::1"]
image_dir = "<REPO>/runtime/ugv-root/received"
```

`<REPO>` 为 Jetson 上仓库的绝对路径。热点或路由器重新分配地址后，同步修改
`http_host`、`http_allowed_peers` 和车机终端的 `--base-url`。

### 启动

顺序固定：Broker → 后台 → 桥接。

```bash
sudo systemctl start mosquitto
sudo systemctl start changan-ugv
sudo systemctl start changan-bridge
```

重启：

```bash
sudo systemctl restart mosquitto
sudo systemctl restart changan-ugv
sudo systemctl restart changan-bridge
```

状态与日志：

```bash
sudo systemctl status mosquitto changan-ugv changan-bridge --no-pager
journalctl -u changan-ugv -f
journalctl -u changan-bridge -f
```

### 一键启动（WSL/Linux 本机当 Jetson）

在 WSL 或原生 Linux 上把本机当作根节点主机时，脚本按固定顺序拉起
Mosquitto(:8883) → UGV Service(:8080) → USB 桥接，Ctrl+C 逆序停止：

```bash
tools/START-JETSON.sh                    # 自动探测 S31 根 OTG 口并启动
tools/START-JETSON.sh --list-ports       # 只列出检测到的 S31 根 OTG 口
tools/START-JETSON.sh --port <BYID>      # 手动指定根 OTG 数据口
tools/START-JETSON.sh --no-regen         # 跳过 Broker 配置与 ACL 重生成
tools/START-JETSON.sh --http-host <IP>   # 覆盖 Service 绑定地址（默认 127.0.0.1）
```

- 每次启动重新生成 Broker 配置与 ACL（`max_packet_size 16384`、image 主题）；
  8883 或 8080 已被占用时直接退出，避免重复后台。
- S31 根 OTG 数据口按 `/dev/serial/by-id/usb-Espressif_Chang-An_UGV_Root_*-if00`
  自动探测；WSL 下找不到时自动执行 `usbipd.exe attach`，设备未共享会提示先以管理员
  权限运行 `usbipd.exe bind --busid <ID>`。
- 前置条件：已安装 `mosquitto`，`.venv` 内已有 `ugv-service` 与 `ugv-serial-bridge`
  （`uv sync --locked`），且 `secrets/ca.pem` 存在。
- 日志：`runtime/ugv-root/mosquitto.log`、`service.log`、`bridge.log`。

### 前台运行（未安装服务时）

```bash
cd <REPO>
uv sync --locked
uv run --locked ugv-service --config /etc/changan/ugv-root.toml
uv run --locked ugv-serial-bridge --port <ROOT_PORT> --ugv-id ugv-root
```

## 二、笔记本车机终端

```bash
cd <CAR_TERMINAL>
uv sync --locked
DISPLAY=:0 LD_PRELOAD="/usr/lib/x86_64-linux-gnu/libtk8.6.so /usr/lib/x86_64-linux-gnu/libtcl8.6.so" \
    uv run --locked python -m car_terminal.gui --base-url http://<JETSON_IP>:8080
```

- WSL 必须带 `DISPLAY` 和 `LD_PRELOAD`，否则中文显示为方块；原生 Linux 可省略。
- 窗口打开后点击“连接”。
- 不要填 `127.0.0.1`，那是笔记本本机，不是 Jetson 后台。

### 一键启动（WSL/Linux）

```bash
tools/START-TERMINAL.sh                                      # 连接 http://127.0.0.1:8080
tools/START-TERMINAL.sh --base-url http://<JETSON_IP>:8080   # 指定后台地址
tools/START-TERMINAL.sh --base-url http://<JETSON_IP>:8080 --command list
```

脚本先 `uv sync --locked`；WSL 下自动补 `DISPLAY=:0` 和 tk 库 `LD_PRELOAD`，
不加 `--command` 时打开 GUI。真机部署时把 `--base-url` 指向 Jetson。

命令行方式：

```bash
uv run --locked python -m car_terminal --base-url http://<JETSON_IP>:8080 --command list
uv run --locked python -m car_terminal --base-url http://<JETSON_IP>:8080 --command "ping ugv-001"
```

后台常驻（已安装用户单元时）：

```bash
systemctl --user start car-terminal.service
systemctl --user status car-terminal.service
systemctl --user restart car-terminal.service
```

## 三、固件编译与烧录

根 C6 与叶子 C6 角色不同，必须分别构建、分别烧录。已有证书和 NVS 保持原样。

### 准备

激活 ESP-IDF 6.1，并在仓库根目录同步依赖：

```bash
source <ESP_IDF>/export.sh        # 或本机 ESP-IDF 激活脚本
cd <REPO>
uv sync --locked
```

### 构建

```bash
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --dry-run
.venv/bin/python tools/lab.py --role ugv --node-id ugv-001 --dry-run

.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root build
.venv/bin/python tools/lab.py --role ugv --node-id ugv-001 build
```

每个节点使用独立构建目录；角色、节点 ID 或架构版本不匹配时工具会拒绝复用缓存。

### 烧录

烧录根板前先停止桥接，释放串口：

```bash
sudo systemctl stop changan-bridge
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --port <ROOT_PORT> flash
sudo systemctl start changan-bridge
```

烧录叶子：

```bash
.venv/bin/python tools/lab.py --role ugv --node-id ugv-001 --port <LEAF_PORT> flash
```

- Linux 端口形如 `/dev/ttyACM0`，Windows 形如 `COM5`，以实物为准。
- 可用 `ls /dev/serial/by-id/` 或插拔设备确认端口。
- 从旧架构升级时，首次构建该节点加一次 `--reset-config`；不要擦除 NVS，不要重新签发证书。

### 高速根节点（ESP32-S31）

`feature/s31-root-hs` 分支支持用 S31 替代根 C6，USB 链路升级为 480 Mbps：

```bash
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 build
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 --port /dev/ttyUSB0 flash
```

烧录走板载 CP210x UART，数据口是 USB-OTG；Jetson 桥接的 `--port` 要换成 S31 的
by-id 路径。完整说明与 mesh_lite 处理方式见 `docs/s31-root.md`。

## 四、完整启动顺序

1. 烧录根 C6，USB 接入 Jetson。
2. 启动 Jetson 三个服务。
3. 烧录或上电叶子 C6。
4. 确认叶子上线（第 2 层，`online`、`ready`）。
5. 打开车机终端，填写 `http://<JETSON_IP>:8080` 并点击“连接”。

## 五、验证

```bash
curl -s http://<JETSON_IP>:8080/api/v1/health
cd <REPO>
uv run --locked ugv-console --command list
ls -lt runtime/ugv-root/received/ugv-001/
```

预期：

- 健康接口返回 `broker_connected: true`。
- `ugv-001` 显示第 2 层、`online=True`、`ready=True`。
- 叶子有图片帧时，`received/ugv-001/` 下文件持续更新；目录总大小超过 256 MiB 时自动删除最旧文件。

## 六、停止

按启动的逆序：

```bash
systemctl --user stop car-terminal.service
sudo systemctl stop changan-bridge
sudo systemctl stop changan-ugv
sudo systemctl stop mosquitto
```
