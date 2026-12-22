#!/usr/bin/env bash
# Build and flash the 2xS31 + 2xC6 deployment from the local WSL/Linux host.
# L1 ugv_root and L2 ugv are ESP32-S31, flashed over the on-board CP210x UART;
# L3 uav and L4 micro_uav are ESP32-C6, located by /dev/serial/by-id so ttyACM
# numbering may change. The S31 root owns the only MUX1 USB tunnel, so every
# non-root layer is built with --root-usb-hs.

# Examples:
#   tools/FLASH-S31.sh --layer root   --node-id ugv-root
#   tools/FLASH-S31.sh --layer ugv    --node-id ugv-001
#   tools/FLASH-S31.sh --layer uav    --node-id uav-001
#   tools/FLASH-S31.sh --layer micro  --node-id micro-001

set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
SELF=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")

LAYER=
ROLE=
NODE_ID=
TARGET=
PORT=
MAC=
ACTION=flash
HS=
HS_SET=0
DRY=0
RESET=0
ALL=0

usage() {
  cat <<'EOF'
Usage: tools/FLASH-S31.sh --layer root|ugv|uav|micro [options]

Topology (2 x S31 + 2 x C6):
  root   ugv_root   ugv-root   esp32s31  CP210x UART flash port
  ugv    ugv        ugv-001    esp32s31  CP210x UART flash port
  uav    uav        uav-001    esp32c6   USB-JTAG port
  micro  micro_uav  micro-001  esp32c6   USB-JTAG port

Non-root builds add --root-usb-hs automatically because the root is S31.

Options:
  --layer NAME       root | ugv | uav | micro
  --role ROLE        ugv_root | ugv | uav | micro_uav (alternative to --layer)
  --node-id ID       enrolled node id (defaults per layer)
  --port PATH        explicit serial port; otherwise auto-detect
  --mac MAC          pick one C6 by MAC when several are attached
  --build            build only (no serial port needed)
  --monitor          open idf.py monitor after resolving the port
  --dry-run          print the lab.py plan without building or opening serial
  --reset-config     pass --reset-config to lab.py
  --root-usb-hs      force the 64 KiB S31-root outbox (non-root only)
  --no-root-usb-hs   force the 32 KiB C6-root outbox (non-root only)
  --all              build all four layers in order (build only)
  --list-ports       list detected C6 and S31 serial ports and exit
  -h, --help         show this help

Examples:
  tools/FLASH-S31.sh --layer root --build
  tools/FLASH-S31.sh --layer ugv --port /dev/ttyUSB1
  tools/FLASH-S31.sh --layer uav
  tools/FLASH-S31.sh --layer micro --mac 90:DA:72:15:FA:AC
  tools/FLASH-S31.sh --all --dry-run
EOF
}

map_layer() {
  case $1 in
    root)  ROLE=ugv_root;  DEF_NODE=ugv-root;  TARGET=esp32s31; DEF_HS=no ;;
    ugv)   ROLE=ugv;       DEF_NODE=ugv-001;   TARGET=esp32s31; DEF_HS=yes ;;
    uav)   ROLE=uav;       DEF_NODE=uav-001;   TARGET=esp32c6;  DEF_HS=yes ;;
    micro) ROLE=micro_uav; DEF_NODE=micro-001; TARGET=esp32c6;  DEF_HS=yes ;;
    *) echo "Unknown layer: $1" >&2; usage >&2; exit 2 ;;
  esac
  NODE_ID=${NODE_ID:-$DEF_NODE}
  if [[ $HS_SET -eq 0 ]]; then HS=$DEF_HS; fi
}

role_to_layer() {
  case $1 in
    ugv_root)  echo root ;;
    ugv)       echo ugv ;;
    uav)       echo uav ;;
    micro_uav) echo micro ;;
    *) return 1 ;;
  esac
}

c6_links() {
  shopt -s nullglob
  local links=(/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*)
  shopt -u nullglob
  [[ ${#links[@]} -eq 0 ]] && return 0
  printf '%s\n' "${links[@]}"
}

s31_links() {
  shopt -s nullglob
  local links=(/dev/serial/by-id/*CP210*)
  shopt -u nullglob
  if [[ ${#links[@]} -eq 0 ]]; then
    shopt -s nullglob
    links=(/dev/ttyUSB*)
    shopt -u nullglob
  fi
  [[ ${#links[@]} -eq 0 ]] && return 0
  printf '%s\n' "${links[@]}"
}

list_ports() {
  local -a links=()
  local found=0
  echo "C6 USB-JTAG:"
  mapfile -t links < <(c6_links)
  for link in "${links[@]}"; do
    [[ -n $link ]] || continue
    echo "  $link -> $(readlink -f "$link")"
    found=1
  done
  [[ $found -eq 1 ]] || echo "  (none)"
  found=0
  echo "S31 CP210x / ttyUSB:"
  mapfile -t links < <(s31_links)
  for link in "${links[@]}"; do
    [[ -n $link ]] || continue
    echo "  $link -> $(readlink -f "$link")"
    found=1
  done
  [[ $found -eq 1 ]] || echo "  (none)"
}

attach_wsl() {
  local vidpid=$1 label=$2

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

wait_for_port() {
  local kind=$1 tries=${2:-30}
  local -a links=()
  for _ in $(seq 1 "$tries"); do
    if [[ $kind == c6 ]]; then
      mapfile -t links < <(c6_links)
    else
      mapfile -t links < <(s31_links)
    fi
    [[ ${#links[@]} -gt 0 ]] && return 0
    sleep 0.5
  done
  return 1
}

resolve_port() {
  local kind=$1
  local -a links=() picks=()

  if [[ $kind == c6 ]]; then
    mapfile -t links < <(c6_links)
    if [[ ${#links[@]} -eq 0 ]]; then
      attach_wsl 303a:1001 "ESP32 USB-JTAG" || return $?
      wait_for_port c6 || { echo "No C6 USB-JTAG port appeared" >&2; return 1; }
      mapfile -t links < <(c6_links)
    fi
  else
    mapfile -t links < <(s31_links)
    if [[ ${#links[@]} -eq 0 ]]; then
      attach_wsl 10c4:ea60 "S31 CP210x" || return $?
      wait_for_port s31 || { echo "No S31 CP210x/ttyUSB port appeared" >&2; return 1; }
      mapfile -t links < <(s31_links)
    fi
  fi

  for link in "${links[@]}"; do
    [[ -n $link ]] || continue
    if [[ -z $MAC || ${link,,} == *"${MAC,,}"* ]]; then
      picks+=("$link")
    fi
  done

  if [[ ${#picks[@]} -eq 1 ]]; then
    PORT=${picks[0]}
    return 0
  fi
  if [[ ${#picks[@]} -eq 0 ]]; then
    echo "No $kind port matched${MAC:+ MAC $MAC}" >&2
    list_ports >&2 || true
    return 1
  fi
  echo "Several $kind boards are attached; pass --port (or --mac for C6):" >&2
  printf '  %s\n' "${picks[@]}" >&2
  return 1
}

while [[ $# -gt 0 ]]; do
  case $1 in
    --layer) LAYER=$2; shift 2 ;;
    --role) ROLE=$2; shift 2 ;;
    --node-id) NODE_ID=$2; shift 2 ;;
    --port) PORT=$2; shift 2 ;;
    --mac) MAC=$2; shift 2 ;;
    --build) ACTION=build; shift ;;
    --monitor) ACTION=monitor; shift ;;
    --dry-run) ACTION=build; DRY=1; shift ;;
    --reset-config) RESET=1; shift ;;
    --root-usb-hs) HS=yes; HS_SET=1; shift ;;
    --no-root-usb-hs) HS=no; HS_SET=1; shift ;;
    --all) ALL=1; shift ;;
    --list-ports) list_ports; exit $? ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ $ALL -eq 1 ]]; then
  [[ $ACTION == build ]] || { echo "--all only supports --build or --dry-run" >&2; exit 2; }
  for layer in root ugv uav micro; do
    echo "== $layer =="
    args=(--layer "$layer" --build)
    [[ $DRY -eq 1 ]] && args+=(--dry-run)
    [[ $RESET -eq 1 ]] && args+=(--reset-config)
    "$SELF" "${args[@]}"
  done
  exit 0
fi

if [[ -n $ROLE ]]; then
  derived=$(role_to_layer "$ROLE") || { echo "Unknown role: $ROLE" >&2; exit 2; }
  if [[ -n $LAYER && $LAYER != "$derived" ]]; then
    echo "--role $ROLE conflicts with --layer $LAYER" >&2
    exit 2
  fi
  LAYER=$derived
fi

[[ -n $LAYER ]] || { echo "Specify --layer root|ugv|uav|micro (or --role)" >&2; usage >&2; exit 2; }

map_layer "$LAYER"

if [[ $ROLE == ugv_root ]]; then
  if [[ $HS_SET -eq 1 && $HS == yes ]]; then
    echo "The root S31 does not take --root-usb-hs" >&2
    exit 2
  fi
  HS=no
fi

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

if [[ $ACTION != build && $DRY -eq 0 ]]; then
  if [[ -n $PORT ]]; then
    :
  elif [[ $TARGET == esp32s31 ]]; then
    resolve_port s31
  else
    resolve_port c6
  fi
fi

ARGS=("$ROOT/tools/lab.py" --role "$ROLE" --node-id "$NODE_ID" --target "$TARGET")
if [[ $ROLE != ugv_root && $HS == yes ]]; then
  ARGS+=(--root-usb-hs)
fi
case $ACTION in
  build) ARGS+=(build) ;;
  monitor) ARGS+=(--port "$PORT" monitor) ;;
  flash) ARGS+=(--port "$PORT" flash) ;;
esac
[[ $DRY -eq 1 ]] && ARGS+=(--dry-run)
[[ $RESET -eq 1 ]] && ARGS+=(--reset-config)

echo "Layer: $LAYER -> $NODE_ID ($ROLE)"
echo "Target: $TARGET; root-usb-hs: $HS"
[[ -n $PORT ]] && echo "Port: $PORT"
echo "Action: $ACTION"
exec "$PY" "${ARGS[@]}"
