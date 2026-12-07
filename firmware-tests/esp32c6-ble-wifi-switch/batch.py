# /// script
# requires-python = ">=3.11"
# dependencies = ["bleak", "esptool==5.6.0"]
# ///
"""Flash a dedicated C6 test board and run both handoff modes repeatedly."""

import argparse
import asyncio
import csv
from datetime import datetime
import json
import math
from pathlib import Path
import re
import statistics
import sys
from threading import Event, Thread
import time
from types import SimpleNamespace

from bleak.exc import BleakError
from esptool.reset import HardReset
from serial import Serial, SerialException
from serial.tools.list_ports import comports

from measure import DEVICE, measure


ROOT = Path(__file__).resolve().parent
MODES = ("switch", "coexist")
METRICS = ("wifi_ready_ms", "app_gap_ms", "longest_gap_ms", "skipped_sample_slots")
FIELDS = ("mode", "trial", "result", "boot", "ble_address", *METRICS, "error")


def firmware_build(mode):
    directory = ROOT / "build" / mode
    config = (directory / "sdkconfig").read_text(encoding="utf-8")
    enabled = "CONFIG_SWITCH_TEST_COEXIST=y" in config.splitlines()
    if enabled != (mode == "coexist"):
        raise ValueError(f"{directory} does not contain the expected firmware mode")
    args = json.loads((directory / "flasher_args.json").read_text(encoding="utf-8"))
    if args["extra_esptool_args"]["chip"] != "esp32c6":
        raise ValueError(f"{directory} was built for a different chip")
    for path in args["flash_files"].values():
        if not (directory / path).is_file():
            raise FileNotFoundError(directory / path)
    return directory, args


async def flash(port, image, log):
    directory, args = image
    files = [argument for entry in args["flash_files"].items() for argument in entry]
    process = await asyncio.create_subprocess_exec(
        sys.executable, "-m", "esptool", "--chip", "esp32c6", "--port", port,
        "--baud", "460800", "--after", "hard-reset", "write-flash",
        *args["write_flash_args"], *files, cwd=directory, stdout=log, stderr=asyncio.subprocess.STDOUT,
    )
    if await process.wait():
        raise RuntimeError(f"Flash failed. See {log.name}")


async def disconnect_wifi(interface):
    process = await asyncio.create_subprocess_exec(
        "netsh", "wlan", "disconnect", f"interface={interface}",
        stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
    )
    output, _ = await process.communicate()
    if process.returncode:
        raise RuntimeError(f"Could not disconnect {interface}: {output.decode('oem', errors='replace')}")


def capture_uart(port, stop, log, failures, disconnected):
    tail = b""
    release_accepted = False
    try:
        while not stop.is_set():
            data = port.read(512)
            if data:
                log.write(data)
                log.flush()
                *lines, tail = (tail + data).split(b"\n")
                for line in lines:
                    if b" BLE_RELEASE_REQUEST_ACCEPTED" in line:
                        release_accepted = True
                    elif release_accepted and b" BLE_DISCONNECTED" in line:
                        disconnected.set()
    except OSError as error:
        failures.append(error)


async def run_trial(args, mode, previous_boot, address, uart_log, pc_log, uses_usb):
    # Keep disconnect/reset outside the latency measurement but inside the trial record.
    await disconnect_wifi(args.interface)
    options = SimpleNamespace(
        mode=mode, profile=args.profile, interface=args.interface,
        timeout=args.timeout, ble_only=False, ble_address=address, release_ble=True,
    )

    def emit(*values, **kwargs):
        print(*values, **kwargs, file=pc_log)

    def open_port():
        deadline = time.monotonic() + 4
        while True:
            port = Serial(baudrate=115200, timeout=0.1)
            port.port = args.port
            port.dtr = False
            port.rts = False
            try:
                port.open()
                return port
            except SerialException:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.25)

    with await asyncio.to_thread(open_port) as port:
        port.reset_input_buffer()
        await asyncio.to_thread(HardReset(port, uses_usb=uses_usb))
        stop = Event()
        c6_disconnected = Event()
        failures = []
        reader = Thread(target=capture_uart, args=(port, stop, uart_log, failures, c6_disconnected))
        reader.start()
        try:
            async with asyncio.timeout(args.timeout + 45):
                result = await measure(options, emit=emit, previous_boot=previous_boot)
            if mode == "coexist" and not await asyncio.to_thread(c6_disconnected.wait, 2):
                raise RuntimeError("Wi-Fi transfer succeeded, missing C6 BLE_DISCONNECTED in UART")
        finally:
            stop.set()
            await asyncio.to_thread(reader.join)
            if mode == "coexist":
                # Give Windows time to release its session before the next reset.
                await asyncio.sleep(1)
            if failures:
                emit(f"C6 UART capture failed: {failures[0]}", flush=True)
        return result


def summarize(records, count, modes=MODES):
    report = {}
    for mode in modes:
        trials = [row for row in records if row["mode"] == mode]
        passed = [row for row in trials if row["result"] == "ok"]
        metrics = {}
        for key in METRICS:
            values = sorted(row[key] for row in passed)
            if values:
                metrics[key] = {
                    "min": values[0], "p50": statistics.median(values),
                    "p95": values[math.ceil(0.95 * len(values)) - 1], "max": values[-1],
                }
        report[mode] = {
            "planned": count, "attempted": len(trials), "passed": len(passed),
            "failed": len(trials) - len(passed), "metrics": metrics,
        }
    return report


async def batch(args, images, output, uses_usb):
    records = []
    previous_boot = None
    address = args.ble_address
    with (output / "trials.csv").open("w", newline="", encoding="utf-8-sig") as rows:
        writer = csv.DictWriter(rows, fieldnames=FIELDS)
        writer.writeheader()
        try:
            for mode in images:
                print(f"Flashing {mode} on {args.port}", flush=True)
                with (output / f"{mode}-flash.log").open("wb") as log:
                    await flash(args.port, images[mode], log)
                for trial in range(1, args.count + 1):
                    row = {"mode": mode, "trial": trial}
                    prefix = output / f"{mode}-{trial:02}"
                    with prefix.with_suffix(".c6.log").open("wb") as uart_log, \
                            prefix.with_suffix(".pc.log").open("w", encoding="utf-8") as pc_log:
                        try:
                            measured = await run_trial(
                                args, mode, previous_boot, address, uart_log, pc_log, uses_usb
                            )
                            previous_boot = measured["boot"]
                            address = measured["ble_address"]
                            row.update(measured, result="ok")
                        except (BleakError, OSError, RuntimeError, ValueError) as error:
                            detail = f"{type(error).__name__}: {error}"
                            print(detail, file=pc_log)
                            row.update(result="failed", error=detail)
                    records.append(row)
                    writer.writerow(row)
                    rows.flush()
                    print(f"{mode} {trial}/{args.count}: {row['result']}", flush=True)
        finally:
            summary = summarize(records, args.count, images)
            (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return any(data["failed"] for data in summary.values())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Serial port of the dedicated C6 test board")
    parser.add_argument("--interface", default="WLAN", help="Windows WLAN interface to switch")
    parser.add_argument("--profile", default=DEVICE, help="Saved manual Windows WLAN profile")
    parser.add_argument("--ble-address", help="Filter for a specific test board Bluetooth address")
    parser.add_argument("--count", type=int, default=50, help="Trials per firmware mode (default: 50)")
    parser.add_argument("--mode", choices=MODES, help="Run only one mode")
    parser.add_argument("--timeout", type=float, default=30, help="Wi-Fi timeout in seconds")
    parser.add_argument("--output", type=Path, help="New directory for trial logs and results")
    args = parser.parse_args()
    if not re.fullmatch(r"COM[1-9][0-9]*", args.port, re.IGNORECASE):
        parser.error("--port must be a Windows COM port")
    if args.count < 1 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--count and --timeout must be positive")
    ports = {item.device.upper(): item for item in comports()}
    device = ports.get(args.port.upper())
    if device is None:
        parser.error(f"{args.port} is not present")
    try:
        images = {mode: firmware_build(mode) for mode in ((args.mode,) if args.mode else MODES)}
        output = args.output or ROOT / "results" / datetime.now().strftime("%Y%m%d-%H%M%S")
        output.mkdir(parents=True, exist_ok=False)
        print(f"Results: {output}", flush=True)
        return int(asyncio.run(batch(args, images, output, device.vid == 0x303A)))
    except (OSError, RuntimeError, ValueError) as error:
        parser.exit(1, f"{type(error).__name__}: {error}\n")


if __name__ == "__main__":
    sys.exit(main())
