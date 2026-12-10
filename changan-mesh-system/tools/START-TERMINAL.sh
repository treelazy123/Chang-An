#!/usr/bin/env bash
# 一键启动车机终端（GUI），连到根节点后台的 HTTP/WS。
# 默认 --base-url http://127.0.0.1:8080（本地当 Jetson 时的地址）；
# 真机部署时改 --base-url http://<JETSON_IP>:8080。
#
# 用法:
#   tools/START-TERMINAL.sh                       # 启动 GUI
#   tools/START-TERMINAL.sh --base-url URL        # 指定后台地址
#   tools/START-TERMINAL.sh --command "list"      # 命令行单条命令

set -euo pipefail

CAR_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../changan-car-terminal" && pwd)

BASE_URL=http://127.0.0.1:8080
CMD=

usage() {
  cat <<'EOF'
Usage: tools/START-TERMINAL.sh [options]

One-click start of the car terminal (GUI), talking to the root host over HTTP/WS.

Options:
  --base-url URL    backend address (default http://127.0.0.1:8080)
  --command CMD     run a single CLI command instead of the GUI (e.g. "list")
  -h, --help        show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case $1 in
    --base-url) BASE_URL=$2; shift 2 ;;
    --command) CMD=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

[[ -d $CAR_ROOT ]] || { echo "找不到车机终端仓库: $CAR_ROOT" >&2; exit 2; }
cd "$CAR_ROOT"
uv sync --locked

# WSL 需要 DISPLAY + LD_PRELOAD 才能正常显示中文；原生 Linux 可省略。
if grep -qi microsoft /proc/version 2>/dev/null || [[ -n ${WSL_DISTRO_NAME:-} ]]; then
  [[ -z ${DISPLAY:-} ]] && export DISPLAY=:0
  PRELOAD=
  for lib in /usr/lib/x86_64-linux-gnu/libtk8.6.so /usr/lib/x86_64-linux-gnu/libtcl8.6.so; do
    [[ -f $lib ]] && PRELOAD="${PRELOAD}${PRELOAD:+ }$lib"
  done
  [[ -n $PRELOAD ]] && export LD_PRELOAD="$PRELOAD"
fi

if [[ -n $CMD ]]; then
  uv run --locked python -m car_terminal --base-url "$BASE_URL" --command "$CMD"
else
  exec uv run --locked python -m car_terminal.gui --base-url "$BASE_URL"
fi
