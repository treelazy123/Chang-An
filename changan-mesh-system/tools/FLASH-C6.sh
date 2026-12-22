#!/usr/bin/env bash
# Build and flash one enrolled node from the local WSL/Linux host.
# The C6 USB-JTAG port is located by /dev/serial/by-id so ttyACM numbering may change.

# Examples:
#   tools/FLASH-C6.sh --role ugv_root  --node-id ugv-root
#   tools/FLASH-C6.sh --role ugv       --node-id ugv-001
#   tools/FLASH-C6.sh --role uav       --node-id uav-001
#   tools/FLASH-C6.sh --role micro_uav --node-id micro-001

set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ROLE=micro_uav
NODE_ID=micro-001
PORT=
MAC=
ACTION=flash
EXTRA=()

usage() {
  cat <<'EOF'
Usage: tools/FLASH-C6.sh [options]

  --role ROLE        ugv_root | ugv | uav | micro_uav (default: micro_uav)
  --node-id ID       enrolled node id (default: micro-001)
  --port PATH        explicit serial port; otherwise auto-detect
  --mac MAC          pick one C6 by MAC when several are attached
  --build            build only (no serial port needed)
  --monitor          open idf.py monitor after resolving the port
  --dry-run          print the lab.py plan without building or opening serial
  --reset-config     pass --reset-config to lab.py
  --list-ports       list detected Espressif USB-JTAG ports and exit
  -h, --help         show this help

Auto-detection order:
  1. --port
  2. /dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_<MAC>
  3. under WSL, attach usbipd-win device 303a:1001 first
EOF
}

list_ports() {
  local found=0
  shopt -s nullglob
  local links=(/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*)
  shopt -u nullglob
  for link in "${links[@]}"; do
    echo "$link -> $(readlink -f "$link")"
    found=1
  done
  if [[ $found -eq 0 ]]; then
    echo "No Espressif USB-JTAG port in /dev/serial/by-id" >&2
    return 1
  fi
}

attach_wsl_device() {
  command -v usbipd.exe >/dev/null 2>&1 || return 0

  local busid state
  while IFS= read -r line; do
    [[ $line == *303a:1001* ]] || continue
    busid=$(awk '{print $1}' <<<"$line")
    if grep -qi 'not shared' <<<"$line"; then
      echo "usbipd: $busid is not shared yet; run once with administrator rights:" >&2
      echo "  usbipd.exe bind --busid $busid" >&2
      return 3
    fi
    if grep -qi 'attached' <<<"$line"; then
      echo "usbipd: $busid already attached" >&2
      return 0
    fi
    echo "usbipd: attaching $busid to WSL" >&2
    usbipd.exe attach --wsl --busid "$busid" >&2
    for _ in $(seq 1 30); do
      shopt -s nullglob
      local links=(/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*)
      shopt -u nullglob
      [[ ${#links[@]} -gt 0 ]] && return 0
      sleep 0.5
    done
    echo "usbipd: attached $busid but no /dev/serial/by-id entry appeared" >&2
    return 4
  done < <(usbipd.exe list 2>/dev/null)

  echo "usbipd: no ESP32 USB-JTAG device (303a:1001) reported by Windows" >&2
  return 5
}

resolve_port() {
  local -a links=() picks=()
  shopt -s nullglob
  links=(/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*)
  shopt -u nullglob

  if [[ ${#links[@]} -eq 0 ]]; then
    attach_wsl_device || return $?
    shopt -s nullglob
    links=(/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*)
    shopt -u nullglob
  fi

  for link in "${links[@]}"; do
    if [[ -z $MAC || ${link,,} == *"${MAC,,}"* ]]; then
      picks+=("$link")
    fi
  done

  if [[ ${#picks[@]} -eq 1 ]]; then
    PORT=${picks[0]}
    return 0
  fi
  if [[ ${#picks[@]} -eq 0 ]]; then
    echo "No C6 USB-JTAG port matched${MAC:+ MAC $MAC}" >&2
    list_ports >&2 || true
    return 1
  fi
  echo "Several C6 boards are attached; pass --mac or --port:" >&2
  printf '  %s\n' "${picks[@]}" >&2
  return 1
}

while [[ $# -gt 0 ]]; do
  case $1 in
    --role) ROLE=$2; shift 2 ;;
    --node-id) NODE_ID=$2; shift 2 ;;
    --port) PORT=$2; shift 2 ;;
    --mac) MAC=$2; shift 2 ;;
    --build) ACTION=build; shift ;;
    --monitor) ACTION=monitor; shift ;;
    --dry-run) ACTION=build; EXTRA+=(--dry-run); shift ;;
    --reset-config) EXTRA+=(--reset-config); shift ;;
    --list-ports) list_ports; exit $? ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

ACTIVATE=$HOME/.espressif/tools/activate_idf_v6.1.1.sh
if [[ -f $ACTIVATE ]]; then
  # The EIM activation script trips on set -u/-e while sourcing the venv.
  set +eu
  # shellcheck disable=SC1090
  source "$ACTIVATE" >/dev/null 2>&1
  set -eu
fi
if [[ -z ${IDF_PATH:-} ]]; then
  echo "ESP-IDF not active. Install v6.1.1 or source $ACTIVATE first." >&2
  exit 2
fi

PY=$ROOT/.venv/bin/python
if [[ ! -x $PY ]]; then
  echo "Missing $PY; run: cd $ROOT && uv sync --locked" >&2
  exit 2
fi

if [[ $ACTION != build && ${EXTRA[0]:-} != --dry-run ]]; then
  [[ -n $PORT ]] || resolve_port
fi

ARGS=("$ROOT/tools/lab.py" --role "$ROLE" --node-id "$NODE_ID")
case $ACTION in
  build) ARGS+=(build) ;;
  monitor) ARGS+=(--port "$PORT" monitor) ;;
  flash) ARGS+=(--port "$PORT" flash) ;;
esac
ARGS+=("${EXTRA[@]}")

echo "Node: $NODE_ID ($ROLE)"
[[ -n $PORT ]] && echo "Port: $PORT"
echo "Action: $ACTION"
exec "$PY" "${ARGS[@]}"
