# SPI 帧流服务设计方案

> 当前采集/链路状态、I²C 回读兜底与 MIPI CSI 零 HS 排查结论见 [`l9-apollo-c6-link-status.md`](l9-apollo-c6-link-status.md)。
> 当前 I²C 回读模式把 14742B 紧凑数据 + 58B 行填充 + 100B metadata 重排为本文所述相同的 14900B DPT 载荷（padding 含 DIAG 块）。
>
> 状态：设计提案。本文只描述方案，**未修改任何代码**。
> 对象：`Downloads/Apollo_base/Components/spi_stream`（当前实现 123 行）。
> 依据：`spi_stream.c`、`dpt_frame.h`、`spi_link_config.h`、`board_spi.h`、
> `Components/tof/Src/tof.c`、`Appli/Core/Inc/FreeRTOSConfig.h`、
> `Appli/Core/Src/app_freertos.c`。
> 数字约定：标注「推算」的为按常量计算的量级，未上板实测。

---

## 0. 结论先行

1. **该设计不改变线上字节，也不增加总线流量。** 一帧仍是 14920 B、6.25 MHz、
   19.1 ms。架构只把原本隐式的串行化（单任务独占）变成显式的互斥，并增加一次
   14.9 kB 的拷贝。
2. **真正的实时成本不在架构，而在阻塞式 `HAL_SPI_Transmit()`。** 它在传输期间
   占着 CPU 空转轮询，30 fps 下约 57% 的 CPU 时间花在这上面。这是本机实时性能
   的主要负担，与是否分层无关。
3. **带宽是硬约束。** 781.25 kB/s；深度 30 fps 已占 57.3%，留给其他数据源的
   只有约 11.1 kB/帧周期。这是算术，不是设计能优化的。
4. **DPT 是 Power Deck 侧的专用深度帧格式（format 3），不是通用标准。**
   通用的是「长度前缀 + 版本 + 元数据 + 载荷 + CRC」这个信封模式，以及把它
   抽象成 codec 的做法。
5. **做法的标准名称**：分层架构（Layered Architecture）+ 端口与适配器
   （Ports & Adapters，又称六边形架构）+ 依赖倒置 + 管道—过滤器；
   文档体裁按 arc42 / 4+1 视图组织。

---

## 1. 架构风格命名

| 风格 | 在本方案中的作用 | 落点 |
|---|---|---|
| 分层架构（Layered Architecture） | 规定依赖方向，上层依赖下层，下层不知道上层 | L0 HAL → L1 板级 → L2 链路 → L2.5 编码 → L3 门面 → L4 用例 |
| 端口与适配器（Ports & Adapters / Hexagonal） | 业务侧只认端口，硬件细节关在适配器里 | `spi_link` 只认 `board_spi_t`；`frame_stream` 只认 `frame_codec_t` |
| 依赖倒置（DIP） | 策略与传输互不依赖，都依赖抽象 | `dpt_codec` 不 include SPI 头；`spi_link` 不 include ToF 头 |
| 管道—过滤器（Pipeline / Pipes and Filters） | 一次发送被拆成可独立测试的加工阶段 | 采集 → 编码 → 组帧 → 传输 |
| 门面（Facade） | 对用例只暴露一个动词 | `frame_stream_send()` |
| 受保护对象（Guarded Object / Monitor） | 把「CS 拉低到拉高」这段临界区封装起来 | `spi_link_write()` 内部持锁 |

可以一句话概括为：**分层端口适配器架构下的一个帧流服务（Frame Streaming
Service）**。

它不是微内核，也不是事件驱动架构：本项目只有一个 SPI、一个 CS、最多两个
生产者，引入消息总线或插件注册表属于过度设计。

---

## 2. 逻辑视图

```
L4  用例层        tof.c                     camera_task.c
                     |                            |
                     v                            v
L3  门面层        frame_stream  ────────────  frame_stream
                  (每个生产者一个实例)         (独立实例)
                     |        \                   |
                     |         \--- codec -------+-- Strategy
                     v                            v
L2.5 编码层       dpt_codec.c                 camera_codec.c
                  (纯函数, 无 HAL)            (纯函数, 无 HAL)
                     \                            /
                      \___ frame_meta_t 契约 ____/
                     |
                     v
L2  链路层        spi_link  (互斥 + CS + 事务 + 统计)
                     |
                     v
L1  板级层        board_spi.h  (实例/引脚/AF/CS 极性/上限频率)
                     |
                     v
L0  平台层        HAL SPI + GPIO + RCC + RIF  (CubeMX 生成)
```

依赖规则只有一条：**箭头只能向下**。

- `dpt_codec` 不知道 SPI 存在，可以在 PC 上编译、跑单测；
- `spi_link` 不知道 ToF 存在，换一个传感器不用改；
- `tof.c` 不知道 CS 在哪个端口，换板不用改；
- `board_spi.h` 是唯一允许出现 `SPI5`、`GPIOF`、`GPIO_PIN_15` 的地方。

---

## 3. 组件规格

### 3.1 `board_spi`（L1，板级事实）

职责：把「这块板子的 SPI 长什么样」变成数据，不含行为。

```c
typedef struct {
    SPI_HandleTypeDef *hspi;      /* CubeMX 生成的句柄，不拥有 */
    GPIO_TypeDef      *cs_port;
    uint16_t           cs_pin;
    uint32_t           max_sck_hz;
    bool               cs_active_low;
} board_spi_t;

extern const board_spi_t g_board_spi;   /* 定义在 board_spi.c */
```

- 不初始化 GPIO/RCC/RIF：这些归 CubeMX（`.ioc`）或板级 bring-up；
- 不持锁、不发数据；
- 换板只改这一个文件。

### 3.2 `spi_link`（L2，链路事务）

职责：把「一次完整的片选事务」做成原子操作。

```c
typedef struct {
    const board_spi_t *bus;
    osMutexId_t        lock;        /* 保护 CS + 总线 + 统计 */
    uint32_t           timeout_ms;  /* 单次 HAL 调用超时 */
    spi_link_stats_t   stats;
    bool               ready;
} spi_link_t;

int  spi_link_init(spi_link_t *link, const board_spi_t *bus);  /* 内核启动前 */
int  spi_link_start(spi_link_t *link);                         /* osKernelInitialize 之后 */
int  spi_link_write(spi_link_t *link, const uint8_t *buf, size_t len);
int  spi_link_snapshot(const spi_link_t *link, spi_link_stats_t *out);
```

契约：

| 项 | 约定 |
|---|---|
| 前置 | `ready == true`；`buf != NULL`；`len <= UINT16_MAX` |
| 后置（成功） | 恰好一次 CS 有效区间；`stats.sent++`；返回 0 |
| 后置（失败） | CS 已回到无效电平；SPI 已 Abort；`stats.failed++`；返回负错误码 |
| 临界区 | 从 CS 有效到 CS 无效，包含 `HAL_SPI_Transmit` 与错误恢复 |
| 不做 | 不组帧、不拷贝、不解析、不决定发什么 |

这里就是「受保护对象」模式：**共享资源（总线 + CS）和它的锁被封装在同一个
对象里**，调用方无法只拿一半。

### 3.3 `frame_meta_t` / `frame_codec_t`（L2.5，策略接口）

```c
typedef struct {
    uint32_t sequence;
    uint32_t timestamp_ms;
    uint16_t format;      /* 由具体 codec 解释 */
    uint16_t flags;
} frame_meta_t;

typedef struct {
    size_t wire_size;     /* 该格式固定线上长度 */
    int  (*encode)(void *ctx, const uint8_t *payload, size_t payload_len,
                   const frame_meta_t *meta, uint8_t *wire);
} frame_codec_t;
```

- `encode` 是纯函数：相同输入必得相同字节，不碰 HAL、不碰全局；
- 输出长度固定，便于调用方静态分配 wire buffer；
- `ctx` 预留给「需要标定表/查找表」的格式，DPT 用不到时传 `NULL`。

### 3.4 `dpt_codec`（现有 `dpt_frame.h` 的策略化）

职责不变：填 14 B 头、算 CRC32、补零到 4 字节边界。变化只有两点：

1. 不再 `#include "spi_link_config.h"`——协议常量归协议自己；
2. 不再依赖 `SPI_TEST_PAYLOAD_SIZE` 这个「测试」语义的宏，长度由参数传入，
   上限由 codec 自己 `_Static_assert` 守住。

现有字段布局（`dpt_frame.h:47-64`）：

| 偏移 | 长度 | 字段 | 现值 |
|---|---|---|---|
| 0 | 1 | magic | `0x01` |
| 1 | 1 | format | `3` |
| 2 | 4 | sequence，小端 | 调用方给 |
| 6 | 4 | camera_ms，小端 | 调用方给 |
| 10 | 4 | payload_len，小端 | `14900` |
| 14 | 14900 | payload | 原始 CSI 帧 |
| 14914 | 4 | CRC32/ISO-HDLC | 覆盖 `[0, 14914)` |
| 14918 | 2 | padding | `0` |

### 3.5 `camera_codec`（第二个生产者出现时才写）

只在真正落地时新增，接口与 DPT 同构，头部可以自定（例如 12 B：magic
`0x02`、format、seq、timestamp、payload_len u16）。**在第二个 codec 出现前，
不引入函数指针表**——这是 Rule of Three 的边界：两份格式足以证明抽象成立，
零份或一份时抽象只是猜测。

### 3.6 `frame_stream`（L3，门面）

```c
typedef struct {
    spi_link_t       *link;
    const frame_codec_t *codec;
    void             *codec_ctx;
    uint8_t          *wire;
    size_t            wire_cap;
    size_t            max_payload_len;
    frame_stream_stats_t stats;
} frame_stream_t;

int frame_stream_send(frame_stream_t *s, const uint8_t *payload,
                      size_t payload_len, const frame_meta_t *meta);
```

顺序是设计的关键：

```
检查参数 → encode 到本流私有 wire（锁外） → spi_link_write（锁内） → 更新统计
```

**编码在锁外**，所以 CRC 与 memcpy 不会延长别人等锁的时间；**只有真正的
总线事务在锁内**，临界区因此等于「CS 低到 CS 高」，语义单一、易审计。

---

## 4. 运行时视图：一次传输

```
tof_task            frame_stream          dpt_codec           spi_link            HAL
   |                     |                    |                   |                 |
   |-- send(payload) --->|                    |                   |                 |
   |                     |-- encode --------->|                   |                 |
   |                     |<-- 14920 B --------|                   |                 |
   |                     |-- write(wire) ------------------------>|                 |
   |                     |                    |                   |-- lock ---------|
   |                     |                    |                   |-- CS low ------>|
   |                     |                    |                   |-- Transmit ---->| 19.1 ms
   |                     |                    |                   |<-- HAL_OK ------|
   |                     |                    |                   |-- CS high ----->|
   |                     |                    |                   |-- unlock -------|
   |<-- 0 ---------------|                    |                   |                 |
```

| 步骤 | 上下文 | 耗时量级（推算） | 失败处理 |
|---|---|---|---|
| 参数与长度检查 | 任务 | < 1 µs | 返回 `-EINVAL`，不碰总线 |
| encode（memcpy + CRC） | 任务，锁外 | 0.2–0.6 ms | 返回 `-EMSGSIZE` 等，不碰总线 |
| 取锁 | 任务 | 0（无竞争）/ 最长一个在途帧 | 超时返回 `-EBUSY`，丢帧 |
| CS 有效 + 传输 | 任务，锁内，CPU 忙等 | 19.1 ms | Abort、CS 回高、返回 `-EIO` |
| 释放锁 | 任务 | < 1 µs | — |

---

## 5. 并发视图

### 5.1 单核事实

Cortex-M55 单核，没有真正并行，只有抢占。因此「并发」在这里只意味着：

- 两个任务可能同时想用总线；
- 中断可能打断任务，但不会打断临界区（除非临界区关中断，本方案不关）；
- wire buffer 是每流私有，编码阶段无共享写。

### 5.2 共享点清单

| 资源 | 共享者 | 保护方式 |
|---|---|---|
| SPI5 外设 + CS | 所有流 | `spi_link.lock` |
| `spi_link.stats` | 写者持锁，读者任意 | 快照函数持锁拷贝 |
| `frame_stream.wire` | 仅所属任务 | 无需锁（单写者） |
| `frame_stream.stats` | 仅所属任务 | 无需锁 |
| DCMIPP 缓冲 | DMA 与 tof 任务 | snapshot 模式 + cache 维护 |

### 5.3 互斥与优先级

`FreeRTOSConfig.h:80` 已开 `configUSE_MUTEXES=1`，CMSIS-RTOS2 的
`osMutexNew(NULL)` 创建的是带优先级继承的互斥量。`tofTask` 是
`osPriorityHigh`（`app_freertos.c:64`），相机任务应低于它。

- 若相机先拿到锁：tofTask 阻塞，内核把相机临时提升到 tof 的优先级，
  相机不被其他中优先级任务插队，传完 19.1 ms 后释放；
- 优先级继承解决的是**无界反转**，不解决**19 ms 的等待本身**；
- 因此等待上限是一个在途帧，而不是「任意长」。

### 5.4 超时策略

| 策略 | 后果 | 建议 |
|---|---|---|
| 无限等待 | 持锁者若卡死，全体挂起 | 不用 |
| 等待 0 | 竞争即丢帧，统计噪声大 | 不用 |
| 有限等待（如 1 个帧周期） | 可预期地丢帧，系统仍活 | **采用** |

失败语义必须是「丢这一帧」，不是「重试」：深度帧有时效性，迟到的帧比没有更糟。

### 5.5 中断

`spi_link_write` 不关中断，DCMIPP/EXTI 中断仍可抢占。但**任务级**的 tof
处理会被这 19.1 ms 推迟。snapshot 模式保证这段推迟不会导致 DMA 覆写：
采集完一帧就停住，缓冲被冻结，直到重新挂载。

---

## 6. 数据与内存视图

| 缓冲 | 大小 | 所有者 | 生命周期 |
|---|---|---|---|
| `s_csi_buffer` | 14912 B，32 对齐 | DCMIPP DMA | 常驻，snapshot 冻结 |
| `s_frame_buffer` | 14912 B，32 对齐 | tof 任务私有 | 常驻，解析/发送用 |
| 每流 `wire` | 14920 B（4 对齐） | `frame_stream` | 常驻，编码输出 |
| `s_snapshot` | 54×42×4 = 9072 B | tof 任务 | 常驻，深度快照 |
| UART 组包缓冲 | 16+14900+9072+2 ≈ 23.99 kB | tof 任务 | 仅日志开启时生成 |

代价很直接：**每多一个生产者，多约 15 kB 常驻 RAM**。这不是架构开销，是
「线上格式要求 header 与 payload 连续」的必然结果——除非接收端支持 scatter，
否则必须有一块连续 wire。

对齐与 cache：

- `wire` 若将来交给 DMA，必须 32 B 对齐，并在发送前 `SCB_CleanDCache`；
- 当前阻塞式 CPU 发送不经过 DMA，`wire` 无需 cache 维护；
- `s_csi_buffer` 的 clean/invalidate 已由 `tof.c` 负责，codec 不碰。

**零拷贝的边界**：真正的零拷贝需要把 header 写进 payload 前的预留区，
这要求采集端知道线上格式，破坏分层。当前「一次拷贝换一层解耦」是划算的：
14.9 kB 的 memcpy 约几微秒，相对 19.1 ms 可忽略。

---

## 7. 实时性能分析

### 7.1 链路带宽

物理层：SCK = 6.25 MHz，8 bit/byte → **781.25 kB/s**。

| 场景 | 每帧字节 | 帧率 | 占用带宽 | 利用率 |
|---|---|---|---|---|
| 仅深度 | 14920 | 30 fps | 447.6 kB/s | **57.3%** |
| 仅深度 | 14920 | 52.4 fps | 781.25 kB/s | 100%（理论上限） |
| 深度 + 相机（14.8 kB） | 29720/周期 | 30 + 10 fps | 595.6 kB/s | **76.2%** |
| 深度 + 相机 | 29720/周期 | 30 + 20 fps | 743.6 kB/s | **95.2%** |
| 深度 + 0.56 MP RAW8 | 574920/周期 | 30 + 1 fps | 1007.6 kB/s | **129%，不可行** |

结论：

- 深度 30 fps 单独跑很宽裕；
- 相机加进来后，**10 fps 尚可，20 fps 已接近饱和，30 fps 不可能**；
- 全分辨率相机必须走别的通路（DCMIPP 直出、USB、以太网），不能挤这条 SPI。

### 7.2 单帧时间线（30 fps）

```
0 ms                 19.1 ms                       33.3 ms
|---- 14920 B 传输 ----|--------- 14.2 ms 空闲 --------|
                       ^                              ^
                  下一帧 DMA 已在采（已重挂）      下一帧完成事件
```

空闲 14.2 ms 内可塞约 **11.1 kB**，这正好是一个「小相机帧」的上限。

### 7.3 CPU 成本

| 项 | 量级（推算） | 说明 |
|---|---|---|
| `HAL_SPI_Transmit` 阻塞轮询 | **19.1 ms/帧** | 30 fps 下 57.3% CPU 被占用；这是最大项 |
| memcpy 14900 B | 数 µs | 与传输相比可忽略 |
| CRC32（nibble 表） | 0.2–0.6 ms | 14.9 kB × 约 10 指令/字节 |
| 互斥取/放 | 1–2 µs | 无竞争时 |
| 64 个 NOP | 约 0.1 µs | 可忽略 |
| 超时余量 | 最长 100 ms | `SPI_STREAM_TIMEOUT_MS`，总线卡死时的最坏阻塞 |

**这是回答「会不会影响本机实时性能」的核心**：架构本身几乎不花钱，但阻塞
发送把 CPU 按在地上 19.1 ms。若 tofTask 还要做后处理，M55 的负载会很高。
解法不是改分层，而是换传输方式（见 7.6）。

### 7.4 互斥等待的定量后果

设深度 30 fps（周期 33.3 ms），相机先抢到锁：

```
tof 等待 19.1 ms + 自己传输 19.1 ms = 38.2 ms > 33.3 ms
```

**必然晚一帧。** 优先级继承只能保证相机尽快传完，不能把 19.1 ms 变短。
所以「有第二个生产者」这件事本身，就要求做时间预算，而不是只加一把锁。

可行的手段（按代价从低到高）：

1. 相机降到 10 fps 或更小帧；
2. 给两个生产者分时隙（深度优先，相机只在空闲窗口发）；
3. 相机帧缩小到 ≤ 11 kB；
4. 提高 SCK（需接收端与走线支持）；
5. 相机换物理通路。

### 7.5 抖动来源

| 来源 | 量级 | 影响 |
|---|---|---|
| FreeRTOS tick | 1 ms（`configTICK_RATE_HZ=1000`） | 事件唤醒、超时精度 |
| `platform_wait_for_event` 的 `osDelay(1)` 轮询 | 0–1 ms | 帧处理起点抖动 |
| `HAL_GetTick` 时间戳 | 1 ms 分辨率 | `capture_ms` 精度 |
| 总线竞争 | 0–19.1 ms | 最大抖动项 |
| CS 建立/保持 | < 1 µs | 可忽略 |

### 7.6 降低 CPU 占用的路径

| 方案 | CPU | 复杂度 | 备注 |
|---|---|---|---|
| 现状：阻塞轮询 | 19.1 ms/帧 | 低 | 已验证，先保留 |
| `HAL_SPI_Transmit_DMA` + 完成信号量 | 接近 0 | 中 | wire 需 cache clean；缓冲在完成前不可复用 |
| 中断分块发送 | 低 | 中高 | 自己管 FIFO/CS，容易出错 |
| 专用低优先级发送任务 + 队列 | 低（任务仍阻塞） | 中 | 把等待从 tofTask 移走，tof 只入队 |

注意：DMA 只是把「CPU 忙等」变成「任务等信号量」，**总线时间不变**，
带宽与竞争结论完全不变。

---

## 8. DPT format 是什么，通用吗

### 8.1 它是什么

DPT 是 **Power Deck 接收端定义的深度帧传输格式**，当前版本 3。仓库里能确认
的只有宏名 `SPI_DPT_FORMAT` 和注释「Match DEPTH_TEST_FORMAT=3 in the Wi-Fi
Power Deck receiver」；**DPT 三个字母的完整展开仓库没有写**，以 Power Deck
固件为准，不要自行发明全称。

结构是「固定头 + 定长载荷 + CRC + 对齐填充」：

```
+--------+--------+------------------+------------------+--------------+
| magic  | format | sequence (u32 LE)| camera_ms (u32)  | payload_len  |
| 1 B    | 1 B    | 4 B              | 4 B              | 4 B          |
+--------+--------+------------------+------------------+--------------+
| payload 14900 B (RAW8 CSI: 100 x 149)                                  |
+------------------------------------------------------------------------+
| CRC32 4 B (覆盖头+载荷) | pad 2 B |
+-----------------------------------+
总计 14920 B = 3730 个 32 位字
```

### 8.2 是不是通用结构

**不是。** 判断标准有三条，它三条都不满足：

| 通用协议特征 | DPT |
|---|---|
| 自描述（接收方可按类型跳过未知字段） | 否，字段位置写死 |
| 可扩展（未知版本可兼容） | 否，format=3 两端硬编码，改长度要同步改接收端 |
| 标准化组织/公开规范 | 否，Power Deck 私有 |

**通用的是模式，不是字节**：

- 「magic + version + length + metadata + payload + checksum」是通用的**信封
  模式**（framing）；
- 「把信封做成可替换的 codec」是通用的**设计手法**；
- 具体的 0x01/3/14900 只对 Power Deck 有意义。

所以正确的复用姿势是：`frame_codec_t` 留在工程里，`dpt_codec.c` 跟着
Power Deck 走；换一个接收端就换一个 codec，链路层一行不改。

---

## 9. `(n + 3U) & ~(size_t)3U` 剖析

### 9.1 语法

按 C 的优先级从高到低拆：

```
(n + 3U) & ~(size_t)3U
   │  │      │   │
   │  │      │   └── 3U：unsigned int 字面量，值为 3
   │  │      └────── (size_t)：强制类型转换，把 3 转成 size_t 宽度
   │  │              ~：按位取反（一元运算符，优先级高于 &）
   │  └───────────── +：算术加（优先级高于 &）
   └──────────────── 括号：先算 n + 3U
```

等价写法：

```c
(size_t)(n + 3U) & ~((size_t)3U)
```

两个关键点：

1. `3U` 的 `U` 保证是无符号运算。有符号溢出在 C 里是未定义行为；无符号
   溢出是良定义的模 2^N 回绕。
2. `(size_t)` 保证掩码宽度跟 `n` 一致。在 64 位主机上，`~3U` 是 32 位的
   `0xFFFFFFFC`；`~(size_t)3U` 才是 64 位的 `0xFFFFFFFFFFFFFFFC`。

### 9.2 计算

`~(size_t)3U` 把低两位清零，其余位全 1：

```
3U            = ...0000 0000 0000 0011
~(size_t)3U   = ...1111 1111 1111 1100
```

再与 `n + 3` 相与，效果是**把低两位抹掉**，即向下取整到 4 的倍数。
因为分子先加了 3，向下取整就变成**向上取整**：

```
(n + 3) & ~3  ≡  smallest multiple of 4 ≥ n
```

逐步示例（8 位示意）：

| n | n+3 | 二进制 | & ~3 | 结果 |
|---|---|---|---|---|
| 0 | 3 | 0000 0011 | 0000 0000 | 0 |
| 1 | 4 | 0000 0100 | 0000 0100 | 4 |
| 2 | 5 | 0000 0101 | 0000 0100 | 4 |
| 3 | 6 | 0000 0110 | 0000 0100 | 4 |
| 4 | 7 | 0000 0111 | 0000 0100 | 4 |
| 5 | 8 | 0000 1000 | 0000 1000 | 8 |
| 14914 | 14917 | — | — | 14916 |
| 14918 | 14921 | — | — | **14920** |
| 14920 | 14923 | — | — | 14920 |

工程里的实际用途（`spi_link_config.h:10`）：

```c
#define SPI_TEST_FRAME_SIZE ((SPI_DPT_FRAME_SIZE + 3U) & ~3U)
```

`14 + 14900 + 4 = 14918`，补到 **14920**，正好是 4 的倍数（3730 个字），
便于 DMA、memcpy 和接收端按字对齐处理；多出的 2 字节由
`dpt_frame_finalize()` 填 0。

### 9.3 边界与陷阱

| 陷阱 | 说明 | 对策 |
|---|---|---|
| 只对 2 的幂有效 | 对齐到 6 时 `~5` 不是干净掩码 | 非 2 的幂用 `((n + a - 1) / a) * a` |
| 溢出 | `n > SIZE_MAX - 3` 时回绕，可能算出 0 | 先判 `n > SIZE_MAX - 3` 再算 |
| 有符号数 | 对有符号负数右移/取反语义易错 | 全程 `size_t` + `U` 后缀 |
| 掩码宽度 | `~3U` 在 64 位下只有 32 位宽 | 写 `~(size_t)3` |
| 主机/目标宽度不同 | PC 上 64 位、M55 上 32 位 | 序列化尺寸用 `uint32_t`，不用 `size_t` |
| 可读性 | 位运算对新手不直观 | 封装 `align_up(x, a)` 并注释 |

编译器通常把它编译成两条指令（`add` + `and`），无分支，适合中断与热路径。

---

## 10. 质量属性场景

| 属性 | 场景 | 本方案的应对 |
|---|---|---|
| 性能 | 30 fps 深度，单帧 ≤ 20 ms | 编码锁外，临界区只含总线事务；wire 预分配 |
| 并发安全 | 两个任务同时发 | 单一 `spi_link` 互斥，CS 区间原子 |
| 可修改性 | 新增相机格式 | 新增一个 codec，链路与用例不动（OCP） |
| 可测试性 | PC 上验证 CRC/字段 | codec 是纯函数，无 HAL 依赖 |
| 可移植性 | 换板/换 SPI 实例 | 只改 `board_spi.c` |
| 可观测性 | 现场判断丢帧原因 | 每流 `attempted/sent/failed/skipped` + HAL 状态 |
| 可诊断性 | 总线卡死 | 有限超时 + Abort + CS 强制回高 |
| 内存确定性 | 无堆 | 全静态分配，尺寸编译期 `_Static_assert` |

---

## 11. 设计模式清单

### 11.1 实际使用

| 模式 | 落点 | 解决什么 | 不用的后果 |
|---|---|---|---|
| Facade（门面） | `frame_stream_send` | 用例只看到一个动词 | 用例要知道编码、CS、HAL 顺序 |
| Strategy（策略） | `frame_codec_t` + DPT/Camera 两个实现 | 格式可替换 | `if (is_camera)` 长进链路层 |
| Adapter（适配器） | `board_spi`、codec | 把 HAL 句柄/引脚、领域帧适配成统一接口 | HAL 类型泄漏到用例 |
| Constructor Injection（构造注入） | `spi_link_init(link, bus)`、`frame_stream` 的 cfg | 依赖显式、可替换、可测试 | 全局变量隐式耦合 |
| Guarded Object / Monitor（受保护对象） | `spi_link` + mutex | 共享资源与锁同封装 | 调用方忘记加锁 → CS 交叠 |
| Dependency Inversion（依赖倒置） | 链路不依赖协议，协议不依赖链路 | 双向解耦 | 改协议要重编译链路 |
| Information Hiding（信息隐藏） | wire buffer 私有 | 防止外部改写在途数据 | 发送中出现撕裂帧 |
| Design by Contract（契约式设计） | 前置/后置/错误码表 | 失败可预期 | 静默错误、难定位 |

补充的工程原则：

- **SRP**：init 只做 bring-up，send 只做事务，codec 只做字节；
- **OCP**：加格式不改链路；
- **LSP**：任何 codec 都能替换另一个而不破坏调用方；
- **ISP**：接口只有 `encode` 一个函数，不强迫实现用不到的方法；
- **KISS / YAGNI**：一个 SPI 就不做总线抽象层；
- **Rule of Three**：第二个 codec 出现才引入函数指针表。

### 11.2 刻意不用

| 模式/做法 | 为什么不用 |
|---|---|
| Singleton（全局访问点） | 全局状态难测、难多实例；用组合根里的一个静态实例即可，不需要 `getInstance()` |
| Observer / 回调注册 | 每个流只有一个生产者，回调是多余间接层 |
| 完整生产者—消费者队列 | 当前同步发送已满足；等 DMA/多生产者冲突实测后再加 |
| 动态内存 / 对象池 | 帧长固定，静态分配更可预测 |
| 传输层 vtable（多总线） | 只有 SPI5，抽象是空转；`board_spi_t` 数据结构已足够 |
| 深继承 | C 项目，组合优于继承 |

---

## 12. 与几种替代方案对比

| 方案 | 优点 | 缺点 | 结论 |
|---|---|---|---|
| 直接用 HAL（现状） | 最短路径 | 用例承担组帧/CS/错误恢复；加第二个生产者就冲突 | 单生产者可接受，扩展性差 |
| 全局单例 + 全局锁 | 改动小 | 隐式依赖、不可测、锁与资源分离 | 不采用 |
| 完整消息总线 + 队列 | 解耦彻底 | 本项目规模不需要；增加 RAM 与调度复杂度 | 过度设计 |
| 本方案：分层 + 端口适配器 | 责任清晰、可测、扩展成本低 | 多一层函数调用、每流一份 wire | **采用** |

---

## 13. 构建与集成要点（`.ioc` 侧）

这部分不改变架构，但决定能否编译通过：

1. **SPI5 交给 CubeMX 生成**：`MX_SPI5_Init()` 产出 `hspi5`，`board_spi.c`
   只保存指针；删除 `spi_stream_init()` 里手写的 RCC/GPIO/`HAL_SPI_Init`。
2. **CS 仍手动**：NSS 配 `SPI_NSS_SOFT`，PA3 作为普通输出，由 `spi_link`
   拉低/拉高；不要用硬件 NSS。
3. **PA3 与 UART7_RX 冲突**：`Drivers/board/README.md` 把 PA3 规划为
   `UART7_RX`。二者只能选一个，需在 `.ioc` 里定案。
4. **RIF 单一来源**：`HAL_RIF_RISC_SetSlaveSecureAttributes(SPI5)` 与
   `HAL_GPIO_ConfigPinAttributes` 要么归 CubeMX，要么归板级 bring-up，
   不能两处都写。
5. **`HAL_SPI_MODULE_ENABLED` 单一来源**：`stm32n6xx_hal_conf.h` 与
   `makefile.targets` 的 `-D` 不能各说各话。
6. **`.project` 的 linkedResources 会在 Generate Code 后被重写**，新增源文件
   要重新登记。

---

## 14. 风险与未验证项

| 风险 | 影响 | 现状 | 建议 |
|---|---|---|---|
| 阻塞发送占 57% CPU | 后处理与其他任务被压缩 | 已知 | 先测负载，再决定 DMA |
| 双生产者 30+30 fps | 必然超期 | 算术可证 | 限制相机帧率/尺寸 |
| `SPI_STREAM_TIMEOUT_MS=100` | 卡死时阻塞 100 ms | 已知 | 按帧周期收紧 |
| 互斥超时策略 | 丢帧 vs 挂死 | 未定 | 定为「丢帧」 |
| wire 未走 DMA | 将来加 DMA 需 cache 维护 | 未发生 | 预留 32 B 对齐 |
| PA3 复用冲突 | UART 或 CS 二者失效 | 未定案 | `.ioc` 里先定 |
| 接收端格式锁死 | 改长度需同步升级 | 已知 | 用 format 版本号演进 |
| 64 NOP 的 CS 保持 | 接收端时序余量未知 | 未实测 | 用示波器量 t_CSH |
| 1 s 启动延时 | 上电慢 | 已知 | 确认是否为接收端需求，否则删 |

---

## 15. 演进路线

| 阶段 | 动作 | 验收 |
|---|---|---|
| 0 | 保持现状，采集 `g_spi_stream_stats` 与 CPU 负载 | 有基线数据 |
| 1 | 抽出 `board_spi` + `spi_link`，行为不变 | 线上字节逐字节一致；单测通过 |
| 2 | 引入 `frame_codec_t` + `dpt_codec` + `frame_stream` | 同上；tof 调用点只改一行 |
| 3 | 第二个生产者落地时新增 `camera_codec` | 链路层零改动 |
| 4 | 若实测 CPU/竞争超预算，改 DMA 或专用发送任务 | 截止期满足 |

---

## 16. ADR 摘要

| 编号 | 决策 | 理由 | 代价 |
|---|---|---|---|
| ADR-001 | 采用分层 + 端口适配器，不采用全局单例 | 可测、可扩展、依赖显式 | 多一层调用 |
| ADR-002 | 编码在锁外，锁只包 CS 区间 | 缩短临界区，降低等待 | 需要每流 wire |
| ADR-003 | 传输先用阻塞 HAL，暂不上 DMA | 已验证、改动小 | 19.1 ms CPU 占用 |
| ADR-004 | 每流私有 wire，不共享 | 避免编码期竞争 | 每流约 15 kB |
| ADR-005 | 互斥有限等待，失败即丢帧 | 保证系统存活 | 高峰期丢帧 |
| ADR-006 | codec 用函数指针，链路不用 | 两种格式已证明抽象成立 | 一次间接调用 |

---

## 17. 验证计划

1. **主机单测**：CRC 与 `zlib.crc32()` 对拍；字段偏移、长度、填充逐字节比对
   （现有 `tests/test_spi_protocol.py` 的路子）。
2. **黄金帧**：重构前后对同一输入生成 wire，`cmp` 必须完全一致。
3. **静态断言**：`wire_size`、`payload_len`、`UINT16_MAX`、缓冲对齐。
4. **板上统计**：`attempted/sent/failed`、`kernel_hz/sck_hz`、HAL 错误码。
5. **示波器**：CS 建立/保持、SCK 实际频率、帧间空隙。
6. **负载测试**：30 fps 连续跑 10 分钟，观察丢帧与温度/时钟漂移。

---

## 附录 A：一句话回答四个问题

- **影响实时性吗？** 架构本身几乎不；真正的成本是阻塞发送的 19.1 ms CPU
  和总线带宽；加第二个生产者后，互斥等待可达 19.1 ms，需做时间预算。
- **DPT 是什么？** Power Deck 的私有深度帧格式 3，固定 14920 B；不是通用
  标准，通用的是信封模式与 codec 抽象。
- **对齐表达式？** 先加 3，再把低两位置 0，得到不小于 n 的最小 4 的倍数；
  只适用于 2 的幂，注意溢出与掩码宽度。
- **这叫什么？** 分层端口适配器架构下的帧流服务；文档按 arc42/4+1 组织；
  用了 Facade、Strategy、Adapter、构造注入、受保护对象、依赖倒置。
