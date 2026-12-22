"""SU17 direct link protocol shared by the Linux sender and desktop receiver."""
import collections
import re
import secrets
import struct
import zlib

TS = 188
PAYLOAD = TS * 7
GROUP = 6
HEADER = struct.Struct("!4sIIBB")  # signature, session, first sequence, symbol, group size
USB = struct.Struct("!4sHI")
HEARTBEAT = struct.Struct("!4sII")
SYMBOL_BYTES = PAYLOAD + 2
SIGNATURE = {"fec": b"S17D", "arq": b"S17L", "normal": b"S17P"}
MODES = {v: k for k, v in SIGNATURE.items()}
RETRANSMIT = b"S17T"
MODE_CODE = {"fec": b"f", "arq": b"a", "normal": b"n"}


def mode_request(session, mode):
    return b"S17M %08x" % session + MODE_CODE[mode]


def nack_request(session, start, mask):
    return b"S17N %08x%08x%04x" % (session, start, mask)


def usb_frame(packet):
    return USB.pack(b"S17U", len(packet), zlib.crc32(packet)) + packet


def valid_ts(data):
    return (0 < len(data) <= PAYLOAD and len(data) % TS == 0
            and all(data[i] == 0x47 for i in range(0, len(data), TS)))


# Two systematic parity rows [1,...,1] and [1,2,4,...] in GF(256).
# Translation tables and integer XOR keep the per-byte operations in C.
def gf_mul(a, b):
    value = 0
    while b:
        if b & 1:
            value ^= a
        b >>= 1
        a <<= 1
        if a & 256:
            a ^= 0x11D
    return value


COEFF = [1 << i for i in range(GROUP)]
PRODUCT = [bytes(gf_mul(a, b) for b in range(256)) for a in range(256)]
INVERSE = [0] + [row.index(1) for row in PRODUCT[1:]]


def symbol(payload):
    return len(payload).to_bytes(2, "big") + payload.ljust(PAYLOAD, b"\0")


def parity(items):
    p = q = 0
    for idx, data in items:
        block = symbol(data)
        p ^= int.from_bytes(block, "big")
        q ^= int.from_bytes(block.translate(PRODUCT[COEFF[idx]]), "big")
    return p.to_bytes(SYMBOL_BYTES, "big"), q.to_bytes(SYMBOL_BYTES, "big")


def multiply(data, coefficient):
    return int.from_bytes(data.translate(PRODUCT[coefficient]), "big")


def recover(data, repairs, count):
    """Return original TS packets reconstructed from one or two erasures."""
    missing = [i for i in range(count) if i not in data]
    if not missing or len(missing) > len(repairs):
        return {}
    p, q = parity(data.items())
    if 0 in repairs:
        p = int.from_bytes(repairs[0], "big") ^ int.from_bytes(p, "big")
    if 1 in repairs:
        q = int.from_bytes(repairs[1], "big") ^ int.from_bytes(q, "big")
    i = missing[0]
    if len(missing) == 1:
        values = [p if 0 in repairs else multiply(q.to_bytes(SYMBOL_BYTES, "big"),
                                                 INVERSE[COEFF[i]])]
    else:
        j = missing[1]
        rhs = q ^ multiply(p.to_bytes(SYMBOL_BYTES, "big"), COEFF[j])
        first = multiply(rhs.to_bytes(SYMBOL_BYTES, "big"), INVERSE[COEFF[i] ^ COEFF[j]])
        values = [first, p ^ first]
    result = {}
    for index, value in zip(missing, values):
        block = value.to_bytes(SYMBOL_BYTES, "big")
        size = int.from_bytes(block[:2], "big")
        if size > PAYLOAD or not valid_ts(block[2:2 + size]):
            return {}
        result[index] = block[2:2 + size]
    return result


class Encoder:
    def __init__(self, redundancy=2, mode=None):
        self.mode = mode or ("fec" if redundancy else "normal")
        if self.mode not in SIGNATURE or (self.mode == "fec" and redundancy not in (1, 2)):
            raise ValueError("Invalid transmission mode or FEC level")
        self.session = secrets.randbits(32)
        self.sequence = 0
        self.redundancy = redundancy if self.mode == "fec" else 0
        self.group = []
        self.started = None
        self.cache = collections.OrderedDict()
        self.credit = 4.0
        self.last_refill = None

    def requested_mode(self, line):
        for mode in MODE_CODE:
            if line == mode_request(self.session, mode):
                return mode
        return None

    def retransmit(self, line, now):
        """Selective repeat. Cap bursts and retransmission bandwidth for the UART."""
        if self.mode != "arq" or not re.fullmatch(rb"S17N [0-9a-f]{20}", line):
            return
        if int(line[5:13], 16) != self.session:
            return
        start, mask = int(line[13:21], 16), int(line[21:], 16)
        if self.last_refill is not None:
            self.credit = min(4.0, self.credit + (now - self.last_refill) * 50)
        self.last_refill = now
        for offset in range(16):
            if self.credit < 1:
                return
            seq = start + offset
            if not (mask & (1 << offset)) or seq not in self.cache:
                continue
            stamp, packet, attempts = self.cache[seq]
            if now - stamp > 0.35 or attempts >= 2:
                continue
            self.credit -= 1
            self.cache[seq] = (stamp, packet, attempts + 1)
            yield RETRANSMIT + packet[4:]

    def push(self, payload, now):
        if not valid_ts(payload):
            raise ValueError("invalid MPEG-TS packet")
        if not self.group:
            self.started = now
        index = len(self.group)
        packet = HEADER.pack(SIGNATURE[self.mode], self.session, self.sequence - index,
                             index, 0) + payload
        if self.mode == "arq":
            self.cache[self.sequence] = (now, packet, 0)
            while len(self.cache) > 256:
                self.cache.popitem(last=False)
        self.group.append(payload)
        self.sequence += 1
        yield packet
        if len(self.group) == GROUP:
            yield from self.finish()

    def finish(self):
        count = len(self.group)
        if count and self.redundancy:
            # Never spend more than one repair packet on a one-packet group.
            for number, block in enumerate(parity(enumerate(self.group))[:min(count, self.redundancy)]):
                yield HEADER.pack(b"S17D", self.session, self.sequence - count,
                                  GROUP + number, count) + block
        self.group.clear()
        self.started = None

    def heartbeat(self):
        return HEARTBEAT.pack(b"S17H", self.session, self.sequence)
