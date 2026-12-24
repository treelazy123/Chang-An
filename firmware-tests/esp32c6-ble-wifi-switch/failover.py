# /// script
# requires-python = ">=3.11"
# dependencies = ["bleak"]
# ///
"""Measure BLE-to-Wi-Fi failure recovery with a warm standby."""

import argparse
import asyncio
from datetime import datetime
import http.client
import json
from pathlib import Path
import struct
import time

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

from measure import CONTROL, DEVICE, STATUS


STREAM = "0c747148-ce2e-4f5b-bd02-3d74c855fa03"
STREAM_SAMPLE = struct.Struct("<IIQbBH")


class NoFailoverTrigger(TimeoutError):
    """Monitoring ended without a switch request."""


def now():
    return time.monotonic_ns()


class Ledger:
    def __init__(self, log, packets):
        self.log = log
        self.packets = packets
        self.run = None
        self.received = {}
        self.contiguous = 0
        self.duplicates = 0
        self.out_of_order = 0
        self.last_ble = None
        self.ble_arrivals = []
        self.use_ble = True

    def event(self, name, timestamp=None, **fields):
        row = {"event": name, "pc_ns": now() if timestamp is None else timestamp, **fields}
        print(json.dumps(row), file=self.log, flush=True)

    def packet(self, channel, observed, payload, **fields):
        row = {"pc_ns": observed, "channel": channel, "payload": payload, **fields}
        print(json.dumps(row), file=self.packets, flush=True)

    def record(self, channel, run, seq, generated_us, observed):
        if self.run is None and channel == "BLE":
            self.run = run
        if run != self.run:
            return
        if channel == "BLE":
            self.ble_arrivals.append((observed, seq))
            if not self.use_ble:
                self.event("inactive_link_message", observed, channel=channel, seq=seq)
                return
            self.last_ble = observed
        previous = self.received.get(seq)
        self.event("message", observed, channel=channel, seq=seq, generated_us=generated_us,
                   duplicate=previous is not None)
        if previous is not None:
            if previous != generated_us:
                raise RuntimeError(f"Sequence {seq} contains conflicting timestamps")
            self.duplicates += 1
            return
        if seq > self.contiguous + 1:
            self.out_of_order += 1
        self.received[seq] = generated_us
        while self.contiguous + 1 in self.received:
            self.contiguous += 1


class RssiTrigger:
    def __init__(self, threshold, required):
        self.threshold = threshold
        self.required = required
        self.previous_id = 0
        self.latest = None
        self.armed = False
        self.low_count = 0
        self.first_low = None
        self.triggered = None

    def sample(self, sample_id, rssi, age_ms, observed):
        if not sample_id or sample_id == self.previous_id:
            return False
        expected = self.previous_id + 1 if self.previous_id < 65535 else 1
        self.previous_id = sample_id
        self.latest = rssi if -127 <= rssi <= 20 and age_ms < 100 else None
        if self.armed and self.triggered is None:
            if sample_id != expected or self.latest is None or self.latest > self.threshold:
                self.low_count = 0
                self.first_low = None
            if self.latest is not None and self.latest <= self.threshold:
                if self.low_count == 0:
                    self.first_low = observed
                self.low_count += 1
                if self.low_count >= self.required:
                    self.triggered = observed
        return True


async def wait_for_enter(prompt):
    import msvcrt

    print(prompt, flush=True)
    while True:
        if msvcrt.kbhit() and msvcrt.getwch() == "\r":
            return now()
        await asyncio.sleep(0.005)


async def adapter(action, instance):
    process = await asyncio.create_subprocess_exec(
        "pnputil", f"/{action}-device", instance, "/class", "Bluetooth",
        stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
    )
    try:
        output, _ = await asyncio.wait_for(process.communicate(), timeout=15)
    except TimeoutError:
        process.kill()
        await process.communicate()
        raise
    if process.returncode:
        raise RuntimeError(f"pnputil {action} failed: {output.decode('oem', errors='replace')}")


async def measure(args, ledger, connection):
    quality = RssiTrigger(args.rssi_dbm, args.rssi_samples)

    def request_sync(method, path):
        connection.request(method, path)
        response = connection.getresponse()
        body = response.read()
        if response.status != 200:
            raise RuntimeError(f"{method} {path}: {response.status} {body.decode(errors='replace')}")
        return json.loads(body), now()

    async def request(method, path, *, attempts=1):
        for attempt in range(1, attempts + 1):
            try:
                return await asyncio.to_thread(request_sync, method, path)
            except (OSError, http.client.HTTPException) as error:
                connection.close()
                detail = f"{type(error).__name__}: {error}"
                if attempt == attempts:
                    raise RuntimeError(f"{method} {path} failed after {attempt} attempt(s): {detail}") from error
                ledger.event("wifi_request_retry", method=method, path=path, attempt=attempt, error=detail)

    def receive(_, data):
        observed = now()
        rssi_fields = {}
        if len(data) == STREAM_SAMPLE.size:
            run, seq, generated_us, rssi, age, sample_id = STREAM_SAMPLE.unpack(data)
            rssi_fields = {"rssi_dbm": rssi, "rssi_age_ms": age, "sample_id": sample_id}
            if ledger.use_ble and ledger.run in (None, run) and quality.sample(sample_id, rssi, age, observed):
                if quality.triggered == observed:
                    ledger.event("rssi_threshold_met", observed, rssi_dbm=quality.latest)
        elif len(data) == 16:
            run, seq, generated_us = struct.unpack("<IIQ", data)
        else:
            ledger.packet("BLE", observed, None, raw_hex=data.hex())
            ledger.event("invalid_ble_sample", observed, length=len(data))
            return
        ledger.packet("BLE", observed,
                      {"run": run, "seq": seq, "generated_us": generated_us, **rssi_fields},
                      raw_hex=data.hex())
        ledger.record("BLE", run, seq, generated_us, observed)

    ledger.event("wifi_preflight")
    try:
        standby, _ = await request("GET", "/failover")
    except OSError as error:
        raise RuntimeError(
            f"Wi-Fi preflight failed ({type(error).__name__}: {error}). "
            f"Connect Windows Wi-Fi to {DEVICE} and verify http://192.168.4.1/status."
        ) from error
    wifi_rssi = standby.get("wifi_rssi_dbm")
    ledger.event("wifi_ready", boot=standby["boot"], wifi_rssi_dbm=wifi_rssi)
    print(f"Wi-Fi standby RSSI: {f'{wifi_rssi} dBm' if wifi_rssi is not None else 'unavailable'}", flush=True)
    if args.fault == "rssi" and standby.get("rssi_period_ms") != 50:
        raise RuntimeError("Flash the updated coexist firmware with RSSI streaming")

    ledger.event("ble_scan")
    device = await BleakScanner.find_device_by_name(DEVICE, timeout=10)
    if device is None:
        raise RuntimeError(f"{DEVICE} not found")

    disconnected = asyncio.Event()
    ledger.event("ble_connect", address=device.address)
    async with BleakClient(device, pair=False, disconnected_callback=lambda _: disconnected.set()) as client:
        ledger.event("ble_gatt_ready")
        status = json.loads(await client.read_gatt_char(STATUS))
        if status["phase"] != 5 or standby["boot"] != status["boot"]:
            raise RuntimeError("The warm Wi-Fi standby must reach the same coexist firmware")
        await client.start_notify(STREAM, receive)
        start_path = "/failover/start" if args.samples == 500 else f"/failover/start?count={args.samples}"
        run_started = now()
        run, _ = await request("POST", start_path)
        if run["boot"] != standby["boot"] or ledger.run not in (None, run["run"]):
            raise RuntimeError("BLE and Wi-Fi report different runs")
        ledger.run = run["run"]
        ledger.event("ready", boot=run["boot"], run=ledger.run, expected=run["count"])

        async with asyncio.timeout(3):
            while ledger.contiguous < 20:
                if disconnected.is_set():
                    raise RuntimeError("BLE disconnected before injection")
                await asyncio.sleep(0.01)

        async def observe_fault():
            heartbeat_ns = int(args.heartbeat_ms * 1_000_000)
            while True:
                if quality.triggered is not None:
                    return quality.triggered, "rssi"
                if disconnected.is_set():
                    return now(), "disconnect"
                if args.fault == "rssi" and now() >= run_started + (run["count"] * 20 - 250) * 1_000_000:
                    raise NoFailoverTrigger("No RSSI threshold or link failure before the end of the test stream")
                if now() - ledger.last_ble >= heartbeat_ns:
                    return now(), "heartbeat"
                await asyncio.sleep(0.005)

        if args.fault == "manual":
            async with asyncio.timeout(min(15, args.samples * 0.02 / 2)):
                injected = await wait_for_enter("Wi-Fi ready. Press Enter to switch to Wi-Fi now.")
            timing_valid = True
        elif args.fault == "rssi":
            if quality.latest is None:
                raise RuntimeError("No valid initial BLE RSSI sample")
            baseline_rssi = quality.latest
            print(f"BLE baseline {baseline_rssi} dBm, threshold {args.rssi_dbm} dBm.", flush=True)
            auto_armed = not args.mark_attenuation or baseline_rssi <= args.rssi_dbm
            if auto_armed:
                injected = now()
                print("Wi-Fi ready. Monitoring consecutive BLE RSSI samples now.", flush=True)
            else:
                async with asyncio.timeout(min(15, args.samples * 0.02 / 2)):
                    injected = await wait_for_enter(
                        "Wi-Fi ready. Press Enter at the start of controlled BLE attenuation."
                    )
            if disconnected.is_set():
                raise RuntimeError("BLE disconnected before attenuation was marked")
            rssi_at_injection = quality.latest
            silence_ms = (injected - ledger.last_ble) / 1_000_000
            timing_valid = (not auto_armed and rssi_at_injection is not None and rssi_at_injection > args.rssi_dbm
                            and silence_ms < args.heartbeat_ms)
            if not timing_valid and not auto_armed:
                print("BLE was already weak or stalled at the start marker. "
                      "Fault-marker timing will be flagged as invalid.", flush=True)
            quality.armed = True
            ledger.event("rssi_armed", injected, baseline_rssi_dbm=baseline_rssi,
                         rssi_at_injection_dbm=rssi_at_injection,
                         pre_injection_ble_silence_ms=round(silence_ms, 3), timing_valid=timing_valid,
                         auto_armed=auto_armed)
        else:
            injected = now()
            timing_valid = True
        ledger.event("fault_injected", injected, fault=args.fault, contiguous=ledger.contiguous,
                     baseline_rssi_dbm=quality.latest)
        injection = None
        if args.fault == "adapter":
            args.adapter_attempted = True
            injection = asyncio.create_task(adapter("disable", args.device_id))
        elif args.fault == "gatt":
            injection = asyncio.create_task(client.write_gatt_char(CONTROL, b"X", response=False))
        detector = None if args.fault == "manual" else asyncio.create_task(observe_fault())

        first = recovered = cutoff = handoff_ms = None
        try:
            async with asyncio.timeout(max(15, run["count"] * 0.02 + 5)):
                detected, reason = (injected, "manual") if detector is None else await detector
                ledger.use_ble = False
                ledger.event("fault_detected", detected, trigger=reason, channel="Wi-Fi")
                if args.fault in ("manual", "rssi"):
                    print(f"Switching to Wi-Fi ({reason}).", flush=True)
                while ledger.contiguous < run["count"]:
                    if injection is not None and injection.done():
                        injection.result()
                    update, received_at = await request("GET", f"/failover?after={ledger.contiguous}", attempts=3)
                    ledger.packet("Wi-Fi", received_at, update)
                    if update["run"] != ledger.run or update["boot"] != run["boot"]:
                        raise RuntimeError("C6 restarted or switched runs during transfer")
                    for seq, generated_us in enumerate(update["times"], update["first"]):
                        ledger.record("Wi-Fi", update["run"], seq, generated_us, received_at)
                    if update["times"] and first is None:
                        first = received_at
                        cutoff = update["generated"]
                        wifi_rssi = update.get("wifi_rssi_dbm")
                        ledger.event("first_backup_message", first, recovery_target=cutoff, wifi_rssi_dbm=wifi_rssi)
                        print(f"Wi-Fi takeover RSSI: {f'{wifi_rssi} dBm' if wifi_rssi is not None else 'unavailable'}",
                              flush=True)
                        last_ble_ns, last_ble_seq = next(
                            (arrival for arrival in reversed(ledger.ble_arrivals) if arrival[0] <= first)
                        )
                        handoff_ms = round((first - last_ble_ns) / 1_000_000, 3)
                        ledger.event("handoff_measured", first, last_ble_ns=last_ble_ns,
                                     last_ble_seq=last_ble_seq, first_wifi_seq=update["first"],
                                     handoff_ms=handoff_ms)
                    if cutoff is not None and recovered is None and ledger.contiguous >= cutoff:
                        recovered = received_at
                        ledger.event("continuous_delivery_recovered", recovered, seq=ledger.contiguous)
                        stopped, stopped_at = await request(
                            "POST", f"/failover/stop-ble?boot={run['boot']}&run={ledger.run}", attempts=3
                        )
                        if stopped.get("ble_stream_stopped") is not True:
                            raise RuntimeError("C6 did not confirm that BLE business notifications stopped")
                        ledger.event("ble_stream_stopped", stopped_at, run=ledger.run)
                    if not update["times"]:
                        await asyncio.sleep(0.01)
        finally:
            if detector is not None and not detector.done():
                detector.cancel()
            await asyncio.gather(*(task for task in (injection, detector) if task is not None),
                                 return_exceptions=True)
        if injection is not None:
            injection.result()

        source = {}
        while len(source) < run["count"]:
            update, _ = await request("GET", f"/failover?after={len(source)}", attempts=3)
            if update["boot"] != run["boot"] or update["run"] != ledger.run or not update["times"]:
                raise RuntimeError("Could not verify the complete source ledger")
            source.update(enumerate(update["times"], update["first"]))
        missing = sorted(source.keys() - ledger.received.keys())
        mismatch = sum(source.get(seq) != timestamp for seq, timestamp in ledger.received.items())
        elapsed = lambda stamp: round((stamp - injected) / 1_000_000, 3) if stamp is not None else None
        lossless = not missing and not mismatch and recovered is not None
        recovery_ms = elapsed(recovered)
        app_gap_ms = round((first - ledger.last_ble) / 1_000_000, 3) if first is not None else None
        return {
            "fault": args.fault, "trigger": reason, "boot": run["boot"], "run": ledger.run,
            "generated": len(source), "received": len(ledger.received), "missing": missing,
            "duplicates": ledger.duplicates, "out_of_order": ledger.out_of_order, "mismatches": mismatch,
            "detect_ms": elapsed(detected), "first_wifi_ms": elapsed(first), "recovery_ms": recovery_ms,
            "handoff_ms": handoff_ms, "app_gap_ms": app_gap_ms,
            "rssi_threshold_dbm": args.rssi_dbm if args.fault == "rssi" else None,
            "rssi_required_samples": args.rssi_samples if args.fault == "rssi" else None,
            "first_low_ms": elapsed(quality.first_low),
            "threshold_to_recovery_ms": round((recovered - quality.triggered) / 1_000_000, 3)
            if recovered is not None and quality.triggered is not None else None,
            "lossless": lossless, "timing_valid": timing_valid,
            "within_400_ms": lossless and handoff_ms is not None and handoff_ms <= 400,
            "within_200_ms": lossless and handoff_ms is not None and handoff_ms <= 200,
        }


def write_timeline(directory):
    diagnostics = directory / "diagnostics.jsonl"
    if not diagnostics.is_file():
        diagnostics = directory / "events.jsonl"
    with diagnostics.open(encoding="utf-8") as source:
        events = [json.loads(line) for line in source if line.strip()]
    summary = json.loads((directory / "summary.json").read_text(encoding="utf-8"))
    marks = {event["event"]: event for event in events}
    fault = marks.get("fault_injected")
    first_backup = marks.get("first_backup_message")
    handoff = marks.get("handoff_measured")
    last_ble = next((event for event in reversed(events)
                     if event["event"] in ("message", "inactive_link_message")
                     and event.get("channel") == "BLE"
                     and (first_backup is None or event["pc_ns"] <= first_backup["pc_ns"])), None)
    handoff_ms = summary.get("handoff_ms")
    if handoff_ms is None and first_backup and last_ble:
        handoff_ms = (first_backup["pc_ns"] - last_ble["pc_ns"]) / 1_000_000
    app_gap_ms = summary.get("app_gap_ms")
    if app_gap_ms is None and first_backup:
        last_delivered_ble = next((event for event in reversed(events)
                                   if event["event"] == "message" and event.get("channel") == "BLE"
                                   and event["pc_ns"] <= first_backup["pc_ns"]), None)
        if last_delivered_ble:
            app_gap_ms = (first_backup["pc_ns"] - last_delivered_ble["pc_ns"]) / 1_000_000
    lines = ["BLE → Wi-Fi 切换时间线", ""]

    if fault:
        zero = fault["pc_ns"]
        manual = fault.get("fault") == "manual"
        if marks.get("rssi_armed", {}).get("auto_armed"):
            start_label = "开始监测 BLE RSSI"
        else:
            start_label = "按回车发起切换" if manual else "标记故障起点"
        rows = [(zero, start_label)]
        if handoff:
            rows.append((handoff["last_ble_ns"], f"最后一条 BLE 消息，序号 {handoff['last_ble_seq']}"))
        elif last_ble:
            rows.append((last_ble["pc_ns"], f"最后一条 BLE 消息，序号 {last_ble['seq']}"))
        last_rssi = next((event for event in reversed(events)
                          if event["event"] == "ble_rssi" and event["pc_ns"] <= zero), None)
        if last_rssi and last_rssi["rssi_dbm"] is not None:
            rows.append((last_rssi["pc_ns"], f"标记前最后一个 RSSI 样本，{last_rssi['rssi_dbm']} dBm"))
        elif diagnostics.name == "diagnostics.jsonl":
            with (directory / "events.jsonl").open(encoding="utf-8") as source:
                for line in source:
                    packet = json.loads(line)
                    payload = packet.get("payload") or {}
                    if (packet["channel"] == "BLE" and packet["pc_ns"] <= zero
                            and payload.get("sample_id") and payload.get("rssi_age_ms", 255) < 100
                            and -127 <= payload.get("rssi_dbm", 127) <= 20):
                        last_rssi = packet
            if last_rssi and "payload" in last_rssi:
                rows.append((last_rssi["pc_ns"],
                             f"标记前最后收到的 RSSI，{last_rssi['payload']['rssi_dbm']} dBm"))
        for event, label in (
            ("rssi_threshold_met", "满足 RSSI 切换条件"),
            ("fault_detected", "启用 Wi-Fi 业务" if manual else "检测到主链路故障，启用 Wi-Fi"),
            ("first_backup_message", "收到首条 Wi-Fi 消息"),
            ("continuous_delivery_recovered", "恢复连续交付"),
            ("ble_stream_stopped", "C6 确认停止 BLE 业务通知"),
        ):
            if event in marks:
                row = marks[event]
                if event == "first_backup_message" and row.get("wifi_rssi_dbm") is not None:
                    label += f"，RSSI {row['wifi_rssi_dbm']} dBm"
                if event == "continuous_delivery_recovered":
                    label += f"，已连续收到序号 {row['seq']}"
                rows.append((row["pc_ns"], label))
        lines.extend(f"{(stamp - zero) / 1_000_000:+.1f} ms  {label}"
                     for stamp, label in sorted(rows, key=lambda row: row[0]))
        lines.append("")
    else:
        lines.extend(["尚未标记故障起点。", ""])

    if summary.get("error"):
        lines.append(f"测试错误  {summary['error']}")
    else:
        triggers = {"manual": "手动按回车", "rssi": "RSSI 达到门槛",
                    "heartbeat": "BLE 心跳超时", "disconnect": "BLE 断开事件"}
        trigger = summary.get("trigger")
        lines.append(f"切换原因  {triggers.get(trigger, trigger)}")
        lines.append(f"消息核对  收到 {summary['received']}/{summary['generated']} 条，缺失 {len(summary['missing'])} 条")
        if handoff_ms is not None:
            lines.append(f"链路切换时延  {handoff_ms:g} ms（最后一条 BLE 报文 → 第一条 Wi-Fi 报文）")
        if app_gap_ms is not None:
            lines.append(f"业务交付空窗  {app_gap_ms:g} ms（最后一条被业务接收的 BLE 报文 → 第一条 Wi-Fi 报文）")
        if summary.get("timing_valid") is False:
            if marks.get("rssi_armed", {}).get("auto_armed"):
                lines.append("故障标记计时  未标记衰减起点")
            else:
                lines.append("故障标记计时  起点条件异常")
        elif summary.get("recovery_ms") is not None:
            start = "按回车" if trigger == "manual" else "故障标记"
            lines.append(f"{start}到恢复连续交付  {summary['recovery_ms']:g} ms")
    if summary.get("restore_error"):
        lines.append(f"适配器恢复错误  {summary['restore_error']}")
    path = directory / "timeline.txt"
    path.write_text("\n".join(lines) + "\n", encoding="utf-8-sig")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--fault", choices=("gatt", "adapter", "manual", "rssi"))
    action.add_argument("--read-results", type=Path, help="Create a readable timeline for an existing result directory")
    parser.add_argument("--device-id", help="PnP instance ID of the dedicated Windows BLE adapter")
    parser.add_argument("--heartbeat-ms", type=int, default=500)
    parser.add_argument("--rssi-dbm", type=int, default=-75, help="RSSI switch threshold in dBm")
    parser.add_argument("--rssi-samples", type=int, default=3, help="Consecutive low RSSI samples")
    parser.add_argument("--mark-attenuation", action="store_true",
                        help="With --fault rssi, wait for Enter to mark the start of controlled attenuation")
    parser.add_argument("--samples", type=int,
                        help="20 ms messages per run (default: 1500 for manual and RSSI, 500 otherwise)")
    parser.add_argument("--output", type=Path, default=Path(__file__).parent / "results" /
                        datetime.now().strftime("failover-%Y%m%d-%H%M%S"))
    args = parser.parse_args()
    if args.read_results is not None:
        print(write_timeline(args.read_results))
        return 0
    if (args.fault == "adapter") != bool(args.device_id):
        parser.error("--device-id is required only for --fault adapter")
    if args.mark_attenuation and args.fault != "rssi":
        parser.error("--mark-attenuation requires --fault rssi")
    if not 20 <= args.heartbeat_ms <= 1000:
        parser.error("--heartbeat-ms must be between 20 and 1000")
    if not -120 <= args.rssi_dbm <= -20 or not 1 <= args.rssi_samples <= 20:
        parser.error("--rssi-dbm must be between -120 and -20; --rssi-samples between 1 and 20")
    if args.samples is None:
        args.samples = 1500 if args.fault in ("manual", "rssi") else 500
    if not 100 <= args.samples <= 3000:
        parser.error("--samples must be between 100 and 3000")
    args.output.mkdir(parents=True, exist_ok=False)
    result = {}
    connection = http.client.HTTPConnection("192.168.4.1", timeout=1)
    with (
        (args.output / "events.jsonl").open("w", encoding="utf-8") as packets,
        (args.output / "diagnostics.jsonl").open("w", encoding="utf-8") as log,
    ):
        ledger = Ledger(log, packets)
        try:
            result = asyncio.run(measure(args, ledger, connection))
        except (BleakError, OSError, RuntimeError, ValueError, http.client.HTTPException) as error:
            result = {"fault": args.fault, "lossless": False, "error": f"{type(error).__name__}: {error}"}
            if isinstance(error, NoFailoverTrigger):
                result["outcome"] = "no_trigger"
            if args.fault == "rssi":
                result.update(rssi_threshold_dbm=args.rssi_dbm, rssi_required_samples=args.rssi_samples)
            ledger.event("failed", **result)
        finally:
            connection.close()
            if args.fault == "adapter" and getattr(args, "adapter_attempted", False):
                try:
                    asyncio.run(adapter("enable", args.device_id))
                except (OSError, RuntimeError) as error:
                    result["restore_error"] = str(error)
    (args.output / "summary.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    timeline = write_timeline(args.output)
    print(json.dumps(result, indent=2))
    print(f"Results: {args.output}\nTimeline: {timeline}")
    return 0 if result["lossless"] and not result.get("restore_error") else 1


if __name__ == "__main__":
    raise SystemExit(main())
