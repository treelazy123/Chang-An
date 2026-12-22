"""Validate Apollo DPT format-3 depth frames and render them as PNG images."""
from __future__ import annotations

import struct
import zlib

DPT_MAGIC = 0x01
DPT_FORMAT = 3
DPT_HEADER_BYTES = 14
DPT_PAYLOAD_BYTES = 14900
DPT_FRAME_BYTES = DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES + 4
DPT_WIRE_BYTES = (DPT_FRAME_BYTES + 3) & ~3
RAW_WIDTH = 54
RAW_HEIGHT = 42
RAW_PIXELS = RAW_WIDTH * RAW_HEIGHT
META_OFFSET = DPT_PAYLOAD_BYTES - 100
_BINNING_SIZES = {2: (54, 42), 4: (24, 24), 6: (18, 14), 8: (12, 10), 12: (8, 8), 24: (4, 4)}


def decode_depth_frame(blob: bytes) -> tuple[int, int, int, tuple[int, ...]]:
    if len(blob) not in (DPT_FRAME_BYTES, DPT_WIRE_BYTES):
        raise ValueError(f'unexpected DPT frame size {len(blob)}')
    if blob[0] != DPT_MAGIC or blob[1] != DPT_FORMAT:
        raise ValueError('invalid DPT magic/format')
    seq, _camera_ms, payload_len = struct.unpack_from('<III', blob, 2)
    if payload_len != DPT_PAYLOAD_BYTES:
        raise ValueError(f'invalid DPT payload length {payload_len}')
    stored = struct.unpack_from('<I', blob, DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES)[0]
    calculated = zlib.crc32(blob[:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES]) & 0xFFFFFFFF
    if stored != calculated:
        raise ValueError('DPT CRC mismatch')
    payload = blob[DPT_HEADER_BYTES:DPT_HEADER_BYTES + DPT_PAYLOAD_BYTES]
    dyn = struct.unpack_from('<H', payload, META_OFFSET + 58)[0]
    width, height = _BINNING_SIZES.get((dyn >> 6) & 0x1F, (RAW_WIDTH, RAW_HEIGHT))
    pixels = width * height
    if pixels > RAW_PIXELS:
        raise ValueError(f'unsupported DPT pixel count {pixels}')
    distance = struct.unpack_from(f'<{pixels}H', payload, 0)
    return seq, width, height, tuple(value & 0x7FFF for value in distance)


def _rgba(value: int, lo: int, span: int) -> tuple[int, int, int]:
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


def _chunk(tag: bytes, data: bytes) -> bytes:
    return (struct.pack('>I', len(data)) + tag + data
            + struct.pack('>I', zlib.crc32(tag + data) & 0xFFFFFFFF))


def render_depth_png(blob: bytes, scale: int = 4) -> bytes:
    if scale < 1:
        raise ValueError('scale must be positive')
    _seq, width, height, distance = decode_depth_frame(blob)
    nonzero = [value for value in distance if value]
    lo, hi = (min(nonzero), max(nonzero)) if nonzero else (0, 1)
    span = max(1, hi - lo)
    raw = bytearray()
    for out_y in range(height):
        y = height - 1 - out_y
        row = bytearray()
        base = y * width
        for x in range(width):
            rgb = _rgba(distance[base + x], lo, span)
            row.extend(rgb * scale)
        for _ in range(scale):
            raw.append(0)
            raw.extend(row)
    ihdr = struct.pack('>IIBBBBB', width * scale, height * scale, 8, 2, 0, 0, 0)
    return (b'\x89PNG\r\n\x1a\n'
            + _chunk(b'IHDR', ihdr)
            + _chunk(b'IDAT', zlib.compress(bytes(raw), 6))
            + _chunk(b'IEND', b''))
