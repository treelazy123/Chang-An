# 图片帧上传对接（C6 → Jetson 落盘）

L4 叶子节点（`micro_uav`）经 mesh 树把图片帧上行到 root，Jetson 侧控制器分块重组并落盘。图片代码只在 L4 编译；L2 `ugv`、L3 `uav` 与 root 仅做 IP 转发。

## 传输链路

```
帧源（Apollo 深度帧/自测，仅 L4）
  → image_upload_enqueue() → 1 槽队列（队满丢最旧）
  → mqtt_serial 分块（8192 B → base64，QoS0）
  → mesh/v1/nodes/<id>/image → mesh IP 转发
  → root USB 隧道 → host ugv-serial-bridge → Mosquitto:8883
  → Controller → ImageSink → <image_dir>/<node_id>/<name>
```

## 接口契约

### Topic 与传输语义

- Topic：`mesh/v1/nodes/<node_id>/image`；QoS 0，`retain=false`。
- TLS/TCP 会话内保证可靠有序；图片块使用 QoS0，避免 C6 outbox 再复制约 11 KB 载荷。
- 会话中断或主机重启时，在途/排队帧可能丢失；host 丢弃不完整帧，不做重传/持久化。

### 消息体（每块一条）

```json
{
  "v": 1,
  "type": "image",
  "node_id": "micro-001",
  "image_id": "depth-009446.dpt",
  "name": "depth-009446.dpt",
  "seq": 0,
  "count": 2,
  "total_bytes": 14918,
  "data": "<base64 of 8192-byte chunk>"
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `v` / `type` | int / string | 固定 `1` / `"image"` |
| `node_id` | string | 发送节点 ID，须与 topic 中一致 |
| `image_id` | string | 帧唯一标识，重组主键 |
| `name` | string | 落盘文件名；缺省取 `image_id` |
| `seq` / `count` | int | 块序号（0 起）与本帧总块数（1–100000） |
| `total_bytes` | int | 整帧原始字节数（信息性字段） |
| `data` | string | 本块二进制经标准 base64 编码 |

### 分块与重组

- 每块原始 **8192 字节** → base64 约 10924 字符 → JSON 约 11.2 KB，小于节点 `buffer.out_size=12288` 与 broker `max_packet_size 24576`；host `IMAGE_PAYLOAD_MAX=24576`。
- 最后一帧不足 8192 B 按实际长度编码；Apollo 深度帧 14918 B 分 2 块（8192 + 6726）。
- Host 以 `(node_id, image_id)` 为主键缓冲，乱序到达也能按 `seq` 重组；集齐 `count` 块后写盘。
- 丢弃：retain 消息、非法 `seq`/`count`、坏 base64、`count > MAX_CHUNKS`；未完成帧 10 分钟无新块超时；同时在途最多 64 帧 / 64 MB，超限淘汰最旧。

## 生产者 API（固件侧）

头文件 `firmware/components/image_upload/include/image_upload.h`：

```c
void   image_upload_init(void);
bool   image_upload_enqueue(const char *id, const uint8_t *data, size_t len);
void   image_upload_prime(void);                  // 灌入 flash 内嵌自测图片

image_frame_t *image_upload_pop(void);
void   image_upload_release(image_frame_t *frame);
size_t image_upload_queued(void);
size_t image_upload_dropped_oldest(void);
size_t image_upload_alloc_failures(void);
void   image_upload_clear(void);

typedef struct {
    char id[33];       // ≤32 字符，[A-Za-z0-9._-]，建议带扩展名
    uint8_t *data;     // 入队拷贝到堆；自测素材直接指向 flash
    size_t   len;      // 0 < len ≤ IMAGE_FRAME_MAX（8 MiB）
    bool     owned;    // 内部使用：release 时是否 free(data)
} image_frame_t;
```

- 入队时拷贝数据，调用后可释放入参 buffer；队列 1 槽，队满先释放最旧帧再拷贝新帧；基于 FreeRTOS 队列，任意任务可调用。
- 截帧示例：`if (n > 0) image_upload_enqueue("frame-0001.jpg", jpeg, n);`
- `image_upload_prime()` 按队列容量轮转灌入 `firmware/figs/` 自测素材（直接引用 flash，不占堆），用于无真实视频源时端到端验证。
- 仅 `CONFIG_APP_ROLE_MICRO_UAV` 编译 `image_upload` 与 `mqtt_serial` 图片逻辑；L2/L3/root 不携带图片队列与编码缓冲。

## 消费与落盘

```
<image_dir>/<node_id>/<name>
例：runtime/ugv-root/received/micro-001/depth-009446.dpt
    runtime/ugv-root/received/micro-001/depth-009446.png
    runtime/ugv-root/received/micro-001/latest.png
```

- `image_dir` 来自配置，`node_id` 取自 topic；文件名与节点名均通过安全名校验（`^[A-Za-z0-9._-]{1,64}$`），拒绝路径穿越。
- `.dpt` 写盘后由 `depth_render.py` 校验 DPT CRC 并渲染 216×168 RGB PNG，同时原子替换 `latest.png`；非法 DPT 保留原 `.dpt`、跳过渲染并记录 warning。
- 每次写盘后按总大小清理：超过 `MAX_TOTAL_BYTES=256 MiB` 时按 mtime 从旧到新删除，刚写入文件与 `latest.png` 始终保留；同名文件覆盖不重复累积。
- 人工检查：`ls -lt runtime/ugv-root/received/micro-001/ | head`、`stat runtime/ugv-root/received/micro-001/latest.png`。

## 配置与部署

- `image_dir` 默认值：`config/ugv-root.dev.toml`、`config/ugv.example.toml` 为 `../runtime/ugv-root/received`；`config/ugv.jetson.example.toml` 为 `/var/lib/changan/received`；当前 Jetson 部署为 `<repo>/runtime/ugv-root/received`。
- ACL：生产者已授权写 `mesh/v1/nodes/<id>/image`，控制器读 `mesh/v1/nodes/+/image`；配置变更后运行 `python tools/provision_mqtt.py`（或 `configure_broker.py`）重生成 `runtime/ugv-root/acl.conf`。
- 部署：重生成 ACL → 编译烧录叶子固件（`python tools/lab.py --role micro_uav --node-id micro-001 build`，由使用者执行）→ 启动 broker 与 UGV Service，节点上线后自动上传落盘。

## 内存与吞吐约束

- 队列 1 槽加正在发送的 `image_current`，最多驻留 2 帧（约 30 KB 堆）；队满在拷贝新帧前释放旧帧。
- MQTT 未就绪时不入队（`offline_skip`）；断线释放当前帧并清队列；初始化前要求最大连续空闲块 ≥24 KB，避免第三方客户端空指针。
- 静态/出站缓冲：`IMAGE_JSON_MAX=12288`、MQTT `buffer.out_size=12288`、`IMAGE_CHUNK=8192`、图片 QoS0；C6 目标将 mbedTLS IN/OUT content 与 USB-Serial/JTAG TX ring 均降为 8 KiB。
- Apollo 每秒诊断帧由 `apollo_link_frame_is_diag()` 过滤，不占用上行带宽、不落成 `depth-*.dpt`；实际上行约 1.9–2 帧/s。
- 每 tick 发一个分块，流式期间 tick 5 ms。统计日志：`IMG_STAT done= queued= drop_oldest= alloc_fail= diag_skip= offline_skip= heap_free= heap_largest=`。

## 当前验收状态

- 端到端深度链路已跑通：`VL53L9 → Apollo → micro-001 → uav-001 → ugv-001 → ugv-root → 本地 WSL 主机`；主机持续生成 `.dpt`、同名 `.png` 和 `latest.png`，约 2 帧/s，`/api/v1/health` 为 `broker_connected=true`。
- 30 分钟长稳：无复位/panic/OOM/串口错误，健康检查 60/60；C6 `heap_min=21576`、`queued_max=1`、`drop_oldest=0`、`alloc_fail=0`、`bad_len=0`、`bad_crc=0`；`IMG_DONE bytes=14918 chunks=2` 典型 14–20 ms；主机新增 3476 对文件（约 1.93 帧/s），观察结束时 3814 对（75.9 MB），`latest.png` 最大陈旧 0.62 s。
- 全量 host 测试 255 项通过（激活 ESP-IDF 6.1、绕过本机代理）。
- 剩余边界：MIPI CSI/D-PHY 受不能修改硬件约束未打通，继续使用 I²C 回读约 2 帧/s 路径；断线/重启丢在途帧已确认属正常行为；可选参数 `CAB_DIST_SCALE` 与 `CAB_ALGO_SCALE.amb_att` 待后续核对。
- 后续扩展：接入真实视频截帧（调用 `image_upload_enqueue()`）、统一帧 `id` 命名规范、按需提升上行速率。

本文档随代码同步维护；接口字段以 `image_upload.h` 与 `image_sink.py` 为准。

## VD55G1 本地读图

在 Apollo 选择 VD55G1，叶子 C6 使用支持格式 5 的固件。两端均需更新。采集端使用 I2C1 和 12 MHz XCLK，按 30 fps 参数初始化传感器，用 Pipe1 拍摄单帧。每行缓冲为 832 字节，仅发送其中的 804 个有效像素。C6 经 USB 转发分片，不缓存整张图，也不将图片送入深度图 MQTT 队列。

在本目录下运行 `bash tools/WATCH-APOLLO-LINK.sh --port <串口> --once`，或去掉 `--once` 持续监看。watch 启动时会清空 `../apollo-camera/tools/figures/`，请先备份需要保留的图片。完整照片保存为 `vd55g1_*.png`，分辨率 804×704，每像素 8 位灰度。

| SPI 字节偏移 | 格式 5 的内容 |
|---|---|
| 0、1 | 魔数 0x01、格式 5（L9 使用 3，旧版 140×105 预览使用 4） |
| 2、6、10 | 三个小端 uint32，依次为图片序号、采集时间毫秒、固定载荷长度 14900 |
| 14–17 | 四个字节，依次为分片序号 0–39、总片数 40、本片行数、保留 0 |
| 18–14913 | 逐行 Y8，前 39 片各 18 行，末片 2 行，余下填零 |
| 14914–14917 | 前 14914 字节的 CRC32，小端，与 L9 相同 |
| 14918–14919 | SPI 对齐填零，USB 转储省略这两个字节 |

先更新 WATCH 脚本，再更新叶子 C6，最后更新 Apollo 应用。新脚本兼容旧版 Base64 分片。新 C6 仅对格式 5 启用二进制，格式 3、4 和诊断包仍使用原有文本转储。不要用旧脚本读取新二进制分片。

C6 将校验通过的分片送入 USB 队列。首个格式 5 分片到达后，如果申请第二块缓冲后预计仍有超过 32 KiB 内部堆，则启用双缓冲。缓冲用尽时接收任务继续处理 SPI 并累计排队丢片。面板的写入峰值为上个统计周期内单片写入驱动的最长耗时，包含等待驱动缓冲的时间。

每片 14918 字节按 512 字节分为 30 条记录。每条依次为 LF、00 59 35（十六进制）、0x40 加从零开始的记录编号、转义后的数据、LF。数据中的 0A 和 1B 分别转义为 1B 2A 和 1B 3B。记录之间允许插入日志。主机按编号和长度恢复数据，再校验 DPT CRC32。缺块后从下一个编号 0 恢复。主机按图片序号和采集时间戳重组，忽略重复片，只保存集齐 40 片的图片。

Apollo 当前试验配置以 `CAMERA_TILE_PERIOD_MS=30U` 控制相邻分片起始时间，将打包及同步 SPI 耗时计入周期。40 片的名义周期合计 1.2 秒，实际还受 SPI、打包、采集和调度耗时限制。40 ms 配置曾实测平均 1.64 秒/张。超时后至少让出一个系统节拍，不补发突发流量。旧编译选项 `CAMERA_TILE_INTERVAL_MS` 优先，含义仍为发完一片后的固定等待时间。Power Deck 没有 MISO 或 READY 线，无法自动请求重传或按 USB 拥塞反馈调速。

连续监看至少 60 秒，比较完整图片落盘率，以及排队丢片、写失败、主机坏片、SPI 长度错误和 CRC 错误的增量。中途接入可能导致首张缺片。30 ms 对应每秒约 33.3 片，单是 DPT 数据就需要约 497267 字节/秒，实际还需转义、日志和采集时间。若错误计数增长或整图落盘变慢，先将周期恢复为 40 ms，或用 `CAMERA_TILE_INTERVAL_MS=150U` 恢复原等待。

分片序号 255 表示错误报告。偏移 15 为失败阶段，18、22、26 为小端 32 位的有符号返回码、DCMIPP 错误码和 CSI SR0。watch 显示失败阶段，不将错误包作为图像保存。

运行 `bash tools/WATCH-APOLLO-LINK.sh --selftest` 可离线检查 L9、灰度预览、全尺寸分片重组和 PNG 像素。
