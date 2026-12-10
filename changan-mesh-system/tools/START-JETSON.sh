#!/usr/bin/env bash
# 一键启动根节点后台三件套（本地当作 Jetson）：
#   Mosquitto(:8883) -> UGV Service(:8080) -> USB 串口桥接(S31 根 OTG 口)
# 顺序固定 Broker -> Service -> Bridge；Ctrl+C 逆序收掉三个进程。
# 每次自动重生成 broker 配置与 ACL，保证 max_packet_size 16384 与 image 主题。
# S31 根 OTG 数据口走 by-id 自动探测；找不到时自动 usbipd attach（与 FLASH 脚本一致）。
#
# 用法:
#   tools/START-JETSON.sh                 # 自动找 S31 根 OTG 口并启动
#   tools/START-JETSON.sh --list-ports    # 只列出检测到的 S31 根 OTG 口
#   tools/START-JETSON.sh --port <BYID>   # 手动指定 S31 根 OTG 数据口
#   tools/START-JETSON.sh --no-regen      # 跳过 broker 配置/ACL 重生成
#   tools/START-JETSON.sh --http-host IP  # 覆盖 Service 绑定地址(默认 127.0.0.1)

set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"

PORT=
HTTP_HOST=127.0.0.1
HTTP_PORT=8080
BROKER_PORT=8883
REGEN=1

usage() {
  cat <<'EOF'
Usage: tools/START-JETSON.sh [options]

One-click start of the root host (local-as-Jetson): Mosquitto -> UGV Service -> USB bridge.
Ctrl+C stops all three in reverse order.

Options:
  --port BYID       S31 root OTG data port (auto-detected when omitted)
  --http-host IP    UGV Service bind address (default 127.0.0.1)
  --http-port PORT  UGV Service HTTP port (default 8080)
  --no-regen        skip regenerating broker config + ACL
  --list-ports      list detected S31 root OTG ports and exit
  -h, --help        show this help
EOF
}

s31_otg_links() {
  compgen -G '/dev/serial/by-id/usb-Espressif_Chang-An_UGV_Root_*-if00' 2>/dev/null || true
}

list_ports() {
  echo "S31 root OTG (data port):"
  local -a links=()
  mapfile -t links < <(s31_otg_links)
  if [[ ${#links[@]} -eq 0 ]]; then
    echo "  (none)"
  else
    for link in "${links[@]}"; do echo "  $link -> $(readlink -f "$link")"; done
  fi
}

attach_s31_otg() {
  local vidpid=303a:4003 label="S31 root OTG"
  command -v usbipd.exe >/dev/null 2>&1 || return 0
  local attached=0 busid
  while IFS= read -r line; do
    [[ $line == *"$vidpid"* ]] || continue
    busid=$(awk '{print $1}' <<<"$line")
    if grep -qi 'not shared' <<<"$line"; then
      echo "usbipd: $busid ($label) is not shared; run once with administrator rights:" >&2
      echo "  usbipd.exe bind --busid $busid" >&2
      return 3
    fi
    if grep -qi 'attached' <<<"$line"; then
      attached=1
      continue
    fi
    echo "usbipd: attaching $busid ($label) to WSL" >&2
    usbipd.exe attach --wsl --busid "$busid" >&2
    attached=1
  done < <(usbipd.exe list 2>/dev/null)
  if [[ $attached -eq 0 ]]; then
    echo "usbipd: no $label device ($vidpid) reported by Windows" >&2
    return 5
  fi
}

port_in_use() {
  (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null
}

while [[ $# -gt 0 ]]; do
  case $1 in
    --port) PORT=$2; shift 2 ;;
    --http-host) HTTP_HOST=$2; shift 2 ;;
    --http-port) HTTP_PORT=$2; shift 2 ;;
    --no-regen) REGEN=0; shift ;;
    --list-ports) list_ports; exit 0 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

command -v mosquitto >/dev/null 2>&1 || { echo "未找到 mosquitto，先执行: sudo apt install -y mosquitto mosquitto-clients" >&2; exit 2; }
[[ -x .venv/bin/ugv-service && -x .venv/bin/ugv-serial-bridge ]] || { echo "缺 .venv 入口，先执行: cd $ROOT && uv sync --locked" >&2; exit 2; }
[[ -f secrets/ca.pem ]] || { echo "缺 secrets/ca.pem；凭据不应缺失" >&2; exit 2; }

if [[ $REGEN -eq 1 ]]; then
  .venv/bin/python tools/configure_broker.py \
    --inventory config/nodes.json \
    --output runtime/ugv-root/mosquitto.conf \
    --acl-file runtime/ugv-root/acl.conf
fi

if port_in_use "$BROKER_PORT"; then
  echo "端口 $BROKER_PORT 已被占用，可能已有一份后台在跑；先停掉再启动。" >&2; exit 2
fi
if port_in_use "$HTTP_PORT"; then
  echo "端口 $HTTP_PORT 已被占用，可能已有一份后台在跑；先停掉再启动。" >&2; exit 2
fi

if [[ -z $PORT ]]; then
  mapfile -t links < <(s31_otg_links)
  if [[ ${#links[@]} -eq 0 ]]; then
    attach_s31_otg || exit 2
    for _ in $(seq 1 30); do
      mapfile -t links < <(s31_otg_links)
      [[ ${#links[@]} -gt 0 ]] && break
      sleep 0.5
    done
  fi
  if [[ ${#links[@]} -eq 1 ]]; then
    PORT=${links[0]}
  elif [[ ${#links[@]} -gt 1 ]]; then
    echo "Several S31 root OTG ports are attached; pass --port:" >&2
    printf '  %s\n' "${links[@]}" >&2
    exit 2
  else
    echo "No S31 root OTG port appeared" >&2
    exit 2
  fi
fi

mkdir -p runtime/ugv-root
MOSQ_LOG=runtime/ugv-root/mosquitto.log
SVC_LOG=runtime/ugv-root/service.log
BRIDGE_LOG=runtime/ugv-root/bridge.log

mosquitto -c runtime/ugv-root/mosquitto.conf >>"$MOSQ_LOG" 2>&1 &
MOSQ_PID=$!

.venv/bin/ugv-service --config config/ugv-root.dev.toml \
  --http-host "$HTTP_HOST" --http-port "$HTTP_PORT" >>"$SVC_LOG" 2>&1 &
SVC_PID=$!

.venv/bin/ugv-serial-bridge --port "$PORT" --ugv-id ugv-root >>"$BRIDGE_LOG" 2>&1 &
BRIDGE_PID=$!

_cleaned=0
cleanup() {
  [[ $_cleaned -eq 1 ]] && return
  _cleaned=1
  echo
  echo "停止后台 (bridge/service/mosquitto) ..."
  kill "$BRIDGE_PID" "$SVC_PID" "$MOSQ_PID" 2>/dev/null || true
  wait "$BRIDGE_PID" "$SVC_PID" "$MOSQ_PID" 2>/dev/null || true
}
trap cleanup INT TERM EXIT

echo
echo "三件套已启动（Ctrl+C 停止）"
echo "  Bridge 端口 : $PORT"
echo "  健康检查    : curl -s http://$HTTP_HOST:$HTTP_PORT/api/v1/health"
echo "  节点列表    : .venv/bin/ugv-console --base-url http://$HTTP_HOST:$HTTP_PORT --command list"
echo "  图片落盘    : ls -lt runtime/ugv-root/received/micro-001/"
echo "  日志        : tail -f $BRIDGE_LOG $SVC_LOG $MOSQ_LOG"
echo

wait || true
