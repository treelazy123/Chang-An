# ESP32-S31 高速根节点（分支 `feature/s31-root-hs`）

该分支把根节点从 ESP32-C6 换成 ESP32-S31：mesh 树与父节点认证保持不变，根节点
到 Jetson 的 USB 链路改为 USB-OTG High-Speed（CherryUSB CDC-ACM），并把 MUX1
隧道的数据帧上限从 1024 B 提升到 16 KiB 协商。叶子仍为 C6（`ugv-001`，第 2 层）。

```
ugv-001 (C6, L2) ── Wi-Fi mesh ──> ugv-root (S31, L1, SoftAP + NAPT)
                                        │ USB-OTG HS 480 Mbps, CDC-ACM, MUX1
                                        ▼
                              Jetson: changan-bridge → Mosquitto:8883
```

## 为什么 S31 需要特殊处理

公开组件 `espressif/mesh_lite` 1.0.2 的 mesh 核心是闭源预编译库，只发布
esp32/c2/c3/c5/c6/c61/s2/s3 八个版本，没有 esp32s31。乐鑫在新版 Mesh-Lite SDK 中
官方支持 S31（meshlite.espressif.com 的 L1–L5 多跳 demo），但该 SDK 目前只通过
商务渠道发放，公开下载只有配网 APK。

本分支的过渡做法（`third_party/mesh_lite/CMakeLists.txt`）：

- 复用 C61 的预编译 mesh 核心。C61 与 S31 同为 RV32 RISC-V，该库只调用通用
  ESP-IDF API（esp_wifi / esp_now / esp_netif / nvs / lwip / mbedtls / FreeRTOS），
  没有芯片专用符号。
- 唯一障碍是浮点 ABI：S31 工具链为 `-mabi=ilp32f`，C61 库为软浮点，GNU ld 会拒绝。
  `tools/patch_mesh_lite_lib.py` 在构建目录生成一份修正 ELF 标志的
  `libesp_mesh_lite_esp32s31.a`（不改动 `third_party/` 下原库）。
- 拿到官方 S31 Mesh-Lite SDK 后，删除该补丁步骤并替换库文件即可，上层代码不变。

## 编译与烧录

S31 的烧录口是板载 CP210x UART（`/dev/ttyUSB0`），数据口是 USB-OTG（枚举为
CDC-ACM）。两者不要混用。

```bash
source <ESP_IDF_6_1>/export.sh
cd <REPO>
uv sync --locked

# 预演（不编译、不连接硬件）
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 --dry-run

# 编译与烧录
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 build
.venv/bin/python tools/lab.py --role ugv_root --node-id ugv-root --target esp32s31 --port /dev/ttyUSB0 flash
```

叶子 C6 与 S31 根配对时：

```bash
.venv/bin/python tools/lab.py --role ugv --node-id ugv-001 --root-usb-hs build
```

- 构建目录：`build/mqtt_serial/nodes/ugv-root/ugv_root-chain-esp32s31`，与 C6 缓存隔离。
- `lab.py` 对 S31 自动加 `--preview`（IDF 6.1 中 esp32s31 为预览目标）。
- 不要擦除 NVS，不要重新签发证书；根的凭据在 `secrets/ugv-root/` 与 Jetson 端
  `/etc/changan/pki/` 保持原样。
- 与 S31 根配对的叶子 C6 构建时加 `--root-usb-hs`：outbox 提到 64 KiB，允许 4 个
  图片分块在途。与 C6 根配对时不要加，保持 32 KiB，否则 TLS 分配会失败。构建目录
  以 `-hs` 区分，两种部署可并存。

## Jetson 侧

S31 产品的 iSerial 来自芯片 MAC，串口路径形如：

```
/dev/serial/by-id/usb-Espressif_Chang-An_UGV_Root_<12位MAC>-if00
```

把 `changan-bridge.service` 的 `--port` 改为该路径（或先用
`ls /dev/serial/by-id/` 确认），然后：

```bash
sudo systemctl daemon-reload
sudo systemctl restart changan-bridge
journalctl -u changan-bridge -f
```

桥接启动日志会出现 `USB epoch=... data=16384`，表示 16 KiB 大块协商成功；
C6 根节点仍是 `data=1024`。

## MUX1 协议扩展

保持向后兼容，旧根节点/旧桥接不受影响：

| 名称 | 值 | 说明 |
| --- | --- | --- |
| `RESET_OFFER_HS` | 2 | 固件在 RESET 的 seq 中置位，表示支持 16 KiB DATA |
| `READY_DATA_HS` | `0x200` | 桥接在 READY 的 seq 中置位，确认使用 16 KiB |
| `CHUNK_HS` | 16384 | 大块 DATA 上限 |

固件只在 USB 实际枚举为 High-Speed 时提供该能力；桥接只有在收到 offer 后才选择。
`features` 的低位（NETWORK=1、PARENT_GRANT=2）语义不变。

## 回滚

```bash
git switch main
# 恢复 changan-bridge.service 的 --port 为 C6 的 by-id 路径
sudo systemctl restart changan-bridge
```

C6 根节点的固件与构建缓存不受本分支影响。

## 已知限制

- mesh 核心是 C61 库的 ABI 修正版，未经乐鑫确认；实机需要验证入网、层级、父节点
  认证与多跳。若出现异常，优先换用官方 S31 SDK。
- 叶子 C6 的上行已按实测调优：分块 11264 B（编码后约 15 KB，broker
  `max_packet_size` 与宿主控制器图片入站上限均为 16384）、流式期间循环间隔
  5 ms、叶子 `SND_BUF` 65535；outbox 在 C6 根部署为 32 KiB，与 S31 根配对时
  `--root-usb-hs` 提到 64 KiB（4 块在途）；关闭 STA modem 休眠并开启
  `TCP_NODELAY`；根节点把 lwIP
  接收窗口从 5.7 KiB 提到 32 KiB、`RECVMBOX_SIZE` 提到 32，并修正了隧道数据帧
  预算（`recv` 上限扣除 20 B MUX 头）导致的会话重置。内嵌自测素材为 10 张
  800×600 JPEG（44–53 KiB/张，直接从 flash 引用）。实测 5 张一批约 2.7 s，
  单张 0.22–1.4 s（多数 0.3–0.4 s），约 80–110 KB/s；长期平均由自测产出节奏
  （每 10 s 一批）决定。继续提升需从 WiFi 侧或去掉 QoS1 往返入手。
