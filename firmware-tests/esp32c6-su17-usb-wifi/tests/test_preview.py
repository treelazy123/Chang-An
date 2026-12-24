"""Preview recovery without serial, UDP or a running FFmpeg installation."""
import io
import queue
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc"))
from monitor import Preview, STALL_TIMEOUT


class PreviewTest(unittest.TestCase):
    def setUp(self):
        self.preview = Preview(None)
        self.addCleanup(self.preview.close)

    def guard_tick(self, now, started=0):
        proc = Mock()
        proc.poll.return_value = None
        finished = Mock()
        finished.wait.side_effect = [False, True]
        with patch("monitor.time.perf_counter", return_value=now), patch("sys.stderr", io.StringIO()):
            self.preview.guard(proc, started, finished)
        return proc.kill.called

    def test_broken_stream_with_continuing_input(self):
        p = self.preview
        p.latest = (1, b"frame")
        p.last_input = 4.9
        self.assertFalse(self.guard_tick(4.9))
        self.assertTrue(self.guard_tick(5.1))
        self.assertEqual(p.stall_restarts, 1)
        self.assertFalse(p.stats(5.1)["picture"])
        self.assertEqual(p.stats(5.1)["frame_age_ms"], 4100)

    def test_first_frame_retry_backoff_and_reset(self):
        p = self.preview
        p.last_input = 5
        self.assertTrue(self.guard_tick(5))
        self.assertEqual(p.retry_after, STALL_TIMEOUT * 2)
        p.last_input = 10
        self.assertFalse(self.guard_tick(10, started=5))
        p.latest = (9.9, b"new")
        self.assertFalse(self.guard_tick(10, started=5))
        self.assertEqual(p.retry_after, STALL_TIMEOUT)
        self.assertTrue(p.stats(10)["picture"])

    def test_idle_is_not_decode_stall(self):
        self.preview.last_input = 1
        self.assertTrue(self.guard_tick(5))
        self.assertEqual(self.preview.stall_restarts, 0)

    def test_repeated_jpeg_is_fresh(self):
        p = self.preview
        jpeg = b"\xff\xd8\xff\xd9"
        with patch("monitor.time.perf_counter", side_effect=[1, 6]):
            p.frames(io.BytesIO(jpeg + jpeg))
        p.last_input = 6
        self.assertFalse(self.guard_tick(6.1))
        self.assertTrue(p.stats(6.1)["picture"])

    def test_queue_prioritizes_recent_packets(self):
        p = self.preview
        p.ffmpeg = "mock"
        p.packets = queue.Queue(2)
        with patch("monitor.time.perf_counter", side_effect=[1, 2, 3, 3.1, 3.1]):
            for item in (b"first", b"second", b"third"):
                p.submit(item)
            self.assertEqual(p.packet(0), b"third")
        self.assertEqual(p.backlog_drops, 2)
