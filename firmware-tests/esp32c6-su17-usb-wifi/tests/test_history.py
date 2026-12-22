"""Telemetry retention, chart aggregation and lossless CSV export."""
import csv
import io
import json
import sqlite3
import sys
import tempfile
import threading
import time
import unittest
from contextlib import closing
from http.server import ThreadingHTTPServer
from pathlib import Path
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc"))
from history_web import HistoryHandler, bounds, summary
from link_history import History


class HistoryTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "data" / "link-5600.sqlite3"

    def write(self, rows, hours=1):
        history = History(self.path, hours)
        try:
            for stamp, stats in rows:
                history.sample(stats, stamp)
        finally:
            history.close()
        self.assertIsNone(history.error)
        self.assertFalse(history.worker.is_alive())
        return history

    def test_dedup_restart_and_retention(self):
        self.write([(1, {}), (2, {"c6": 9}), (2.9, {"c6": 70}), (25, {})])
        self.write([(3601, {"c6": 17.5}), (3661, {})])
        with closing(sqlite3.connect(self.path)) as db:
            self.assertEqual(db.execute("SELECT t,c6 FROM samples ORDER BY t").fetchall(),
                             [(3601, 17.5), (3661, None)])
        self.write([(3662, {"c6": 3}), (3662.9, {"c6": 4})])
        with closing(sqlite3.connect(self.path)) as db:
            self.assertEqual(db.execute("SELECT c6 FROM samples WHERE t=3662").fetchone(), (3,))

    def test_summary_preserves_peaks_and_gaps(self):
        self.write([(1, {})])
        with closing(sqlite3.connect(self.path)) as db:
            db.row_factory = sqlite3.Row
            with db:
                db.executemany("INSERT INTO samples (t, c6, residual, rssi, bitrate, online, live) "
                               "VALUES (?, ?, ?, ?, ?, 1, 1)",
                               [(10, 1, 0, -52, 2), (11, 95, 13, -71, 4), (1500, 3, 0, -44, 3)])
            out = summary(db, 10, 1809)
            self.assertEqual(out["step"], 2)
            self.assertEqual(len(out["points"]), 2)
            first = out["points"][0]
            self.assertEqual((first["c6"], first["residual"], first["rssi"], first["bitrate"]),
                             (95, 13, -71, 3))
            self.assertIsNone(first["su17"])
            self.assertEqual(summary(db, 51, 99)["points"], [])

    def test_history_api_and_export(self):
        now = int(time.time())
        history = self.write([(now-2, {"online": True, "live": True, "loss": 0, "c6": 27.5,
                                       "mode": "arq", "nacks": 3, "retransmissions": 5}),
                              (now-1, {"online": False, "live": False})])
        server = ThreadingHTTPServer(("127.0.0.1", 0), HistoryHandler)
        server.history = history
        self.addCleanup(server.server_close)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        self.addCleanup(server.shutdown)
        base = f"http://127.0.0.1:{server.server_port}/history"
        with urlopen(base + ".json", timeout=3) as resp:
            points = json.load(resp)["points"]
        self.assertEqual([p["c6"] for p in points], [27.5, None])
        self.assertEqual([p["mode"] for p in points], ["arq", None])
        with urlopen(base + f".csv?start={now-2}&end={now-1}", timeout=3) as resp:
            rows = list(csv.DictReader(io.StringIO(resp.read().decode("utf-8-sig"))))
        self.assertEqual(len(rows), 2)
        self.assertEqual(rows[0]["loss_pct"], "0")
        self.assertEqual(rows[1]["loss_pct"], "")
        self.assertEqual(rows[1]["c6_online"], "0")
        self.assertEqual(rows[0]["c6_rtt_ms"], "27.5")
        self.assertEqual(rows[0]["mode"], "arq")
        self.assertEqual(rows[0]["nack_requests_5s"], "3")
        self.assertEqual(rows[0]["retransmissions_received_5s"], "5")
        self.assertIn("T", rows[0]["time_local_iso8601"])

    def test_bounds(self):
        self.assertEqual(bounds("start=1&end=9999", 1, 5000), (1401, 5000))
        for query in ["start=3&end=2", "start=bad", "end=0", "start=9999"]:
            with self.assertRaises(ValueError):
                bounds(query, 1, 5000)
