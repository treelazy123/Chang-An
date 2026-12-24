#!/usr/bin/env python3
"""Run the local SU17 video monitor and UDP receiver."""
import argparse
import ipaddress
import json
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
import webbrowser
from http.server import ThreadingHTTPServer
from pathlib import Path

from history_web import HistoryHandler
from link_history import History, data_file
from receiver import Monitor
from video_link import MODE_CODE

STALE_FRAME = 2.0
STALL_TIMEOUT = 4.0
MAX_BACKLOG = 0.5


class Preview:
    """Decode only on the PC. Never let a slow decoder block network reception."""

    def __init__(self, ffmpeg):
        self.ffmpeg = ffmpeg
        self.packets = queue.Queue(192)
        self.latest = None
        self.backlog_drops = 0
        self.last_input = None
        self.stall_restarts = 0
        self.retry_after = STALL_TIMEOUT
        self.decoder = None
        self.closing = threading.Event()
        self.worker = threading.Thread(target=self.run, daemon=True)
        if ffmpeg:
            self.worker.start()

    def submit(self, packet):
        if self.ffmpeg:
            self.last_input = time.perf_counter()
            item = (self.last_input, packet)
            try:
                self.packets.put_nowait(item)
            except queue.Full:
                # Keep the live edge, even while an old decoder is shutting down.
                try:
                    self.packets.get_nowait()
                    self.backlog_drops += 1
                except queue.Empty:
                    pass
                self.packets.put_nowait(item)  # Single producer.

    def packet(self, timeout):
        while True:
            stamp, data = self.packets.get(timeout=timeout)
            if time.perf_counter() - stamp <= MAX_BACKLOG:
                return data
            self.backlog_drops += 1

    def stats(self, now):
        latest = self.latest
        age = max(0, now - latest[0]) if latest else None
        return dict(picture=age is not None and age < STALE_FRAME,
                    frame_age_ms=round(age * 1000) if age is not None else None,
                    decoder_restarts=self.stall_restarts,
                    preview_drops=self.backlog_drops)

    def guard(self, proc, started, finished):
        # Independent of the writer: stdin.write can itself block on a stuck child.
        while not finished.wait(0.2):
            if self.closing.is_set() or proc.poll() is not None:
                return
            now = time.perf_counter()
            latest = self.latest
            produced = latest is not None and latest[0] >= started
            if produced:
                self.retry_after = STALL_TIMEOUT
            if self.last_input is None or now - self.last_input >= STALE_FRAME:
                # A blocked write may outlive the producer. No new child until data resumes.
                finished.set()
                proc.kill()
                return
            if now - (latest[0] if produced else started) >= self.retry_after:
                self.stall_restarts += 1
                if not produced:
                    self.retry_after = min(32.0, self.retry_after * 2)
                print("No decoded frame despite TS input; restarting preview decoder",
                      file=sys.stderr, flush=True)
                finished.set()
                proc.kill()
                return

    def frames(self, pipe):
        # FFmpeg outputs a sequence of standalone JPEGs. Keep only the newest frame.
        buf = bytearray()
        while True:
            block = pipe.read(32768)
            if not block:
                return
            buf.extend(block)
            while True:
                end = buf.find(b"\xff\xd9")
                if end < 0:
                    break
                self.latest = (time.perf_counter(), bytes(buf[:end + 2]))
                del buf[:end + 2]

    def run(self):
        # Pass timestamps through, avoiding bursts of repeated pictures across a gap.
        # Older FFmpeg versions use -vsync, which is absent from recent builds.
        try:
            help_text = subprocess.check_output([self.ffmpeg, "-hide_banner", "-h", "full"],
                                                stderr=subprocess.STDOUT, timeout=5)
        except (OSError, subprocess.SubprocessError):
            help_text = b""
        sync = (["-fps_mode", "passthrough"] if b"-fps_mode" in help_text else
                ["-vsync", "0"] if b"-vsync" in help_text else [])
        del help_text
        cmd = [self.ffmpeg, "-nostdin", "-loglevel", "error", "-probesize", "128k",
               "-analyzeduration", "100000", "-flags", "low_delay", "-f", "mpegts",
               "-i", "pipe:0", "-an", "-vf", "scale=1280:-2", "-c:v", "mjpeg",
               "-q:v", "4", *sync, "-f", "image2pipe", "pipe:1"]
        while not self.closing.is_set():
            try:
                data = self.packet(timeout=0.5)
            except queue.Empty:
                continue
            with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  bufsize=0) as proc:
                self.decoder = proc
                finished = threading.Event()
                guard = threading.Thread(target=self.guard,
                                         args=(proc, time.perf_counter(), finished), daemon=True)
                reader = threading.Thread(target=self.frames, args=(proc.stdout,), daemon=True)
                reader.start()
                guard.start()
                try:
                    while not self.closing.is_set():
                        proc.stdin.write(data)
                        data = self.packet(timeout=STALE_FRAME)
                except OSError:
                    # Back off on startup errors, not on a deliberate watchdog kill.
                    finished.wait(1)
                except queue.Empty:
                    pass
                finally:
                    finished.set()
                    proc.kill()
                    proc.wait()
                    guard.join(timeout=1)
                    reader.join(timeout=1)
                    self.decoder = None

    def close(self):
        self.closing.set()
        decoder = self.decoder
        if decoder:
            decoder.kill()
        if self.worker.is_alive():
            self.worker.join(timeout=3)


class Dashboard(HistoryHandler):
    def do_POST(self):
        # Only accept explicit changes from this loopback dashboard.
        host = self.headers.get("Host", "")
        if (host not in (f"127.0.0.1:{self.server.server_port}", f"localhost:{self.server.server_port}")
                or self.headers.get("Origin") != "http://" + host):
            return self.send_error(403)
        if self.path != "/mode":
            return self.send_error(404)
        target = self.headers.get("X-Video-Mode")
        if target not in MODE_CODE:
            return self.send_error(400)
        stats = json.loads(self.server.stats)
        if not (stats.get("live") and stats.get("online") and stats.get("mode") in MODE_CODE):
            return self.send_error(409)
        try:
            self.server.changes.put_nowait((stats["session"], target))
        except queue.Full:
            return self.send_error(409)
        self.send_response(202)
        self.end_headers()

    def do_GET(self):
        if self.path == "/":
            mime, body = "text/html; charset=utf-8", self.server.html
        elif self.path == "/stats":
            mime, body = "application/json", self.server.stats
        elif self.path == "/video":
            self.video()
            return
        else:
            return super().do_GET()
        self.reply(mime, body)

    def video(self):
        self.send_response(200)
        self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.connection.settimeout(3)
        previous = None
        try:
            while True:
                image = self.server.preview.latest
                if not image or time.perf_counter() - image[0] >= STALE_FRAME:
                    return
                if image is not previous:
                    payload = image[1]
                    self.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n"
                                     % len(payload) + payload + b"\r\n")
                    previous = image
                else:
                    time.sleep(0.01)
        except OSError:
            return


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=5600, help="video port, telemetry uses port+1")
    parser.add_argument("--http", type=int, help="localhost dashboard port (UDP 8765, S31 8766)")
    parser.add_argument("--s31", nargs="?", const="auto", metavar="COMx",
                        help="S31 native USB-OTG CDC data port (default: detect SU17S31AP)")
    parser.add_argument("--source", type=ipaddress.IPv4Address, help="only accept this C6 IPv4")
    parser.add_argument("--no-browser", action="store_true")
    parser.add_argument("--history-hours", type=int, default=24,
                        help="retain 1 to 720 hours of link measurements (default: 24)")
    args = parser.parse_args()
    if args.http is None:
        args.http = 8766 if args.s31 else 8765
    if not 1 <= args.port <= 65534 or not 1 <= args.http <= 65535:
        parser.error("Invalid port pair or HTTP port")
    if not 1 <= args.history_hours <= 720:
        parser.error("--history-hours must be in the range 1..720")
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg and os.name == "nt" and Path(r"D:\Tools\FFmpeg\bin\ffmpeg.exe").is_file():
        ffmpeg = r"D:\Tools\FFmpeg\bin\ffmpeg.exe"
    if not ffmpeg:
        print("FFmpeg unavailable; monitoring only.", file=sys.stderr)
    bridge = None
    if args.s31:
        try:
            from s31_usb import S31Link
            bridge = S31Link(args.s31)
        except ImportError:
            parser.error("S31 mode requires pyserial: python -m pip install pyserial")
    preview = Preview(ffmpeg)
    try:
        monitor = Monitor(args.port, preview.submit, str(args.source) if args.source else None, bridge)
        http = ThreadingHTTPServer(("127.0.0.1", args.http), Dashboard)
    except OSError as error:
        parser.error(f"Cannot start monitor (HTTP {args.http}, input {args.s31 or args.port}): {error}")
    http.html = Path(__file__).with_name("index.html").read_bytes()
    http.preview = preview
    http.changes = queue.Queue(1)
    db_key = f"s31-{args.port}" if bridge else args.port
    history = http.history = History(data_file(db_key), args.history_hours)
    http.stats = json.dumps({"history_hours": args.history_hours}).encode()
    url = f"http://127.0.0.1:{args.http}/"
    route = f"S31 USB-OTG {args.s31}" if bridge else f"UDP {args.port}/{args.port+1}"
    print(f"SU17 | {route} | {url} | Ctrl+C to stop", flush=True)
    print(f"Link history | {args.history_hours} h | {history.path} | {url}history", flush=True)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    if not args.no_browser:
        threading.Thread(target=webbrowser.open, args=(url,), daemon=True).start()
    refresh = 0
    try:
        while True:
            monitor.tick()
            now = time.perf_counter()
            if not http.changes.empty():
                session, target = http.changes.get_nowait()
                monitor.request_mode(session, target, now)
            if now >= refresh:
                stats = monitor.snapshot(now)
                stats.update(port=args.port, decoder=bool(ffmpeg), **preview.stats(now))
                history.sample(stats)
                stats.update(history_hours=history.hours, history_error=bool(history.error),
                             history_skipped=history.skipped)
                http.stats = json.dumps(stats).encode()
                refresh = now + 0.25
    except KeyboardInterrupt:
        pass
    finally:
        http.shutdown()
        http.server_close()
        monitor.close()
        history.close()
        preview.close()


if __name__ == "__main__":
    main()
