"""Check erasures, reordered USB/UDP traffic and loss accounting without hardware."""
import itertools
import random
import sys
import types
import unittest
import zlib
from unittest.mock import patch
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc"))
from receiver import Monitor, Playback, WAIT
from video_link import Encoder, HEADER, USB


def make_packets(data, fec=2):
    encoder = Encoder(fec)
    packets = [packet for item in data for packet in encoder.push(item, 1)]
    return packets + list(encoder.finish())


def feed(stream, packet, now):
    _, _, base, index, count = HEADER.unpack_from(packet)
    stream.add(base, index, count, packet[HEADER.size:], now)


class ProtocolTest(unittest.TestCase):
    def test_sender_video_profiles(self):
        with patch.dict(sys.modules, {k: types.ModuleType(k) for k in ("termios", "tty", "fcntl")}):
            import send
        self.assertEqual(send.video_options(False), ["-c:v", "copy"])
        uart = send.video_options(True)
        for key, value in [("-c:v", "libx264"), ("-maxrate", "1100k"), ("-g", "25")]:
            self.assertEqual(uart[uart.index(key) + 1], value)

    def setUp(self):
        self.data = [(b"\x47" + bytes([i]) * 187) * (i % 7 + 1) for i in range(18)]

    def test_short_groups(self):
        for count in range(1, 7):
            packets = make_packets(self.data[:count])
            for losses in range(min(count, 2) + 1):
                for dropped in itertools.combinations(range(len(packets)), losses):
                    output = []
                    stream = Playback(output.append)
                    stream.observe(0, 0)
                    for index, packet in enumerate(packets):
                        if index not in dropped:
                            feed(stream, packet, 1)
                    stream.drain(2)
                    self.assertEqual(output, self.data[:count])
                    self.assertEqual(stream.totals["missing"], 0)
                    self.assertEqual(stream.totals["repaired"], sum(i < count for i in dropped))

    def test_reordering_and_duplicates_are_not_loss(self):
        for seed in range(50):
            output = []
            stream = Playback(output.append)
            stream.observe(0, 0)
            packets = make_packets(self.data)
            packets += packets[::2]
            random.Random(seed).shuffle(packets)
            for index, packet in enumerate(packets):
                feed(stream, packet, 1 + index * .001)
            stream.drain(2)
            self.assertEqual(output, self.data)
            self.assertEqual(stream.totals["expected"], len(self.data))
            self.assertEqual(stream.totals["missing"] + stream.totals["repaired"], 0)

    def test_whole_lost_block_and_late_data(self):
        packets = make_packets(self.data)
        output = []
        stream = Playback(output.append)
        for packet in packets[:8] + packets[16:]:
            feed(stream, packet, 1)
        self.assertEqual(output, self.data[:6])
        feed(stream, packets[8], 1 + WAIT + .01)
        self.assertEqual(output, self.data[:6] + self.data[12:])
        self.assertEqual(stream.totals["missing"], 6)

    def test_fec_off_and_missing_tail(self):
        packets = make_packets(self.data, 0)
        stream = Playback(lambda _: None)
        for packet in packets[:-1]:
            feed(stream, packet, 1)
        stream.observe(len(packets), 1.1)
        stream.drain(2)
        self.assertEqual(stream.totals["missing"], 1)
        self.assertEqual(stream.totals["expected"], len(packets))

    def test_long_outage_preserves_first_returning_packet(self):
        output = []
        stream = Playback(output.append)
        stream.observe(0, 0)
        stream.add(10000, 0, 0, self.data[0], 1)
        stream.drain(2)
        self.assertEqual(output, self.data[:1])
        self.assertEqual(stream.totals["missing"], 10000)
        self.assertEqual(stream.totals["expected"], 10001)

    def test_sender_flushes_tail_on_eof_with_partial_usb_writes(self):
        # Exercise the Linux pump on Windows without opening a physical serial port.
        with patch.dict(sys.modules, {k: types.ModuleType(k) for k in ("termios", "tty", "fcntl")}):
            import send
        sent = bytearray()
        source, usb = 7, 8

        def ready(readers, writers, errors, timeout):
            return ([source] if source in readers else [], writers, [])

        def write(fd, data):
            self.assertEqual(fd, usb)
            chunk = data[:117]
            sent.extend(chunk)
            return len(chunk)

        tail = self.data[2]
        with patch.object(send.select, "select", ready), \
             patch.object(send.os, "read", side_effect=[tail, b""]), \
             patch.object(send.os, "write", write):
            with self.assertRaisesRegex(ConnectionError, "FFmpeg ended"):
                send.forward(source, usb, 2, False)
        packets = []
        while sent:
            signature, size, crc = USB.unpack_from(sent)
            payload = bytes(sent[USB.size:USB.size + size])
            del sent[:USB.size + size]
            self.assertEqual((signature, len(payload), zlib.crc32(payload)), (b"S17U", size, crc))
            if payload.startswith(b"S17D"):
                packets.append(payload)
        self.assertEqual(len(packets), 2)
        self.assertEqual(packets[0][HEADER.size:], tail)
        self.assertEqual(HEADER.unpack_from(packets[1])[-2:], (6, 1))


class MonitorTest(unittest.TestCase):
    def setUp(self):
        self.output = []
        with patch("receiver.bind_udp"):
            self.monitor = Monitor(5600, self.output.append)
        self.addr = ("127.0.0.1", 32123)
        self.status = b"S17C abc12345 -54 5 6 7"
        self.monitor.control_packet(self.status, self.addr, 10)
        self.payload = b"\x47" + bytes(187)

    def test_two_echoes_and_timeout(self):
        m = self.monitor
        m.probes[b"0123abcd"] = (10, set())
        m.control_packet(b"S17R 0123abcd", self.addr, 10.007)
        m.control_packet(b"S17R 0123abcd", self.addr, 10.013)
        m.video_packet(b"S17A 0123abcd", 10.021)
        stats = m.snapshot(10.1)
        self.assertEqual((stats["c6"], stats["su17"]), (7.0, 21.0))
        self.assertEqual((stats["rssi"], stats["drops"], stats["depth"]), (-54, 5, 7))
        stats = m.snapshot(14)
        self.assertFalse(stats["online"])
        self.assertIsNone(stats["su17"])
        m.control_packet(b"S17C 1234abcd -65 0 0 0", self.addr, 14.1)
        self.assertIsNone(m.snapshot(14.2)["c6"])

    def test_restart_and_loss_display(self):
        m = self.monitor
        packets = make_packets([self.payload] * 12)
        for index, packet in enumerate(packets):
            if index not in (1, 2, 8, 9, 10):
                m.video_packet(packet, 11)
        m.playback.drain(11.2)
        stats = m.snapshot(11.3)
        self.assertAlmostEqual(stats["loss"], 100 * 5 / 12)
        self.assertEqual(stats["residual"], 25)
        self.assertEqual(stats["repaired"], 2)
        self.assertIsNone(m.snapshot(14)["loss"])
        fresh = make_packets([self.payload], 0)[0]
        m.video_packet(fresh, 15)
        m.video_packet(packets[-1], 15.01)
        m.video_packet(fresh[:12] + b"\xff\xffbad", 15.02)
        m.playback.drain(15.2)
        stats = m.snapshot(15.3)
        self.assertEqual(stats["expected"], 1)
        self.assertEqual(stats["loss"], 0)
        m.video_packet(self.payload, 16)
        stats = m.snapshot(16.3)
        self.assertTrue(stats["legacy"])
        self.assertIsNone(stats["loss"])


if __name__ == "__main__":
    unittest.main()
