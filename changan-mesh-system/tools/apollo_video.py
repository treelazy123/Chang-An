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
        self.dashboard = None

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
            self.dashboard = (
                identify, state, f"{w} × {h}" if self.latest else "—",
                f"{fps:.2f}", self.count, seq if self.latest else "—",
                loss, stats.get("usb_drop", 0), monitor.binary_errors + monitor.packet_errors,
            )
            self.status = (f"{identify}  {state}{detail}   {fps:.2f} 帧/s   已收 {self.count} 帧"
                           f"   {loss}   USB丢帧 {stats.get('usb_drop', 0)}   坏包 {monitor.binary_errors + monitor.packet_errors}")

    def read(self):
        with self.lock:
            return self.latest, self.status


def custom_titlebar(root):
    """Request an undecorated X11 window managed by the desktop."""
    if root.tk.call("tk", "windowingsystem") != "x11":
        return False
    import os
    import re
    import subprocess
    try:
        root.update_idletasks()
        tree = subprocess.check_output(
            ["xwininfo", "-id", hex(root.winfo_id()), "-tree"],
            env=dict(os.environ, LC_ALL="C"), timeout=1, stderr=subprocess.DEVNULL)
        parent = re.search(rb"Parent window id: (0x[0-9a-fA-F]+)", tree)
        if not parent or parent[1] == b"0x0" or b"Root window id: " + parent[1] + b" " in tree:
            return False
        subprocess.run(["xprop", "-id", parent[1], "-f", "_MOTIF_WM_HINTS", "32c",
                        "-set", "_MOTIF_WM_HINTS", "2, 0, 0, 0, 0"],
                       check=True, timeout=1, stderr=subprocess.DEVNULL)
        return True
    except (OSError, subprocess.SubprocessError):
        return False


def title_controls(root, top, cancel):
    import tkinter as tk
    bg = top["bg"]
    ink = "#334563"

    def toggle(event=None):
        root.attributes("-zoomed", not root.attributes("-zoomed"))

    def begin(event):
        nonlocal offset
        offset = event.x_root - root.winfo_x(), event.y_root - root.winfo_y()

    def drag(event):
        if offset and not root.attributes("-zoomed"):
            root.geometry(f"+{event.x_root-offset[0]}+{max(0, event.y_root-offset[1])}")

    offset = None
    for widget in [top, *top.winfo_children()]:
        widget.bind("<ButtonPress-1>", begin)
        widget.bind("<B1-Motion>", drag)
        widget.bind("<Double-Button-1>", toggle)

    def control(name, action, hover):
        c = tk.Canvas(top, name=name, width=34, height=32, bg=bg, cursor="hand2",
                      highlightthickness=0, takefocus=True)
        c.pack(side="right", padx=2)
        c.create_oval(2, 1, 32, 31, fill="#e7edf7", outline="", tags="disc")
        c.bind("<Enter>", lambda e: c.itemconfigure("disc", fill=hover))
        c.bind("<Leave>", lambda e: c.itemconfigure("disc", fill="#e7edf7"))
        c.bind("<ButtonRelease-1>", lambda e: action() if 0 <= e.x < 34 and 0 <= e.y < 32 else None)
        c.bind("<Return>", lambda e: action())
        c.bind("<space>", lambda e: action())
        c.bind("<FocusIn>", lambda e: c.itemconfigure("disc", outline="#325ee8"))
        c.bind("<FocusOut>", lambda e: c.itemconfigure("disc", outline=""))
        return c

    close = control("close", cancel, "#ffd3da")
    for y in (11, 21):
        close.create_line(12, y, 22, 32-y, fill="#bc3248", width=2)
    zoom = control("zoom", toggle, "#cadbff")
    mini = control("minimize", root.iconify, "#cadbff")
    mini.create_line(11, 19, 23, 19, fill=ink, width=2)

    def draw_zoom(event=None):
        if event and event.widget != root:
            return
        zoom.delete("icon")
        if root.attributes("-zoomed"):
            zoom.create_line(14, 12, 14, 10, 23, 10, 23, 19, 21, 19, fill=ink, tags="icon")
            zoom.create_rectangle(11, 13, 20, 22, outline=ink, tags="icon")
        else:
            zoom.create_rectangle(12, 11, 22, 21, outline=ink, tags="icon")

    root.bind("<Configure>", draw_zoom)
    draw_zoom()

    grip = tk.Canvas(root, width=15, height=15, bg=bg, highlightthickness=0,
                     cursor="bottom_right_corner")
    grip.place(relx=1, rely=1, anchor="se")
    for d in (4, 8, 12):
        grip.create_line(d, 13, 13, d, fill="#8697b4")

    def resize(event):
        if not root.attributes("-zoomed"):
            width = max(700, event.x_root - root.winfo_rootx() + 6)
            height = max(480, event.y_root - root.winfo_rooty() + 6)
            root.geometry(f"{width}x{height}")

    grip.bind("<B1-Motion>", resize)


def window(stop, save_and_close):
    import tkinter as tk
    bg, surface, line = "#f4f7fc", "#ffffff", "#d6dfef"
    ink, muted, blue, amber = "#182949", "#546783", "#315ee5", "#a05209"
    root = tk.Tk()
    root.withdraw()
    root.title("Apollo  ·  实时预览")
    root.configure(bg=bg)

    def cancel(event=None):
        stop.set()
        root.withdraw()
        return "break"

    root.protocol("WM_DELETE_WINDOW", cancel)
    for key in ("<Escape>", "<Control-c>", "<Control-C>"):
        root.bind(key, cancel)

    def label(parent, text, size=13, color=muted, bold=False):
        return tk.Label(parent, text=text, fg=color, bg=parent["bg"], bd=0,
                        font=("Noto Sans CJK SC", -size, "bold" if bold else "normal"))

    top = tk.Frame(root, bg=bg)
    top.pack(fill="x", padx=18, pady=12)
    lens = tk.Canvas(top, width=30, height=30, bg=bg, highlightthickness=0)
    lens.pack(side="left")
    lens.create_oval(2, 2, 28, 28, outline=blue, width=2)
    lens.create_oval(9, 9, 21, 21, fill=blue, outline="")
    lens.create_oval(20, 2, 28, 10, fill=ink, outline=bg, width=2)
    label(top, "APOLLO", 17, ink, True).pack(side="left", padx=(9, 18))
    source = label(top, "实时预览")
    source.pack(side="left")
    badge = label(top, "●  等待连接", 13, amber, True)
    badge.configure(bg="#fff0d7", padx=12, pady=4)


    footer = tk.Frame(root, bg=bg)
    footer.pack(side="bottom", fill="x", padx=18, pady=12)
    save = tk.Button(footer, text="保存并关闭", command=save_and_close, cursor="hand2",
              font=("Noto Sans CJK SC", -13, "bold"), bg=blue, fg="#ffffff",
              activebackground="#2548b7", activeforeground=bg, relief="flat",
              highlightthickness=0, bd=0, padx=16, pady=6)
    save.pack(side="right")
    save.bind("<Enter>", lambda e: save.configure(bg="#2548b7"))
    save.bind("<Leave>", lambda e: save.configure(bg=blue))
    message = label(footer, "等待 C6 串口")
    message.configure(anchor="w")
    message.pack(side="left", fill="x", expand=True, padx=(0, 12))

    metrics = tk.Frame(root, bg=surface)
    metrics.pack(side="bottom", fill="x", padx=16, pady=(10, 0))
    values = []
    for i, title in enumerate(("帧率  FPS", "分辨率", "接收帧数", "帧序号", "USB 丢帧", "坏包")):
        metrics.columnconfigure(i, weight=1, uniform="metric")
        cell = tk.Frame(metrics, bg=surface)
        cell.grid(row=0, column=i, sticky="ew", pady=8)
        if i:
            tk.Frame(cell, bg=line, width=1).pack(side="left", fill="y", pady=5)
        label(cell, title, 12).pack()
        value = label(cell, "—", 16, blue if i == 0 else ink, True)
        value.pack()
        values.append(value)

    panel = tk.Label(root, bg="#101827", fg="#b7c8e5", text="等待首帧…",
                     font=("Noto Sans CJK SC", -15), highlightthickness=1,
                     highlightbackground=line, bd=0, padx=0, pady=0)
    panel.pack(expand=True, fill="both", padx=16)
    root.geometry(f"812x{min(800, root.winfo_screenheight()-80)}")
    root.minsize(700, 480)
    if custom_titlebar(root):
        title_controls(root, top, cancel)
    badge.pack(side="right", padx=(0, 12))
    root.deiconify()

    def refresh(data):
        if not data:
            return
        name, state, size, fps, count, seq, loss, drops, errors = data
        live = state == "接收中"
        source.configure(text=name)
        badge.configure(text="●  实时接收" if live else "●  等待信号",
                        fg="#08755d" if live else amber, bg="#d9f6ec" if live else "#fff0d7")
        message.configure(text=loss if live else state, fg=muted if live else amber)
        for field, number in zip(values, (fps, size, count, seq, drops, errors)):
            field.configure(text=number)
        for field, number in zip(values[-2:], (drops, errors)):
            field.configure(fg=amber if number else ink)

    return root, panel, refresh


def preview_photo(png, width, height, area):
    """Fit the original frame inside the panel without changing the recording."""
    import io
    import tkinter as tk
    scale = min(area[0] / width, area[1] / height)
    size = max(1, round(width * scale)), max(1, round(height * scale))
    try:
        from PIL import Image, ImageTk
    except ImportError:
        # Tk zoom only accepts integers. Copy strips for fractional scales.
        src = tk.PhotoImage(data=png, format="png")
        if scale.is_integer():
            return src.zoom(int(scale))
        for axis, target in enumerate(size):
            length = (src.width(), src.height())[axis]
            if length == target:
                continue
            shape = [src.width(), src.height()]
            shape[axis] = target
            dst = tk.PhotoImage(width=shape[0], height=shape[1])
            for i in range(min(length, target)):
                start = [0, 0]
                end = [src.width(), src.height()]
                pos = [0, 0]
                zoom = [1, 1]
                start[axis] = i if length < target else (2*i+1)*length//(2*target)
                end[axis] = start[axis] + 1
                pos[axis] = i*target//length if length < target else i
                if length < target:
                    zoom[axis] = (i+1)*target//length - pos[axis]
                src.tk.call(str(dst), "copy", str(src), "-from", *start, *end,
                            "-to", *pos, "-zoom", *zoom)
            src = dst
        return src

    with Image.open(io.BytesIO(png)) as image:
        return ImageTk.PhotoImage(image.resize(size, getattr(Image, "Resampling", Image).BILINEAR))


def run(args, monitor_class, monitor=None, preview=None, until=None):
    stop = threading.Event()
    save_requested = False

    def save_and_close():
        nonlocal save_requested
        if not stop.is_set():
            save_requested = True
            stop.set()

    gui = not (args.pipe or args.headless)
    if gui:
        try:
            import tkinter as tk
        except ImportError:
            print("缺少 Tk，请安装 python3-tk 或使用 --pipe / --headless", file=sys.stderr)
            return 2
        try:
            root, panel, refresh = window(stop, save_and_close)
        except tk.TclError as exc:
            print(f"无法打开显示窗口，请使用 --pipe / --headless ({exc})", file=sys.stderr)
            return 2

    preview = preview or Preview()
    monitor = monitor or monitor_class(on_frame=preview.publish, save=True)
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
    last_area = None
    displayed = 0
    next_refresh = start
    try:
        while not stop.is_set() and not args.stopping:
            now = time.monotonic()
            if until is not None and now >= until:
                break
            frame, status = preview.read()
            if now >= next_report:
                print(status, preview.link, monitor.output_status(), file=sys.stderr, flush=True)
                next_report = now + args.interval
            if args.pipe and frame and frame[0] != displayed and not args.headless:
                displayed, png, *_ = frame
                sys.stdout.buffer.write(png)
                sys.stdout.buffer.flush()
            if gui:
                area = panel.winfo_width() - 2, panel.winfo_height() - 2
                if frame and min(area) > 0 and (frame[0] != displayed or area != last_area):
                    displayed, png, w, h, _ = frame
                    photo = preview_photo(png, w, h, area)
                    panel.configure(image=photo, text="")
                    panel.image = photo
                    last_area = area
                if now >= next_refresh:
                    with preview.lock:
                        dashboard = preview.dashboard
                    refresh(dashboard)
                    next_refresh = now + 0.25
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
        monitor.recorder.close(save=save_requested and not (args.stopping or errors or monitor.save_error))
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
        self.frame_bytes = None
        self.top = None

    def close(self):
        self.top = self.partial = self.previous = None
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
        while pending or len(frame) < self.frame_bytes:
            r, w, _ = select.select([self.proc.stdout], [self.proc.stdin] if pending else [],
                                     [], max(0, deadline - time.monotonic()))
            if not r and not w:
                raise TimeoutError("H.264 解码超时")
            if w:
                pending = pending[os.write(self.proc.stdin.fileno(), pending):]
            if r:
                block = os.read(self.proc.stdout.fileno(), self.frame_bytes - len(frame))
                if not block:
                    raise OSError("FFmpeg H.264 解码失败")
                frame.extend(block)
        return bytes(frame)

    def feed(self, seq, timestamp, index, count, part, frame_bytes, half):
        if half is None:
            return self._feed_unit(seq, timestamp, index, count, part, frame_bytes)
        # A full snapshot shares a camera sequence and timestamp. Use a
        # distinct sequence per IDR internally, including at wraparound.
        key = (seq, timestamp)
        if half == 0 and index == 0:
            self.top = None
        if half == 1 and (not self.top or self.top[0] != key):
            self.top = None
            raise ValueError("H.264 缺少同一帧的上半幅")
        pixels = self._feed_unit((2 * seq + half) & 0xffffffff, timestamp,
                                 index, count, part, frame_bytes // 2)
        if pixels is None:
            return None
        if half == 0:
            self.top = (key, pixels)
            return None
        top, self.top = self.top, None
        return top[1] + pixels

    def _feed_unit(self, seq, timestamp, index, count, part, frame_bytes):
        import re
        if frame_bytes != self.frame_bytes:
            self.close()
            self.frame_bytes = frame_bytes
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
