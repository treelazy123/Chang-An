#!/usr/bin/env python3
"""Decode and validate Apollo DPT format-3 depth frames uploaded by the C6 leaf.

The L4 ``micro_uav`` leaf receives depth frames from the Apollo STM32N6 over SPI
and uploads each one over MQTT; the UGV host reassembles them under
``<image_dir>/<node_id>/depth-XXXXXX.dpt`` (see host/src/changan_ugv/nodes/image_sink.py).
Each file is one DPT format-3 frame, 14918 bytes on disk (14920 on the SPI wire):

    [0]       magic 0x01
    [1]       format 3
    [2..5]    sequence        (LE u32)
    [6..9]    camera_ms       (LE u32)
    [10..13]  payload_len     (LE u32, == 14900)
    [14..]    payload         (raw VL53L9 CSI frame)
    [14914]   CRC32/ISO-HDLC  (LE u32, over header + payload)
    [14918]   2 B zero pad    (present only in the 14920-byte wire form)

The payload is the raw CSI frame captured by the DCMIPP (RAW8). For the only
binning the Apollo firmware transmits (binning 2), it lays out as:

    [0..4535]     distance  2268 x u16 LE  (bits 0..14 = raw value, bit 15 = flag)
    [4536..9071]  amplitude 2268 x u16 LE
    [9072..13607] ambient   2268 x u16 LE
    [13608..14741]dss_lut   1134 bytes
    [14742..14799]I2C diagnostics (56 B) + mode (V1 full video, V2 distance only, VC CSI video)
    [14800..14899]metadata  status line (100 B)

Important: the transmitted payload is the *raw* sensor frame, NOT the calibrated
millimetre depth map. The depth post-process (vl53l9-transform) runs on Apollo and
is not sent over SPI, so the decoder can only recover raw distance / amplitude /
ambient. Metadata byte offsets below are derived from ``vl53l9_metadata_t``
(Drivers/vl53l9/Utils/Inc/vl53l9_utils.h) under the ARM EABI bitfield packing the
firmware uses; they are best-effort and should be checked against a real capture.

The CRC here is the firmware's nibble-table CRC32, which is byte-identical to
``zlib.crc32`` (see --selftest); that equivalence is what lets this tool verify a
frame survived the whole SPI -> MQTT -> disk path unmodified.

Usage:
    python dpt_decode.py depth-000001.dpt                # validate + summary
    python dpt_decode.py depth-000001.dpt --raw out.raw  # dump the 14900 B payload
    python dpt_decode.py depth-000001.dpt --pgm out.pgm  # render raw distance (8-bit)
    python dpt_decode.py depth-000001.dpt --png out.png  # render raw distance (Pillow)
"""
from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

# --- DPT format-3 container (apollo-camera Components/spi_link) --------------
DPT_MAGIC = 0x01
DPT_FORMAT = 3
DPT_HEADER_BYTES = 14
DPT_PAYLOAD_BYTES = 14900
DPT_CRC_BYTES = 4
DPT_FRAME_BYTES = DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES + DPT_CRC_BYTES  # 14918
DPT_WIRE_BYTES = (DPT_FRAME_BYTES + 3) & ~3  # 14920

# --- VL53L9 raw frame layout (binning 2, the only binning the firmware sends) -
RAW_BINNING = 2
RAW_WIDTH = 54
RAW_HEIGHT = 42
RAW_PIXELS = RAW_WIDTH * RAW_HEIGHT  # 2268
DIST_OFFSET = 0
AMP_OFFSET = RAW_PIXELS * 2
AMB_OFFSET = RAW_PIXELS * 4
DSS_OFFSET = RAW_PIXELS * 6
DSS_BYTES = RAW_PIXELS // 2
META_OFFSET = DPT_PAYLOAD_BYTES - 100  # 14800: start of the status line
META_BYTES = 100
# Apollo I2C-readback timing diagnostics written into the 58 B padding gap.
DIAG_OFFSET = RAW_PIXELS * 6 + RAW_PIXELS // 2  # 14742
DIAG_MAGIC = 0x47414944  # "DIAG" little-endian
_DIAG_FIELDS = (
    "trig_ms", "wait_ms", "get_ms", "capture_ms", "parse_ms",
    "prev_spi_ms", "prev_post_ms", "prev_cycle_ms", "period_ms",
    "pclk1_hz", "timingr", "last_error",
)

# Raw resolution by binning (vl53l9_utils.c _get_raw_resolution).
_BINNING_LUT = {2: (54, 42), 4: (24, 24), 6: (18, 14), 8: (12, 10), 12: (8, 8), 24: (4, 4)}

# Nibble-table CRC32 from apollo-camera Components/spi_link (dpt_codec.c).
_CRC_NIBBLE = (
    0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC,
    0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
    0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C,
    0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C,
)


def crc32_firmware(data: bytes) -> int:
    """Bit-exact port of the firmware dpt_crc32() nibble-table CRC32."""
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        crc = (crc >> 4) ^ _CRC_NIBBLE[crc & 0x0F]
        crc = (crc >> 4) ^ _CRC_NIBBLE[crc & 0x0F]
    return crc ^ 0xFFFFFFFF


def decode_frame(data: bytes, *, expected_format: int = DPT_FORMAT) -> dict:
    """Parse a DPT frame. Accepts the 14918-byte disk form and the 14920-byte wire form."""
    if len(data) not in (DPT_FRAME_BYTES, DPT_WIRE_BYTES):
        raise ValueError(f"unexpected frame size {len(data)} (want {DPT_FRAME_BYTES} or {DPT_WIRE_BYTES})")
    magic, fmt = data[0], data[1]
    seq, camera_ms, payload_len = struct.unpack_from("<III", data, 2)
    payload = data[DPT_HEADER_BYTES:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES]
    crc_stored = struct.unpack_from("<I", data, DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES)[0]
    crc_calc = zlib.crc32(data[:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES])
    return {
        "magic": magic,
        "format": fmt,
        "sequence": seq,
        "camera_ms": camera_ms,
        "payload_len": payload_len,
        "crc_stored": crc_stored,
        "crc_calc": crc_calc,
        "crc_ok": crc_stored == crc_calc,
        "payload": payload,
        "container_ok": (magic == DPT_MAGIC and fmt == expected_format
                         and payload_len == DPT_PAYLOAD_BYTES and crc_stored == crc_calc),
    }


def parse_raw_payload(payload: bytes) -> dict:
    """Parse the raw VL53L9 frame (binning 2) into arrays and metadata fields."""
    if len(payload) != DPT_PAYLOAD_BYTES:
        raise ValueError(f"payload is {len(payload)} bytes (want {DPT_PAYLOAD_BYTES})")

    # Metadata: the tail status line. frame_counter is the first field, so its
    # offset is safe; binning is a bitfield read at a derived byte offset.
    meta = payload[META_OFFSET:META_OFFSET + META_BYTES]
    frame_counter = struct.unpack_from("<I", meta, 0)[0]
    temperature = struct.unpack_from("<H", meta, 4)[0]
    refs = struct.unpack_from("<8H", meta, 36)
    frame_width = struct.unpack_from("<H", meta, 52)[0]
    frame_height = struct.unpack_from("<H", meta, 54)[0]
    settings = meta[56]
    ambient_attenuation = meta[57]
    dyn = struct.unpack_from("<H", meta, 58)[0]
    error_code = struct.unpack_from("<H", meta, 60)[0]
    error_status = meta[62]
    frame_period = struct.unpack_from("<I", meta, 68)[0]
    crop = struct.unpack_from("<I", meta, 72)[0]
    nb_shot = [
        int.from_bytes(meta[76 + i * 3:79 + i * 3], "little")
        for i in range(4)
    ]
    # bitfield layout: reserved_dyn:4 dss_mode:2 binning:5 context:1 nb_step:4
    binning = (dyn >> 6) & 0x1F
    metadata = {
        "sync_mode": settings & 0x03,
        "power_mode": (settings >> 2) & 0x03,
        "format": (settings >> 4) & 0x03,
        "acquisition_mode": (settings >> 6) & 0x03,
        "ambient_attenuation": ambient_attenuation,
        "dss_mode": (dyn >> 4) & 0x03,
        "context": (dyn >> 11) & 0x01,
        "nb_step": (dyn >> 12) & 0x0F,
        "error_code": error_code,
        "error_status": error_status,
        "frame_period": frame_period,
        "crop_x_size": crop & 0x3F,
        "crop_y_size": (crop >> 6) & 0x3F,
        "crop_x_offset": (crop >> 12) & 0x3F,
        "crop_y_offset": (crop >> 18) & 0x3F,
        "crop_enable": (crop >> 24) & 0x01,
        "ref_amplitude_ch1_long": refs[0],
        "ref_distance_ch1_long": refs[1],
        "ref_amplitude_ch2_long": refs[2],
        "ref_distance_ch2_long": refs[3],
        "ref_amplitude_ch1_short": refs[4],
        "ref_distance_ch1_short": refs[5],
        "ref_amplitude_ch2_short": refs[6],
        "ref_distance_ch2_short": refs[7],
        "nb_shot_step1": nb_shot[0],
        "nb_shot_step4_5": nb_shot[1],
        "nb_shot_step6": nb_shot[2],
        "nb_shot_step7": nb_shot[3],
    }

    if binning in _BINNING_LUT:
        w, h = _BINNING_LUT[binning]
        npix = w * h
    else:  # fall back to the firmware's asserted binning and guess a square-ish shape
        w, h, npix = RAW_WIDTH, RAW_HEIGHT, RAW_PIXELS
        binning = RAW_BINNING

    diag = None
    if struct.unpack_from("<I", payload, DIAG_OFFSET)[0] == DIAG_MAGIC:
        words = struct.unpack_from("<14I", payload, DIAG_OFFSET)
        marker = payload[DIAG_OFFSET + 56:META_OFFSET]
        diag = {"version": words[1], "video": marker in (b"V1", b"V2", b"VC"),
                "depth_only": marker == b"V2", "bus": "CSI-2" if marker == b"VC" else "I²C"}
        diag.update(zip(_DIAG_FIELDS, words[2:]))

    dist = struct.unpack_from(f"<{npix}H", payload, DIST_OFFSET)
    if diag and diag["depth_only"]:
        amp = amb = dss = None
    else:
        amp = struct.unpack_from(f"<{npix}H", payload, AMP_OFFSET)
        amb = struct.unpack_from(f"<{npix}H", payload, AMB_OFFSET)
        dss = payload[DSS_OFFSET:DSS_OFFSET + npix // 2]

    return {
        "binning": binning,
        "width": w,
        "height": h,
        "pixels": npix,
        "frame_counter": frame_counter,
        "temperature": temperature,
        "frame_width": frame_width,
        "frame_height": frame_height,
        "metadata": metadata,
        "distance": dist,
        "amplitude": amp,
        "ambient": amb,
        "dss_lut": dss,
        "diag": diag,
    }


def _distance_gray8(dist, normalize: bool) -> list[int]:
    """Map 15-bit raw distance values to 8-bit gray. Flag bit (15) is masked off."""
    values = [v & 0x7FFF for v in dist]
    if normalize and values:
        lo, hi = min(values), max(values)
        span = hi - lo or 1
        return [((v - lo) * 255) // span for v in values]
    return [v >> 7 for v in values]


def _upscale(gray: list[int], w: int, h: int, scale: int) -> bytes:
    out = bytearray()
    for y in range(h):
        row = gray[y * w:(y + 1) * w]
        line = bytearray()
        for px in row:
            line.extend([px] * scale)
        for _ in range(scale):
            out.extend(line)
    return bytes(out)


def render_pgm(dist, w, h, scale, normalize) -> bytes:
    gray = _distance_gray8(dist, normalize)
    img = _upscale(gray, w, h, scale)
    header = f"P5\n{w * scale} {h * scale}\n255\n".encode()
    return header + img


def render_png(dist, w, h, scale, normalize) -> bytes:
    try:
        from PIL import Image
    except ImportError as exc:
        raise RuntimeError("PNG output needs Pillow (pip install pillow); use --pgm instead") from exc
    gray = _distance_gray8(dist, normalize)
    img = _upscale(gray, w, h, scale)
    im = Image.frombytes("L", (w * scale, h * scale), img)
    import io
    buf = io.BytesIO()
    im.save(buf, format="PNG")
    return buf.getvalue()


def _summary(frame: dict, raw: dict) -> str:
    ok = frame["container_ok"]
    lines = [
        f"container : {'OK' if ok else 'INVALID'}",
        f"magic     : 0x{frame['magic']:02x} (want 0x{DPT_MAGIC:02x})",
        f"format    : {frame['format']} (want {DPT_FORMAT})",
        f"sequence  : {frame['sequence']}",
        f"camera_ms : {frame['camera_ms']}",
        f"payload   : {frame['payload_len']} bytes (want {DPT_PAYLOAD_BYTES})",
        f"crc       : stored=0x{frame['crc_stored']:08x} calc=0x{frame['crc_calc']:08x} "
        f"{'OK' if frame['crc_ok'] else 'MISMATCH'}",
    ]
    if ok:
        lines += [
            f"raw frame : binning={raw['binning']} {raw['width']}x{raw['height']} "
            f"({raw['pixels']} px) frame_counter={raw['frame_counter']}",
            f"           : temperature={raw['temperature']} "
            f"csi frame {raw['frame_width']}x{raw['frame_height']}",
        ]
        diag = raw.get("diag")
        if diag:
            lines.append(
                "diag      : " + " ".join(f"{k}={v}" for k, v in diag.items() if k != "version")
            )
    return "\n".join(lines)


def _selftest() -> bool:
    import random
    rng = random.Random(0xC6A6)
    for size in (0, 1, 3, 14914, 14920):
        data = bytes(rng.randrange(256) for _ in range(size))
        if crc32_firmware(data) != zlib.crc32(data) & 0xFFFFFFFF:
            return False
    # Round-trip: encode a synthetic frame and decode it back.
    payload = bytes(rng.randrange(256) for _ in range(DPT_PAYLOAD_BYTES))
    wire = bytearray(DPT_WIRE_BYTES)
    wire[0] = DPT_MAGIC
    wire[1] = DPT_FORMAT
    struct.pack_into("<III", wire, 2, 7, 123456, DPT_PAYLOAD_BYTES)
    wire[DPT_HEADER_BYTES:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES] = payload
    struct.pack_into("<I", wire, DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES,
                     crc32_firmware(bytes(wire[:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES])))
    dec = decode_frame(bytes(wire))
    return dec["container_ok"] and dec["payload"] == payload and dec["sequence"] == 7


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Decode and validate an Apollo DPT format-3 frame.")
    ap.add_argument("path", nargs="?", help="path to a depth-XXXXXX.dpt file")
    ap.add_argument("--raw", metavar="FILE", help="dump the 14900-byte payload verbatim")
    ap.add_argument("--pgm", metavar="FILE", help="render raw distance as an 8-bit PGM")
    ap.add_argument("--png", metavar="FILE", help="render raw distance as a PNG (needs Pillow)")
    ap.add_argument("--scale", type=int, default=4, help="integer upscale factor for renders (default 4)")
    ap.add_argument("--normalize", action="store_true", help="min-max stretch distance instead of >>7")
    ap.add_argument("--selftest", action="store_true", help="verify CRC equivalence with zlib and exit")
    args = ap.parse_args(argv)

    if args.selftest:
        print("crc32_firmware == zlib.crc32:", _selftest())
        return 0 if _selftest() else 1

    if not args.path:
        ap.error("a .dpt path is required (or use --selftest)")

    data = Path(args.path).read_bytes()
    frame = decode_frame(data)
    if frame["container_ok"]:
        raw = parse_raw_payload(frame["payload"])
    else:
        raw = None
    print(_summary(frame, raw) if raw else _summary(frame, {
        "binning": 0, "width": 0, "height": 0, "pixels": 0, "frame_counter": 0,
        "temperature": 0, "frame_width": 0, "frame_height": 0,
    }))

    wrote = False
    if args.raw:
        Path(args.raw).write_bytes(frame["payload"])
        print(f"wrote raw payload -> {args.raw} ({len(frame['payload'])} bytes)")
        wrote = True
    if args.pgm or args.png:
        if raw is None:
            print("cannot render: container invalid", file=sys.stderr)
            return 1
        if args.pgm:
            Path(args.pgm).write_bytes(render_pgm(raw["distance"], raw["width"], raw["height"],
                                                  args.scale, args.normalize))
            print(f"wrote depth PGM -> {args.pgm}")
            wrote = True
        if args.png:
            try:
                blob = render_png(raw["distance"], raw["width"], raw["height"],
                                  args.scale, args.normalize)
            except RuntimeError as exc:
                print(str(exc), file=sys.stderr)
                return 1
            Path(args.png).write_bytes(blob)
            print(f"wrote depth PNG -> {args.png}")
            wrote = True

    if not wrote:
        print("(no output file requested; pass --raw/--pgm/--png to write)")
    return 0 if frame["container_ok"] else 2


if __name__ == "__main__":
    raise SystemExit(main())
