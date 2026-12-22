"""End-to-end loss injection through the sender and the desktop receiver."""
import io
import sys
import types
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc"))
from receiver import Monitor, WAIT
from video_link import Encoder, USB, HEADER, mode_request, nack_request

with patch.dict(sys.modules, {k: types.ModuleType(k) for k in ("termios", "tty", "fcntl")}):
    import send


class ModesTest(unittest.TestCase):
    def setUp(self):
        self.data = [(b"\x47" + bytes([n])*187)*7 for n in range(12)]
        self.out = []
        self.bridge = Mock()
        self.bridge.stats.return_value = {}
        self.m = Monitor(5600, self.out.append, bridge=self.bridge)
        self.m.control_packet(b"S17C 1234abcd -49 0 0 0", ("192.168.4.2", 5601), 1)
        self.addCleanup(self.m.close)

    def prepare(self, mode, lose=(1, 3)):
        self.encoder = Encoder(2, mode)
        self.packets = [p for d in self.data for p in self.encoder.push(d, 1)]
        for i, packet in enumerate(self.packets):
            if i not in lose:
                self.m.video_packet(packet, 1)

    def request(self, now):
        self.bridge.reset_mock()
        self.m.playback.drain(now)
        self.m.service_feedback(now)
        if self.bridge.send_probe.called:
            return self.bridge.send_probe.call_args.args[0]

    def test_normal(self):
        self.prepare("normal")
        self.assertEqual(len(self.packets), 12)
        self.assertIsNone(self.request(1.02))
        self.m.playback.drain(1.11)
        self.assertEqual(self.out, [d for i, d in enumerate(self.data) if i not in (1, 3)])
        stats = self.m.snapshot(1.2)
        self.assertEqual(stats["mode"], "normal")
        self.assertEqual(stats["loss"], stats["residual"])
        self.assertEqual(stats["missing"], 2)

    def test_fec_no_requests(self):
        self.prepare("fec")
        self.assertEqual(len(self.packets), 16)
        self.assertIsNone(self.request(1.01))
        self.assertEqual(self.out, self.data)
        self.m.playback.drain(1.12)
        self.assertEqual(self.m.snapshot(1.2)["repaired"], 2)

    def test_arq_mask_duplicates_and_recovery(self):
        self.prepare("arq")
        self.assertEqual(len(self.packets), 12)
        self.assertIsNone(self.request(1.004))
        n = self.request(1.010)
        self.assertEqual(n, nack_request(self.encoder.session, 1, 5))
        replies = list(self.encoder.retransmit(n, 1.018))
        self.assertEqual(len(replies), 2)
        for p in [replies[1], replies[1], replies[0]]:
            self.m.video_packet(p, 1.036)
        self.assertIsNone(self.request(1.06))
        self.assertEqual(self.out, self.data)
        self.m.playback.drain(1.1)
        stats = self.m.snapshot(1.2)
        self.assertEqual((stats["mode"], stats["nacks"], stats["retransmissions"]),
                         ("arq", 1, 3))
        self.assertEqual((stats["expected"], stats["missing"], stats["repaired"]), (12, 0, 2))
        self.assertGreater(stats["loss"], 0)
        self.assertEqual(stats["residual"], 0)

    def test_arq_reorder_retry_and_expiry(self):
        self.prepare("arq")
        self.m.video_packet(self.packets[1], 1.005)
        n = self.request(1.010)
        self.assertEqual(n, nack_request(self.encoder.session, 3, 1))
        self.assertIsNone(self.request(1.03))
        self.assertEqual(n, self.request(1.051))
        self.assertIsNone(self.request(1.075))
        self.m.video_packet(next(self.encoder.retransmit(n, 1.06)), 1 + WAIT + .001)
        self.assertEqual(self.out, self.data[:3] + self.data[4:])
        self.assertEqual(self.m.snapshot(1.2)["missing"], 1)
        self.assertIsNone(self.request(1.15))

    def test_arq_cache_bounds_and_validation(self):
        enc = Encoder(0, "arq")
        for i in range(260):
            list(enc.push(self.data[i % 12], 1))
        self.assertEqual(len(enc.cache), 256)
        for request in [b"S17N zzz", nack_request(enc.session ^ 1, 7, 1),
                        nack_request(enc.session, 0, 15)]:
            self.assertFalse(list(enc.retransmit(request, 1)))
        n = nack_request(enc.session, 5, 0xffff)
        self.assertEqual(len(list(enc.retransmit(n, 1))), 4)
        self.assertEqual(len(list(enc.retransmit(n, 1))), 0)
        single = nack_request(enc.session, 5, 1)
        self.assertEqual(len(list(enc.retransmit(single, 1.1))), 1)
        self.assertFalse(list(enc.retransmit(single, 1.2)))
        self.assertFalse(list(enc.retransmit(n, 1.5)))

    def test_nack_burst_and_offline_limits(self):
        self.prepare("arq", (1, 2, 3, 4, 5, 6))
        self.assertEqual(self.request(1.01), nack_request(self.encoder.session, 1, 15))
        self.assertIsNone(self.request(1.014))
        self.assertEqual(self.request(1.025), nack_request(self.encoder.session, 5, 3))
        self.m.last_status = -10
        self.assertIsNone(self.request(1.06))

    def test_direct_udp_feedback_port(self):
        self.prepare("arq", (2,))
        with patch("receiver.bind_udp") as bind:
            monitor = Monitor(5600, self.out.append)
        self.addCleanup(monitor.close)
        peer = ("192.168.4.2", 1234)
        monitor.control_packet(b"S17C 1234abcd -49 0 0 0", peer, 1)
        for i, packet in enumerate(self.packets):
            if i != 2:
                monitor.video_packet(packet, 1)
        monitor.service_feedback(1.02)
        bind.return_value.sendto.assert_called_once_with(nack_request(self.encoder.session, 2, 1), peer)

    def test_switch_control_and_old_session(self):
        self.prepare("arq", ())
        old = self.encoder
        self.m.request_mode(old.session, "normal", 1.01)
        req = self.request(1.02)
        self.assertEqual(old.requested_mode(req), "normal")
        self.assertEqual(self.request(1.28), req)
        self.prepare("normal", ())
        self.assertIsNone(self.encoder.requested_mode(req))
        self.m.video_packet(next(old.push(self.data[0], 1.3)), 1.35)
        self.assertIsNone(self.request(1.36))
        self.assertEqual(self.m.snapshot(1.4)["mode"], "normal")
        self.assertEqual(self.out, self.data * 2)

    def test_cli_defaults_and_conflicts(self):
        for flags, expected in [("", ("fec", 2)), ("--uart", ("fec", 1)),
                                ("--uart --mode arq", ("arq", 1)),
                                ("--fec 0", ("normal", 2)), ("--mode normal", ("normal", 2))]:
            args = send.parse_args(flags.split())
            self.assertEqual((args.mode, args.fec), expected)
        for flags in ("--legacy --mode arq", "--mode arq --fec 1", "--mode fec --fec 0"):
            with patch("sys.stderr", io.StringIO()), self.assertRaises(SystemExit):
                send.parse_args(flags.split())

    def test_real_sender_pump_and_control_lines(self):
        source, usb = 7, 8
        wire = bytearray()
        events = iter([(source, b"".join(self.data[:6])),
                       (usb, nack_request(12, 3, 1) + b"\n" + mode_request(12, "normal")[:5]),
                       (usb, mode_request(12, "normal")[5:] + b"\n"),
                       (source, b"".join(self.data[6:])), (source, b"")])

        def ready(readers, writers, errors, timeout):
            if writers:
                return [], writers, []
            fd, self.block = next(events)
            return [fd], [], []

        def write(fd, data):
            wire.extend(data[:100])
            return min(100, len(data))

        with patch.object(send.select, "select", ready), patch.object(send.os, "write", write), \
             patch.object(send.os, "read", lambda *_: self.block), patch("sys.stderr", io.StringIO()), \
             patch("video_link.secrets.randbits", side_effect=[12, 13]):
            with self.assertRaisesRegex(ConnectionError, "FFmpeg ended"):
                send.forward(source, usb, 1, False, "arq")
        headers = []
        while wire:
            _, size, _ = USB.unpack_from(wire)
            if size >= HEADER.size:
                headers.append(HEADER.unpack_from(wire, USB.size))
            del wire[:USB.size + size]
        self.assertEqual([h[0] for h in headers], [b"S17L"]*6+[b"S17T"]+[b"S17P"]*6)
        self.assertEqual(headers[6][1:4], (12, 0, 3))
        self.assertEqual(headers[7][1:4], (13, 0, 0))
