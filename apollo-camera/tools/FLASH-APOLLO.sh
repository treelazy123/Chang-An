#!/usr/bin/env bash
# FLASH-APOLLO.sh — Apollo (STM32N6) FSBL + Appli 一键编译+签名烧录到外部 NOR (XSPI2)
#
# 在 apollo-camera 目录下按传感器和模式选一条执行。
# 以下命令均完整编译、签名、烧录并校验 FSBL 和 Appli。
#   ./tools/FLASH-APOLLO.sh VD55G1 --image   # 高清灰度图片，804×704
#   ./tools/FLASH-APOLLO.sh VD55G1 --video   # 灰度视频，130×114
#   ./tools/FLASH-APOLLO.sh VD55G1 --video --h264  # VENC 804×704，需新版 WATCH
#   ./tools/FLASH-APOLLO.sh VL53L9 --image   # L9 深度图片
#   ./tools/FLASH-APOLLO.sh VL53L9 --video   # L9 伪彩深度视频
# 省略模式时默认使用 --image。四种模式共用支持格式 3、4、5 的 C6 固件。
#
# 默认流程: CubeIDE headless 编译 FSBL+Appli → objcopy → 签名 → 写 NOR。
# 两条签名流水线 (均从 ELF 出发, 对应 ST 官方 postbuild.sh):
#   FSBL : elf --objcopy--> bin --SigningTool(-t fsbl -of 0x80000000)--> 签名bin --写--> NOR 0x70000000
#   Appli: elf --objcopy--> bin --SigningTool(-nk -hv 2.3 -align)--> 签名bin --写--> NOR 0x70100000
#   烧录顺序固定 先 Appli 后 FSBL (中途断电也不会失去第一阶段引导)。
#
# 签名工具链复用本目录的 .env (CUBE_BIN/OBJCOPY/LOADER/MAP_BASE/PORT, 模板见 .env.example)
# 优先级: 命令行参数 > 环境变量 > tools/.env > 系统默认目录自动探测。不依赖仓库外目录。
#
# 用法:  ./tools/FLASH-APOLLO.sh <VL53L9|VL5359|VD55G1> [--image|--video] [选项]
#   VL5359 是 VL53L9 (L9) 的兼容写法。
#   --cubeide <path>      CubeIDE headless 启动器 (headless-build.sh, 默认自动探测)
#   --no-build            跳过编译, 直接用已有 .elf 签名烧录
#   --image               默认图片模式，L9 深度图或 VD55G1 804×704 分片
#   --video               L9 伪彩深度视频或 VD55G1 130×114 灰度视频
#   --h264                仅 VD55G1 --video，启用 H.264 硬件编码
#   --build-only          只编译出 .elf, 不签名不烧录
#   --fsbl-elf <path>     FSBL .elf (默认 FSBL/Debug/Apollo_base_FSBL.elf)
#   --appli-elf <path>    Appli .elf (默认 Appli/Debug/Apollo_base_Appli.elf)
#   --port <iface>        调试口 (默认 SWD, 可 usb1 等)
#   --loader <path>       覆盖外部加载器 .stldr
#   --skip-fsbl           只处理 Appli
#   --skip-appli          只处理 FSBL
#   --no-erase            跳过擦除 (默认只擦镜像覆盖的 4K sector, Appli 不碰 FSBL 区)
#   --sign-only           只编译+objcopy+签名, 不碰硬件
#   -h|--help             显示用法
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CAMERA_ROOT="$(cd "$HERE/.." && pwd)"
ENV_FILE="$HERE/.env"

FSBL_ELF="$CAMERA_ROOT/FSBL/Debug/Apollo_base_FSBL.elf"
APPLI_ELF="$CAMERA_ROOT/Appli/Debug/Apollo_base_Appli.elf"
FSBL_OFFSET=0x70000000
APPLI_OFFSET=0x70100000
MAP_BASE=0x70000000
PORT=""
LOADER=""
HEADLESS=""            # CubeIDE headless build 启动器 (自动探测优先)
BUILD=1                # 默认先编译 FSBL+Appli
BUILD_ONLY=0
BUILD_WS="$CAMERA_ROOT/.build-ws"   # headless build 的临时 workspace (不入库)
MODE=""
H264=0
SIGN_ONLY=0
ERASE=1
DO_FSBL=1
DO_APPLI=1

SECTOR_SIZE=0x1000        # 自建加载器声明 65536 个 4KB 扇区 (实测, 不是 64KB)
FSBL_RESERVED=0x10000     # NOR 头部 64KB 留给 FSBL, Appli 擦除不得触碰
SIGN_HEADER=0x400         # 签名头 + 0x400 对齐, FSBL 跳转固定 payload 在偏移 +0x400

err() { echo "[ERROR] $*" >&2; exit 1; }
info() { echo "[build_flash] $*"; }
step() { echo; echo "==== $* ===="; }

case "${1:-}" in
  VL5359|VL53L9) SENSOR=VL53L9 ;;
  VD55G1) SENSOR=VD55G1 ;;
  -h|--help) awk 'NR==1{next} /^set -euo pipefail/{exit} {print}' "$0"; exit 0 ;;
  *) err "请选择传感器：VL5359 或 VD55G1。用法：$0 <VL53L9|VL5359|VD55G1> [--image|--video] [选项]" ;;
esac
shift

while [ $# -gt 0 ]; do
  case "$1" in
    --cubeide)    HEADLESS="$2"; shift 2 ;;
    --no-build)   BUILD=0; shift ;;
    --h264) H264=1; shift ;;
    --image|--video)
      [ -z "$MODE" ] || [ "$MODE" = "$1" ] || err "--image 与 --video 不能同时使用"
      MODE="$1"; shift ;;
    --build-only) BUILD_ONLY=1; shift ;;
    --fsbl-elf)   FSBL_ELF="$2"; shift 2 ;;
    --appli-elf)  APPLI_ELF="$2"; shift 2 ;;
    --port)       PORT="$2"; shift 2 ;;
    --loader)     LOADER="$2"; shift 2 ;;
    --skip-fsbl)  DO_FSBL=0; shift ;;
    --skip-appli) DO_APPLI=0; shift ;;
    --no-erase)   ERASE=0; shift ;;
    --sign-only)  SIGN_ONLY=1; shift ;;
    -h|--help)    awk 'NR==1{next} /^set -euo pipefail/{exit} {print}' "$0"; exit 0 ;;
    *) err "未知参数: $1 (用 --help 查看用法)" ;;
  esac
done
if [ -z "$MODE" ]; then MODE=--image; fi
if [ "$H264" = 1 ] && { [ "$MODE" != --video ] || [ "$SENSOR" != VD55G1 ]; }; then
  err "--h264 仅可与 VD55G1 --video 一起使用"
fi
if [ "$MODE" = --video ] && [ "$DO_APPLI" != 1 ]; then
  err "--video 需要 Appli"
fi
[ "$BUILD" = 1 ] || [ "$BUILD_ONLY" = 0 ] || err "--no-build 与 --build-only 不能同时使用"
[ "$DO_FSBL" = "1" ] || [ "$DO_APPLI" = "1" ] || err "FSBL / Appli 至少处理一个 (不要同时 --skip-fsbl --skip-appli)"

# ---------- 从 tools/.env 读工具路径 (只作兜底, 已设置的变量优先) ----------
load_env_file() {
  local f="$ENV_FILE"
  [ -f "$f" ] || return 0
  local line k v
  while IFS= read -r line; do
    line="${line%%#*}"                       # 去行尾注释
    line="$(printf '%s' "$line" | xargs)"    # 去首尾空白
    [ -n "$line" ] || continue
    k="${line%%=*}"; v="${line#*=}"
    k="$(printf '%s' "$k" | xargs | tr '[:lower:]' '[:upper:]')"
    v="$(printf '%s' "$v" | xargs)"
    v="${v%\"}"; v="${v#\"}"; v="${v%\'}"; v="${v#\'}"
    case "$k" in
      CUBE_BIN)  CUBE_BIN="${CUBE_BIN:-$v}" ;;
      OBJCOPY)   OBJCOPY="${OBJCOPY:-$v}" ;;
      LOADER)    LOADER="${LOADER:-$v}" ;;
      MAP_BASE)  MAP_BASE="${MAP_BASE:-$v}" ;;
      PORT)      PORT="${PORT:-$v}" ;;
    esac
  done < "$f"
}

# ---------- 工具解析: 环境变量 > .env > PATH > 默认安装目录候选 ----------
resolve_cube_bin() {
  [ -n "${CUBE_BIN:-}" ] && { echo "$CUBE_BIN"; return; }
  if command -v STM32_Programmer_CLI >/dev/null 2>&1; then
    dirname "$(command -v STM32_Programmer_CLI)"; return
  fi
  local c
  for c in \
    "$HOME/.local/share/stm32cube/bundles/programmer"/*/bin \
    /opt/STM32CubeProgrammer/bin \
    "$HOME"/STM32CubeProgrammer/bin \
    /Applications/STMicroelectronics/STM32CubeProgrammer/STM32CubeProgrammer.app/Contents/Resources/bin \
    "/c/Program Files/STMicroelectronics/STM32CubeProgrammer/STM32CubeProgrammer.exe/bin"; do
    [ -x "$c/STM32_Programmer_CLI" ] || [ -x "$c/STM32_Programmer_CLI.exe" ] || continue
    echo "$c"; return
  done
  err "找不到 STM32CubeProgrammer CLI: export CUBE_BIN=<bin目录> 或装到默认位置"
}

resolve_objcopy() {
  [ -n "${OBJCOPY:-}" ] && { echo "$OBJCOPY"; return; }
  if command -v arm-none-eabi-objcopy >/dev/null 2>&1; then
    command -v arm-none-eabi-objcopy; return
  fi
  local f
  for f in "$HOME"/.local/share/stm32cube/bundles/gnu-tools-for-stm32/*/bin/arm-none-eabi-objcopy \
           /Applications/STM32CubeIDE.app/Contents/Eclipse/plugins/\
com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*/tools/bin/arm-none-eabi-objcopy; do
    [ -x "$f" ] && { echo "$f"; return; }
  done
  err "找不到 arm-none-eabi-objcopy: export OBJCOPY=<路径> 或加入 PATH"
}

# ---------- 找 CubeIDE headless build 启动器 ----------
resolve_headless() {
  [ -n "${HEADLESS:-}" ] && { echo "$HEADLESS"; return; }
  if command -v stm32cubeidec >/dev/null 2>&1; then
    command -v stm32cubeidec; return
  fi
  local h
  for h in \
    "$HOME"/.local/share/stm32cubeide/opt/st/stm32cubeide_*/headless-build.sh \
    "$HOME"/STM32CubeIDE/*/headless-build.sh \
    "$HOME"/STM32CubeIDE/*/stm32cubeide \
    /opt/st/stm32cubeide_*/headless-build.sh \
    /opt/st/stm32cubeide_*/stm32cubeide \
    /Applications/STM32CubeIDE.app/Contents/MacOS/stm32cubeide; do
    [ -x "$h" ] && { echo "$h"; return; }
  done
  err "找不到 CubeIDE headless build 启动器: export CUBEIDE=<headless-build.sh 路径> 或 --cubeide 指定"
}

# ---------- 编译 FSBL/Appli (CubeIDE headless), 产出 $FSBL_ELF / $APPLI_ELF ----------
build_firmware() {
  local headless="$1"
  [ -f "$headless" ] || err "headless 启动器不存在: $headless"

  # 1) 先刷新 build hook (补 CDT 可能漏识别的共享源文件), 幂等
  if [ -f "$CAMERA_ROOT/scripts/sync-build-hook.py" ]; then
    python3 "$CAMERA_ROOT/scripts/sync-build-hook.py" >/dev/null || err "sync-build-hook.py 失败"
  fi

  # 2) 重建 workspace (干净, 避免上次残留工程/锁文件)
  rm -rf "$BUILD_WS"

  # 3) 组装 import/build 参数: 只分别 import 两个子工程 (根 .project 会被 -importAll 拒收)
  local args=(-data "$BUILD_WS")
  if [ "$DO_APPLI" = 1 ]; then
    local -x APOLLO_SENSOR_FLAG="-DAPOLLO_SENSOR=APOLLO_SENSOR_$SENSOR"
    args+=(-D "${APOLLO_SENSOR_FLAG#-D}")
    info "Appli 传感器 $SENSOR 模式 $MODE"
    if [ "$MODE" = --video ]; then
      APOLLO_SENSOR_FLAG+=" -DAPOLLO_VIDEO=1"
      args+=(-D APOLLO_VIDEO=1)
      if [ "$H264" = 1 ]; then
        APOLLO_SENSOR_FLAG+=" -DAPOLLO_H264=1"
        args+=(-D APOLLO_H264=1)
        info "VD55G1 → STM32N6 VENC H.264 804×704"
      elif [ "$SENSOR" = VD55G1 ]; then
        info "VD55G1 RAW8 → 130×114 单包视频预览"
      else
        info "VL53L9 → 连续深度帧，主机伪彩录像"
      fi
    elif [ "$SENSOR" = VD55G1 ]; then
      info "VD55G1 RAW8 → 804×704 分片传输"
    fi
  fi
  local label=""
  [ "$DO_APPLI" = "1" ] && { args+=(-import "$CAMERA_ROOT/Appli" -cleanBuild "Apollo_base_Appli/Debug"); label="Appli"; }
  [ "$DO_FSBL"  = "1" ] && { args+=(-import "$CAMERA_ROOT/FSBL"  -cleanBuild "Apollo_base_FSBL/Debug");  label="${label:+$label+}FSBL"; }

  info "编译 ${label:-<无>} (CubeIDE headless)…"
  local base; base="$(basename "$headless")"
  local build_log="$CAMERA_ROOT/.build.log"
  local rc=0
  case "$base" in
    stm32cubeide)   # GUI 二进制需显式 headless application
      "$headless" --launcher.suppressErrors -nosplash \
        -application org.eclipse.cdt.managedbuilder.core.headlessbuild "${args[@]}" \
        > "$build_log" 2>&1 || rc=$? ;;
    *)              # headless-build.sh / stm32cubeidec 已自带 headless 语义
      "$headless" "${args[@]}" > "$build_log" 2>&1 || rc=$? ;;
  esac

  if [ "$rc" -ne 0 ]; then
    # 失败: 只回显日志里真正有信息量的行, 而非整段 gcc 命令
    grep -nE 'error:|undefined reference|Build Failed|not valid|cannot find|No such file|fatal' "$build_log" | tail -40 >&2 || true
    info "完整日志: $build_log"
    err "编译失败 (退出码 $rc)"
  fi

  # 成功: 一行汇总, 仅回显有 warning/error 的工程 (0/0 的不啰嗦)
  info "编译成功 (${label})"
  grep -E 'Build Finished\.' "$build_log" | grep -vE '0 errors, 0 warnings' | sed 's/^/  /' || true

  # 4) 校验产物
  [ "$DO_APPLI" = "0" ] || [ -f "$APPLI_ELF" ] || err "Appli 编译后未生成 ELF: $APPLI_ELF"
  [ "$DO_FSBL"  = "0" ] || [ -f "$FSBL_ELF"  ] || err "FSBL 编译后未生成 ELF: $FSBL_ELF"
}

# 读 ELF/bin 向量表 (小端): 返回 SP / Reset
read_vec() {
  python3 - "$1" "$2" <<'PY'
import sys, struct
data = open(sys.argv[1], "rb").read(8)
sp, reset = struct.unpack("<2I", data)
print(sp if sys.argv[2] == "sp" else reset)
PY
}

# ---------- 单个镜像: objcopy + 护栏 + 签名 ----------
# 参数: kind(fsbl|appli) elf offset
prepare() {
  local kind="$1" elf="$2" offset="$3"
  local label; [ "$kind" = "fsbl" ] && label="FSBL" || label="Appli"
  local binf signed sign_args=()

  [ -f "$elf" ] || err "$label: 找不到 ELF ($elf) — 先在 CubeIDE 用对应 .ld 构建, 或 --${kind}-elf 指定"
  binf="$(dirname "$elf")/$kind.bin"
  signed="$(dirname "$elf")/${kind}_sign.bin"

  info "──── $label 准备 ────"
  "$OBJCOPY" -O binary "$elf" "$binf"
  local raw; raw=$(wc -c < "$binf" | tr -d ' ')
  info "elf  : $elf"
  info "bin  : $binf ($raw 字节)"

  local sp reset
  sp=$(read_vec "$binf" sp); reset=$(read_vec "$binf" reset)
  info "向量表: SP=$sp  Reset=0x$(printf '%08x' "$reset")"

  # 护栏: 校验 Reset 向量落在正确地址域, 防止链接脚本用错烧出变砖镜像
  if [ "$kind" = "fsbl" ]; then
    [ "$reset" -ge $((0x34000000)) ] && [ "$reset" -le $((0x35FFFFFF)) ] \
      || err "FSBL Reset=0x$(printf '%x' "$reset") 不在内部 SRAM2(0x34xxxxxx): 须用 AXISRAM2_fsbl.ld 链接"
    sign_args=(-t fsbl -of 0x80000000)
    info "护栏: FSBL Reset 在 SRAM2 ✅"
  else
    [ "$reset" -ge $((0x70000000)) ] && [ "$reset" -le $((0x70FFFFFF)) ] \
      || err "Appli Reset=0x$(printf '%x' "$reset") 不在 NOR 映射区(0x70xxxxxx): XIP 启动会 HardFault, 请换 ROMxspi2.ld 重新构建"
    info "护栏: Appli Reset 在 NOR ✅"
  fi

  rm -f "$signed"   # 签名工具输出只读, 重签前需删除
  local sign_log="$CAMERA_ROOT/.sign.log"
  "$SIGN" -bin "$binf" -nk -hv 2.3 -align -o "$signed" -s "${sign_args[@]+"${sign_args[@]}"}" \
    > "$sign_log" 2>&1 || { cat "$sign_log" >&2; err "$label 签名失败 (日志: $sign_log)"; }
  local ssz; ssz=$(wc -c < "$signed" | tr -d ' ')
  info "signed: $signed ($ssz 字节, header+padding=0x400)"
  [ $((ssz - raw)) -eq $((SIGN_HEADER)) ] || err "$label 签名头差值 $((ssz - raw)) != $SIGN_HEADER, 请人工确认"

  eval "${kind}_signed='$signed'"
  eval "${kind}_size='$ssz'"
  eval "${kind}_offset='$offset'"
}

# ---------- 单个镜像: 擦 + 写 + 校验 ----------
# 参数: kind(fsbl|appli)
flash_one() {
  local kind="$1"
  local label; [ "$kind" = "fsbl" ] && label="FSBL" || label="Appli"
  local signed size offset
  signed=$(eval echo \$${kind}_signed)
  size=$(eval echo \$${kind}_size)
  offset=$(eval echo \$${kind}_offset)

  [ -f "$LOADER" ] || err "外部加载器不存在: $LOADER (可用 --loader 指定)"

  local base=$((MAP_BASE))
  [ $((offset)) -ge $((base)) ] || err "$label 烧录偏移 0x$(printf '%x' "$offset") < 映射基址 0x$(printf '%x' "$base")"

  local argv=("$CLI" -c "port=$PORT" -y -el "$LOADER")
  if [ "$ERASE" = "1" ]; then
    local s0 s1
    s0=$(( (offset - base) / SECTOR_SIZE ))
    s1=$(( s0 + (size + SECTOR_SIZE - 1) / SECTOR_SIZE ))
    if [ "$kind" = "appli" ] && [ "$s0" -lt $(( FSBL_RESERVED / SECTOR_SIZE )) ]; then
      err "Appli 擦除范围 $s0..$((s1 - 1)) 触及 FSBL 区 (NOR 头部 64KB), 已阻止以免变砖"
    fi
    argv+=(-e "$s0" "$((s1 - 1))")
    info "erase: sector $s0..$((s1 - 1)) (NOR 片内偏移 $(( s0 * SECTOR_SIZE ))..$(( s1 * SECTOR_SIZE - 1 )))"
  fi
  argv+=(-w "$signed" "$(printf '0x%x' "$offset")" -v)

  info "──── 烧录 $label → 0x$(printf '%x' "$offset") ────"
  "${argv[@]}" || err "$label 烧录失败 (检查 ST-Link 连接/占用、BOOT 模式、loader 与硬件引脚匹配)"
  if [ "$kind" = "fsbl" ]; then
    info "FSBL 完成: attach 检查 \$pc∈0x34xxxxxx (SRAM2)"
  else
    info "Appli 完成: attach 检查 \$pc∈0x701xxxxx, VTOR(0xE000ED08)=0x70100400"
  fi
}

# ---------- 主流程 ----------
load_env_file

# 阶段零: 编译 (默认开; --no-build 跳过, --build-only 到此为止)
if [ "$BUILD" = "1" ]; then
  step "编译 FSBL + Appli"
  HEADLESS="$(resolve_headless)"
  build_firmware "$HEADLESS"
fi
if [ "$DO_APPLI" = 1 ]; then
  LC_ALL=C grep -aFq "ApolloSensor=$SENSOR" "$APPLI_ELF" ||
    err "Appli ELF 型号不匹配或缺少型号标记，请重新编译 $SENSOR"
  elf_mode=--image
  if LC_ALL=C grep -aEq "ApolloVideo=(Y8|L9|H264)" "$APPLI_ELF"; then elf_mode=--video; fi
  if [ "$H264" = 1 ] && ! LC_ALL=C grep -aFq "ApolloAVC=804x704" "$APPLI_ELF"; then
    err "Appli ELF 缺少 804×704 标记，请重新编译"
  fi
  elf_h264=0
  if LC_ALL=C grep -aFq "ApolloVideo=H264" "$APPLI_ELF"; then elf_h264=1; fi
  [ "$H264" = "$elf_h264" ] || err "Appli ELF 与 --h264 选项不匹配，请重新编译"
  [ "$MODE" = "$elf_mode" ] || err "Appli ELF 模式为 $elf_mode，当前选择 $MODE，请重新编译"
fi
if [ "$BUILD_ONLY" = 1 ]; then
  info "编译完成，未签名未烧录"
  exit 0
fi

CUBE_BIN="$(resolve_cube_bin)"
CLI="$CUBE_BIN/STM32_Programmer_CLI"
[ -x "$CLI" ] || CLI="$CUBE_BIN/STM32_Programmer_CLI.exe"   # Windows/WSL
SIGN="$CUBE_BIN/STM32_SigningTool_CLI"
[ -x "$SIGN" ] || SIGN="$CUBE_BIN/STM32_SigningTool_CLI.exe"
OBJCOPY="$(resolve_objcopy)"
PORT="${PORT:-SWD}"
LOADER="${LOADER:-$CUBE_BIN/ExternalLoader/STM32N6_MT25QU02_4S4S4S.stldr}"
[ -f "$LOADER" ] || LOADER="$CAMERA_ROOT/tools/loaders/STM32N6_MT25QU02_4S4S4S.stldr"

info "CLI    : $CUBE_BIN"
info "objcopy: $OBJCOPY"
info "loader : $LOADER"
info "port   : $PORT"

# 阶段一: 全部 objcopy + 护栏 + 签名 (任一失败不碰硬件)
step "签名"
[ "$DO_APPLI" = "1" ] && prepare appli "$APPLI_ELF" "$APPLI_OFFSET"
[ "$DO_FSBL"  = "1" ] && prepare fsbl  "$FSBL_ELF"  "$FSBL_OFFSET"

if [ "$SIGN_ONLY" = "1" ]; then
  info "--sign-only: 完成, 未触碰硬件"
  exit 0
fi

# 阶段二: 先 Appli 后 FSBL
step "检查 ST-Link"
if ! lsusb 2>/dev/null | grep -qi '0483:'; then
  BUSID=$(usbipd.exe list 2>/dev/null | awk '/0483:374f/ {print $1; exit}' || true)
  {
    echo "[ERROR] WSL 里看不到 ST-Link (lsusb 无 0483:xxxx)。"
    if [ -n "${BUSID:-}" ]; then
      echo "在 Windows 管理员 PowerShell 执行:"
      echo "    usbipd.exe attach --wsl --busid $BUSID"
    else
      echo "先 usbipd.exe list 找 ST-Link 的 BUSID, 再 usbipd.exe attach --wsl --busid <id>"
    fi
  } >&2
  exit 1
fi
info "ST-Link 已就绪"

step "烧录"
[ "$DO_APPLI" = "1" ] && flash_one appli
[ "$DO_FSBL"  = "1" ] && flash_one fsbl

info "✅ 全部烧录+校验完成. 断电重上电看启动链: BootROM → FSBL(SRAM2) → Appli(XIP@NOR 0x70100400)"
