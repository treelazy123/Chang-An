"""MUX1 binary protocol. CRC protects type, channel, epoch, token, seq, length and data."""
import binascii
from dataclasses import dataclass
import struct
RESET, READY, OPEN, OPEN_OK, DATA, ACK, CLOSE, PING, PONG = range(1, 10)
NETWORK = 10  # Optional channel-255 report, negotiated by READY seq=1.
PARENT_REQUEST, PARENT_GRANT = 11, 12  # READY seq=2 adds root authorization.
LEGACY_CHUNK = 512
CHUNK = 1024
CHUNK_HS = 16384
RESET_OFFER_1024 = 1
RESET_OFFER_HS = 2
READY_DATA_1024 = 0x100
READY_DATA_HS = 0x200
MAX_CHANNELS = 8
HEADER = struct.Struct('!4sBBIIHHH')
@dataclass(frozen=True)
class Frame:
    kind: int
    channel: int = 255
    epoch: int = 0
    token: int = 0
    seq: int = 0
    data: bytes = b''
    def encode(self):
        if not 1 <= self.kind <= PARENT_GRANT or len(self.data) > (CHUNK_HS if self.kind == DATA else LEGACY_CHUNK):
            raise ValueError('Invalid tunnel frame')
        head = HEADER.pack(b'MUX1', self.kind, self.channel, self.epoch, self.token,
                           self.seq, len(self.data), 0)
        crc = binascii.crc_hqx(head[4:18] + self.data, 0xffff)
        return head[:18] + struct.pack('!H', crc) + self.data
MAGIC = b'MUX1'
class Decoder:
    """Incremental MUX1 stream decoder. Parses whole frames per feed so the
    per-byte cost stays off the DATA path; a 16 KiB frame used to be scanned
    byte by byte, which capped the host link near 1 MB/s."""
    def __init__(self):
        self.buffer = bytearray()
    def feed(self, data):
        buf = self.buffer
        buf += data
        result = []
        pos = 0
        while True:
            if len(buf) - pos < HEADER.size:
                break
            if buf[pos:pos + 4] != MAGIC:
                idx = buf.find(MAGIC, pos)
                if idx < 0:
                    # Keep a possible partial magic split across reads.
                    pos = max(pos, len(buf) - (len(MAGIC) - 1))
                    break
                pos = idx
                if len(buf) - pos < HEADER.size:
                    break
            _, kind, ch, epoch, token, seq, size, crc = HEADER.unpack(buf[pos:pos + 20])
            if not 1 <= kind <= PARENT_GRANT or size > (CHUNK_HS if kind == DATA else LEGACY_CHUNK):
                buf.clear()
                raise ValueError('Invalid tunnel header; reset all streams')
            end = pos + 20 + size
            if len(buf) < end:
                break
            payload = bytes(buf[pos + 20:end])
            computed = binascii.crc_hqx(bytes(buf[pos + 4:pos + 18]) + payload, 0xffff)
            if computed != crc:
                buf.clear()
                raise ValueError('Tunnel CRC error; reset all streams')
            result.append(Frame(kind, ch, epoch, token, seq, payload))
            pos = end
        if pos:
            del buf[:pos]
        return result
