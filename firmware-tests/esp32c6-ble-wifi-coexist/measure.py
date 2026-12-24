# /// script
# requires-python = ">=3.11"
# dependencies = ["bleak"]
# ///
"""Measure ESP32-C6 downlink goodput and application RTT during RF coexistence."""

import argparse
import asyncio
import csv
import json
import math
import secrets
import socket
import struct
from collections import Counter
from contextlib import AsyncExitStack
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path
from time import perf_counter


DEVICE = "C6-Coexist-Test"
STATUS_UUID = "91647f1b-97c7-4ba2-a2a5-724d84981d01"
STREAM_UUID = "91647f1b-97c7-4ba2-a2a5-724d84981d02"
PROBE_PORT = 5051
STREAM_PORT = 5052
UDP_STREAM_PORT = 5053
UDP_MAGIC = 0x31445543
UDP_HEADER = struct.Struct("<2I")
UDP_REQUEST = struct.Struct("<7I")
UDP_COUNTS = struct.Struct("<4I")
UDP_MAX_PACKETS_PER_SECOND = 2000
BLE, WIFI = 1, 2
STATUS = struct.Struct("<5I")
U32 = struct.Struct("<I")

# Scenario -> (connected links, links carrying data and RTT probes)
SCENARIOS = {
    "ble-only": (BLE, BLE),
    "wifi-only": (WIFI, WIFI),
    "ble-with-wifi": (BLE | WIFI, BLE),
    "wifi-with-ble": (BLE | WIFI, WIFI),
    "both": (BLE | WIFI, BLE | WIFI),
}


@dataclass(frozen=True)
class Status:
    boot: int
    flags: int
    ble_disconnects: int
    wifi_disconnects: int
    wifi_channel: int

    @classmethod
    def decode(cls, raw):
        return cls(*STATUS.unpack(raw))

    def validate(self, connected, initial=None):
        expected = connected | (connected << 2)
        if self.flags != expected:
            raise ValueError(f"radio/link flags 0x{self.flags:x}, expected 0x{expected:x}")
        if initial is not None:
            if self.boot != initial.boot:
                raise ValueError("DUT boot ID changed or links reached different boards")
            if self != initial:
                raise ValueError(f"DUT link state changed: {initial} -> {self}")


@dataclass
class Traffic:
    start: float
    duration: float
    bytes_by_second: Counter = field(default_factory=Counter)
    first_rx: float | None = None
    last_rx: float | None = None
    gap_seconds: float = 0.0
    received: int = 0
    last_sequence: int | None = None
    sequence_gaps: int = 0
    repeated_or_late: int = 0
    notification_sizes: set = field(default_factory=set)
    probes: list = field(default_factory=list)

    @property
    def end(self):
        return self.start + self.duration

    def add(self, now, length, sequence=None, *, bin_second=None):
        if bin_second is None and not self.start <= now < self.end:
            return
        if sequence is not None:
            if self.last_sequence is not None:
                step = (sequence - self.last_sequence) & 0xFFFFFFFF
                if step == 0 or step >= 0x80000000:
                    self.repeated_or_late += 1
                    return
                self.sequence_gaps += step - 1
            self.last_sequence = sequence
            self.notification_sizes.add(length + U32.size)
        if self.first_rx is None:
            self.first_rx = now
        if self.last_rx is not None:
            self.gap_seconds = max(self.gap_seconds, now - self.last_rx)
        self.last_rx = now
        self.received += 1
        offset = int(now - self.start) if bin_second is None else bin_second
        self.bytes_by_second[offset] += length

    def bins(self):
        for offset in range(math.ceil(self.duration)):
            seconds = min(self.duration - offset, 1)
            length = self.bytes_by_second[offset]
            yield offset, seconds, length, length * 8 / seconds / 1000

    def summary(self):
        latency = sorted(row[1] for row in self.probes if row[2] == "ok")
        total = self.bytes_by_second.total()
        gap = self.duration if self.first_rx is None else min(self.duration, max(
            self.gap_seconds, self.first_rx - self.start, self.end - self.last_rx
        ))
        report = {
            "payload_bytes": total,
            "goodput_kbps": total * 8 / self.duration / 1000,
            "lowest_full_second_kbps": min(
                (kbps for _, seconds, _, kbps in self.bins() if seconds == 1), default=None
            ),
            "longest_rx_gap_ms": gap * 1000,
            "probe_counts": dict(Counter(row[2] for row in self.probes)),
            "probe_success_pct": 100 * len(latency) / len(self.probes) if self.probes else None,
            "rtt_ms": {
                f"p{n}": latency[math.ceil(n * len(latency) / 100) - 1] if latency else None
                for n in (50, 95, 99, 100)
            },
        }
        if self.last_sequence is not None:
            report.update(
                notifications=self.received, notification_sizes=sorted(self.notification_sizes),
                sequence_gaps=self.sequence_gaps, repeated_or_late=self.repeated_or_late,
            )
        return report


async def wifi_probe(sock):
    loop = asyncio.get_running_loop()
    token = secrets.token_bytes(8)
    await loop.sock_sendall(sock, token)
    while True:
        reply = await loop.sock_recv(sock, 512)
        if reply[:8] == token:
            return Status.decode(reply[8:])


async def read_wifi_stream(reader, traffic, issues):
    try:
        while data := await reader.read(65536):
            traffic.add(perf_counter(), len(data))
            await asyncio.sleep(0)
        issues.add("Wi-Fi TCP stream closed before the run ended")
    except OSError as exc:
        issues.add(f"Wi-Fi TCP stream failed: {exc}")


class UdpReception:
    def __init__(self, args):
        self.token = secrets.randbits(32)
        self.size = args.udp_size
        self.rate = args.udp_kbps
        self.duration_ms = round(args.duration * 1000)
        self.warmup_ms = round(args.warmup * 1000)
        self.seen = bytearray(self.duration_ms * self.rate // (self.size * 8))
        self.highest = -1
        self.duplicates = 0
        self.reordered = 0

    async def receive(self, peer, traffic, issues):
        loop = asyncio.get_running_loop()
        try:
            while True:
                data = await loop.sock_recv(peer, 65536)
                if len(data) < UDP_HEADER.size:
                    continue
                token, seq = UDP_HEADER.unpack_from(data)
                if token != self.token or seq & 0x80000000:
                    continue
                if len(data) != self.size or seq >= len(self.seen):
                    issues.add("Wi-Fi UDP received an invalid measurement datagram")
                    continue
                if self.seen[seq]:
                    self.duplicates += 1
                    continue
                self.seen[seq] = 1
                self.reordered += seq < self.highest
                self.highest = max(self.highest, seq)
                # Attribute late or reordered deliveries to the original send slot.
                offset = seq * self.size * 8 // (self.rate * 1000)
                traffic.add(perf_counter(), len(data), bin_second=offset)
                await asyncio.sleep(0)
        except OSError as exc:
            issues.add(f"Wi-Fi UDP stream failed: {exc}")

    def summary(self, sender_counts, received):
        scheduled, sent, send_errors, pacing_skips = sender_counts
        if scheduled != len(self.seen) or sent + send_errors + pacing_skips != scheduled or received > sent:
            raise ValueError("Wi-Fi UDP sender/receiver counts are inconsistent")
        return {
            "target_kbps": self.rate,
            "datagram_payload_bytes": self.size,
            "scheduled_datagrams": scheduled,
            "sent_datagrams": sent,
            "sender_kbps": sent * self.size * 8 / self.duration_ms,
            "sender_send_errors": send_errors,
            "sender_pacing_skips": pacing_skips,
            "received_datagrams": received,
            "lost_datagrams": sent - received,
            "loss_pct": 100 * (sent - received) / sent if sent else None,
            "duplicate_datagrams": self.duplicates,
            "reordered_datagrams": self.reordered,
        }


async def collect_probes(link, probe, traffic, args, initial, connected, issues):
    due = traffic.start
    while due < traffic.end:
        await asyncio.sleep(max(0, due - perf_counter()))
        started = perf_counter()
        if started < due:
            continue
        if started >= traffic.end:
            break
        rtt, detail = None, ""
        try:
            status = await asyncio.wait_for(probe(), args.probe_timeout)
            rtt = (perf_counter() - started) * 1000
            status.validate(connected, initial)
            outcome = "ok"
        except TimeoutError:
            outcome = "timeout"
        except Exception as exc:
            outcome, detail = "error", str(exc)
            if isinstance(exc, (ValueError, struct.error)):
                issues.add(f"{link} invalid probe: {detail}")
        traffic.probes.append((started - traffic.start, rtt, outcome, detail))
        due = max(due + args.probe_interval, perf_counter())


async def measure(args, result, traffic, issues):
    connected, loaded = SCENARIOS[args.scenario]
    udp = UdpReception(args) if args.udp_kbps is not None else None
    async with AsyncExitStack() as stack:
        probes = {}
        armed = False
        if connected & BLE:
            from bleak import BleakClient, BleakScanner

            def matches(device, advertisement):
                if args.ble_address:
                    return device.address.casefold() == args.ble_address.casefold()
                return advertisement.local_name == DEVICE

            device = await BleakScanner.find_device_by_filter(matches, timeout=args.setup_timeout)
            if device is None:
                raise RuntimeError(f"BLE device {args.ble_address or DEVICE} not found")
            result["ble_address"] = device.address
            def disconnected(_client):
                if armed:
                    issues.add("BLE disconnected during the run")

            client = await stack.enter_async_context(BleakClient(
                device, disconnected_callback=disconnected, timeout=args.setup_timeout
            ))
            async def ble_probe():
                return Status.decode(await client.read_gatt_char(STATUS_UUID, use_cached=False))

            probes["ble"] = ble_probe
        if connected & WIFI:
            peer = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            stack.callback(peer.close)
            peer.connect((args.host, PROBE_PORT))
            peer.setblocking(False)
            probes["wifi"] = lambda: wifi_probe(peer)

        initial = None
        for link, probe in probes.items():
            try:
                status = await asyncio.wait_for(probe(), args.setup_timeout)
                result["initial_status"][link] = asdict(status)
                status.validate(connected, initial)
            except TimeoutError as exc:
                raise RuntimeError(f"{link} preflight probe timed out") from exc
            initial = status

        if loaded & WIFI and udp is None:
            async with asyncio.timeout(args.setup_timeout):
                reader, writer = await asyncio.open_connection(args.host, STREAM_PORT)
                stack.callback(writer.close)
                if U32.unpack(await reader.readexactly(U32.size))[0] != initial.boot:
                    raise ValueError("TCP stream boot ID did not match the probes")
        if loaded & BLE:
            def receive(_characteristic, data):
                if len(data) < U32.size:
                    issues.add("Short BLE notification")
                elif "ble" in traffic:
                    sequence = U32.unpack_from(data)[0]
                    traffic["ble"].add(perf_counter(), len(data) - U32.size, sequence)

            await asyncio.wait_for(client.start_notify(STREAM_UUID, receive), args.setup_timeout)

        if udp is not None:
            data_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            stack.callback(data_socket.close)
            data_socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
            data_socket.connect((args.host, UDP_STREAM_PORT))
            data_socket.setblocking(False)
            async with asyncio.timeout(args.setup_timeout):
                reader, writer = await asyncio.open_connection(args.host, UDP_STREAM_PORT)
                stack.callback(writer.close)
                await asyncio.get_running_loop().sock_sendall(data_socket, b"\0")
                writer.write(UDP_REQUEST.pack(
                    UDP_MAGIC, udp.token, data_socket.getsockname()[1], udp.size, udp.rate,
                    udp.warmup_ms, udp.duration_ms,
                ))
                await writer.drain()
                try:
                    reply = await reader.readexactly(UDP_HEADER.size)
                except asyncio.IncompleteReadError as exc:
                    message = "DUT closed the UDP control connection before acknowledging the test"
                    if udp.rate > udp.size * 8:
                        message += ". Flash the current firmware to enable rates above 1000 datagrams/s"
                    raise RuntimeError(message) from exc
                magic, boot = UDP_HEADER.unpack(reply)
                if magic != UDP_MAGIC or boot != initial.boot:
                    raise ValueError("UDP control response did not match the DUT or protocol")
        start = perf_counter() + args.warmup
        armed = True
        probe_tasks = []
        for link, bit in (("ble", BLE), ("wifi", WIFI)):
            if loaded & bit:
                traffic[link] = Traffic(start, args.duration)
                probe_tasks.append(asyncio.create_task(collect_probes(
                    link, probes[link], traffic[link], args, initial, connected, issues
                )))
        tasks = probe_tasks.copy()
        if loaded & WIFI:
            receive = (udp.receive(data_socket, traffic["wifi"], issues) if udp is not None
                       else read_wifi_stream(reader, traffic["wifi"], issues))
            reader_task = asyncio.create_task(receive)
            tasks.append(reader_task)
        print(f"{args.scenario}: warming up for {args.warmup:g}s, then measuring for {args.duration:g}s",
              flush=True)
        try:
            while (remaining := start + args.duration - perf_counter()) > 0:
                await asyncio.sleep(remaining)
            await asyncio.gather(*probe_tasks)
            if loaded & WIFI:
                if udp is not None:
                    counts = UDP_COUNTS.unpack(await asyncio.wait_for(
                        reader.readexactly(UDP_COUNTS.size), args.setup_timeout
                    ))
                    # TCP completion can overtake the last UDP datagrams.
                    await asyncio.sleep(0.5)
                    result["wifi_udp"] = udp.summary(counts, traffic["wifi"].received)
                reader_task.cancel()
                writer.close()
            if loaded & BLE and client.is_connected:
                try:
                    await asyncio.wait_for(client.stop_notify(STREAM_UUID), args.setup_timeout)
                except Exception as exc:
                    issues.add(f"BLE stop notifications failed: {exc}")
            for link, probe in probes.items():
                try:
                    status = await asyncio.wait_for(probe(), args.setup_timeout)
                    result["final_status"][link] = asdict(status)
                    status.validate(connected, initial)
                except TimeoutError:
                    issues.add(f"{link} final probe timed out")
                except Exception as exc:
                    issues.add(f"{link} final probe failed: {exc}")
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            armed = False


async def run(args, output):
    traffic, issues = {}, set()
    result = {
        "settings": {key: value for key, value in vars(args).items() if key != "output"},
        "initial_status": {},
        "final_status": {},
    }
    try:
        await measure(args, result, traffic, issues)
    except Exception as exc:
        issues.add(f"{type(exc).__name__}: {exc}")
    result["links"] = {link: data.summary() for link, data in traffic.items()}
    for link, summary in result["links"].items():
        if not summary["payload_bytes"]:
            issues.add(f"{link} delivered no measured payload")
        if not summary["probe_counts"].get("ok"):
            issues.add(f"{link} completed no valid RTT probes")
    result["issues"] = sorted(issues)

    with (output / "throughput.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(("link", "offset_s", "window_s", "payload_bytes", "goodput_kbps"))
        for link, data in traffic.items():
            writer.writerows((link, *row) for row in data.bins())
    with (output / "probes.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(("link", "offset_s", "rtt_ms", "outcome", "detail"))
        for link, data in traffic.items():
            writer.writerows((link, *row) for row in data.probes)
    report = json.dumps(result, indent=2)
    (output / "summary.json").write_text(report + "\n", encoding="utf-8")
    print(report)
    print(f"Results: {output}")
    return 1 if issues else 0


def nonnegative(value):
    number = float(value)
    if not math.isfinite(number) or number < 0:
        raise argparse.ArgumentTypeError("expected a finite nonnegative number")
    return number


def positive(value):
    number = nonnegative(value)
    if number == 0:
        raise argparse.ArgumentTypeError("expected a positive number")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario", choices=SCENARIOS)
    parser.add_argument("--duration", type=positive, default=60,
                        help="measurement window in seconds (default: %(default)s)")
    parser.add_argument("--warmup", type=nonnegative, default=3, help="unmeasured warmup in seconds")
    parser.add_argument("--probe-interval", type=positive, default=0.25, help="seconds between RTT probes")
    parser.add_argument("--probe-timeout", type=positive, default=1, help="RTT probe timeout in seconds")
    parser.add_argument("--setup-timeout", type=positive, default=15, help="setup timeout per operation")
    parser.add_argument("--host", default="192.168.4.1", help="IPv4 address of the DUT")
    parser.add_argument("--ble-address", help="select a specific BLE device by address")
    parser.add_argument("--udp-kbps", type=int, help="fixed Wi-Fi UDP payload bitrate in kbps (default: TCP)")
    parser.add_argument("--udp-size", type=int, default=1200, help="UDP payload bytes, including test header")
    parser.add_argument("--output", type=Path, help="new directory for CSV and JSON results")
    args = parser.parse_args()
    if args.udp_kbps is not None:
        if not SCENARIOS[args.scenario][1] & WIFI:
            parser.error("--udp-kbps requires a scenario with Wi-Fi traffic")
        if not 256 <= args.udp_size <= 1400:
            parser.error("UDP size must be 256–1400 bytes")
        max_kbps = args.udp_size * 8 * UDP_MAX_PACKETS_PER_SECOND // 1000
        if not 1 <= args.udp_kbps <= max_kbps:
            parser.error(f"UDP rate must be 1–{max_kbps} kbps with {args.udp_size}-byte payloads "
                         f"(at most {UDP_MAX_PACKETS_PER_SECOND} datagrams/s)")
        if not 0.1 <= args.duration <= 300 or args.warmup > 30:
            parser.error("UDP duration must be 0.1–300 s and warmup at most 30 s")
        args.duration = round(args.duration * 1000) / 1000
        args.warmup = round(args.warmup * 1000) / 1000
        if round(args.duration * 1000) * args.udp_kbps < args.udp_size * 8:
            parser.error("UDP duration is too short to send one datagram at the configured rate")
    label = args.scenario + ("-udp" if args.udp_kbps is not None else "")
    output = args.output or (Path(__file__).resolve().parent / "results" /
                             f"{datetime.now():%Y%m%d-%H%M%S-%f}-{label}")
    output.mkdir(parents=True, exist_ok=False)
    raise SystemExit(asyncio.run(run(args, output)))


if __name__ == "__main__":
    main()
