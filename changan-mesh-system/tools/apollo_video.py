"""Local Apollo viewer. The serial reader never waits for a slow display."""
import sys
import threading
import time
from collections import deque


class Preview:
    def __init__(self):
        self.lock = threading.Lock()
        self.latest = None
        self.count = 0
        self.times = deque(maxlen=250)
        self.status = "等待 C6 串口"
        self.link = ""

    def publish(self, seq, pixels, width, height):
        with self.lock:
            self.count += 1
            self.times.append(time.monotonic())
            self.latest = (self.count, pixels, width, height, seq)

    def snapshot(self, monitor):
        now = time.monotonic()
        with self.lock:
            while self.times and now - self.times[0] > 10:
                self.times.popleft()
            if monitor.fd is None:
                state = monitor.open_error
            elif monitor.latest_error:
                state = monitor.latest_error
            elif not self.times or now - self.times[-1] > 3:
                state = "等待完整图像"
            else:
                state = "接收中"
            fps = 0.0
            if len(self.times) > 1 and self.times[-1] > self.times[0]:
                fps = (len(self.times) - 1) / (self.times[-1] - self.times[0])
            detail = ""
            if self.latest:
                _, _, w, h, seq = self.latest
                detail = f"  {w}×{h}   seq {seq}"
            identify = f"{monitor.sensor or 'Apollo'} {monitor.mode or 'auto'}"
            timing = ((monitor.latest_info or {}).get("raw") or {}).get("diag")
            if "avc" in (monitor.latest_info or {}):
                identify += " H.264"
            if timing:
                identify += " " + timing["bus"]
            stats = monitor.stats or {}
            if stats:
                self.link = (f"  C6累计 长度={stats.get('bad_len', 0)} CRC={stats.get('bad_crc', 0)}"
                             f" USB写失败={stats.get('usb_err', 0)} 缓冲={stats.get('slots', '?')}"
                             f" USB峰值={stats.get('usb_peak_ms', 0)}ms")
            loss = (f"跳号 {monitor.video_gaps}" if monitor.mode == "video"
                    else f"缺片 {monitor.incomplete}")
            self.status = (f"{identify}  {state}{detail}   {fps:.2f} 帧/s   已收 {self.count} 帧"
                           f"   {loss}   USB丢帧 {stats.get('usb_drop', 0)}   坏包 {monitor.binary_errors + monitor.packet_errors}")

    def read(self):
        with self.lock:
            return self.latest, self.status


def window():
    import tkinter as tk
    root = tk.Tk()
    root.title("Apollo  /  Live")
    root.configure(bg="#10161c")
    top = tk.Frame(root, bg="#10161c")
    top.pack(fill="x", padx=16, pady=12)
    tk.Label(top, text="APOLLO   /   LIVE", bg="#10161c", fg="#75e1c4",
             font=("TkDefaultFont", 12, "bold")).pack(side="left")
    tk.Label(top, text="Esc  停止并保存", bg="#10161c", fg="#aab8c5").pack(side="right")
    panel = tk.Label(root, bg="#06090c", fg="white", text="等待画面…")
    panel.pack(expand=True, fill="both")
    status = tk.Label(root, anchor="w", bg="#10161c", fg="#dce6ed")
    status.pack(fill="x", padx=16, pady=10)
    root.geometry(f"836x{min(800, root.winfo_screenheight()-80)}")
    return root, panel, status


def run(args, monitor_class, monitor=None, preview=None, until=None):
    gui = not (args.pipe or args.headless)
    if gui:
        try:
            import tkinter as tk
        except ImportError:
            print("缺少 Tk，请安装 python3-tk 或使用 --pipe / --headless", file=sys.stderr)
            return 2
        try:
            root, panel, label = window()
        except tk.TclError as exc:
            print(f"无法打开显示窗口，请使用 --pipe / --headless ({exc})", file=sys.stderr)
            return 2

    preview = preview or Preview()
    monitor = monitor or monitor_class(on_frame=preview.publish, save=True)
    stop = threading.Event()
    errors = []

    def receive():
        try:
            while not stop.is_set():
                monitor.poll(0.1)
                preview.snapshot(monitor)
                if monitor.recorder.error:
                    stop.set()
        except Exception as exc:
            errors.append(exc)
            stop.set()
        finally:
            monitor.close()

    reader = threading.Thread(target=receive, name="apollo-usb")
    reader.start()
    start = time.monotonic()
    if until is None and args.seconds:
        until = start + args.seconds
    next_report = start
    displayed = 0
    last_status = None
    if gui:
        root.protocol("WM_DELETE_WINDOW", stop.set)
        root.bind("<Escape>", lambda event: stop.set())
    try:
        while not stop.is_set() and not args.stopping:
            now = time.monotonic()
            if until is not None and now >= until:
                break
            frame, status = preview.read()
            if now >= next_report:
                print(status, preview.link, monitor.output_status(), file=sys.stderr, flush=True)
                next_report = now + args.interval
            if frame and frame[0] != displayed and not args.headless:
                displayed, png, w, h, _ = frame
                if args.pipe:
                    sys.stdout.buffer.write(png)
                    sys.stdout.buffer.flush()
                else:
                    photo = tk.PhotoImage(data=png, format="png")
                    if w == 400:
                        photo = photo.zoom(2)
                    if w in (130, 140):
                        photo = photo.zoom(5)
                    panel.configure(image=photo, text="")
                    panel.image = photo
            if gui:
                if status != last_status:
                    label.configure(text=status)
                    last_status = status
                root.update()
            # On WSL a clock correction can stall a timed Event.wait for
            # seconds. Keep the stop flag, but pace the GUI with relative sleep.
            if not stop.is_set() and not args.stopping:
                time.sleep(0.015)
    except KeyboardInterrupt:
        pass
    except BrokenPipeError:
        # Prevent another write to a closed consumer at interpreter exit.
        import os
        with open(os.devnull, "wb") as null:
            os.dup2(null.fileno(), sys.stdout.fileno())
    finally:
        stop.set()
        if gui:
            root.destroy()
        reader.join()
        monitor.recorder.close()
    print(monitor.output_status(), file=sys.stderr)
    if monitor.recorder.error or monitor.save_error:
        return 1
    if errors:
        raise errors[0]
    print(preview.read()[1], file=sys.stderr)
    return 1 if args.seconds and not preview.count else 0


class AVCDecoder:
    """One Annex B access unit per sequence. Never present dependent pictures
    after loss until an IDR with fresh SPS/PPS is available."""
    def __init__(self):
        self.proc = None
        self.partial = None
        self.previous = None
        self.waiting = True
        self.skipped = 0

    def close(self):
        self.partial = self.previous = None
        self.waiting = True
        if self.proc is not None:
            proc, self.proc = self.proc, None
            proc.kill()
            proc.wait()
            proc.stdin.close()
            proc.stdout.close()

    def _decode(self, data):
        import os
        import select
        import subprocess
        if self.proc is None:
            self.proc = subprocess.Popen([
                "ffmpeg", "-v", "error", "-xerror", "-probesize", "32",
                "-analyzeduration", "1", "-flags", "low_delay", "-threads", "1",
                "-f", "h264", "-i", "pipe:0", "-threads", "1", "-vsync", "0",
                "-pix_fmt", "gray", "-f", "rawvideo", "pipe:1"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
                stderr=subprocess.DEVNULL, start_new_session=True)
            os.set_blocking(self.proc.stdin.fileno(), False)
        # An access unit delimiter releases the current frame immediately.
        pending = memoryview(data + b"\0\0\0\1\x09\xf0")
        deadline = time.monotonic() + 0.75
        frame = bytearray()
        while pending or len(frame) < 400 * 352:
            r, w, _ = select.select([self.proc.stdout], [self.proc.stdin] if pending else [],
                                     [], max(0, deadline - time.monotonic()))
            if not r and not w:
                raise TimeoutError("H.264 解码超时")
            if w:
                pending = pending[os.write(self.proc.stdin.fileno(), pending):]
            if r:
                block = os.read(self.proc.stdout.fileno(), 400 * 352 - len(frame))
                if not block:
                    raise OSError("FFmpeg H.264 解码失败")
                frame.extend(block)
        return bytes(frame)

    def feed(self, seq, timestamp, index, count, part):
        import re
        key = (seq, timestamp, count)
        if index == 0:
            if self.partial is not None:
                self.skipped += 1
                self.waiting = True
            self.partial = (key, [])
        if not self.partial or key != self.partial[0] or index != len(self.partial[1]):
            self.partial = None
            self.waiting = True
            raise ValueError("H.264 分片缺失或乱序")
        parts = self.partial[1]
        parts.append(part)
        if len(parts) < count:
            return None
        self.partial = None
        data = b"".join(parts)
        types = [m[1][0] & 31 for m in re.finditer(b"\x00\x00\x01(.)", data, re.S)]
        keyframe = {7, 8, 5}.issubset(types)
        if self.previous is None or seq != (self.previous + 1) & 0xffffffff:
            self.waiting = True
        if self.waiting and not keyframe:
            self.skipped += 1
            return None
        if not keyframe and (1 not in types or 5 in types):
            self.waiting = True
            raise ValueError("H.264 帧不完整")
        try:
            pixels = self._decode(data)
        except OSError:
            self.close()
            raise
        self.waiting = False
        self.previous = seq
        return pixels
