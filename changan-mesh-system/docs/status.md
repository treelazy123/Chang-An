# 验收状态

## 方案与测试基线

- 当前采用唯一四层方案：`ugv-root → ugv → uav → micro_uav`；终端仅使用本地 HTTP/WebSocket，节点使用本地 MQTT/TLS 与 MUX1 隧道。
- 后台负责管理准入、授权、撤销和任务，不另设认证代理程序。
- 主机回归覆盖 JSON 合同、四角色配置、身份增量登记、证书/ACL、USB 通道、任务持久化、重启对账、HTTP/WS 终端和授权撤销；隔离集成测试使用临时 Broker 与主机执行器，不访问现场 Broker 或 COM 口，不替代实物验收。
- 主机全量回归：激活 ESP-IDF 6.1 且 `NO_PROXY=127.0.0.1,localhost` 时，`uv run --locked python tools/run_tests.py` 共 **255 项全部通过**。

## 当前实物验收

- **端到端链路已跑通**：`VL53L9 → Apollo(STM32N657) → micro-001 → uav-001 → ugv-001 → ugv-root → 本地 WSL 主机（Jetson）`。主机 `runtime/ugv-root/received/micro-001/` 持续收到 14918 B `depth-*.dpt` 并自动生成同名 PNG 与 `latest.png`，约 2 帧/s；`/api/v1/health` 返回 `broker_connected=true`。
- **S31 角色**：`ugv-001` 与 `ugv-root` 已烧录；root 数据口挂回 WSL 后桥接稳定 `OPEN channel=0/1/2`。CP210x 烧录口已移除。
- **C6 内存与上传**：`micro-001` 已启用 8192 B 分块、12 KB JSON/出站缓冲、图片 QoS0、1 槽队列、8 KB USB TX ring 与 8 KB mbedTLS IN/OUT content；实测 `STATUS heap=87908–88076`、`heap_min=21576`、`IMG_STAT queued_max=1 drop_oldest=0 alloc_fail=0`。
- **30 分钟长稳观察**：连续 30 分钟无复位/panic/OOM/串口错误，健康检查 60/60；`bad_len=0`、`bad_crc=0`；Apollo 帧率均值 2.91/s（含每秒诊断帧），`IMG_DONE bytes=14918 chunks=2` 典型 14–20 ms；主机新增 3476 对 `.dpt/.png`（约 1.93 帧/s），观察结束时 3814 对（75.9 MB），`latest.png` 最大陈旧 0.62 s、无坏样本。
- **图片渲染**：`ImageSink` 对 DPT 校验 CRC 后自动渲染 216×168 PNG，并原子维护 `latest.png`；`depth_render.py` 为纯标准库实现，无 Pillow 依赖。

## 未完成与已知边界

- **MIPI CSI/D-PHY 未打通**：受“不能修改硬件”约束，当前使用 I²C 回读约 2 帧/s 的稳定路径；仅在未来需要时继续纯软件单变量排查。
- **QoS0 断线丢帧**：断线或主机重启时在途/排队帧丢失已确认为正常行为，不实现重传/持久化。
- **可选参数核对**：`CAB_DIST_SCALE` 与 `CAB_ALGO_SCALE.amb_att` 仍待后续确认，不影响当前链路和帧率。
- **代码状态**：工作区存在未提交改动，需确认后再 review/commit。
