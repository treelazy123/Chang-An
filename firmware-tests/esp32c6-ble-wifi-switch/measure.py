# /// script
# requires-python = ">=3.11"
# dependencies = ["bleak"]
# ///
"""Measure the BLE-to-Wi-Fi status handoff on Windows."""

import argparse
import asyncio
import json
import time
import urllib.request

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError


DEVICE = "C6-Switch-Test"
STATUS = "0c747148-ce2e-4f5b-bd02-3d74c855fa01"
CONTROL = "0c747148-ce2e-4f5b-bd02-3d74c855fa02"
URL = "http://192.168.4.1/status"
POLL_SECONDS = 0.25
# Mirror enum phase in main/main.c.
PHASE_BLE_ONLY = 1
PHASE_WAIT_WIFI = 3
PHASE_WIFI_ACTIVE = 4
PHASE_COEXIST = 5


async def connect_wifi(profile, interface):
    command = ["netsh", "wlan", "connect", f"name={profile}", f"ssid={DEVICE}"]
    if interface:
        command.append(f"interface={interface}")
    process = await asyncio.create_subprocess_exec(
        *command, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT
    )
    output, _ = await process.communicate()
    if process.returncode:
        raise RuntimeError(f"netsh failed ({process.returncode}): {output.decode(errors='replace')}")


def read_wifi():
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(URL, timeout=0.75) as response:
        return json.load(response)


async def await_wifi(args, boot, log):
    deadline = time.monotonic() + args.timeout
    valid_phases = (PHASE_WAIT_WIFI, PHASE_WIFI_ACTIVE) if args.mode == "switch" else (PHASE_COEXIST,)
    connect_error = None
    while time.monotonic() < deadline:
        log("PC_WIFI_CONNECT_REQUEST")
        try:
            await connect_wifi(args.profile, args.interface)
        except RuntimeError as error:
            # On a cold restart Windows may be asked to connect before the AP is visible.
            connect_error = error
            if args.mode == "coexist":
                raise
        retry_at = time.monotonic() + 3
        while time.monotonic() < min(deadline, retry_at):
            try:
                status = await asyncio.to_thread(read_wifi)
            except (OSError, ValueError):
                status = None
            if status and status.get("boot") == boot and status.get("phase") in valid_phases:
                return time.monotonic(), status["seq"]
            await asyncio.sleep(POLL_SECONDS)
    detail = f" ({connect_error})" if connect_error else ""
    raise TimeoutError(f"No Wi-Fi status from the same C6 before the timeout{detail}")


async def measure(args, emit=print, previous_boot=None):
    origin = time.monotonic()

    def log(message, observed=None):
        elapsed = ((time.monotonic() if observed is None else observed) - origin) * 1000
        emit(f"t_ms={elapsed:.1f} {message}", flush=True)

    address = getattr(args, "ble_address", None)
    if address:
        device = await BleakScanner.find_device_by_address(address, timeout=10)
    else:
        device = await BleakScanner.find_device_by_name(DEVICE, timeout=10)
    if device is None:
        raise RuntimeError(f"{DEVICE} BLE peripheral not found")
    log(f"PC_BLE_FOUND address={device.address}")

    disconnected = asyncio.Event()
    log("PC_BLE_CONNECT_AND_DISCOVER")
    async with BleakClient(
        device, disconnected_callback=lambda _: disconnected.set(),
        pair=False,
    ) as client:
        log("PC_BLE_CONNECTED")
        log("PC_GATT_STATUS_READ")
        expected_phase = PHASE_BLE_ONLY if args.mode == "switch" else PHASE_COEXIST
        deadline = time.monotonic() + 5
        while True:
            status = json.loads(await client.read_gatt_char(STATUS))
            if status["phase"] == expected_phase:
                break
            if args.mode == "switch" and status["phase"] == PHASE_COEXIST:
                raise RuntimeError("This board is running coexist firmware. Use measure.py coexist or flash switch firmware.")
            if args.mode == "coexist" and status["phase"] == PHASE_BLE_ONLY:
                raise RuntimeError("This board is running switch firmware. Use measure.py switch or flash coexist firmware.")
            if time.monotonic() >= deadline:
                raise RuntimeError(f"Expected firmware phase {expected_phase}, got {status['phase']}")
            await asyncio.sleep(POLL_SECONDS)

        boot = status["boot"]
        if boot == previous_boot:
            raise RuntimeError("C6 boot ID is unchanged after reset")
        last_ble = time.monotonic(), status["seq"]
        largest_ble_gap = 0.0
        log(f"PC_BLE_STATUS seq={last_ble[1]}", last_ble[0])
        if args.ble_only:
            emit(json.dumps(status))
            return
        if args.mode == "switch":
            control = client.services.get_characteristic(CONTROL)
            if control is None or "write-without-response" not in control.properties:
                raise RuntimeError("Flash the updated switch firmware before running the handoff test")
        start = time.monotonic()
        if args.mode == "switch":
            log("PC_SWITCH_REQUEST")
            await client.write_gatt_char(CONTROL, b"W", response=True)
            log("PC_SWITCH_ACK")
            log("PC_SWITCH_COMMIT")
            await client.write_gatt_char(CONTROL, b"G", response=False)
            await asyncio.wait_for(disconnected.wait(), timeout=5)
            log("PC_BLE_DISCONNECTED")
            first_wifi = await await_wifi(args, boot, log)
        else:
            wifi_task = asyncio.create_task(await_wifi(args, boot, log))
            try:
                while not wifi_task.done():
                    # Poll one state source while Windows associates and starts DHCP.
                    await asyncio.wait({wifi_task}, timeout=POLL_SECONDS)
                    if wifi_task.done():
                        break
                    status = json.loads(await client.read_gatt_char(STATUS))
                    observed = time.monotonic()
                    if wifi_task.done():
                        # An in-flight BLE read may finish after the first Wi-Fi observation.
                        break
                    largest_ble_gap = max(largest_ble_gap, observed - last_ble[0])
                    last_ble = observed, status["seq"]
                    log(f"PC_BLE_STATUS seq={last_ble[1]}", last_ble[0])
                first_wifi = await wifi_task
            finally:
                if not wifi_task.done():
                    wifi_task.cancel()
                    await asyncio.gather(wifi_task, return_exceptions=True)

        log(f"PC_FIRST_WIFI_STATUS seq={first_wifi[1]}", first_wifi[0])
        gap_ms = (first_wifi[0] - last_ble[0]) * 1000
        ready_ms = (first_wifi[0] - start) * 1000
        skipped = max(0, first_wifi[1] - last_ble[1] - 1)
        longest_ms = max(gap_ms, largest_ble_gap * 1000)
        emit(f"wifi_ready_ms={ready_ms:.1f} app_gap_ms={gap_ms:.1f} "
             f"longest_gap_ms={longest_ms:.1f} skipped_sample_slots={skipped}")
        if args.mode == "coexist" and getattr(args, "release_ble", False):
            log("PC_BLE_RELEASE_REQUEST")
            try:
                await client.write_gatt_char(CONTROL, b"D", response=True)
                await asyncio.wait_for(disconnected.wait(), timeout=5)
            except TimeoutError as error:
                raise RuntimeError("Wi-Fi transfer succeeded, Windows did not confirm BLE disconnect in 5 s") from error
            except (BleakError, OSError) as error:
                raise RuntimeError(f"Wi-Fi transfer succeeded, BLE cleanup failed: {error}") from error
            log("PC_BLE_DISCONNECTED")
        return {
            "boot": boot, "ble_address": device.address,
            "wifi_ready_ms": round(ready_ms, 3), "app_gap_ms": round(gap_ms, 3),
            "longest_gap_ms": round(longest_ms, 3), "skipped_sample_slots": skipped,
        }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("switch", "coexist"))
    parser.add_argument("--profile", default=DEVICE, help="Previously saved Windows Wi-Fi profile")
    parser.add_argument("--interface", help="Windows WLAN interface when there is more than one")
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--ble-only", action="store_true", help="Read one BLE status without requesting the Wi-Fi handoff")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        asyncio.run(measure(args))
    except (TimeoutError, RuntimeError, OSError, BleakError) as error:
        parser.exit(1, f"{type(error).__name__}: {error}\n")


if __name__ == "__main__":
    main()
