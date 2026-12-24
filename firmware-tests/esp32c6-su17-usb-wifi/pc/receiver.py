"""Single SU17 receiver. All stream state belongs to the UDP polling thread."""
import collections
import math
import secrets
import select
import socket
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "su17"))
from video_link import (GROUP, HEADER, HEARTBEAT, MODES, RETRANSMIT, SYMBOL_BYTES,
                        mode_request, nack_request, recover, valid_ts)

WINDOW = 5.0
WAIT = 0.090
OFFLINE = 3.0


@dataclass
class Group:
    data: dict = field(default_factory=dict)
    parity: dict = field(default_factory=dict)
    count: int = 0


def valid_symbol(index, count, data):
    if index < GROUP:
        return count == 0 and valid_ts(data)
    return index <= GROUP + 1 and 1 <= count <= GROUP and len(data) == SYMBOL_BYTES


class Playback:
    """Release in-order packets immediately. Hold gaps only for the recovery window."""

    def __init__(self, output):
        self.output = output
        self.groups = {}
        self.next_seq = None
        self.settled = None
        self.originals = set()
        self.restored = set()
        self.high = 0
        self.pending = {}
        self.deadlines = collections.deque()
        self.requests = {}
        self.next_nack = 0
        self.totals = collections.Counter()

    def observe(self, end, now, base=None):
        if self.next_seq is None:
            self.next_seq = end
            self.settled = end
            self.high = end
        if end <= self.high:
            return
        if end - self.high > 8192:
            # A long outage should not require processing every sequence individually.
            resume = end if base is None else base
            self.totals["expected"] += resume - self.settled
            self.totals["missing"] += resume - self.settled - len(self.originals | self.restored)
            self.totals["repaired"] += len(self.restored - self.originals)
            self.originals.clear()
            self.restored.clear()
            self.pending.clear()
            self.deadlines.clear()
            self.requests.clear()
            self.groups.clear()
            self.next_seq = resume
            self.settled = resume
        self.high = end
        self.deadlines.append((now + WAIT, end))

    def nack(self, session, now):
        """Batch up to four holes, allowing small reordering and one retry."""
        if now < self.next_nack or self.next_seq is None or self.next_seq >= self.high:
            return None
        batch = []
        cursor = self.next_seq
        for deadline, end in self.deadlines:
            if now < deadline - WAIT + 0.006:
                break
            if deadline - now < 0.010:
                cursor = max(cursor, end)
                continue
            for seq in range(cursor, end):
                if batch and seq - batch[0] >= 16:
                    break
                tries, due = self.requests.get(seq, (0, 0))
                if seq in self.pending or tries >= 2 or now < due:
                    continue
                batch.append(seq)
                self.requests[seq] = tries + 1, now + 0.038
                if len(batch) == 4:
                    break
            cursor = max(cursor, end)
            if batch and (end >= batch[0] + 16 or len(batch) == 4):
                break
        if batch:
            start = batch[0]
            mask = sum(1 << (seq - start) for seq in batch)
            self.next_nack = now + 0.010
            self.totals["nacks"] += 1
            return nack_request(session, start, mask)

    def retransmission(self, seq, data, now):
        self.drain(now)
        self.totals["retransmissions"] += 1
        if seq in self.requests and self.next_seq <= seq < self.high:
            self.pending.setdefault(seq, (data, True))
            self.drain(now)

    def add(self, base, index, count, data, now):
        self.drain(now)
        is_repair = index >= GROUP
        if is_repair:
            end = base + count
        else:
            end = base + index + 1
        if self.next_seq is None:
            self.observe(base, now)
        self.observe(end, now, base)
        if not is_repair and base + index >= self.settled:
            self.originals.add(base + index)
        if end <= self.next_seq:
            return
        group = self.groups.setdefault(base, Group())
        if is_repair:
            if group.count and group.count != count:
                return
            group.count = count
            group.parity[index - GROUP] = data
        else:
            group.data[index] = data
            self.pending[base + index] = (data, False)
        if group.parity and all(i < group.count for i in group.data):
            for i, value in recover(group.data, group.parity, group.count).items():
                if base + i >= self.next_seq:
                    self.pending.setdefault(base + i, (value, True))
        self.drain(now)

    def drain(self, now):
        expired = self.settled
        while self.deadlines and self.deadlines[0][0] <= now:
            _, expired = self.deadlines.popleft()
        while self.next_seq is not None and self.next_seq < self.high:
            entry = self.pending.get(self.next_seq)
            if not entry and self.next_seq >= expired:
                break
            if entry:
                payload, repaired = self.pending.pop(self.next_seq)
                if repaired:
                    self.restored.add(self.next_seq)
                self.totals["video"] += len(payload)
                self.output(payload)
            self.next_seq += 1
        # An original can arrive after FEC already supplied its bytes. Measure
        # loss only at the deadline, without holding up decoded video.
        while self.settled is not None and self.settled < expired:
            if self.settled not in self.originals:
                key = "repaired" if self.settled in self.restored else "missing"
                self.totals[key] += 1
            self.totals["expected"] += 1
            self.originals.discard(self.settled)
            self.restored.discard(self.settled)
            self.requests.pop(self.settled, None)
            self.settled += 1
        for base in list(self.groups):
            if base + GROUP <= self.next_seq:
                del self.groups[base]


def bind_udp(port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2 * 1024 * 1024)
    if sys.platform == "win32":
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    sock.bind(("0.0.0.0", port))
    sock.setblocking(False)
    return sock


class Monitor:
    def __init__(self, port, output, source=None, bridge=None):
        self.bridge = bridge
        self.video = None if bridge else bind_udp(port)
        self.control = None if bridge else bind_udp(port + 1)
        self.source = source
        self.output = output
        self.samples = collections.deque()
        self.rtt = {"c6": collections.deque(), "su17": collections.deque()}
        self.probes = {}
        self.peer = None
        self.boot = None
        self.last_status = self.last_data = self.last_probe = 0
        self.rssi = self.drops = self.skipped = self.depth = None
        self.retired = collections.deque(maxlen=16)
        self.reset(None, time.perf_counter())

    def reset(self, session, now):
        self.session = session
        self.mode = "legacy" if session == "legacy" else None
        self.change = None
        self.playback = Playback(self.output)
        self.samples.clear()
        self.samples.append((now, collections.Counter()))
        self.last_data = 0

    def control_packet(self, packet, addr, now):
        if packet.startswith(b"S17R ") and addr == self.peer:
            self.echo(packet[5:], "c6", now)
            return
        if not packet.startswith(b"S17C "):
            return
        try:
            _, boot, rssi, drops, skipped, depth = packet.split()
            values = int(rssi), int(drops), int(skipped), int(depth)
        except ValueError:
            return
        if self.boot != boot or self.peer != addr:
            self.peer = addr
            self.boot = boot
            self.probes.clear()
            for history in self.rtt.values():
                history.clear()
            self.last_probe = 0
        self.rssi, self.drops, self.skipped, self.depth = values
        self.last_status = now

    def echo(self, token, name, now):
        probe = self.probes.get(token)
        if probe and name not in probe[1] and now - probe[0] < OFFLINE:
            probe[1].add(name)
            self.rtt[name].append((now, (now - probe[0]) * 1000))

    def video_packet(self, packet, now):
        if packet.startswith(b"S17A "):
            self.echo(packet[5:], "su17", now)
            return
        if valid_ts(packet):
            if self.session != "legacy":
                self.reset("legacy", now)
            self.last_data = now
            self.playback.totals["video"] += len(packet)
            self.output(packet)
            return
        if len(packet) == HEARTBEAT.size and packet.startswith(b"S17H"):
            _, session, end = HEARTBEAT.unpack(packet)
            if self.session is None:
                self.reset(session, now)
            if session == self.session:
                self.playback.observe(end, now)
            return
        if len(packet) <= HEADER.size:
            return
        sig, session, base, index, count = HEADER.unpack_from(packet)
        data = packet[HEADER.size:]
        if not valid_symbol(index, count, data) or base + max(index, count) > 0xffffffff:
            return
        if sig == RETRANSMIT:
            if session == self.session and self.mode == "arq" and index < GROUP:
                self.playback.totals["wire"] += len(packet)
                self.playback.retransmission(base + index, data, now)
            return
        mode = MODES.get(sig)
        if not mode or (index >= GROUP and mode != "fec"):
            return
        if session != self.session:
            if session in self.retired:
                return
            if self.session is not None:
                self.retired.append(self.session)
                self.playback.drain(now + WAIT)
            self.reset(session, now)
        if self.mode and self.mode != mode:
            return
        self.mode = mode
        self.last_data = now
        self.playback.totals["wire"] += len(packet)
        self.playback.add(base, index, count, data, now)

    def close(self):
        if self.bridge:
            self.bridge.close()
        else:
            self.control.close()
            self.video.close()

    def receive_udp(self):
        ready, _, _ = select.select([self.control, self.video], [], [], 0.015)
        for sock in ready:
            for _ in range(96):
                try:
                    packet, addr = sock.recvfrom(65535)
                except (BlockingIOError, ConnectionResetError):
                    break
                if len(packet) > HEADER.size + SYMBOL_BYTES:
                    continue
                yield sock is self.control, addr, packet

    def request_mode(self, session, mode, now):
        if (self.session == session and isinstance(session, int) and self.mode != mode
                and self.mode and self.peer and now - self.last_status < OFFLINE
                and now - self.last_data < 2):
            self.change = (mode, now + 2, now)

    def feedback(self, message):
        if self.bridge:
            self.bridge.send_probe(message)
        else:
            self.control.sendto(message, self.peer)

    def service_feedback(self, now):
        if self.change and now >= self.change[1]:
            self.change = None
        if not self.peer or now - self.last_status >= OFFLINE:
            return
        try:
            if self.change and now >= self.change[2]:
                target, expires, _ = self.change
                self.change = target, expires, now + 0.25
                self.feedback(mode_request(self.session, target))
            if self.mode == "arq":
                message = self.playback.nack(self.session, now)
                if message:
                    self.feedback(message)
        except OSError:
            pass  # Retry within the same deadline.

    def tick(self):
        incoming = self.bridge.receive() if self.bridge else self.receive_udp()
        for control, addr, packet in incoming:
            now = time.perf_counter()
            if self.source and addr[0] != self.source:
                continue
            if self.peer and now - self.last_status < OFFLINE and addr[0] != self.peer[0]:
                continue
            if control:
                self.control_packet(packet, addr, now)
            else:
                self.video_packet(packet, now)
        now = time.perf_counter()
        self.playback.drain(now)
        self.service_feedback(now)
        if self.peer and now - self.last_status < OFFLINE and now - self.last_probe >= 0.5:
            token = secrets.token_hex(4).encode()
            self.probes = {k: v for k, v in self.probes.items() if now - v[0] < OFFLINE}
            self.probes[token] = (now, set())
            self.last_probe = now
            try:
                self.feedback(b"S17Q " + token)
            except OSError:
                self.probes.pop(token, None)

    def snapshot(self, now):
        online = self.peer is not None and now - self.last_status < OFFLINE
        live = self.last_data > 0 and now - self.last_data < 2
        current = self.playback.totals.copy()
        self.samples.append((now, current))
        while len(self.samples) > 2 and self.samples[1][0] <= now - WINDOW:
            self.samples.popleft()
        then, previous = self.samples[0]
        diff = current - previous
        period = max(now - then, 0.25)
        expected = diff["expected"]
        loss = diff["missing"]
        recovered = diff["repaired"]
        status = {
            "online": online, "live": live, "legacy": self.session == "legacy",
            "mode": self.mode if live else None,
            "session": self.session if live else None,
            "nacks": diff["nacks"], "retransmissions": diff["retransmissions"],
            "peer": self.peer[0] if online else None,
            "rssi": self.rssi if online and self.rssi else None,
            "drops": self.drops if online else None, "skipped": self.skipped if online else None,
            "depth": self.depth if online else None,
            "bitrate": round(diff["video"] * 8 / period / 1e6, 3) if live else 0,
            "wire": round(diff["wire"] * 8 / period / 1e6, 3) if live else 0,
            "expected": expected, "missing": loss, "repaired": recovered,
            "loss": 100 * (loss + recovered) / expected if expected and live else None,
            "residual": 100 * loss / expected if expected and live else None,
        }
        for name, history in self.rtt.items():
            while history and history[0][0] < now - WINDOW:
                history.popleft()
            values = [v for _, v in history] if online and history and now - history[-1][0] < OFFLINE else []
            status[name] = round(values[-1], 1) if values else None
            status[name + "_p95"] = round(sorted(values)[math.ceil(len(values)*0.95)-1], 1) if values else None
        if self.bridge:
            status.update(self.bridge.stats(now))
        return status
