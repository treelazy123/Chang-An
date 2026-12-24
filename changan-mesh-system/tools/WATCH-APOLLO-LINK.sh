#!/usr/bin/env bash
# WATCH-APOLLO-LINK.sh — 直接监视叶子 C6 与 Apollo(STM32N6) 之间的 SPI 图像链路
#
# 数据源只有叶子 C6 的 USB-Serial/JTAG 串口 (与烧录口同一个):
#   - C6 固件 apollo_link 组件输出链路统计 (帧率、帧数、长度/CRC 错误、序号)
#     以及限速输出的 DPT base64 分片转储;
#   - 本脚本从串口流中重组 DPT 帧并用 tools/dpt_decode.py 校验 CRC、
#     解析帧参数并渲染终端 ASCII 热力图；
#   - 每个完整深度帧或灰度帧另存为 PNG 到 apollo-camera/tools/figures
#     (每次启动先清空该目录)，并在终端显示实时图片速率。
# 不依赖根节点、UGV Service、Wi-Fi/Mesh 或落盘文件。
#
# 用法:
#   tools/WATCH-APOLLO-LINK.sh [选项]
#     --port DEV        C6 USB 串口 (默认自动找 Espressif USB JTAG 串口)
#     --interval SEC    刷新间隔秒 (默认 1)
#     --once            等待完整 DPT 帧后打印一次快照并退出 (最多约 35 秒)
#     --no-ascii        不显示 ASCII 预览
#     --no-clear        每次追加完整快照 (保留滚动历史, 便于复制)
#     --selftest        用合成 Apollo/C6 输出离线自测解析链路后退出
#     -h|--help         显示帮助

set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
exec python3 - "$ROOT" "$@" <<'PY'
import base64
import glob
import importlib.util
import os
import re
import select
import struct
import sys
import termios
import time
import unicodedata
import zlib
from pathlib import Path

root = Path(sys.argv[1])
args = sys.argv[2:]

port_arg = None
interval = 1.0
once = False
ascii_on = True
clear = True
selftest = False

i = 0
while i < len(args):
    a = args[i]
    if a in ("-h", "--help"):
        print("""用法: tools/WATCH-APOLLO-LINK.sh [选项]
  --port DEV       C6 USB 串口 (默认自动找 Espressif USB JTAG 串口)
  --interval SEC   刷新间隔秒 (默认 1)
  --once           等待完整 DPT 帧后打印一次快照并退出 (最多约 35 秒)
  --no-ascii       不显示 ASCII 预览
  --no-clear       每次追加完整快照 (保留滚动历史, 便于复制)
  --selftest       用合成 Apollo/C6 输出离线自测解析链路后退出
  启动时会清空 apollo-camera/tools/figures 并把每个完整图像帧存为 PNG。
  -h, --help       显示帮助""")
        sys.exit(0)
    elif a == "--selftest":
        selftest = True; i += 1
    elif a == "--port":
        port_arg = args[i + 1]; i += 2
    elif a == "--interval":
        interval = float(args[i + 1]); i += 2
    elif a == "--once":
        once = True; i += 1
    elif a == "--no-ascii":
        ascii_on = False; i += 1
    elif a == "--no-clear":
        clear = False; i += 1
    else:
        print(f"未知参数: {a}", file=sys.stderr)
        sys.exit(2)

if interval <= 0:
    print("--interval 必须大于 0", file=sys.stderr)
    sys.exit(2)

spec = importlib.util.spec_from_file_location("dpt_decode", root / "tools" / "dpt_decode.py")
dpt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dpt)

FIGURES_DIR = (root.parent / "apollo-camera" / "tools" / "figures").resolve()
IMAGE_SCALE = 8
RATE_WINDOW_S = 10.0
SAVE_IMAGES = False

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
APOLLO_RE = re.compile(r"apollo_link:\s+(.*)")
APOLLO_POWER_RE = re.compile(r"apollo_power:\s+(.*)")
CAMERA_RE = re.compile(r"camera_rx:\s+(.*)")


def find_port():
    if port_arg:
        return port_arg
    links = sorted(glob.glob("/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*-if00"))
    if links:
        return links[0]
    # 兜底: 遍历 ttyACM 找 Espressif 设备
    for dev in sorted(glob.glob("/dev/ttyACM*")):
        base = os.path.basename(dev)
        try:
            with open(f"/sys/class/tty/{base}/device/../idVendor") as fh:
                if fh.read().strip().lower() == "303a":
                    return dev
        except OSError:
            pass
    return None


class LinkMonitor:
    def __init__(self):
        self.port = None
        self.fd = None
        self.open_error = "未找到 Espressif USB JTAG 串口"
        self.buf = b""
        self.binary = bytearray()
        self.binary_errors = 0
        self.last_rx = 0.0
        self.connected_at = 0.0
        self.ready = False
        self.ready_line = ""
        self.stats = None
        self.stats_at = 0.0
        self.stat_reset_seq = None
        self.probe = None
        self.pins = None
        self.power = None
        self.power_at = 0.0
        self.xshut_level = None
        self.xshut_at = 0.0
        self.xshut_changed_at = 0.0
        self.power_by_xshut = {0: [], 1: []}
        self.idle_at = 0.0
        self.dpt_seq = None
        self.dpt_expected = 0
        self.dpt_chunks = []
        self.dpt_compact = False
        self.latest_bytes = None
        self.latest_seq = None
        self.latest_at = 0.0
        self.latest_error = None
        self.latest_info = None
        self.saved_count = 0
        self.saved_last_seq = None
        self.saved_last_path = None
        self.save_error = None
        self.frame_times = []
        self.seq_samples = []
        self.stat_seq_samples = []
        self.link_rate = None
        self.stat_link_rate = None
        self.tile_key = None
        self.tiles = {}
        self.incomplete = 0

    def connect(self):
        port = find_port()
        if self.port != port:
            self.port = port
            self.ready = False
            self.stats = None
            self.stats_at = 0.0
            self.latest_bytes = None
            self.latest_seq = None
            self.latest_info = None
            self.probe = None
            self.pins = None
            self.power = None
            self.power_at = 0.0
            self.xshut_level = None
            self.xshut_at = 0.0
            self.xshut_changed_at = 0.0
            self.power_by_xshut = {0: [], 1: []}
            self.buf = b""
            self.dpt_seq = None
            self.dpt_chunks = []
            self.dpt_compact = False
        if not port:
            self.fd = None
            self.open_error = "未找到 Espressif USB JTAG 串口"
            return
        try:
            fd = os.open(port, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
            attrs = termios.tcgetattr(fd)
            attrs[0] = 0
            attrs[1] = 0
            attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            attrs[3] = 0
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
            termios.tcflush(fd, termios.TCIOFLUSH)
            self.fd = fd
            self.connected_at = time.time()
            self.open_error = ""
        except OSError as exc:
            self.fd = None
            self.open_error = f"{type(exc).__name__}: {exc}"

    def close(self):
        self.binary.clear()
        self.tile_key = None
        self.saved_last_seq = None
        self.tiles.clear()
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None

    def poll(self, timeout):
        if self.fd is None:
            self.connect()
            if self.fd is None:
                time.sleep(min(max(timeout, 0.05), 0.5))
                return
        try:
            readable, _, _ = select.select([self.fd], [], [], max(0.0, timeout))
        except (OSError, ValueError):
            self.close()
            return
        if not readable:
            return
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return
        except OSError as exc:
            self.open_error = f"串口断开: {exc}"
            self.close()
            return
        if not data:
            self.open_error = "串口断开"
            self.close()
            return
        self.last_rx = time.time()
        self.feed_usb(data)

    def feed_usb(self, data):
        records = (self.buf + data).split(b"\n")
        self.buf = records.pop()
        if len(self.buf) > 8192:
            self.buf = b""
            self.binary.clear()
            self.binary_errors += 1
        for raw in records:
            if raw.startswith(b"\0Y5"):
                self.feed_binary(raw)
            elif raw:
                self.handle_line(raw.decode("utf-8", "replace"))

    def feed_binary(self, raw):
        # USB records share the console with ordinary log lines.
        index = raw[3] - 0x40 if len(raw) >= 4 else -1
        if index == 0 and self.binary:
            self.binary_errors += 1
            self.binary.clear()
        part = raw[4:].replace(b"\x1b*", b"\n").replace(b"\x1b;", b"\x1b")
        remaining = dpt.DPT_FRAME_BYTES - len(self.binary)
        if index * 512 != len(self.binary) or len(part) != min(512, remaining):
            if self.binary or index == 0:
                self.binary_errors += 1
            self.binary.clear()
            return
        self.binary.extend(part)
        if len(self.binary) == dpt.DPT_FRAME_BYTES:
            packet = bytes(self.binary)
            self.binary.clear()
            if packet[1] != TILE_FORMAT or zlib.crc32(packet[:-4]) != int.from_bytes(packet[-4:], "little"):
                self.binary_errors += 1
                return
            self.accept_packet(packet, time.time(), binary=True)

    def handle_line(self, raw_line):
        line = ANSI_RE.sub("", raw_line).rstrip("\r\n")
        now = time.time()
        m = APOLLO_RE.search(line)
        if m:
            self.handle_apollo(m.group(1).strip(), now)
            return
        m = APOLLO_POWER_RE.search(line)
        if m:
            self.handle_power(m.group(1).strip(), now)
            return
        m = CAMERA_RE.search(line)
        if m:
            self.handle_camera(m.group(1).strip(), now)

    def handle_apollo(self, body, now):
        if body.startswith("SPI slave ready"):
            self.ready = True
            self.ready_line = body
            self.idle_at = 0.0
            return
        if body.startswith("STAT"):
            fields = {}
            for key, val in re.findall(r"(\w+)=(-?\d+(?:\.\d+)?)", body):
                fields[key] = float(val) if "." in val else int(val)
            total = fields.get("frames", 0)
            if self.stats is not None and total < self.stats.get("frames", 0):
                self.tiles.clear()
                self.tile_key = None
                self.saved_last_seq = None
                self.latest_bytes = None
                self.latest_seq = None
                self.latest_info = None
                self.seq_samples = []
                self.stat_seq_samples = []
                self.link_rate = None
                self.stat_link_rate = None
            self.stats = fields
            self.stats_at = now
            last_seq = int(fields.get("last_seq", 0)) & 0xFFFFFFFF
            if last_seq and (last_seq & 0xFFFFFF00) != 0x5D000000:
                self.stat_seq_samples.append((now, last_seq))
                self.stat_seq_samples = [
                    (t, s) for t, s in self.stat_seq_samples if t >= now - 30.0]
                if len(self.stat_seq_samples) >= 2:
                    t0, s0 = self.stat_seq_samples[0]
                    t1, s1 = self.stat_seq_samples[-1]
                    if t1 > t0 and s1 > s0:
                        self.stat_link_rate = (s1 - s0) / (t1 - t0)
            if (last_seq >> 24) == 0xEE and ((last_seq >> 8) & 0xFF) != 0:
                lvl = (((last_seq >> 16) & 0xFF) >> 7) & 1
                if self.xshut_level != lvl:
                    self.xshut_level = lvl
                    self.xshut_changed_at = now
                self.xshut_at = now
            return
        if body.startswith("PIN"):
            self.pins = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", body)}
            return
        if (body.startswith("DPT_BEGIN") or body.startswith("DPT_B64_BEGIN")
                or body.startswith("DPT_DIAG_B64_BEGIN")):
            fields = dict(re.findall(r"(\w+)=(\d+)", body))
            self.dpt_seq = int(fields.get("seq", 0))
            self.dpt_expected = int(fields.get("bytes", dpt.DPT_FRAME_BYTES))
            self.dpt_chunks = []
            self.dpt_compact = body.startswith("DPT_DIAG_B64_BEGIN")
            return
        if body.startswith("DPT_HEX"):
            if self.dpt_seq is not None:
                hex_text = body.split(None, 1)[1] if " " in body else ""
                try:
                    self.dpt_chunks.append(bytes.fromhex(hex_text))
                except ValueError:
                    self.latest_error = "DPT_HEX 解析失败"
            return
        if (body.startswith("DPT_B64_END") or body.startswith("DPT_END")
                or body.startswith("DPT_DIAG_B64_END")):
            if self.dpt_seq is not None:
                data = b"".join(self.dpt_chunks)
                if self.dpt_compact:
                    if len(data) >= dpt.DPT_HEADER_BYTES + 4:
                        self.latest_bytes = data
                        self.latest_seq = self.dpt_seq
                        self.latest_at = now
                        self.latest_error = None
                        self.latest_info = decode_diag_frame(data)
                    else:
                        self.latest_error = f"诊断帧长度不足 ({len(data)}/{self.dpt_expected})"
                elif len(data) >= dpt.DPT_FRAME_BYTES:
                    self.accept_packet(data[:dpt.DPT_FRAME_BYTES], now)
                else:
                    self.latest_error = f"DPT 长度不足 ({len(data)}/{self.dpt_expected})"
                self.dpt_seq = None
                self.dpt_chunks = []
                self.dpt_compact = False
            return
        if body.startswith("DPT_B64") or body.startswith("DPT_DIAG_B64"):
            if self.dpt_seq is not None:
                b64_text = body.split(None, 1)[1] if " " in body else ""
                try:
                    self.dpt_chunks.append(base64.b64decode(b64_text, validate=True))
                except Exception:
                    self.latest_error = "DPT_B64 解析失败"
            return

    def accept_packet(self, data, now, binary=False):
        info = decode_latest(data)
        if info.get("error"):
            self.latest_error = info["error"]
            return
        if not binary and info["sequence"] != self.dpt_seq:
            self.latest_error = "串口与 SPI 帧号不一致"
            return
        self.latest_error = None
        if "tile" in info:
            if self.tile_key is None:
                self.frame_times.clear()
            key = (info["sequence"], info["camera_ms"])
            if key != self.tile_key:
                if self.tiles and len(self.tiles) < TILE_COUNT:
                    self.incomplete += 1
                self.tile_key = key
                self.tiles.clear()
            index, pixels = info.pop("tile")
            if index in self.tiles:
                return
            self.tiles[index] = pixels
            if len(self.tiles) < TILE_COUNT:
                return
            info["y8"] = b"".join(self.tiles[i] for i in range(TILE_COUNT))
            info["raw"] = {"width": FULL_WIDTH, "height": FULL_HEIGHT}
        self.latest_bytes = data
        self.latest_seq = info["sequence"]
        self.latest_at = now
        self.latest_info = info
        self.handle_real_frame(info, info["sequence"], now)

    def handle_real_frame(self, info, seq, now):
        if not info or info.get("error") or not info.get("raw") or not info.get("crc_ok"):
            return
        seq = int(seq) & 0xFFFFFFFF
        if seq == self.saved_last_seq and self.saved_count > 0:
            return
        self.saved_last_seq = seq
        self.seq_samples.append((now, seq))
        self.seq_samples = [(t, s) for t, s in self.seq_samples if t >= now - 30.0]
        if len(self.seq_samples) >= 2:
            t0, s0 = self.seq_samples[0]
            t1, s1 = self.seq_samples[-1]
            if t1 > t0 and s1 > s0:
                self.link_rate = (s1 - s0) / (t1 - t0)
        if SAVE_IMAGES:
            try:
                if "y8" in info:
                    prefix = "vd55g1"
                    blob = render_y8_png(info["y8"], info["raw"]["width"], info["raw"]["height"])
                else:
                    prefix = "depth"
                    blob = render_depth_png(info["dist_masked"], info["raw"]["width"],
                                            info["raw"]["height"], IMAGE_SCALE)
                stamp = time.strftime("%Y%m%d_%H%M%S", time.localtime(now))
                ms = int((now - int(now)) * 1000)
                path = FIGURES_DIR / f"{prefix}_{stamp}_{ms:03d}.png"
                path.write_bytes(blob)
                self.saved_count += 1
                saved_at = time.monotonic()
                self.frame_times.append(saved_at)
                window = 60.0 if self.tile_key is not None else RATE_WINDOW_S
                cutoff = saved_at - window
                self.frame_times = [t for t in self.frame_times if t >= cutoff]
                self.saved_last_path = path
                self.save_error = None
            except Exception as exc:
                self.save_error = f"{type(exc).__name__}: {exc}"

    def handle_power(self, body, now):
        m = re.search(
            r"Vbus=([\d.]+)V\s+shunt=(-?[\d.]+)mV\s+I=(-?[\d.]+)mA(?:\s+P=([\d.]+)mW)?",
            body)
        if m:
            self.power = (
                float(m.group(1)),
                float(m.group(2)),
                float(m.group(3)),
                float(m.group(4)) if m.group(4) is not None else None,
            )
            self.power_at = now
            if (self.xshut_level is not None
                    and now - self.xshut_at < 4.0):
                bucket = self.power_by_xshut[self.xshut_level]
                bucket.append(self.power[2])
                if len(bucket) > 120:
                    del bucket[:-120]

    def handle_camera(self, body, now):
        if body.startswith("SPI slave ready"):
            self.ready = True
            self.ready_line = body
            self.idle_at = 0.0
            return
        m = re.search(r"probe result:\s*sclk_edges=(\d+)\s+mosi_edges=(\d+)", body)
        if m:
            self.probe = (int(m.group(1)), int(m.group(2)))
            return
        if "ina226" in body:
            m = re.search(r"Vbus=([\d.]+)V\s+shunt=([\d.]+)mV\s+I=([\d.]+)mA", body)
            if m:
                self.power = (float(m.group(1)), float(m.group(2)), float(m.group(3)), None)
                return
        if body.startswith("slave idle"):
            self.idle_at = now


def signed_byte(value):
    value = int(value) & 0xFF
    return value - 256 if value >= 128 else value


def describe_probe_seq(seq):
    seq = int(seq) & 0xFFFFFFFF
    if (seq & 0xFFFFFF00) == 0x5D000000:
        return (f"Apollo 无帧状态 0x{seq:08X}；tof_task 等待 CSI 帧超时，"
                "传感器/DCMIPP 状态见下")
    return None


def parse_status_diag(payload):
    if len(payload) < 68 * 4:
        return None
    nwords = min(len(payload) // 4, 105)
    values = struct.unpack_from(f"<{nwords}I", payload, 0)
    if values[0] != 0x53544154:
        return None
    keys = [
        "timeout_count", "flags", "last_error", "platform_evt", "pins",
        "sensor_fsm", "sensor_command", "sensor_command_error",
        "sensor_frame_ready", "sensor_frame_counter", "sensor_error_code",
        "sensor_error_status", "sensor_synchro", "sensor_power_mode",
        "sensor_output_if", "sensor_signaling_mode",
        "csi_width", "csi_height", "csi_vc", "csi_dt", "csi_data_rate",
        "sensor_fail_mask",
        "frame_count", "received_count", "sensor_skipped", "last_sensor_seq",
        "spi_failed", "tick",
        "dcmipp_state", "dcmipp_error", "dcmipp_pipe0_state",
        "dcmipp_cmcr", "dcmipp_cmsr1", "dcmipp_cmsr2", "dcmipp_cmier",
        "dcmipp_p0fctcr", "dcmipp_p0fscr", "dcmipp_p0ppm0ar1",
        "dcmipp_p0dccntr", "dcmipp_p0sr",
        "dcmipp_p0cfscr", "dcmipp_p0cfctcr",
        "csi_cr", "csi_pcr", "csi_sr0", "csi_sr1", "csi_ier0", "csi_ier1",
        "csi_prcr", "csi_pfcr", "csi_pmcr", "csi_ptcr0", "csi_ptcr1",
        "csi_ptsr", "csi_err1", "csi_err2", "csi_lmcfgr", "csi_vc0cfgr1",
        "nvic_iser1", "nvic_ispr1", "nvic_iabr1",
        "abort_count", "rearm_fail", "i2c_recover_count",
        "l9_ext_clock", "l9_vddio_vdda_intr", "l9_csi2_isl",
        "diag_trig_rc", "diag_tries", "diag_wait_ms", "diag_begin_ms",
        "diag_park_ms", "diag_task_ms",
        "diag_fcnt_before", "diag_fcnt_after_trig", "diag_fcnt_last",
        "diag_fcnt_delta_max",
        "diag_cmd_err_before", "diag_cmd_err_after_trig", "diag_cmd_err_or",
        "diag_fsm_before", "diag_fsm_last", "diag_fr_or",
        "diag_err_code_or", "diag_err_status_or",
        "diag_sr1_or", "diag_sr1_last", "diag_sr0_or", "diag_err1_or",
        "diag_err2_or", "diag_cmsr1_or", "diag_cmsr2_or", "diag_dcm_err_or",
        "diag_p0dcc_max", "diag_p0dcc_last",
        "diag_evt_or", "diag_intr", "diag_intr_edges", "diag_intr_low",
        "diag_samples", "diag_read_fail", "diag_trig_ms", "diag_cmd_err_last",
        "diag_win_ms",
    ]
    return dict(zip(keys, values[1:]))


def decode_diag_frame(data):
    if len(data) < dpt.DPT_HEADER_BYTES + 4:
        return {"error": f"诊断帧过短 ({len(data)})"}
    magic = data[0]
    fmt = data[1]
    seq = struct.unpack_from("<I", data, 2)[0]
    payload = data[dpt.DPT_HEADER_BYTES:]
    info = {
        "sequence": seq,
        "crc_ok": None,
        "container_ok": magic == dpt.DPT_MAGIC and fmt == dpt.DPT_FORMAT,
        "raw": None,
        "heatmap": None,
        "compact_diag": True,
    }
    note = describe_probe_seq(seq)
    if note:
        info["probe_note"] = note
        if (int(seq) & 0xFFFFFF00) == 0x5D000000:
            status = parse_status_diag(payload)
            if status:
                info["status_diag"] = status
        return info
    info["error"] = "非诊断帧的紧凑转储"
    return info


TILE_FORMAT = 5
FULL_WIDTH, FULL_HEIGHT, TILE_ROWS = 804, 704, 18
TILE_COUNT = (FULL_HEIGHT + TILE_ROWS - 1) // TILE_ROWS
Y8_FORMAT = 4
Y8_WIDTH, Y8_HEIGHT = 140, 105


def render_y8_png(pixels, width, height):
    if len(pixels) != width * height:
        raise ValueError("Y8 pixel count mismatch")
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    rows = b"".join(b"\0" + pixels[i:i + width]
                    for i in range(0, len(pixels), width))
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", zlib.compress(rows, 1)) + _png_chunk(b"IEND", b""))


def decode_latest(data):
    try:
        fmt = data[1] if data[1] in (TILE_FORMAT, Y8_FORMAT) else dpt.DPT_FORMAT
        frame = dpt.decode_frame(data, expected_format=fmt)
        if not frame["container_ok"]:
            return {"error": "图像帧头或 CRC 错误"}
    except Exception as exc:
        return {"error": f"{type(exc).__name__}: {exc}"}
    info = {
        "sequence": frame["sequence"],
        "crc_ok": frame["crc_ok"],
        "container_ok": frame["container_ok"],
        "raw": None,
        "heatmap": None,
    }
    if fmt == TILE_FORMAT:
        payload = frame["payload"]
        index, count, rows, reserved = payload[:4]
        if index == 255:
            stages = {1: "HSE/XCLK", 2: "I2C/传感器初始化", 3: "Pipe1 配置",
                      4: "传感器起流", 5: "等帧/CSI", 6: "SPI 发送", 7: "CSI 选通", 8: "CSI 重置"}
            rc, errors, csi = struct.unpack_from("<iII", payload, 4)
            return {"error": f"VD55G1 {stages.get(count, count)} rc={rc} DCMIPP=0x{errors:08x} CSI=0x{csi:08x}"}
        if (index >= TILE_COUNT or count != TILE_COUNT or reserved or
                rows != min(TILE_ROWS, FULL_HEIGHT - index * TILE_ROWS)):
            return {"error": "VD55G1 分片头错误"}
        info["camera_ms"] = frame["camera_ms"]
        info["tile"] = (index, payload[4:4 + rows * FULL_WIDTH])
        return info
    if fmt == Y8_FORMAT:
        info["raw"] = {"width": Y8_WIDTH, "height": Y8_HEIGHT}
        info["y8"] = frame["payload"][:Y8_WIDTH * Y8_HEIGHT]
        return info
    note = describe_probe_seq(frame["sequence"])
    if note:
        info["probe_note"] = note
        payload = frame.get("payload", b"")
        if (int(frame["sequence"]) & 0xFFFFFF00) == 0x5D000000:
            status = parse_status_diag(payload)
            if status:
                info["status_diag"] = status
        return info
    if not frame["container_ok"]:
        return info
    try:
        raw = dpt.parse_raw_payload(frame["payload"])
    except Exception as exc:
        info["error"] = f"payload: {exc}"
        return info
    dist_masked = [v & 0x7FFF for v in raw["distance"]]
    nz = [v for v in dist_masked if v]
    info["raw"] = raw
    info["dist_masked"] = dist_masked
    info["nz"] = nz
    # 预生成数值图原始行，渲染时再按终端宽度/行数裁剪
    w, h = raw["width"], raw["height"]
    lo, hi = (min(nz), max(nz)) if nz else (0, 1)
    cellw = max(3, len(str(hi)))
    step = 4
    rows = []
    for y in range(0, h, step):
        line = []
        for x in range(0, w, step):
            vals = [dist_masked[yy * w + xx]
                    for yy in range(y, min(y + step, h))
                    for xx in range(x, min(x + step, w))
                    if dist_masked[yy * w + xx]]
            if not vals:
                line.append(f"{'-':>{cellw}}")
            else:
                line.append(f"{round(sum(vals) / len(vals)):>{cellw}d}")
        rows.append("  " + " ".join(line))
    rows.reverse()
    info["heatmap"] = (lo, hi, rows)
    return info


def _png_chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))


def _depth_rgb(value, lo, span):
    if not value:
        return 0, 0, 0
    t = (value - lo) / span
    t = 0.0 if t < 0.0 else (1.0 if t > 1.0 else t)
    if t < 0.25:
        return 255, int(255 * (t / 0.25)), 0
    if t < 0.5:
        return int(255 * (1.0 - (t - 0.25) / 0.25)), 255, 0
    if t < 0.75:
        return 0, 255, int(255 * ((t - 0.5) / 0.25))
    return 0, int(255 * (1.0 - (t - 0.75) / 0.25)), 255


def render_depth_png(dist_masked, w, h, scale):
    nz = [v for v in dist_masked if v]
    lo, hi = (min(nz), max(nz)) if nz else (0, 1)
    span = max(1, hi - lo)
    raw = bytearray()
    for out_y in range(h):
        y = h - 1 - out_y
        row = bytearray()
        base = y * w
        for x in range(w):
            r, g, b = _depth_rgb(dist_masked[base + x], lo, span)
            row.extend((r, g, b) * scale)
        for _ in range(scale):
            raw.append(0)
            raw.extend(row)
    ihdr = struct.pack(">IIBBBBB", w * scale, h * scale, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n"
            + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 6))
            + _png_chunk(b"IEND", b""))


def prepare_figures_dir():
    import shutil
    FIGURES_DIR.mkdir(parents=True, exist_ok=True)
    for entry in FIGURES_DIR.iterdir():
        if entry.is_dir() and not entry.is_symlink():
            shutil.rmtree(entry)
        else:
            entry.unlink()


def build_snapshot(mon):
    now = time.time()
    stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    lines = [f"===== Leaf C6 + Apollo 链路  {stamp} ====="]
    if mon.fd is not None:
        lines.append(f"C6 USB 串口 : ✅ {mon.port}")
    else:
        target = mon.port or "自动检测"
        lines.append(f"C6 USB 串口 : ❌ {target} ({mon.open_error})")

    if mon.fd is not None:
        if mon.last_rx <= 0:
            if now - mon.connected_at >= 1.5:
                lines.append("C6 输出     : ⚠️ 串口无输出 (固件需使用 USB Serial/JTAG 控制台)")
            else:
                lines.append("C6 输出     : 等待日志...")
        elif now - mon.last_rx > 5.0:
            lines.append(f"C6 输出     : ⚠️ 已静默 {now - mon.last_rx:.0f}s")
        elif mon.ready_line:
            lines.append(f"C6 状态     : {mon.ready_line}")

    apollo_line = None
    if mon.stats is not None:
        st = mon.stats
        age_ms = int(st.get("age_ms", -1))
        errors = int(st.get("bad_len", 0)) + int(st.get("bad_crc", 0))
        stale = now - mon.stats_at > 4.0
        fresh = 0 <= age_ms <= 4000
        if stale:
            state = f"🔴 日志停更 {now - mon.stats_at:.0f}s"
        elif st.get("frames", 0) > 0 and fresh:
            state = "🟢 LIVE"
        elif st.get("frames", 0) > 0:
            state = f"🔴 无新帧 (已停 {age_ms / 1000:.0f}s)"
        else:
            state = "🔴 无帧"
        last_seq = int(st.get("last_seq", 0)) & 0xFFFFFFFF
        unit = "片" if mon.tile_key is not None else "帧"
        parts = [state, f"{st.get('fps', 0):.1f} {unit}/s", f"{unit}={st.get('frames', 0)}",
                 f"seq={last_seq} (0x{last_seq:08X})", f"错误={errors}"]
        if errors:
            parts.append(f"(长度={int(st.get('bad_len', 0))} CRC={int(st.get('bad_crc', 0))})")
        if age_ms >= 0:
            age_text = f"{age_ms / 1000:.1f}s" if age_ms >= 2000 else f"{age_ms}ms"
            parts.append(f"最近帧 {age_text} 前")
        apollo_line = "Apollo SPI  : " + "  ".join(parts)
    elif mon.latest_info and not mon.latest_info.get("error"):
        crc = "✅" if mon.latest_info.get("crc_ok") else "❌"
        apollo_line = f"Apollo SPI  : 🟢 已收到帧  CRC {crc}"
    elif mon.ready:
        if mon.idle_at and now - mon.idle_at < 6.0:
            apollo_line = "Apollo SPI  : 🔴 无帧 (C6 等待 SPI 事务；检查 Apollo 上电和 SCK/MOSI/CS 接线)"
        else:
            apollo_line = "Apollo SPI  : ⚪ 等待 SPI 帧..."
    if apollo_line:
        lines.append(apollo_line)

    if mon.stats is not None:
        st = mon.stats
        errors = int(st.get("bad_len", 0)) + int(st.get("bad_crc", 0))
        age_ms = int(st.get("age_ms", -1))
        probe_note = describe_probe_seq(st.get("last_seq", 0))
        if st.get("frames", 0) > 0 and not (0 <= age_ms <= 4000):
            tail = f"；上次帧：{probe_note}" if probe_note else ""
            lines.append(
                f"传输可行性  : 🔴 最近 4s 无新帧（C6 最后收帧距今 {age_ms / 1000:.0f}s，Apollo 当前未发送）{tail}"
            )
        elif st.get("frames", 0) > 0 and probe_note:
            icon = "🔴" if "失败" in probe_note else "🟡"
            lines.append(f"传输可行性  : {icon} {probe_note}")
        elif mon.tile_key is not None:
            lines.append("传输可行性  : 🟢 已收到 VD55G1 分片，集齐 40 片后保存图片")
        elif st.get("frames", 0) > 0:
            lines.append("传输可行性  : 🟢 已有完整 DPT 帧，SPI 链路已通")
        elif errors > 0:
            lines.append("传输可行性  : 🟡 有 SPI 事务但帧长度/CRC 不匹配，检查接线和 Apollo 发送格式")
        else:
            lines.append("传输可行性  : 🔴 尚无任何 SPI 事务，检查 4 根接线/Apollo 运行状态")

    diag = []
    if mon.pins is not None:
        pins = mon.pins
        diag.append(
            f"CS低={pins.get('cs_low', 0)}/{pins.get('samples', 0)} "
            f"SCK高={pins.get('sck_high', 0)} MOSI高={pins.get('mosi_high', 0)} "
            f"电平={pins.get('cs', 0)}/{pins.get('sck', 0)}/{pins.get('mosi', 0)}")
        if pins.get("samples", 0) > 0 and pins.get("cs_low", 0) == 0 and pins.get("sck_high", 0) == 0:
            diag.append("C6 引脚无活动: Apollo 未发帧(检查 RUN/重新上电) 或 3 根信号线未接通")
        elif pins.get("samples", 0) > 0 and pins.get("cs_low", 0) == 0:
            diag.append("SCK 有活动但 CS 一直为高: 检查 PA3->GPIO4(CS)")
        elif pins.get("samples", 0) > 0 and pins.get("sck_high", 0) == 0:
            diag.append("CS 有拉低但 SCK 无高电平: 检查 PF15->GPIO6(SCK)")
    if mon.probe is not None:
        diag.append(f"SCK 边沿={mon.probe[0]} MOSI 边沿={mon.probe[1]}")
        if mon.probe[0] == 0 and mon.probe[1] == 0:
            diag.append("Apollo 未驱动 SPI 线")
    if mon.power is not None:
        vbus, shunt, cur, pwr = mon.power
        part = f"Vbus={vbus:.2f}V I={cur:.0f}mA"
        if pwr is not None:
            part += f" P={pwr:.0f}mW"
        diag.append(part)
    if diag:
        lines.append("诊断        : " + "  ".join(diag))

    if mon.xshut_level is not None or mon.power_by_xshut[0] or mon.power_by_xshut[1]:
        parts = []
        avgs = {}
        for lvl in (1, 0):
            vals = mon.power_by_xshut[lvl]
            if vals:
                avg = sum(vals) / len(vals)
                avgs[lvl] = avg
                parts.append(
                    f"XSHUT={lvl}: 均={avg:.1f}mA 范围={min(vals):.0f}~{max(vals):.0f}mA (n={len(vals)})")
            else:
                parts.append(f"XSHUT={lvl}: 等待样本")
        if 0 in avgs and 1 in avgs:
            parts.append(f"差值(1-0)={avgs[1] - avgs[0]:+.1f}mA")
        lines.append("电流对比    : " + "  ".join(parts))

    if mon.latest_info and mon.latest_info.get("status_diag"):
        d = mon.latest_info["status_diag"]
        flags = d["flags"]
        fsm_names = {0: "none", 1: "ready_to_boot", 2: "standby", 3: "streaming"}
        sync_names = {0: "slave", 1: "manual", 2: "autonomous"}
        out_names = {0: "csi2", 1: "i3c"}
        evt = d["platform_evt"]
        evt_parts = []
        if evt & 1:
            evt_parts.append("GPIO_IT")
        if evt & 16:
            evt_parts.append("CAM_FRAME")
        evt_text = f"0x{evt:X}" + (f"[{','.join(evt_parts)}]" if evt_parts else "")
        lines.append(
            "无帧状态    : "
            f"超时#{d['timeout_count']} tick={d['tick']} "
            f"streaming={int(bool(flags & 1))} armed={int(bool(flags & 2))} "
            f"link={int(bool(flags & 4))} ready={int(bool(flags & 8))} "
            f"last_error={signed_byte(d['last_error'])} "
            f"evt={evt_text} "
            f"XSHUT={d['pins'] & 1} INT={(d['pins'] >> 1) & 1}"
        )
        lines.append(
            "L9传感器    : "
            f"FSM={d['sensor_fsm']}({fsm_names.get(d['sensor_fsm'], '?')}) "
            f"CMD=0x{d['sensor_command']:X} CMD_ERR=0x{d['sensor_command_error']:X} "
            f"FRAME_READY=0x{d['sensor_frame_ready']:X} "
            f"FRAME_COUNTER={d['sensor_frame_counter']} "
            f"ERR_CODE=0x{d['sensor_error_code']:X} "
            f"ERR_STATUS=0x{d['sensor_error_status']:X} "
            f"SYNC={d['sensor_synchro']}({sync_names.get(d['sensor_synchro'], '?')}) "
            f"POWER={d['sensor_power_mode']} "
            f"OUT={d['sensor_output_if']}({out_names.get(d['sensor_output_if'], '?')}) "
            f"SIG={d['sensor_signaling_mode']} "
            f"CSI={d['csi_width']}x{d['csi_height']} VC={d['csi_vc']} "
            f"DT=0x{d['csi_dt']:X} RATE=0x{d['csi_data_rate']:X} "
            f"read_fail=0x{d['sensor_fail_mask']:X}"
        )
        iser = d["nvic_iser1"]
        ispr = d["nvic_ispr1"]
        iabr = d["nvic_iabr1"]
        csi_bit = 1 << (47 - 32)
        dcmipp_bit = 1 << (48 - 32)
        lines.append(
            "DCMIPP/CSI  : "
            f"State={d['dcmipp_state']} Err=0x{d['dcmipp_error']:X} "
            f"Pipe0={d['dcmipp_pipe0_state']} "
            f"CMCR=0x{d['dcmipp_cmcr']:08X} "
            f"CMSR1=0x{d['dcmipp_cmsr1']:08X} CMSR2=0x{d['dcmipp_cmsr2']:08X} "
            f"CMIER=0x{d['dcmipp_cmier']:08X} "
            f"P0FCTCR=0x{d['dcmipp_p0fctcr']:08X} "
            f"P0FSCR=0x{d['dcmipp_p0fscr']:08X} "
            f"P0PPM0AR1=0x{d['dcmipp_p0ppm0ar1']:08X} "
            f"P0DCCNTR={d['dcmipp_p0dccntr']} "
            f"P0SR=0x{d['dcmipp_p0sr']:08X} "
            f"P0CFSCR=0x{d['dcmipp_p0cfscr']:08X} "
            f"P0CFCTCR=0x{d['dcmipp_p0cfctcr']:08X}"
        )
        lines.append(
            "CSI2寄存器  : "
            f"CR=0x{d['csi_cr']:08X} PCR=0x{d['csi_pcr']:08X} "
            f"SR0=0x{d['csi_sr0']:08X} SR1=0x{d['csi_sr1']:08X} "
            f"IER0=0x{d['csi_ier0']:08X} IER1=0x{d['csi_ier1']:08X} "
            f"PRCR=0x{d['csi_prcr']:08X} PFCR=0x{d['csi_pfcr']:08X} "
            f"PMCR=0x{d['csi_pmcr']:08X} PTCR0=0x{d['csi_ptcr0']:08X} "
            f"PTCR1=0x{d['csi_ptcr1']:08X} PTSR=0x{d['csi_ptsr']:08X} "
            f"ERR1=0x{d['csi_err1']:08X} ERR2=0x{d['csi_err2']:08X} "
            f"LMCFGR=0x{d['csi_lmcfgr']:08X} VC0CFGR1=0x{d['csi_vc0cfgr1']:08X} "
            f"NVIC CSI(en={int(bool(iser & csi_bit))},pend={int(bool(ispr & csi_bit))},act={int(bool(iabr & csi_bit))}) "
            f"DCMIPP(en={int(bool(iser & dcmipp_bit))},pend={int(bool(ispr & dcmipp_bit))},act={int(bool(iabr & dcmipp_bit))}) "
            f"frame={d['frame_count']} recv={d['received_count']} "
            f"skip={d['sensor_skipped']} last_seq={d['last_sensor_seq']} "
            f"spi_fail={d['spi_failed']}"
        )
        l9pack = d["l9_vddio_vdda_intr"]
        lines.append(
            "L9回读      : "
            f"EXT_CLOCK={d['l9_ext_clock']}Hz "
            f"VDDIO={l9pack & 0xFF} VDDA={(l9pack >> 8) & 0xFF} "
            f"INTR_OUT_MODE={(l9pack >> 16) & 0xFF} "
            f"CSI2_ISL=0x{d['l9_csi2_isl']:04X}"
        )
        lines.append(
            "恢复计数    : "
            f"abort={d['abort_count']} rearm_fail={d['rearm_fail']} "
            f"i2c_recover={d['i2c_recover_count']}"
        )
        if "diag_trig_rc" in d:
            intr_pack = d.get("diag_intr", 0)
            lines.append(
                "窗口诊断    : "
                f"trig_rc={signed_byte(d.get('diag_trig_rc', 0))} "
                f"tries={d.get('diag_tries', 0)} "
                f"wait={d.get('diag_wait_ms', 0)}ms "
                f"win={d.get('diag_win_ms', 0)}ms "
                f"trig={d.get('diag_trig_ms', 0)}ms "
                f"begin={d.get('diag_begin_ms', 0)}ms "
                f"park={d.get('diag_park_ms', 0)}ms "
                f"task={d.get('diag_task_ms', 0)}ms "
                f"fcnt[bef={d.get('diag_fcnt_before', 0)} "
                f"aft={d.get('diag_fcnt_after_trig', 0)} "
                f"last={d.get('diag_fcnt_last', 0)} "
                f"dmax={d.get('diag_fcnt_delta_max', 0)}] "
                f"cmd_err[bef={d.get('diag_cmd_err_before', 0)} "
                f"aft={d.get('diag_cmd_err_after_trig', 0)} "
                f"or={d.get('diag_cmd_err_or', 0)} "
                f"last={d.get('diag_cmd_err_last', 0)}] "
                f"fsm={d.get('diag_fsm_before', 0)}->{d.get('diag_fsm_last', 0)} "
                f"fr_or=0x{d.get('diag_fr_or', 0):X} "
                f"err_or=0x{d.get('diag_err_code_or', 0):X}/0x{d.get('diag_err_status_or', 0):X} "
                f"intr={intr_pack & 0xFF}->{(intr_pack >> 8) & 0xFF} "
                f"edges={d.get('diag_intr_edges', 0)} "
                f"low={d.get('diag_intr_low', 0)}/{d.get('diag_samples', 0)} "
                f"evt_or=0x{d.get('diag_evt_or', 0):X} "
                f"read_fail={d.get('diag_read_fail', 0)}"
            )
            lines.append(
                "窗口CSI/DCM : "
                f"SR1_or=0x{d.get('diag_sr1_or', 0):08X} "
                f"SR1_last=0x{d.get('diag_sr1_last', 0):08X} "
                f"SR0_or=0x{d.get('diag_sr0_or', 0):08X} "
                f"ERR1_or=0x{d.get('diag_err1_or', 0):08X} "
                f"ERR2_or=0x{d.get('diag_err2_or', 0):08X} "
                f"CMSR1_or=0x{d.get('diag_cmsr1_or', 0):08X} "
                f"CMSR2_or=0x{d.get('diag_cmsr2_or', 0):08X} "
                f"dcm_err_or=0x{d.get('diag_dcm_err_or', 0):X} "
                f"P0DCC={d.get('diag_p0dcc_last', 0)}/{d.get('diag_p0dcc_max', 0)}"
            )

    if SAVE_IMAGES:
        rate_now = time.monotonic()
        diag = None
        if mon.latest_info and mon.latest_info.get("raw"):
            diag = mon.latest_info["raw"].get("diag")
        if mon.tile_key is not None:
            times = [t for t in mon.frame_times if t >= rate_now - 60.0]
            if len(times) >= 2 and times[-1] > times[0]:
                period = (times[-1] - times[0]) / (len(times) - 1)
                link_part = f"落盘平均间隔 {period:.2f} s ({1 / period:.3f} 张/s)"
            else:
                link_part = "近60秒落盘不足两张"
        elif mon.link_rate is not None:
            link_part = f"链路实际 {mon.link_rate:.2f} 张/s (seq 推算)"
        elif mon.stat_link_rate is not None:
            link_part = f"链路实际 {mon.stat_link_rate:.2f} 张/s (STAT seq 推算)"
        elif diag and diag.get("period_ms", 0) > 0:
            period_ms = diag["period_ms"]
            link_part = f"链路实际 {1000.0 / period_ms:.2f} 张/s (周期 {period_ms} ms)"
        else:
            link_part = "链路实际 -- 张/s"
        window = 60.0 if mon.tile_key is not None else RATE_WINDOW_S
        rate = sum(t >= rate_now - window for t in mon.frame_times) / window
        lines.append(
            f"图像速率    : 落盘 {rate:.2f} 张/s "
            f"(累计 {mon.saved_count} 张, 最近 {window:.0f}s) | {link_part}"
        )
        if mon.save_error:
            lines.append(f"图片目录    : ❌ {FIGURES_DIR} ({mon.save_error})")
        elif mon.saved_last_path is not None:
            lines.append(f"图片目录    : {FIGURES_DIR}  最新 {mon.saved_last_path.name}")
        else:
            lines.append(f"图片目录    : {FIGURES_DIR} (等待完整图像帧)")

    if mon.tile_key is not None:
        stats = mon.stats or {}
        if "slots" in stats:
            lines.append(f"USB 二进制  : 缓冲={stats['slots']} 写入峰值={stats.get('usb_peak_ms', 0)}ms 排队丢片={stats.get('usb_drop', 0)} "
                         f"写失败={stats.get('usb_err', 0)} 主机坏片={mon.binary_errors}")
        lines.append(f"VD55G1 分片  : seq={mon.tile_key[0]}  {len(mon.tiles)}/{TILE_COUNT}  缺片丢帧 {mon.incomplete}")
    if mon.latest_error:
        lines.append(f"最新帧      : ❌ {mon.latest_error}")
    elif mon.latest_info:
        info = mon.latest_info
        if info.get("error"):
            lines.append(f"最新帧      : ❌ {info['error']}")
        elif info.get("probe_note"):
            crc = "—(紧凑诊断)" if info.get("compact_diag") else ("✅" if info.get("crc_ok") else "❌")
            lines.append(f"最新帧      : ℹ️ {info['probe_note']}  CRC {crc}")
        else:
            raw = info.get("raw")
            crc = "✅" if info.get("crc_ok") else "❌"
            if "y8" in info:
                pixels = info["y8"]
                width, height = raw["width"], raw["height"]
                lines.append(f"VD55G1      : seq={info['sequence']} CRC {crc}  {width}×{height} Y8  灰度 {min(pixels)}..{max(pixels)}")
                if ascii_on:
                    ramp = " .:-=+*#%@"
                    for y in range(0, height, (height + 17) // 18):
                        lines.append("".join(ramp[v * len(ramp) // 256]
                                             for v in pixels[y*width:(y+1)*width:(width+49)//50]))
            elif raw:
                meta = raw.get("metadata", {})
                sync_names = {0: "slave", 1: "manual", 2: "autonomous"}
                power_names = {0: "regular", 1: "low", 2: "ultra_low"}
                context_names = {0: "short", 1: "long"}
                lines.append(
                    f"最新帧      : seq={info['sequence']}  CRC {crc}  {raw['width']}x{raw['height']}  "
                    f"温度 {raw['temperature']}°C  sync={sync_names.get(meta.get('sync_mode'), meta.get('sync_mode'))}  "
                    f"power={power_names.get(meta.get('power_mode'), meta.get('power_mode'))}  "
                    f"context={context_names.get(meta.get('context'), meta.get('context'))}  "
                    f"error={meta.get('error_code')}"
                )
                nz = info["nz"]
                total = len(info["dist_masked"])
                if nz:
                    lines.append(
                        f"距离        : min={min(nz)}  avg={sum(nz)/len(nz):.0f}  max={max(nz)}  "
                        f"非零 {len(nz)}/{total}"
                    )
                else:
                    lines.append("距离        : 全 0")
                if ascii_on and info.get("heatmap"):
                    lo, hi, rows = info["heatmap"]
                    lines.append("")
                    lines.append(f"距离数值图 (mm, 4×4 非零均值, 范围 {lo}..{hi}, - = 无效, 已垂直翻转):")
                    lines.extend(rows)
            else:
                lines.append(f"最新帧      : seq={info.get('sequence')}  CRC {crc}  (容器格式无效)")
    elif mon.fd is not None and mon.last_rx > 0:
        lines.append("最新帧      : 尚未收到 DPT 帧")
    return lines


def char_width(ch):
    if unicodedata.combining(ch):
        return 0
    return 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1


def wrap_line(line, cols):
    if not line:
        return [""]
    parts, current, width = [], [], 0
    for ch in line:
        cw = char_width(ch)
        if width + cw > cols and current:
            parts.append("".join(current))
            current, width = [ch], cw
        else:
            current.append(ch)
            width += cw
    parts.append("".join(current))
    return parts


def trim_heatmap(block, limit):
    if len(block) <= limit:
        return block
    try:
        start = next(i for i, line in enumerate(block) if "距离数值图" in line)
    except StopIteration:
        return block[:limit]
    end = start + 1
    while end < len(block) and block[end].startswith("  "):
        end += 1
    before, heat, after = block[:start], block[start:end], block[end:]
    rows = heat[1:]
    while len(before) + 1 + len(rows) + len(after) > limit and len(rows) > 1:
        rows = rows[::2]
    if len(before) + 1 + len(rows) + len(after) > limit:
        heat = []
    else:
        heat = heat[:1] + rows
    return (before + heat + after)[:limit]


def prepare_frame(lines):
    import shutil
    size = shutil.get_terminal_size(fallback=(110, 40))
    cols = max(40, size.columns - 1)
    max_rows = max(10, size.lines - 1)
    wrapped = []
    for line in lines:
        wrapped.extend(wrap_line(line, cols))
    wrapped = trim_heatmap(wrapped, max_rows)
    return wrapped, max_rows


def diff_and_write(prev, lines, max_rows):
    prev_h, new_h = len(prev), len(lines)
    if prev_h > max_rows:
        prev_h = 0
    height = max(prev_h, new_h)
    out = []
    if prev_h:
        out.append(f"\r\033[{prev_h}A")
    for idx in range(height):
        line = lines[idx] if idx < new_h else ""
        old = prev[idx] if idx < len(prev) else None
        if old != line or idx >= new_h:
            out.append("\r\033[2K")
            if line:
                out.append(line)
        out.append("\n")
    sys.stdout.write("".join(out))
    sys.stdout.flush()


def run_selftest():
    def make_frame(seq, body, fmt=dpt.DPT_FORMAT):
        wire = bytearray(dpt.DPT_WIRE_BYTES)
        wire[0] = dpt.DPT_MAGIC
        wire[1] = fmt
        struct.pack_into("<III", wire, 2, seq, 123456, dpt.DPT_PAYLOAD_BYTES)
        wire[dpt.DPT_HEADER_BYTES:dpt.DPT_HEADER_BYTES + dpt.DPT_PAYLOAD_BYTES] = body
        crc = dpt.crc32_firmware(bytes(wire[:dpt.DPT_HEADER_BYTES + dpt.DPT_PAYLOAD_BYTES]))
        struct.pack_into("<I", wire, dpt.DPT_HEADER_BYTES + dpt.DPT_PAYLOAD_BYTES, crc)
        return bytes(wire[:dpt.DPT_FRAME_BYTES])

    mon = LinkMonitor()

    def dump(seq, frame):
        mon.handle_line(f"I (1) apollo_link: DPT_B64_BEGIN seq={seq} bytes={len(frame)}")
        for off in range(0, len(frame), 192):
            b64 = base64.b64encode(frame[off:off + 192]).decode("ascii")
            mon.handle_line(f"I (1) apollo_link: DPT_B64 {b64}")
        mon.handle_line("I (1) apollo_link: DPT_B64_END")

    def dump_diag(seq, compact):
        mon.handle_line(f"I (1) apollo_link: DPT_DIAG_B64_BEGIN seq={seq} bytes={len(compact)}")
        for off in range(0, len(compact), 192):
            b64 = base64.b64encode(compact[off:off + 192]).decode("ascii")
            mon.handle_line(f"I (1) apollo_link: DPT_DIAG_B64 {b64}")
        mon.handle_line("I (1) apollo_link: DPT_DIAG_B64_END")

    mon.handle_line("I (1) apollo_link: SPI slave ready (SCK=6 MOSI=7 CS=4 frame=14920B)")

    status_words = [0] * 105
    status_words[0] = 0x53544154
    status_words[1] = 7
    status_words[2] = 1 | 2 | 4 | 8
    status_words[3] = 0xFFFFFFFE
    status_words[4] = 0x11
    status_words[5] = 0x3
    status_words[6] = 3
    status_words[7] = 0x1
    status_words[9] = 1
    status_words[10] = 42
    status_words[13] = 2
    status_words[16] = 1
    status_words[17] = 100
    status_words[18] = 148
    status_words[20] = 0x2A
    status_words[21] = 0x3B9ACA00
    status_words[22] = 0x1F
    status_words[23] = 5
    status_words[24] = 6
    status_words[25] = 1
    status_words[26] = 42
    status_words[27] = 2
    status_words[28] = 123456
    status_words[29] = 1
    status_words[30] = 0x20
    status_words[31] = 2
    status_words[32] = 0x12345678
    status_words[33] = 0x80
    status_words[35] = 0x1000
    status_words[36] = 1
    status_words[37] = 5
    status_words[38] = 0x20000000
    status_words[39] = 1234
    status_words[40] = 1
    status_words[41] = 2
    status_words[42] = 3
    status_words[43] = 0x00010000
    status_words[44] = 0x00030003
    status_words[45] = 0x00000001
    status_words[46] = 0x00000001
    status_words[47] = 0x00018000
    status_words[48] = 0x00018000
    status_words[49] = 0x00000001
    status_words[50] = 0x003C000C
    status_words[51] = 0
    status_words[52] = 0x00000000
    status_words[53] = 0x00000080
    status_words[54] = 1
    status_words[55] = 0
    status_words[56] = 0
    status_words[57] = 0x00000100
    status_words[58] = 0x00000020
    status_words[59] = 0x00018000
    status_words[60] = 0
    status_words[61] = 0
    status_words[62] = 3
    status_words[63] = 0
    status_words[64] = 4
    status_words[65] = 12500000
    status_words[66] = 0x00010101
    status_words[67] = 0x2A12
    status_words[68] = 0xFFFFFFFB
    status_words[69] = 2
    status_words[70] = 120
    status_words[71] = 25
    status_words[72] = 21
    status_words[73] = 160
    status_words[74] = 40
    status_words[75] = 42
    status_words[76] = 42
    status_words[77] = 2
    status_words[81] = 3
    status_words[82] = 3
    status_words[86] = 0x24180000
    status_words[87] = 0x24180000
    status_words[88] = 0x20000
    status_words[91] = 0x3
    status_words[96] = 0x11
    status_words[97] = 0x0101
    status_words[98] = 3
    status_words[99] = 2
    status_words[100] = 7
    status_words[102] = 4
    status_words[104] = 135
    status_body = bytearray(dpt.DPT_PAYLOAD_BYTES)
    struct.pack_into("<105I", status_body, 0, *status_words)
    status_seq = 0x5D000001
    mon.handle_line(f"I (1) apollo_link: STAT frames=1 fps=0.7 bad_len=0 bad_crc=0 last_seq={status_seq} age_ms=100")
    mon.handle_line("I (1) apollo_link: PIN samples=10 cs_low=1 sck_high=5 mosi_high=5 cs=1 sck=0 mosi=0")
    mon.handle_line("I (1) apollo_power: POWER Vbus=5.000V shunt=1.00mV I=10.0mA P=50.0mW")
    dump(status_seq, make_frame(status_seq, bytes(status_body)))

    info = mon.latest_info or {}
    diag = info.get("status_diag") or {}
    snap = "\n".join(build_snapshot(mon))
    ok = (
        mon.ready
        and mon.stats is not None and mon.stats.get("frames") == 1
        and mon.latest_bytes is not None and len(mon.latest_bytes) == dpt.DPT_FRAME_BYTES
        and bool(info.get("crc_ok"))
        and "无帧状态" in info.get("probe_note", "")
        and diag.get("sensor_fsm") == 3
        and diag.get("sensor_frame_counter") == 42
        and diag.get("sensor_fail_mask") == 0x1F
        and diag.get("abort_count") == 3
        and diag.get("rearm_fail") == 0
        and diag.get("i2c_recover_count") == 4
        and "Apollo SPI  : 🟢 LIVE" in snap
        and "无帧状态    :" in snap
        and "超时#7 tick=123456 streaming=1 armed=1 link=1 ready=1 last_error=-2" in snap
        and "evt=0x11[GPIO_IT,CAM_FRAME]" in snap
        and "FSM=3(streaming)" in snap
        and "FRAME_COUNTER=42" in snap
        and "read_fail=0x1F" in snap
        and "DCMIPP/CSI  :" in snap
        and "P0DCCNTR=1234" in snap
        and "CSI2寄存器  :" in snap
        and "NVIC CSI(en=1,pend=0,act=0) DCMIPP(en=1,pend=0,act=0)" in snap
        and "frame=5 recv=6 skip=1 last_seq=42 spi_fail=2" in snap
        and "L9回读      : EXT_CLOCK=12500000Hz" in snap
        and "CSI2_ISL=0x2A12" in snap
        and "恢复计数    : abort=3 rearm_fail=0 i2c_recover=4" in snap
        and diag.get("diag_trig_rc") == 0xFFFFFFFB
        and diag.get("diag_fcnt_delta_max") == 2
        and diag.get("diag_sr1_or") == 0x24180000
        and "窗口诊断    : trig_rc=-5 tries=2 wait=120ms win=135ms trig=4ms" in snap
        and "fcnt[bef=40 aft=42 last=42 dmax=2]" in snap
        and "fsm=3->3 fr_or=0x0" in snap
        and "intr=1->1 edges=3 low=2/7 evt_or=0x11 read_fail=0" in snap
        and "窗口CSI/DCM : SR1_or=0x24180000 SR1_last=0x24180000" in snap
        and "P0DCC=0/0" in snap
        and "诊断        :" in snap
        and "Vbus=5.00V I=10mA" in snap
    )
    mon.handle_line(f"I (1) apollo_link: STAT frames=1 fps=0.0 bad_len=0 bad_crc=0 last_seq={status_seq} age_ms=10000")
    stale_snap = "\n".join(build_snapshot(mon))
    ok = ok and "🟢 LIVE" not in stale_snap and "无新帧" in stale_snap

    compact_status = make_frame(status_seq, bytes(status_body))[:dpt.DPT_HEADER_BYTES + 640]
    dump_diag(status_seq, compact_status)
    compact_info = mon.latest_info or {}
    compact_diag = compact_info.get("status_diag") or {}
    compact_snap = "\n".join(build_snapshot(mon))
    ok = (
        ok
        and bool(compact_info.get("compact_diag"))
        and compact_diag.get("sensor_fsm") == 3
        and compact_diag.get("sensor_frame_counter") == 42
        and compact_diag.get("abort_count") == 3
        and "FRAME_COUNTER=42" in compact_snap
        and "恢复计数    : abort=3 rearm_fail=0 i2c_recover=4" in compact_snap
        and compact_diag.get("diag_win_ms") == 135
        and "窗口诊断    : trig_rc=-5 tries=2" in compact_snap
    )
    sample_dist = [100 + (i % 50) * 20 for i in range(dpt.RAW_PIXELS)]
    png = render_depth_png(sample_dist, dpt.RAW_WIDTH, dpt.RAW_HEIGHT, IMAGE_SCALE)
    png_ok = (
        png.startswith(b"\x89PNG\r\n\x1a\n")
        and struct.unpack(">II", png[16:24]) == (dpt.RAW_WIDTH * IMAGE_SCALE,
                                                 dpt.RAW_HEIGHT * IMAGE_SCALE)
        and b"IEND" in png[-16:]
    )
    pixels = bytes(i % 256 for i in range(Y8_WIDTH * Y8_HEIGHT))
    seq = 0x5D000001
    gray = make_frame(seq, pixels.ljust(dpt.DPT_PAYLOAD_BYTES, b"\0"), Y8_FORMAT)
    dump(seq, gray)
    png = render_y8_png(pixels, Y8_WIDTH, Y8_HEIGHT)
    damaged = bytearray(gray)
    damaged[20] ^= 1
    idat_size = struct.unpack_from(">I", png, 33)[0]
    scanlines = zlib.decompress(png[41:41 + idat_size])
    ok = (ok and png_ok and mon.latest_info.get("y8") == pixels
          and "VD55G1" in "\n".join(build_snapshot(mon))
          and scanlines == b"".join(b"\0" + pixels[i:i+140] for i in range(0, 14700, 140))
          and struct.unpack(">IIBB", png[16:26]) == (140, 105, 8, 0)
          and "error" in decode_latest(damaged))
    # Feed actual USB base64 lines, including a missing tile, a duplicate,
    # out-of-order delivery and the short final tile (two rows).
    full = bytes((i * 37) % 251 for i in range(FULL_WIDTH * FULL_HEIGHT))
    def tile(seq, i):
        start = i * FULL_WIDTH * TILE_ROWS
        chunk = full[start:start + FULL_WIDTH * TILE_ROWS]
        body = bytes((i, TILE_COUNT, len(chunk) // FULL_WIDTH, 0)) + chunk
        return make_frame(seq, body.ljust(dpt.DPT_PAYLOAD_BYTES, b"\0"), TILE_FORMAT)

    dump(8, tile(8, 0))
    for i in reversed(range(1, TILE_COUNT)):
        dump(9, tile(9, i))
    dump(9, tile(9, 1))
    ok = ok and mon.latest_seq != 9 and mon.incomplete == 1
    import tempfile
    global FIGURES_DIR, SAVE_IMAGES
    old_dir, old_save = FIGURES_DIR, SAVE_IMAGES
    try:
        with tempfile.TemporaryDirectory() as temp:
            FIGURES_DIR, SAVE_IMAGES = Path(temp), True
            dump(9, tile(9, 0))
            saved = mon.saved_last_path.read_bytes()
            n = struct.unpack_from(">I", saved, 33)[0]
            lines = zlib.decompress(saved[41:41+n])
            ok = ok and lines == b"".join(b"\0" + full[i:i+804] for i in range(0, len(full), 804))
    finally:
        FIGURES_DIR, SAVE_IMAGES = old_dir, old_save
    ok = (ok and mon.latest_seq == 9 and mon.latest_info["y8"] == full
          and "804×704" in "\n".join(build_snapshot(mon)))
    png = render_y8_png(full, FULL_WIDTH, FULL_HEIGHT)
    ok = ok and struct.unpack(">IIBB", png[16:26]) == (804, 704, 8, 0)
    def binary_records(packet):
        for off in range(0, len(packet), 512):
            chunk = packet[off:off+512].replace(b"\x1b", b"\x1b;").replace(b"\n", b"\x1b*")
            yield b"\n\0Y5" + bytes([64 + off // 512]) + chunk + b"\n"

    bad = bytearray(tile(11, 0))
    bad[200] ^= 1
    mon.feed_usb(b"".join(binary_records(bad)))
    missing = list(binary_records(tile(11, 1)))
    mon.feed_usb(b"".join(missing[:3] + missing[4:]))
    ok = ok and mon.binary_errors == 2 and mon.latest_seq == 9
    try:
        with tempfile.TemporaryDirectory() as temp:
            FIGURES_DIR, SAVE_IMAGES = Path(temp), True
            for i in range(TILE_COUNT):
                stream = b"console log\n".join(binary_records(tile(12, i)))
                for pos in range(0, len(stream), 173):
                    mon.feed_usb(stream[pos:pos+173])
            ok = (ok and mon.latest_seq == 12 and mon.latest_info["y8"] == full
                  and mon.saved_last_path.read_bytes() == png and mon.binary_errors == 2)
    finally:
        FIGURES_DIR, SAVE_IMAGES = old_dir, old_save
    fault = bytes((255, 2)).ljust(dpt.DPT_PAYLOAD_BYTES, b"\0")
    dump(10, make_frame(10, fault, TILE_FORMAT))
    ok = ok and "I2C" in mon.latest_error
    print("WATCH selftest:", "OK" if ok else "FAILED")
    return 0 if ok else 1


def main():
    global SAVE_IMAGES
    prepare_figures_dir()
    SAVE_IMAGES = True
    mon = LinkMonitor()
    try:
        if once:
            start = time.monotonic()
            deadline = start + max(35.0, interval + 0.5)
            while time.monotonic() < deadline:
                mon.poll(min(0.1, max(0.0, deadline - time.monotonic())))
                if (mon.stats is not None and mon.latest_bytes is not None
                        and time.monotonic() - start >= 0.3):
                    break
            print("\n".join(build_snapshot(mon)))
            mon.close()
            return

        prev = []
        while True:
            end = time.monotonic() + interval
            while True:
                left = end - time.monotonic()
                if left <= 0:
                    break
                mon.poll(min(left, 0.2))
            raw_lines = build_snapshot(mon)
            if clear:
                lines, max_rows = prepare_frame(raw_lines)
                if lines != prev:
                    diff_and_write(prev, lines, max_rows)
                    prev = lines
            else:
                print("\n".join(raw_lines))
                print()
                sys.stdout.flush()
    except KeyboardInterrupt:
        mon.close()
        if not once:
            print()


if selftest:
    raise SystemExit(run_selftest())

main()
PY
