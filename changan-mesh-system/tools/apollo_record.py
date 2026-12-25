"""Write silent H.264 MP4 segments without blocking the serial receiver."""
import queue
import subprocess
import threading
import time
from datetime import datetime


class Recorder:
    def __init__(self, directory):
        self.directory = directory
        self.pending = []
        self.jobs = queue.Queue(maxsize=32)
        self.worker = None
        self.path = None
        self.error = None
        self.dropped = 0
        self.proc = None
        self.key = None
        self.start = time.monotonic()
        self.finished = False

    def submit(self, sensor, png, width, height):
        if self.error:
            return
        if self.worker is None:
            self.worker = threading.Thread(target=self._run, name="apollo-mp4")
            self.worker.start()
        try:
            self.jobs.put_nowait((time.monotonic(), (sensor, width, height), png))
        except queue.Full:
            self.dropped += 1

    def _finish(self):
        proc, self.proc = self.proc, None
        if proc is None:
            return
        try:
            proc.stdin.close()
        finally:
            try:
                code = proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise RuntimeError("FFmpeg 结束超时")
        if code:
            raise RuntimeError(f"FFmpeg 退出码 {code}，请检查编码器和磁盘空间")


    def _start(self, now, key):
        sensor, width, height = key
        self.directory.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S_%f")
        path = self.directory / f"{sensor}_{stamp}.mp4"
        # A fixed playback clock keeps slow depth captures and dropped frames
        # at their original pace. The clock is not the camera capture rate.
        self.hz = 30 if sensor == "vd55g1" else 20
        # A black lead-in accounts for waiting for the first valid frame.
        delay = round((now - self.start) * self.hz)
        self.temporary = path.with_suffix(".mp4.part")
        self.pending.append((self.temporary, path))
        self.proc = subprocess.Popen([
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-n",
            "-probesize", "32", "-analyzeduration", "1", "-f", "image2pipe", "-framerate", str(self.hz), "-c:v", "png",
            "-i", "pipe:0", "-an",
            # 4:2:0 needs even dimensions, including legacy 140x105 frames.
            "-vf", f"pad=ceil(iw/2)*2:ceil(ih/2)*2,tpad=start={delay}:start_mode=add",
            "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "15",
            "-preset", "ultrafast", "-threads", "2", "-g", str(self.hz * 2),
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", "-f", "mp4", str(self.temporary)
        ], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, bufsize=0, start_new_session=True)
        self.path = path
        self.key = key
        self.finished = False
        self.last_index = delay - 1

    def _write(self, png):
        view = memoryview(png)
        while view:
            n = self.proc.stdin.write(view)
            if not n:
                raise BrokenPipeError("FFmpeg 未接收数据")
            view = view[n:]

    def _hold_until(self, exclusive):
        while self.last_index + 1 < exclusive:
            self._write(self.last_png)
            self.last_index += 1

    def _run(self):
        try:
            while True:
                try:
                    now, key, png = self.jobs.get(timeout=0.2)
                except queue.Empty:
                    if self.proc is not None:
                        self._hold_until(int((time.monotonic() - self.start) * self.hz))
                    continue
                if key is None:
                    if self.proc is not None:
                        self._hold_until(round((now - self.start) * self.hz))
                    break
                if self.proc is None:
                    self._start(now, key)
                index = round((now - self.start) * self.hz)
                self._hold_until(index)
                if index > self.last_index:
                    self._write(png)
                    self.last_index = index
                self.last_png = png
        except FileNotFoundError as exc:
            self.error = f"{exc}，录像需要 FFmpeg 和 libx264"
        except Exception as exc:
            self.error = str(exc)
        finally:
            try:
                self._finish()
            except Exception as exc:
                self.error = str(exc)

    def end_segment(self):
        if self.worker is None:
            return
        while self.worker.is_alive():
            try:
                self.jobs.put((time.monotonic(), None, None), timeout=0.2)
                break
            except queue.Full:
                continue
        self.worker.join()
        self.worker = None
        self.start = time.monotonic()

    def close(self, save=False):
        self.end_segment()
        try:
            if save and not self.error and self.pending:
                for temporary, path in self.pending:
                    temporary.rename(path)
                self.finished = True
        finally:
            for temporary, _ in self.pending:
                temporary.unlink(missing_ok=True)
            self.pending.clear()
