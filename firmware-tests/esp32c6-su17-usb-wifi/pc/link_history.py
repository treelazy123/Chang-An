"""Local, one-second link telemetry. Only the writer thread touches the write connection."""
import queue
import sqlite3
import sys
import threading
import time
from pathlib import Path

# Column order is shared by sample insertion and CSV export.
FIELDS = ("online live picture legacy peer c6 c6_p95 su17 su17_p95 loss residual "
          "expected repaired missing bitrate wire rssi depth drops skipped preview_drops "
          "s31_online s31_station s31_drops s31_skipped mode nacks retransmissions s31_usb_speed").split()
CSV_NAMES = ("time_local_iso8601 c6_online video_live picture legacy peer "
             "c6_rtt_ms c6_p95_ms su17_rtt_ms su17_p95_ms loss_pct residual_pct "
             "expected_5s repaired_5s missing_5s ts_mbps udp_mbps rssi_dbm queue_depth "
             "c6_drops_total usb_skipped_bytes_total preview_drops_total "
             "s31_online s31_station s31_drops_total s31_usb_skipped_bytes_total "
             "mode nack_requests_5s retransmissions_received_5s s31_usb_speed").split()
COLUMNS = "t," + ",".join(FIELDS)


def data_file(port):
    return Path(__file__).resolve().parent / "data" / f"link-{port}.sqlite3"


class History:
    def __init__(self, path, hours=24):
        self.path = Path(path)
        self.hours = hours
        self.error = None
        self.skipped = 0
        self.saved = None
        self.last = None
        self.inbox = queue.Queue(60)
        self.worker = threading.Thread(target=self._run, daemon=True, name="link-history")
        self.worker.start()

    def sample(self, stats, timestamp=None):
        second = int(time.time() if timestamp is None else timestamp)
        if second == self.last:
            return
        self.last = second
        row = (second, *(stats.get(key) for key in FIELDS))
        try:
            self.inbox.put_nowait(row)
        except queue.Full:
            self.skipped += 1

    def _open(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        db = sqlite3.connect(self.path, timeout=2)
        try:
            db.execute("PRAGMA journal_mode=WAL")
            db.execute("PRAGMA synchronous=NORMAL")
            db.execute("CREATE TABLE IF NOT EXISTS samples (t INTEGER PRIMARY KEY,"
                       + ",".join(FIELDS) + ")")
            existing = {r[1] for r in db.execute("PRAGMA table_info(samples)")}
            for name in FIELDS:
                if name not in existing:
                    db.execute(f"ALTER TABLE samples ADD COLUMN {name}")
            return db
        except Exception:
            db.close()
            raise

    def _run(self):
        db = None
        cleanup = 0
        insert = f"INSERT OR REPLACE INTO samples ({COLUMNS}) VALUES (" + ",".join(
            ["?"] * (1 + len(FIELDS))) + ")"
        try:
            while True:
                row = self.inbox.get()
                if row is None:
                    break
                try:
                    if db is None:
                        db = self._open()
                    with db:
                        if row[0] >= cleanup:
                            db.execute("DELETE FROM samples WHERE t <= ?", (row[0] - self.hours * 3600,))
                        db.execute(insert, row)
                    if row[0] >= cleanup:
                        cleanup = row[0] + 60
                    self.saved = row[0]
                    self.error = None
                except (OSError, sqlite3.Error) as exc:
                    if self.error != str(exc):
                        print(f"Link history write failed: {exc}", file=sys.stderr, flush=True)
                    self.error = str(exc)
                    self.skipped += 1
                    if db is not None:
                        db.close()
                        db = None
        finally:
            if db is not None:
                db.close()

    def close(self):
        try:
            self.inbox.put(None, timeout=2)
        except queue.Full:
            return
        self.worker.join(timeout=4)
