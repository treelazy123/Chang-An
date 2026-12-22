"""Bidirectional S31 USB-OTG CDC-ACM bridge for SU17 datagrams and feedback."""
import socket
import struct
import sys
import time
import zlib

from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "su17"))
from video_link import USB, HEADER, SYMBOL_BYTES

ROUTE = struct.Struct("!c4sH")
USB_ID = (0x303A, 0x4003)
USB_SERIAL = "SU17S31AP"
MAX_BODY = ROUTE.size + HEADER.size + SYMBOL_BYTES


class Deframer:
    def __init__(self):
        self.data = bytearray()
        self.skipped = 0

    def feed(self, chunk):
        self.data.extend(chunk)
        data = self.data
        while len(data) >= USB.size:
            pos = data.find(b"S17U")
            if pos:
                # A signature can itself straddle two serial reads.
                count = pos if pos > 0 else len(data) - 3
                del data[:count]
                self.skipped += count
                continue
            _, size, crc = USB.unpack_from(data)
            if ROUTE.size < size <= MAX_BODY:
                end = USB.size + size
                if len(data) < end:
                    return
                body = bytes(data[USB.size:end])
                if zlib.crc32(body) == crc:
                    del data[:end]
                    kind, ip, port = ROUTE.unpack_from(body)
                    yield kind, (socket.inet_ntoa(ip), port), body[ROUTE.size:]
                    continue
            del data[:1]
            self.skipped += 1


def find_device(device="auto"):
    from serial.tools import list_ports
    ports = list(list_ports.comports())
    if device.lower() != "auto":
        for p in ports:
            if p.device.lower() == device.lower() and p.vid is not None:
                if (p.vid, p.pid) != USB_ID or p.serial_number == "S31-USB-TEST":
                    raise OSError(f"{device} is not the S31 video CDC port. Check USB-OTG")
        return device
    found = [p.device for p in ports if (p.vid, p.pid) == USB_ID and
             (p.serial_number or "").upper() == USB_SERIAL]
    if len(found) != 1:
        raise OSError("Expected one SU17S31AP OTG port. Specify --s31 COMx if needed")
    return found[0]


class S31Link:
    def __init__(self, device):
        import serial
        self.serial = serial
        self.device = device
        self.port = None
        self.framer = Deframer()
        self.retry = 0
        self.last_error = None
        self.last_beacon = None
        self.station = False
        self.drops = 0
        self.speed = None

    def close(self):
        if self.port is not None:
            self.port.close()
            self.port = None
        self.last_beacon = None
        self.speed = None
        self.framer.data.clear()

    def disconnected(self, exc):
        self.close()
        self.retry = time.perf_counter() + 2
        if str(exc) != self.last_error:
            self.last_error = str(exc)
            print(f"S31: {exc}; retrying in 2 s", file=sys.stderr, flush=True)

    def receive(self):
        try:
            if self.port is None:
                if time.perf_counter() < self.retry:
                    time.sleep(0.015)
                    return
                name = find_device(self.device)
                # CDC line coding is nominal. Data uses native USB bulk endpoints.
                self.port = self.serial.Serial(port=None, baudrate=115200, timeout=0.006,
                                               write_timeout=0.05, xonxoff=False,
                                               rtscts=False, dsrdtr=False)
                self.port.dtr = True
                self.port.rts = False
                self.port.port = name
                self.port.open()
                if hasattr(self.port, "set_buffer_size"):
                    try:
                        self.port.set_buffer_size(rx_size=65536)
                    except (OSError, self.serial.SerialException):
                        pass  # Optional driver hint.
                self.last_error = None
                print(f"S31 USB-OTG CDC | {name}", flush=True)
            chunk = self.port.read(min(32768, self.port.in_waiting or 1))
            for kind, addr, packet in self.framer.feed(chunk):
                if kind == b"B":
                    try:
                        sig, station, drops, speed = packet.split()
                        if sig == b"S31B" and station in (b"0", b"1") and speed in (b"HS", b"FS"):
                            self.drops = int(drops)
                            self.speed = speed.decode("ascii")
                            self.station = station == b"1"
                            self.last_beacon = time.perf_counter()
                    except ValueError:
                        continue
                elif kind in (b"V", b"C"):
                    yield kind == b"C", addr, packet
        except (OSError, self.serial.SerialException, ValueError) as exc:
            self.disconnected(exc)

    def send_probe(self, message):
        if self.port is None:
            raise OSError("S31 offline")
        try:
            if self.port.write(message + b"\n") != len(message) + 1:
                raise OSError("Short S31 probe write")
        except (OSError, self.serial.SerialException) as exc:
            self.disconnected(exc)
            raise OSError("S31 probe failed") from exc

    def stats(self, now):
        online = self.last_beacon is not None and now - self.last_beacon < 3
        return dict(s31_port=self.port.port if self.port else self.device,
                    s31_usb_speed=self.speed if online else None,
                    s31_online=online, s31_station=self.station if online else None,
                    s31_drops=self.drops if online else None, s31_skipped=self.framer.skipped)
