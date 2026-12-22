#!/usr/bin/env python3
"""Bench probe, SU17 USB-to-LQ forwarder, and ground receiver. Python 3.8+."""
import argparse
import contextlib
import ipaddress
import os
from pathlib import Path
import re
import secrets
import select
import socket
import struct
import time
import zlib

U32 = struct.Struct("!I")
SOURCE = struct.Struct("!4sHHIIQI")  # 28 bytes before CRC
RELAY = struct.Struct("!4sIII32s")
GROUND = struct.Struct("!4sII52s")
PROBE = struct.Struct("!4sIIQ")
STATUS = struct.Struct("!IIIII12x")


def seal(data):
    return data + U32.pack(zlib.crc32(data))


def valid(data, layout):
    return (len(data) == layout.size + 4 and
            zlib.crc32(data[:-4]) == U32.unpack_from(data, layout.size)[0])


def relay_record(data):
    if not valid(data, RELAY):
        return False
    kind = data[:4]
    return kind == b"RHB1" or (kind == b"RLY1" and data[16:20] == b"MCR1"
                               and valid(data[16:48], SOURCE))


class Deframer:
    ROM_MESSAGE = b"waiting for download"

    def __init__(self):
        self.data = bytearray()
        self.skipped = 0
        self.received = 0
        self.startup_bytes = 0
        self.heartbeats = 0
        self.download_mode = False
        self.rom_tail = b""

    def diagnostic(self, state, now):
        if now - state.last_relay < 3:
            status = "OK"
        elif self.download_mode:
            status = "ROM_DOWNLOAD"
        elif not (self.received or self.startup_bytes):
            status = "NO_BYTES"
        elif state.usb.count:
            status = "STALLED"
        elif not self.received:
            status = "STARTUP_ONLY"
        else:
            status = "NO_VALID_FRAME"
        return (f"usb_state={status} usb_rx_B={self.received} usb_hb={self.heartbeats} "
                f"usb_start_B={self.startup_bytes}")

    def _scan_rom(self, chunk):
        scan = self.rom_tail + chunk
        self.rom_tail = scan[-(len(self.ROM_MESSAGE) - 1):]
        if self.ROM_MESSAGE in scan:
            self.download_mode = True

    def inspect_startup(self, fd):
        # Snapshot queued bytes only. Don't replay old samples as live data.
        try:
            chunk = os.read(fd, 4096)
        except BlockingIOError:
            return
        self.startup_bytes += len(chunk)
        self._scan_rom(chunk)

    def feed(self, chunk):
        self.received += len(chunk)
        self.data.extend(chunk)
        self._scan_rom(chunk)
        n = RELAY.size + 4
        while len(self.data) >= n:
            packet = bytes(self.data[:n])
            if relay_record(packet):
                del self.data[:n]
                self.download_mode = False
                if packet[:4] == b"RHB1":
                    self.heartbeats += 1
                yield packet
                continue
            # Preserve incomplete record signatures across successive USB reads.
            k = self.data.find(b"R", 1)
            count = k if k > 0 else len(self.data)
            self.skipped += count
            del self.data[:count]


class Sequence:
    """Count gaps in the observed span. Late arrivals within 4096 records repair gaps."""
    def __init__(self):
        self.session = None
        self.first = self.high = self.count = 0
        self.recent = set()
        self.old = []
        self.duplicates = self.late = 0

    def accept(self, session, seq):
        if session != self.session:
            if session in self.old:
                return False
            if self.session is not None:
                self.old = (self.old + [self.session])[-8:]
            self.session = session
            self.first = self.high = seq
            self.count = self.duplicates = self.late = 0
            self.recent.clear()
        if seq in self.recent:
            self.duplicates += 1
            return False
        if seq < self.high - 4095:
            return False
        if seq < self.high:
            self.late += 1
        self.high = max(seq, self.high)
        self.first = min(seq, self.first)
        self.count += 1
        self.recent.add(seq)
        if len(self.recent) > 8192:
            self.recent = {i for i in self.recent if i > self.high - 4096}
        return True

    @property
    def gaps(self):
        return self.high - self.first + 1 - self.count if self.count else 0


class State:
    def __init__(self):
        self.usb = Sequence()
        self.data = Sequence()
        self.lq = Sequence()
        self.last_data = self.last_relay = self.last_hb = float("-inf")
        self.value = self.src_drop = self.usb_drop = 0
        self.associated = self.good = self.bad = self.channel = 0
        self.uav_id = self.micro_uav_id = "-"

    def ingest(self, packet, now):
        kind, boot, seq, failed, payload = RELAY.unpack_from(packet)
        if boot != self.usb.session and boot not in self.usb.old:
            self.last_hb = self.last_data = float("-inf")
            self.uav_id = self.micro_uav_id = "-"
        if not self.usb.accept(boot, seq):
            return
        self.last_relay = now
        if self.usb.high == seq:
            self.usb_drop = failed
        if kind == b"RHB1":
            if seq == self.usb.high or now - self.last_hb > 2:
                self.associated, self.good, self.bad, self.channel, _ = STATUS.unpack(payload)
                # Old RHB1 frames have twelve zero bytes here.
                node_id = payload[20:].rstrip(b"\0")
                self.uav_id = node_id.decode("ascii") if re.fullmatch(rb"uav-[0-9]{3}", node_id) else "-"
                self.last_hb = now
        else:
            _, node, value, origin, index, _, failures = SOURCE.unpack_from(payload)
            if self.data.accept((node, origin), index) and self.data.high == index:
                self.micro_uav_id = f"micro-{node:03d}"
                self.value, self.src_drop, self.last_data = value, failures, now

    def on_ground(self, buf, now):
        if not valid(buf, GROUND) or buf[:4] != b"GND1":
            return False
        _, session, seq, packet = GROUND.unpack_from(buf)
        if not relay_record(packet):
            return False
        if self.lq.accept(session, seq):
            self.ingest(packet, now)
        return True

    def show(self, now):
        station = ("up" if self.associated else "down") if now - self.last_hb < 3 else "?"
        if now - self.last_relay >= 3:
            state = "NO_RELAY"
        elif now - self.last_data >= 2:
            state = "NO_MICRO_DATA"
        else:
            state = "LIVE"
        val = str(self.value) if state == "LIVE" else "-"
        uav = self.uav_id if state != "NO_RELAY" else "-"
        micro_uav = self.micro_uav_id if state == "LIVE" else "-"
        return (f"{state} sta={station} ch={self.channel} value={val} "
                f"micro_uav={micro_uav} uav={uav} "
                f"micro_rx={self.data.count} micro_gap={self.data.gaps} src_drop={self.src_drop} "
                f"ap_ok={self.good} ap_bad={self.bad} usb_gap={self.usb.gaps} usb_drop={self.usb_drop}")


@contextlib.contextmanager
def serial_source(path, stream):
    import fcntl
    import termios
    import tty
    # Only read from the native ESP USB device. Avoid opening flight peripherals.
    node = (Path("/sys/class/tty") / Path(path).resolve().name / "device").resolve()
    parent = next((p for p in node.parents if (p / "idVendor").is_file()), None)
    if not parent or ((parent / "idVendor").read_text().strip().lower(),
                      (parent / "idProduct").read_text().strip().lower()) != ("303a", "1001"):
        raise ValueError("Expected ESP USB Serial/JTAG 303a:1001. Check /dev/serial/by-id/")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOCTTY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        original = termios.tcgetattr(fd)
        try:
            tty.setraw(fd, termios.TCSANOW)
            flags = termios.tcgetattr(fd)
            flags[2] &= ~(termios.CRTSCTS | termios.HUPCL)
            flags[2] |= termios.CLOCAL | termios.CREAD
            termios.tcsetattr(fd, termios.TCSANOW, flags)
            stream.inspect_startup(fd)
            yield fd
        finally:
            with contextlib.suppress(OSError, termios.error):
                termios.tcsetattr(fd, termios.TCSANOW, original)
    finally:
        os.close(fd)


def bridge(sock, target, device):
    session, index, errors = secrets.randbits(32), 0, 0
    state, stream = State(), Deframer()
    report = 0
    sock.setblocking(False)
    with serial_source(device, stream) as fd:
        while True:
            ready, _, _ = select.select([fd], [], [], 0.2)
            now = time.monotonic()
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    raise OSError("USB disconnected")
                for packet in stream.feed(chunk):
                    state.ingest(packet, now)
                    if target:
                        out = seal(GROUND.pack(b"GND1", session, index, packet))
                        index = (index + 1) & 0xffffffff
                        try:
                            sock.sendto(out, target)
                        except OSError:
                            errors += 1
            if now >= report:
                print(f"{state.show(now)} {stream.diagnostic(state, now)} "
                      f"usb_skip_B={stream.skipped} lq_tx={index} "
                      f"send_fail={errors}", flush=True)
                report = now + 1


def ground(sock, source, stop=None):
    state, probes = State(), Sequence()
    bad = 0
    report, last_probe = 0, float("-inf")
    sock.settimeout(0.2)
    while stop is None or not stop.is_set():
        try:
            buf, addr = sock.recvfrom(2048)
        except socket.timeout:
            buf, addr = None, None
        now = time.monotonic()
        if buf is not None and addr[0] == source:
            if valid(buf, PROBE) and buf[:4] == b"LQT1":
                _, session, seq, stamp = PROBE.unpack_from(buf)
                probes.accept(session, seq)
                last_probe = now
                # Echo only test requests from the explicitly selected peer.
                try:
                    sock.sendto(seal(PROBE.pack(b"LQA1", session, seq, stamp)), addr)
                except OSError as exc:
                    print(f"Probe received, echo failed: {exc}", flush=True)
            elif not state.on_ground(buf, now):
                bad += 1
        if now >= report:
            label = "LQ_PROBE" if now - last_probe < 2 and now - state.last_relay >= 3 else state.show(now)
            print(f"{label} lq_rx={state.lq.count} lq_gap={state.lq.gaps} "
                  f"lq_late={state.lq.late} lq_dup={state.lq.duplicates} bad={bad} "
                  f"probe_rx={probes.count} probe_gap={probes.gaps}", flush=True)
            report = now + 1


def probe(sock, target, count):
    session = secrets.randbits(32)
    sent, rtts = {}, {}
    next_send = time.monotonic()
    while len(sent) < count or time.monotonic() < next_send + 1:
        now = time.monotonic()
        if len(sent) < count and now >= next_send:
            index, stamp = len(sent), time.monotonic_ns()
            sock.sendto(seal(PROBE.pack(b"LQT1", session, index, stamp)), target)
            sent[index] = stamp
            next_send = now + 0.1
        sock.settimeout(max(0.001, next_send - now) if len(sent) < count else 0.05)
        try:
            packet, addr = sock.recvfrom(2048)
        except socket.timeout:
            continue
        if addr != target or not valid(packet, PROBE):
            continue
        sig, run, seq, stamp = PROBE.unpack_from(packet)
        if sig == b"LQA1" and run == session and sent.get(seq) == stamp:
            rtts.setdefault(seq, (time.monotonic_ns() - stamp) / 1e6)
    result = f"sent={count} echo={len(rtts)} unanswered={count-len(rtts)}"
    if rtts:
        times = sorted(rtts.values())
        result += f" RTT_p95_ms={times[(95*len(times)-1)//100]:.2f}"
    print(result, flush=True)
    return 0 if rtts else 1


def address(value):
    try:
        ip = ipaddress.IPv4Address(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc))
    if ip.is_multicast or ip.is_unspecified or int(ip) == 0xffffffff:
        raise argparse.ArgumentTypeError("Use a unicast IPv4 address")
    return str(ip)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cmd = parser.add_subparsers(dest="action", required=True)
    g = cmd.add_parser("ground", help="Listen for SU17 messages on the LQ ground host")
    g.add_argument("--source", type=address, default="192.168.1.88")
    p = cmd.add_parser("probe", help="Probe the LQ segment without either C6")
    p.add_argument("--to", type=address, required=True)
    p.add_argument("--count", type=int, default=100)
    b = cmd.add_parser("bridge", help="Read uav C6 on SU17 (local diagnostics if --to omitted)")
    b.add_argument("--device", required=True)
    b.add_argument("--to", type=address)
    for sub in (g, b, p):
        sub.add_argument("--port", type=int, default=15610)
        sub.add_argument("--bind", type=address, help="Local IPv4 on LQ interface")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("Invalid UDP port")
    if args.action == "probe" and not 1 <= args.count <= 100000:
        parser.error("Use --count between 1 and 100000")
    if args.action == "bridge" and not os.path.isdir("/sys/class/tty"):
        parser.error("bridge requires Linux on the SU17")
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind((args.bind or "0.0.0.0", args.port if args.action == "ground" else 0))
            if args.action == "ground":
                print(f"Listening on {sock.getsockname()}, accepting {args.source}", flush=True)
                ground(sock, args.source)
            else:
                target = (args.to, args.port) if args.to else None
                if args.action == "probe":
                    return probe(sock, target, args.count)
                bridge(sock, target, args.device)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
