# /// script
# requires-python = ">=3.11"
# dependencies = ["bleak"]
# ///
"""Run repeated BLE RSSI failover trials with Wi-Fi already connected."""

import argparse
from datetime import datetime
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parent
OUTCOMES = ("rssi", "heartbeat", "disconnect", "no_trigger", "error")
METRICS = ("trigger_to_recovery_ms", "threshold_to_recovery_ms", "app_gap_ms", "handoff_ms")


def summarize(args, records):
    groups = {}
    for outcome in OUTCOMES:
        trials = [row for row in records if row["outcome"] == outcome]
        verified = [row for row in trials if row.get("lossless") is True]
        metrics = {}
        for key in METRICS:
            values = sorted(row[key] for row in verified if row.get(key) is not None)
            if values:
                metrics[key] = {
                    "count": len(values),
                    "median": statistics.median(values),
                    "p95": values[math.ceil(0.95 * len(values)) - 1],
                    "max": values[-1],
                }
        groups[outcome] = {
            "count": len(trials),
            "lossless_verified": len(verified),
            "lossless_trigger_to_recovery_within_200_ms": sum(
                row.get("trigger_to_recovery_ms") is not None and row["trigger_to_recovery_ms"] <= 200
                for row in verified
            ),
            "metrics_ms": metrics,
        }
    return {
        "planned": args.count,
        "attempted": len(records),
        "settings": {
            "rssi_threshold_dbm": args.rssi_dbm,
            "rssi_required_samples": args.rssi_samples,
            "samples_per_trial": args.samples,
            "heartbeat_ms": args.heartbeat_ms,
            "pause_seconds": args.pause,
        },
        "groups": groups,
        "trials": records,
    }


def run_trial(command, directory, number):
    process = subprocess.run([*command, "--output", str(directory)], check=False)
    summary_path = directory / "summary.json"
    if summary_path.is_file():
        result = json.loads(summary_path.read_text(encoding="utf-8"))
    else:
        result = {"error": "Trial exited without a summary", "lossless": False}

    diagnostics = directory / "diagnostics.jsonl"
    if diagnostics.is_file():
        with diagnostics.open(encoding="utf-8") as source:
            events = {row["event"]: row for row in map(json.loads, source)}
    else:
        events = {}
    detected = events.get("fault_detected", {})
    outcome = result.get("trigger") or detected.get("trigger") or result.get("outcome", "error")
    if result.get("detect_ms") is not None and result.get("recovery_ms") is not None:
        result["trigger_to_recovery_ms"] = round(result["recovery_ms"] - result["detect_ms"], 3)
    return {
        **result,
        "trial": number,
        "directory": directory.name,
        "exit_code": process.returncode,
        "outcome": outcome,
        "wifi_standby_rssi_dbm": events.get("wifi_ready", {}).get("wifi_rssi_dbm"),
        "wifi_takeover_rssi_dbm": events.get("first_backup_message", {}).get("wifi_rssi_dbm"),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--count", type=int, default=50)
    parser.add_argument("--rssi-dbm", type=int, default=-75, choices=range(-120, -19), metavar="DBM")
    parser.add_argument("--rssi-samples", type=int, default=5, choices=range(1, 21), metavar="COUNT")
    parser.add_argument("--samples", type=int, default=1500, choices=range(100, 3001), metavar="COUNT")
    parser.add_argument("--heartbeat-ms", type=int, default=500, choices=range(20, 1001), metavar="MS")
    parser.add_argument("--pause", type=float, default=2.0, metavar="SECONDS")
    parser.add_argument("--output", type=Path, help="New directory for the batch and per-trial logs")
    args = parser.parse_args()
    if args.count < 1 or not math.isfinite(args.pause) or args.pause < 0:
        parser.error("--count must be positive and --pause must be finite and non-negative")

    output = (args.output or ROOT / "results" / datetime.now().strftime("rssi-batch-%Y%m%d-%H%M%S")).resolve()
    output.mkdir(parents=True, exist_ok=False)
    summary_path = output / "summary.json"
    print(f"Batch results: {summary_path}", flush=True)
    command = [
        sys.executable, "-u", str(ROOT / "failover.py"), "--fault", "rssi",
        "--rssi-dbm", str(args.rssi_dbm), "--rssi-samples", str(args.rssi_samples),
        "--samples", str(args.samples), "--heartbeat-ms", str(args.heartbeat_ms),
    ]
    records = []
    summary = summarize(args, records)
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    for number in range(1, args.count + 1):
        print(f"\n=== RSSI trial {number}/{args.count} ===", flush=True)
        records.append(run_trial(command, output / f"trial-{number:03d}", number))
        summary = summarize(args, records)
        pending = summary_path.with_suffix(".tmp")
        pending.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        pending.replace(summary_path)
        if number < args.count:
            time.sleep(args.pause)

    for outcome, group in summary["groups"].items():
        print(f"{outcome}: {group['count']} trials, {group['lossless_verified']} verified lossless, "
              f"{group['lossless_trigger_to_recovery_within_200_ms']} lossless and recovered within 200 ms of trigger")
        for name, stats in group["metrics_ms"].items():
            print(f"  {name}: median={stats['median']:g}, P95={stats['p95']:g}, max={stats['max']:g} ms")
    print(f"Batch results: {summary_path}")
    return int(any(row["outcome"] != "no_trigger" and not row.get("lossless") for row in records))


if __name__ == "__main__":
    raise SystemExit(main())
