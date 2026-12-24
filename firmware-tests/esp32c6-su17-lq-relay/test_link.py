"""Bench checks. No boards or external network needed."""
import contextlib
import io
import socket
import threading
import unittest
from unittest.mock import patch

import link


def sample(index, boot=123, node=1):
    return link.seal(link.SOURCE.pack(b"MCR1", node, index % 1000, boot, index, 100 * index, 0))


def relay(index, body=None, uav_id=b""):
    heartbeat = body is None
    if heartbeat:
        body = link.STATUS.pack(1, index, 0, 6, index * 100)[:20] + uav_id.ljust(12, b"\0")
    return link.seal(link.RELAY.pack(b"RHB1" if heartbeat else b"RLY1", 42, index, 0, body))


def packet(index, data):
    return link.seal(link.GROUND.pack(b"GND1", 55, index, data))


class TestLink(unittest.TestCase):
    def test_usb_startup_does_not_replay_backlog(self):
        stream, state = link.Deframer(), link.State()
        with patch.object(link.os, "read", side_effect=BlockingIOError):
            stream.inspect_startup(3)
        self.assertIn("NO_BYTES", stream.diagnostic(state, 0))
        stale = relay(1, sample(1)) + b"waiting for "
        with patch.object(link.os, "read", return_value=stale):
            stream.inspect_startup(3)
        self.assertIn("STARTUP_ONLY", stream.diagnostic(state, 0))
        self.assertEqual(stream.startup_bytes, len(stale))
        self.assertEqual(list(stream.feed(b"download\r\n")), [])
        self.assertIn("ROM_DOWNLOAD", stream.diagnostic(state, 0))
        fresh = relay(2, uav_id=b"uav-001")
        self.assertEqual(list(stream.feed(fresh)), [fresh])
        self.assertFalse(stream.download_mode)

    def test_usb_diagnostics(self):
        stream = link.Deframer()
        state = link.State()
        self.assertIn("NO_BYTES", stream.diagnostic(state, 0))
        list(stream.feed(b"x"*42 + b"waiting for "))
        self.assertIn("NO_VALID_FRAME", stream.diagnostic(state, .1))
        list(stream.feed(b"download\r\n"))
        self.assertIn("ROM_DOWNLOAD", stream.diagnostic(state, .2))
        for record in stream.feed(relay(0, uav_id=b"uav-001")):
            state.ingest(record, 1)
        self.assertEqual(stream.heartbeats, 1)
        self.assertIn("usb_state=OK", stream.diagnostic(state, 1))
        self.assertIn("STALLED", stream.diagnostic(state, 4.1))

    def test_role_and_node_names(self):
        state = link.State()
        state.on_ground(packet(1, relay(0)), 1)
        state.on_ground(packet(2, relay(1, sample(1))), 1.1)
        self.assertIn("micro_uav=micro-001 uav=-", state.show(1.2))
        state.on_ground(packet(3, relay(2, uav_id=b"uav-002")), 2)
        state.on_ground(packet(4, relay(3, sample(2, node=2))), 2.1)
        self.assertIn("micro_uav=micro-002 uav=uav-002", state.show(2.2))
        self.assertIn("micro_uav=- uav=uav-002", state.show(4.2))
        self.assertIn("micro_uav=- uav=-", state.show(6))

    def test_usb_reassembly(self):
        a, b = relay(0), relay(1, sample(0))
        stream = b"boot" + a + b + b[:-1] + a
        for n in [1, 7, 32, 52, 64, 4096]:
            d = link.Deframer()
            self.assertEqual([r for i in range(0, len(stream), n)
                              for r in d.feed(stream[i:i+n])], [a, b, a])
            self.assertEqual(d.skipped, 55)

    def test_crc_rejection(self):
        ok = sample(3)
        bad = ok[:-1] + bytes([ok[-1] ^ 1])
        state = link.State()
        self.assertFalse(state.on_ground(packet(2, relay(1, bad)), 1))
        msg = packet(3, relay(2, ok))
        self.assertEqual((len(ok), len(relay(2, ok)), len(msg)), (32, 52, 68))
        for i in range(len(msg)):
            self.assertFalse(state.on_ground(msg[:i] + bytes([msg[i] ^ 1]) + msg[i+1:], 2))
        self.assertEqual(state.lq.count, 0)

    def test_sequence_session_and_reordering(self):
        counter = link.Sequence()
        for n in [9, 11, 12, 12, 10]:
            counter.accept(100, n)
        self.assertEqual((counter.count, counter.gaps, counter.duplicates, counter.late),
                         (4, 0, 1, 1))
        counter.accept(101, 0)
        self.assertFalse(counter.accept(100, 14))
        self.assertEqual((counter.count, counter.gaps), (1, 0))

    def test_segment_gaps_and_status(self):
        s = link.State()
        self.assertIn("NO_RELAY", s.show(0))
        s.on_ground(packet(0, relay(0)), .1)
        self.assertIn("NO_MICRO_DATA", s.show(.2))
        for g, u, m in [(1, 1, 0), (2, 2, 2), (3, 4, 4), (5, 6, 6)]:
            self.assertTrue(s.on_ground(packet(g, relay(u, sample(m))), 1 + g * .1))
        self.assertIn("LIVE", s.show(2))
        self.assertEqual((s.data.gaps, s.usb.gaps, s.lq.gaps), (3, 2, 1))
        self.assertIn("NO_RELAY", s.show(5))

    def test_udp_probe_on_loopback(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server, \
             socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
            server.bind(("127.0.0.1", 0))
            stop = threading.Event()
            with contextlib.redirect_stdout(io.StringIO()) as text:
                thread = threading.Thread(target=link.ground, args=(server, "127.0.0.1", stop),
                                          daemon=True)
                thread.start()
                try:
                    result = link.probe(client, server.getsockname(), 5)
                finally:
                    stop.set()
                    thread.join(2)
            self.assertIn("echo=5 unanswered=0", text.getvalue())
            self.assertEqual(result, 0)

    def test_bridge_on_loopback(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server, \
             socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender:
            server.bind(("127.0.0.1", 0))
            server.settimeout(1)
            records = relay(0) + relay(1, sample(123)) + relay(2, sample(124))
            with patch.object(link, "serial_source", return_value=contextlib.nullcontext(3)), \
                 patch.object(link.select, "select", return_value=([3], [], [])), \
                 patch.object(link.os, "read", side_effect=[records[:32], records[32:], b""]), \
                 contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(OSError, "disconnected"):
                    link.bridge(sender, server.getsockname(), "virtual")
            s = link.State()
            for i in range(3):
                self.assertTrue(s.on_ground(server.recv(2048), i))
            self.assertEqual((s.value, s.lq.count, s.usb.count, s.data.count), (124, 3, 3, 2))


if __name__ == "__main__":
    unittest.main()
