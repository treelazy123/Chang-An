"""Exercise WATCH against a simulated C6. Never open a device or user media."""
import base64
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import tempfile
import time
import unittest
import zlib


TOOLS = Path(__file__).resolve().parents[1] / "tools"


def packet(fmt, seq, payload):
    header = struct.pack("<BBIII", 1, fmt, seq, 50 * seq, 14900)
    data = header + payload.ljust(14900, b"\0")
    return data + struct.pack("<I", zlib.crc32(data))


def usb(seq, data):
    lines = [f"DPT_B64_BEGIN seq={seq} bytes=14918"]
    lines += ["DPT_B64 " + base64.b64encode(data[i:i+768]).decode()
              for i in range(0, len(data), 768)]
    lines.append("DPT_B64_END")
    return "".join(f"I (1) apollo_link: {line}\r\n" for line in lines).encode()


def simulate_window(tools):
    """Exercise the viewer loop without a display in the isolated script copy."""
    with (tools / "apollo_video.py").open("a") as module:
        module.write("""
def window(stop, save_and_close):
    from pathlib import Path
    button = Path(__file__).with_suffix(".click")
    class Stub:
        def winfo_width(self): return 1
        def winfo_height(self): return 1
        def destroy(self): pass
        def update(self):
            if button.exists():
                save_and_close()
    return Stub(), Stub(), lambda data: None
""")


@unittest.skipUnless(os.name == "posix", "requires a POSIX pseudo-terminal")
class WatchModeValidation(unittest.TestCase):
    def test_unknown_mode(self):
        result = subprocess.run([str(TOOLS / "WATCH-APOLLO.sh"), "--ivideo"],
                                capture_output=True, timeout=4)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"--ivideo", result.stderr)
        self.assertIn(b"--video", result.stderr)

    def test_mismatch_keeps_files(self):
        import pty
        import termios
        depth = bytearray(14900)
        depth[14742:14746] = b"DIAG"
        stream = depth.copy()
        stream[14798:14800] = b"V1"
        cases = [
            ("VD55G1", "--video", 5, bytes([0, 40, 18, 0])),
            ("VD55G1", "--image", 4, bytes(14700)),
            ("VL53L9", "--video", 3, depth),
            ("VL53L9", "--image", 3, stream),
            ("VL53L9", "--image", 3, stream[:14798] + b"V2" + stream[14800:]),
            ("VL53L9", "--image", 3, stream[:14798] + b"VC" + stream[14800:]),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp) / "mesh" / "tools"
            tools.mkdir(parents=True)
            for name in ("WATCH-APOLLO.sh", "dpt_decode.py", "apollo_record.py", "apollo_video.py"):
                shutil.copy(TOOLS / name, tools)
            media = Path(tmp) / "apollo-camera" / "tools"
            old = [media / "images/old.png", media / "videos/old.mp4"]
            for path in old:
                path.parent.mkdir(parents=True)
                path.write_bytes(b"history")
            for sensor, requested, fmt, payload in cases:
                with self.subTest(sensor=sensor, requested=requested):
                    master, slave = pty.openpty()
                    self.addCleanup(os.close, master)
                    self.addCleanup(os.close, slave)
                    cmd = [str(tools / "WATCH-APOLLO.sh"), requested, "--headless",
                           "--port", os.ttyname(slave), "--seconds", "3"]
                    with subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as proc:
                        for _ in range(150):
                            if termios.tcgetattr(slave)[3] == 0:
                                break
                            time.sleep(0.01)
                        self.assertEqual(termios.tcgetattr(slave)[3], 0)
                        os.write(master, usb(1, packet(fmt, 1, payload)))
                        _, err = proc.communicate(timeout=5)
                    self.assertEqual(proc.returncode, 2, err.decode())
                    self.assertIn("模式不匹配", err.decode())
                    for text in (sensor, "--video", "--image"):
                        self.assertIn(text, err.decode())
                    for path in old:
                        self.assertEqual(path.read_bytes(), b"history")


@unittest.skipUnless(os.name == "posix" and shutil.which("ffmpeg") and shutil.which("ffprobe"),
                     "requires a POSIX pseudo-terminal and FFmpeg")
class ApolloModes(unittest.TestCase):
    def test_video_sigint_discards_recording_across_stall(self):
        import pty
        import termios
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp) / "mesh" / "tools"
            tools.mkdir(parents=True)
            for name in ("WATCH-APOLLO.sh", "dpt_decode.py", "apollo_record.py", "apollo_video.py"):
                shutil.copy(TOOLS / name, tools)
            media = Path(tmp) / "apollo-camera" / "tools"
            videos = media / "videos"
            videos.mkdir(parents=True)
            (videos / "old.mp4").touch()
            (videos / "keep.txt").touch()
            simulate_window(tools)
            master, slave = pty.openpty()
            self.addCleanup(os.close, master)
            self.addCleanup(os.close, slave)
            with subprocess.Popen(["bash", str(tools / "WATCH-APOLLO.sh"), "--video",
                                   "--port", os.ttyname(slave), "--seconds", "10"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as proc:
                for _ in range(150):
                    if termios.tcgetattr(slave)[3] == 0:
                        break
                    time.sleep(0.01)
                self.assertEqual(termios.tcgetattr(slave)[3], 0)
                self.assertTrue((videos / "old.mp4").exists())
                os.write(master, usb(1, packet(4, 1, bytes([60])*14700)))
                time.sleep(3.3)
                os.write(master, usb(2, packet(4, 2, bytes([90])*14700)))
                time.sleep(0.3)
                self.assertTrue(list(videos.glob("*.part")))
                proc.send_signal(signal.SIGINT)
                _, err = proc.communicate(timeout=15)
                self.assertEqual(proc.returncode, 0, err.decode())
            self.assertTrue((videos / "keep.txt").exists())
            self.assertFalse(list(videos.glob("*.part")))
            self.assertEqual(list(videos.glob("*.mp4")), [videos / "old.mp4"])

    def test_auto_switch_and_finalize(self):
        import pty
        import termios
        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp) / "mesh" / "tools"
            tools.mkdir(parents=True)
            for name in ("WATCH-APOLLO.sh", "dpt_decode.py", "apollo_record.py", "apollo_video.py"):
                shutil.copy(TOOLS / name, tools)
            media = Path(tmp) / "apollo-camera" / "tools"
            images = media / "images"
            images.mkdir(parents=True)
            (images / "old.png").write_bytes(b"old")
            (images / "keep.txt").write_bytes(b"keep")
            videos = media / "videos"
            videos.mkdir()
            (videos / "old.mp4").write_bytes(b"history")
            simulate_window(tools)
            master, slave = pty.openpty()
            self.addCleanup(os.close, master)
            self.addCleanup(os.close, slave)
            with subprocess.Popen(["bash", str(tools / "WATCH-APOLLO.sh"),
                                   "--port", os.ttyname(slave), "--no-ascii", "--seconds", "6"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as proc:
                for _ in range(150):
                    if termios.tcgetattr(slave)[3] == 0:
                        break
                    time.sleep(0.01)
                self.assertEqual(termios.tcgetattr(slave)[3], 0)
                def send(fmt, seq, payload, corrupt=False):
                    data = bytearray(packet(fmt, seq, payload))
                    if corrupt:
                        data[18] ^= 1
                    os.write(master, usb(seq, data))

                depth = bytearray(14900)
                struct.pack_into("<2268H", depth, 0, *range(2268))
                depth[14742:14746] = b"DIAG"
                send(3, 1, depth)
                depth[14798:14800] = b"V1"
                send(3, 1, depth)
                time.sleep(0.25)
                depth[14798:14800] = b"V2"
                send(3, 2, depth)
                for i in range(40):
                    rows = min(18, 704 - 18*i)
                    send(5, 2, bytes((i, 40, rows, 0)) + bytes([i])*804*rows)
                def packed(value):
                    return (bytes([value])*14820).ljust(14896, b"\0") + b"Y8P2"
                send(4, 2, packed(123))
                time.sleep(0.1)
                send(4, 3, bytes([231])*14700, corrupt=True)
                send(4, 4, packed(81))
                time.sleep(0.5)
                (tools / "apollo_video.click").touch()
                _, err = proc.communicate(timeout=15)
                self.assertEqual(proc.returncode, 0, err.decode())
            self.assertFalse((images / "old.png").exists())
            self.assertEqual((images / "keep.txt").read_bytes(), b"keep")
            self.assertEqual((videos / "old.mp4").read_bytes(), b"history")
            self.assertEqual(len(list(images.glob("*.png"))), 2)
            self.assertEqual(len(list(videos.glob("*.mp4"))), 3)
            for sensor, dims, video_dims in (("vd55g1", (804, 704), (130, 114)),
                                             ("vl53l9", (432, 336), (432, 336))):
                image, = images.glob(sensor + "_*.png")
                self.assertEqual(struct.unpack_from(">II", image.read_bytes(), 16), dims)
                video, = (media / "videos").glob(sensor + "_*.mp4")
                probe = subprocess.check_output([
                    "ffprobe", "-v", "error", "-count_frames", "-show_entries",
                    "stream=width,height,pix_fmt,nb_read_frames", "-of", "csv=p=0", str(video)])
                width, height, fmt, count = probe.strip().split(b",")
                self.assertEqual(fmt, b"yuv420p")
                self.assertEqual((int(width), int(height)), video_dims)
                self.assertGreaterEqual(int(count), 2)

    def test_h264_binary_join_loss_and_recording(self):
        import pty
        import termios

        # IDR every five frames. Split the encoder output at AUD boundaries,
        # then remove the AUD like VENC's bare Annex B access units.
        stream = subprocess.check_output([
            "ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=640x560:rate=20",
            "-frames:v", "20", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "12",
            "-tune", "zerolatency", "-x264-params", "aud=1:keyint=5:scenecut=0",
            "-f", "h264", "-"])
        units = [part[1:] for part in stream.split(b"\0\0\0\1\x09")[1:]]
        self.assertEqual(len(units), 20)
        self.assertGreater(len(units[10]), 14892)

        with tempfile.TemporaryDirectory() as tmp:
            tools = Path(tmp) / "mesh/tools"
            tools.mkdir(parents=True)
            for name in ("WATCH-APOLLO.sh", "dpt_decode.py", "apollo_record.py", "apollo_video.py"):
                shutil.copy(TOOLS / name, tools)
            simulate_window(tools)
            master, slave = pty.openpty()
            self.addCleanup(os.close, master)
            self.addCleanup(os.close, slave)
            with subprocess.Popen([str(tools / "WATCH-APOLLO.sh"), "--port", os.ttyname(slave),
                                   "--video", "--seconds", "6"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as proc:
                for _ in range(150):
                    if termios.tcgetattr(slave)[3] == 0:
                        break
                    time.sleep(.01)
                self.assertEqual(termios.tcgetattr(slave)[3], 0)
                for seq, unit in enumerate(units):
                    if seq == 0:
                        continue  # join between keyframes
                    count = (len(unit) + 14891) // 14892
                    for index in range(count):
                        if seq == 10 and index == 1:
                            continue  # drop one fragment of the next keyframe
                        chunk = unit[index*14892:(index+1)*14892]
                        trailer = struct.pack("<HBB4s", len(chunk), index, count, b"AVC2")
                        data = packet(4, seq, chunk.ljust(14892, b"\0") + trailer)
                        for pos in range(0, len(data), 512):
                            part = data[pos:pos+512].replace(b"\x1b", b"\x1b;").replace(b"\n", b"\x1b*")
                            os.write(master, b"\n\0Y5" + bytes([64 + pos//512]) + part + b"\n")
                    time.sleep(.05)
                time.sleep(0.5)
                (tools / "apollo_video.click").touch()
                _, err = proc.communicate(timeout=12)
                log = err.decode()
                self.assertEqual(proc.returncode, 0, log)
                self.assertIn("已收 10 帧", log)
                self.assertIn("跳号 5", log)
                self.assertIn("H.264", log)
                self.assertIn("录像队列丢帧 0", log)
            video, = (Path(tmp) / "apollo-camera/tools/videos").glob("*.mp4")
            probe = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries",
                                             "stream=width,height,pix_fmt", "-of", "csv=p=0", str(video)])
            self.assertEqual(probe.strip(), b"640,560,yuv420p")
            subprocess.run(["ffmpeg", "-v", "error", "-xerror", "-i", str(video),
                            "-f", "null", "-"], check=True)
