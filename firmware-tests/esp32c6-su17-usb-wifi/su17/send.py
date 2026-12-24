#!/usr/bin/env python3
"""SU17 Linux: send RTSP video to the C6, optionally rate-limited for the S31 UART."""

import argparse
import contextlib
import fcntl
import os
import select
import shutil
import subprocess
import sys
import termios
import time
import tty
from pathlib import Path

from video_link import Encoder, PAYLOAD, SIGNATURE, TS, usb_frame


@contextlib.contextmanager
def serial_port(path, *, check=False):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        original = termios.tcgetattr(fd)
        try:
            tty.setraw(fd, termios.TCSANOW)
            settings = termios.tcgetattr(fd)
            settings[2] &= ~(termios.CRTSCTS | termios.HUPCL)
            settings[2] |= termios.CLOCAL | termios.CREAD
            termios.tcsetattr(fd, termios.TCSANOW, settings)
            if not check:
                termios.tcflush(fd, termios.TCIOFLUSH)
            yield fd
        finally:
            with contextlib.suppress(termios.error, OSError):
                termios.tcsetattr(fd, termios.TCSANOW, original)
    finally:
        os.close(fd)


def inspect_usb(path):
    device = Path(path).resolve()
    node = (Path("/sys/class/tty") / device.name / "device").resolve()
    for parent in (node, *node.parents):
        if (parent / "idVendor").is_file() and (parent / "idProduct").is_file():
            ids = ":".join((parent / f).read_text().strip() for f in ("idVendor", "idProduct"))
            print(f"{device} USB {ids}", flush=True)
            if ids != "303a:1001":
                raise ValueError("Expected Espressif USB Serial/JTAG (303a:1001). Check /dev/serial/by-id/")
            break


def check_usb(usb, duration=8):
    """Read only. No FFmpeg, heartbeat or video writes during diagnosis."""
    print(f"Listening for C6 status for {duration} s ...", flush=True)
    until = time.monotonic() + duration
    data = bytearray()
    while True:
        remaining = until - time.monotonic()
        if remaining <= 0 or not select.select([usb], [], [], remaining)[0]:
            break
        chunk = os.read(usb, 1024)
        if not chunk:
            raise ConnectionError("USB disconnected")
        if len(data) < 2048:
            print(repr(chunk[:2048 - len(data)]), flush=True)
        data.extend(chunk)
        if len(data) >= 65536:
            break
    if b"C6 wifi=" in data:
        print("C6 status received. Check wifi= and reason= above.")
        return 0
    if not data:
        print("No USB bytes received. Check other readers, board reset and firmware startup.")
    else:
        print(f"Received {len(data)} bytes, no C6 Wi-Fi status detected.")
    return 1


def forward(source, usb, fec, legacy, mode=None, on_change=None):
    """Bound the USB backlog to one FFmpeg read. Retain short writes and split lines."""
    encoder = Encoder(fec, mode)
    pending = bytearray()
    feedback = bytearray()
    ts_data = bytearray()
    last_video = last_write = time.monotonic()
    last_report = last_status = last_video
    video_bytes = written_bytes = received_bytes = 0
    heartbeat = last_video
    eof = False
    while True:
        if eof and not pending:
            raise ConnectionError("FFmpeg ended the stream")
        readers = [usb] if pending or eof else [usb, source]
        ready, writable, _ = select.select(readers, [usb] if pending else [], [], 0.01)
        now = time.monotonic()
        if usb in ready:
            report = os.read(usb, 1024)
            if not report:
                raise ConnectionError("USB disconnected")
            received_bytes += len(report)
            feedback.extend(report)
            while b"\n" in feedback:
                line, _, feedback = feedback.partition(b"\n")
                if line.startswith(b"S17Q ") and len(line) == 13:
                    if not legacy and not eof and len(pending) < 32768:
                        pending.extend(usb_frame(b"S17A " + line[5:]))
                elif not legacy and not eof and line.startswith(b"S17N ") and len(pending) < 24576:
                    for packet in encoder.retransmit(line, now):
                        pending.extend(usb_frame(packet))
                elif not legacy and not eof and line.startswith(b"S17M "):
                    requested = encoder.requested_mode(line)
                    if requested and requested != encoder.mode:
                        for packet in encoder.finish():
                            pending.extend(usb_frame(packet))
                        encoder = Encoder(fec, requested)
                        if on_change:
                            on_change(requested)
                        heartbeat = now
                        print(f"SU17 mode={requested} fec={encoder.redundancy}",
                              file=sys.stderr, flush=True)
                elif line.startswith(b"C6 "):
                    last_status = now
                    print(line.decode("ascii", "replace"), file=sys.stderr, flush=True)
            if len(feedback) > 1024:
                feedback.clear()
        if source in ready:
            block = os.read(source, 16 * 1024)
            video_bytes += len(block)
            eof = not block
            last_video = now
            if legacy:
                pending.extend(block)
            else:
                ts_data.extend(block)
        if not legacy:
            while len(ts_data) >= PAYLOAD or (len(ts_data) >= TS and (eof or now - last_video >= 0.010)):
                size = min(PAYLOAD, len(ts_data) // TS * TS)
                payload = bytes(ts_data[:size])
                del ts_data[:size]
                for packet in encoder.push(payload, now):
                    pending.extend(usb_frame(packet))
            if encoder.started is not None and (eof or now - encoder.started >= 0.040):
                for packet in encoder.finish():
                    pending.extend(usb_frame(packet))
            if (eof and source in ready) or (not eof and now >= heartbeat and len(pending) < 32768):
                pending.extend(usb_frame(encoder.heartbeat()))
                heartbeat = now + 0.4
        if usb in writable:
            try:
                written = os.write(usb, pending)
            except BlockingIOError:
                written = 0
            if written:
                written_bytes += written
                del pending[:written]
                last_write = now
        if now - last_report >= 2:
            if now - last_status >= 4:
                print(f"SU17 no C6 status: TS_in={video_bytes} USB_out={written_bytes} "
                      f"USB_in={received_bytes} pending={len(pending)} B (last 2 s). "
                      "Stop sender and run with --check.", file=sys.stderr, flush=True)
            video_bytes = written_bytes = received_bytes = 0
            last_report = now
        if now - last_write > 15 and pending:
            raise TimeoutError("USB stalled")
        if now - last_video > 15:
            raise TimeoutError("no video from FFmpeg")


def video_options(uart):
    if not uart:
        return ["-c:v", "copy"]
    # Allow room for TS, short FEC groups and the 3 Mbaud 8N1 UART framing.
    return [
        "-vf", "scale=1280:720:flags=fast_bilinear", "-r", "25",
        "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
        "-pix_fmt", "yuv420p", "-b:v", "1000k", "-maxrate", "1100k",
        "-bufsize", "150k", "-g", "25", "-sc_threshold", "0", "-bf", "0",
    ]


def stream(args):
    command = [
        "ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "warning",
        "-rtsp_transport", args.transport, "-i", args.url,
        "-map", "0:v:0", *video_options(args.uart),
        "-f", "mpegts", "-muxdelay", "0", "-flush_packets", "1", "pipe:1",
    ]
    with serial_port(args.device) as usb:
        mode = "raw TS" if args.legacy else (
            f"TS with FEC 6+{args.fec}" if args.mode == "fec" else f"TS {args.mode}")
        profile = "720p25 x264 1000k (S31 UART)" if args.uart else "copy"
        print(f"RTSP/{args.transport} -> {profile} -> {mode} -> {args.device}", file=sys.stderr)
        with subprocess.Popen(command, stdout=subprocess.PIPE, bufsize=0) as ffmpeg:
            try:
                # Preserve an in-flight selection across automatic RTSP restarts.
                forward(ffmpeg.stdout.fileno(), usb, args.fec, args.legacy, args.mode,
                        lambda mode: setattr(args, "mode", mode))
            finally:
                ffmpeg.terminate()
                try:
                    ffmpeg.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    ffmpeg.kill()


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", default="/dev/ttyACM1")
    parser.add_argument("--check", action="store_true", help="listen for C6 status only for 8 s")
    parser.add_argument("--url", default="rtsp://192.168.1.99:1234/test.sdp")
    parser.add_argument("--transport", choices=["tcp", "udp"], default="tcp")
    parser.add_argument("--uart", action="store_true",
                        help="transcode to H.264 720p25 1 Mbps for S31 UART, requires libx264")
    parser.add_argument("--mode", choices=list(SIGNATURE), help="initial mode (default: fec)")
    parser.add_argument("--fec", type=int, choices=[0, 1, 2],
                        help="repair packets per group of up to 6 (default: 1 with --uart, else 2)")
    parser.add_argument("--legacy", action="store_true", help="send plain TS for direct FFplay")
    args = parser.parse_args(argv)
    if args.legacy and (args.mode or args.fec is not None):
        parser.error("--legacy cannot be combined with --mode or --fec")
    if args.mode and args.fec is not None and (
            (args.mode == "fec") != bool(args.fec) or args.mode == "arq"):
        parser.error("use --fec 1/2 with --mode fec, or omit --fec for arq/normal")
    args.mode = args.mode or ("normal" if args.fec == 0 else "fec")
    # Keep an FEC level available for a subsequent live switch.
    args.fec = args.fec or (1 if args.uart else 2)
    return args


def main():
    args = parse_args()
    if args.check:
        try:
            inspect_usb(args.device)
            with serial_port(args.device, check=True) as usb:
                sys.exit(check_usb(usb))
        except (OSError, termios.error, ValueError) as error:
            parser.error(f"{error}. Check device and stop any other sender before --check")
    if not shutil.which("ffmpeg"):
        parser.error("ffmpeg is missing from PATH")
    while True:
        try:
            stream(args)
        except PermissionError as error:
            parser.error(f"{error}. Check dialout group membership and port permissions")
        except BlockingIOError as error:
            parser.error(f"{error}. Check for another sender on {args.device}")
        except (OSError, termios.error, ValueError) as error:
            print(f"{error}; reconnecting in 2 s", file=sys.stderr)
            time.sleep(2)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
