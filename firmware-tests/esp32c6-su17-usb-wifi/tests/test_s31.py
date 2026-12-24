"""Exercise the S31 USB CDC boundary without an attached board or network sockets."""
import io
import socket
import sys
import time
import types
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc"))
from receiver import Monitor
from s31_usb import Deframer, ROUTE, S31Link, find_device
from video_link import Encoder, usb_frame


def frame(kind, data):
    return usb_frame(ROUTE.pack(kind, socket.inet_aton("192.168.4.2"), 49152) + data)


class Port:
    port = "COMtest"

    def __init__(self):
        self.buffer = bytearray()
        self.writes = []
        self.closed = False

    def open(self):
        self.opened_with = (self.port, self.dtr, self.rts)

    @property
    def in_waiting(self):
        return len(self.buffer)

    def read(self, n):
        if self.closed:
            raise OSError("unplug")
        data = self.buffer[:n]
        del self.buffer[:n]
        return data

    def write(self, data):
        self.writes.append(data)
        return len(data)

    def close(self):
        self.closed = True


class BridgeTest(unittest.TestCase):
    def setUp(self):
        self.port = Port()
        self.serial = types.SimpleNamespace(Serial=Mock(side_effect=lambda **kw: self.port),
                                            SerialException=OSError)
        with patch.dict(sys.modules, {"serial": self.serial}):
            self.link = S31Link("COMtest")
        ports = types.SimpleNamespace(list_ports=types.SimpleNamespace(comports=lambda: []))
        mock_ports = patch.dict(sys.modules, {"serial.tools": ports})
        mock_ports.start()
        self.addCleanup(mock_ports.stop)
        self.output = []
        with patch("receiver.bind_udp", side_effect=AssertionError("Unexpected UDP bind")):
            self.monitor = Monitor(5600, self.output.append, bridge=self.link)
        self.addCleanup(self.monitor.close)

    def test_cdc_settings(self):
        self.monitor.tick()
        options = self.serial.Serial.call_args.kwargs
        self.assertIsNone(options["port"])
        self.assertEqual(options["baudrate"], 115200)
        self.assertFalse(any(options[key] for key in ("xonxoff", "rtscts", "dsrdtr")))
        self.assertEqual(self.port.opened_with, ("COMtest", True, False))

    def test_auto_port_requires_one_video_cdc(self):
        ports = [types.SimpleNamespace(device="COM5", vid=0x303A, pid=0x1001)]
        tools = types.SimpleNamespace(list_ports=types.SimpleNamespace(comports=lambda: ports))
        with patch.dict(sys.modules, {"serial": self.serial, "serial.tools": tools}):
            with self.assertRaises(OSError):
                find_device()
            ports.append(types.SimpleNamespace(device="COM13", vid=0x10C4, pid=0xEA60))
            with self.assertRaises(OSError):
                find_device("COM13")
            ports.append(types.SimpleNamespace(device="COM14", vid=0x303A, pid=0x4003,
                                               serial_number="S31-USB-TEST"))
            with self.assertRaises(OSError):
                find_device()
            ports.append(types.SimpleNamespace(device="COM15", vid=0x303A, pid=0x4003,
                                               serial_number="SU17S31AP"))
            self.assertEqual(find_device(), "COM15")
            ports.append(types.SimpleNamespace(device="COM16", vid=0x303A, pid=0x4003,
                                               serial_number="SU17S31AP"))
            with self.assertRaises(OSError):
                find_device()

    def test_fragment_and_crc_resync(self):
        payload = bytes(range(256))*5 + b"S17U"
        good = frame(b"V", payload)
        broken = bytearray(frame(b"C", b"S17C 12345678"))
        broken[-1] ^= 1
        for size in (1, 5, 64, 512, 4096):
            stream = b"junk" + broken + good + good
            decoder = Deframer()
            got = [entry for i in range(0, len(stream), size)
                   for entry in decoder.feed(stream[i:i+size])]
            self.assertEqual(got, [(b"V", ("192.168.4.2", 49152), payload)]*2)
            self.assertEqual(decoder.skipped, len(broken) + 4)

    def test_two_rtt_paths_and_fec(self):
        self.port.buffer.extend(frame(b"B", b"S31B 1 5 HS") + frame(b"C", b"S17C 1234abcd -45 4 0 2"))
        self.monitor.tick()
        request, = self.port.writes
        self.assertRegex(request, rb"^S17Q [a-f0-9]{8}\n$")
        token = request[5:-1]
        self.port.buffer.extend(frame(b"C", b"S17R " + token) + frame(b"V", b"S17A " + token))
        encoder = Encoder()
        ts = [(b"\x47" + bytes([i])*187)*7 for i in range(6)]
        packets = [p for data in ts for p in encoder.push(data, 1)]
        for i, packet in enumerate(packets):
            if i not in (1, 3):
                self.port.buffer.extend(frame(b"V", packet))
        self.monitor.tick()
        now = time.perf_counter() + .2
        self.monitor.playback.drain(now)
        stats = self.monitor.snapshot(now)
        self.assertEqual(self.output, ts)
        self.assertTrue(stats["s31_online"] and stats["s31_station"] and stats["online"])
        self.assertEqual(stats["s31_usb_speed"], "HS")
        self.assertEqual((stats["s31_drops"], stats["drops"]), (5, 4))
        self.assertIsNotNone(stats["c6"])
        self.assertIsNotNone(stats["su17"])
        self.assertEqual((stats["repaired"], stats["residual"]), (2, 0))

    def test_status_when_c6_is_offline_and_after_unplug(self):
        self.port.buffer.extend(frame(b"B", b"S31B 0 0 FS"))
        self.monitor.tick()
        stats = self.monitor.snapshot(time.perf_counter())
        self.assertTrue(stats["s31_online"])
        self.assertEqual(stats["s31_usb_speed"], "FS")
        self.assertFalse(stats["online"])
        self.port.close()
        with patch("sys.stderr", io.StringIO()):
            self.monitor.tick()
        self.assertFalse(self.link.stats(time.perf_counter())["s31_online"])
        self.link.retry = 0
        self.port = Port()
        self.port.buffer.extend(frame(b"B", b"S31B 1 13 HS"))
        self.monitor.tick()
        self.assertTrue(self.link.stats(time.perf_counter())["s31_station"])


if __name__ == "__main__":
    unittest.main()
