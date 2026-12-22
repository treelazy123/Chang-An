"""Read-only history page, downsampled charts and full resolution CSV."""
import csv
import io
import json
import sqlite3
import time
from contextlib import closing
from datetime import datetime
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

from link_history import COLUMNS, CSV_NAMES


def bounds(query, hours, now):
    params = parse_qs(query, keep_blank_values=True)
    earliest = now - hours * 3600 + 1
    start = max(earliest, int(params.get("start", [earliest])[0]))
    end = min(now, int(params.get("end", [now])[0]))
    if start > end:
        raise ValueError("Time range outside retention")
    return start, end


def summary(db, start, end):
    # At most 900 buckets. Peak delay and loss preserve short spikes.
    first = db.execute("SELECT t FROM samples WHERE t BETWEEN ? AND ? ORDER BY t LIMIT 1",
                       (start, end)).fetchone()
    origin = first[0] if first else start
    step = (end - origin) // 900 + 1
    cursor = db.execute("""
        SELECT (t - ?) / ? AS bucket, min(t) AS first, max(t) AS last,
               count(*) AS n, sum(online) AS online, sum(live) AS live,
               CASE WHEN count(DISTINCT mode)>1 THEN 'mixed' ELSE max(mode) END AS mode,
               max(c6) AS c6, max(su17) AS su17, max(loss) AS loss,
               max(residual) AS residual, min(rssi) AS rssi,
               avg(bitrate) AS bitrate, avg(CASE WHEN legacy=0 THEN wire END) AS wire
        FROM samples WHERE t BETWEEN ? AND ? GROUP BY bucket ORDER BY bucket
    """, (origin, step, start, end))
    return {"start": start, "end": end, "step": step, "points": [dict(r) for r in cursor]}


def csv_chunks(db, start, end):
    buf = io.StringIO()
    writer = csv.writer(buf)
    buf.write("\ufeff")
    writer.writerow(CSV_NAMES)
    for row in db.execute(f"SELECT {COLUMNS} FROM samples WHERE t BETWEEN ? AND ? ORDER BY t",
                          (start, end)):
        stamp = datetime.fromtimestamp(row[0]).astimezone().isoformat(timespec="seconds")
        writer.writerow((stamp, *row[1:]))
        if buf.tell() > 65536:
            yield buf.getvalue().encode()
            buf.seek(0)
            buf.truncate()
    if buf.tell():
        yield buf.getvalue().encode()


class HistoryHandler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path in ("/", "/history"):
            body = Path(__file__).with_name("history.html").read_bytes()
            self.reply("text/html; charset=utf-8", body)
            return
        if url.path not in ("/history.json", "/history.csv"):
            self.send_error(404)
            return
        history = self.server.history
        now = int(time.time())
        try:
            start, end = bounds(url.query, history.hours, now)
        except ValueError:
            self.send_error(400, "Invalid time range")
            return
        try:
            with closing(sqlite3.connect(history.path.as_uri() + "?mode=ro", uri=True, timeout=2)) as db:
                db.row_factory = sqlite3.Row
                if url.path == "/history.csv":
                    # The default HTTP/1.0 response ends at connection close.
                    parts = csv_chunks(db, start, end)
                    first = next(parts)
                    self.connection.settimeout(10)
                    self.send_response(200)
                    self.send_header("Content-Type", "text/csv; charset=utf-8")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Disposition",
                                     f'attachment; filename="SU17-link-{start}-{end}.csv"')
                    self.end_headers()
                    self.wfile.write(first)
                    for part in parts:
                        self.wfile.write(part)
                    return
                result = summary(db, start, end)
                result.update(hours=history.hours, now=now, saved=history.saved,
                              failed=bool(history.error), skipped=history.skipped)
                self.reply("application/json", json.dumps(result).encode())
        except sqlite3.Error:
            self.send_error(503, "History storage unavailable")
        except OSError:
            return

    def reply(self, mime, body):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
