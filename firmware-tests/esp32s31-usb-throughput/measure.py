"""Measure USB-OTG CDC-ACM throughput between the S31 and Jetson."""

import argparse
import os
import struct
import time

import serial


BLOCK_SIZE = 16 * 1024
MIB = 1024 * 1024
DEFAULT_SECONDS = 30
SAMPLE_MIB = 64
DOWNLOAD_BATCH = 512 * 1024
DOWNLOAD_ATTEMPTS = 3
REQUEST = struct.Struct("<4sI")
RESULT = struct.Struct("<4sII")


def make_pattern():
    pattern = bytearray(BLOCK_SIZE)
    value = 1
    for index in range(len(pattern)):
        value = (value * 1664525 + 1013904223) & 0xFFFFFFFF
        pattern[index] = value >> 24
    return bytes(pattern)


def read_exact(port, size):
    data = port.read(size)
    if len(data) != size:
        raise ValueError(f"USB read timed out after {len(data)} of {size} bytes")
    return data


def write_exact(port, data):
    if port.write(data) != len(data):
        raise ValueError("USB write was incomplete")


def start_transfer(port, command, size):
    write_exact(port, REQUEST.pack(command, size))
    if read_exact(port, 4) != b"OKAY":
        raise ValueError("Test firmware did not accept the command")


def verify_result(result, size):
    marker, device_bytes, device_us = RESULT.unpack(result)
    if marker != b"DONE" or device_bytes != size or not device_us:
        raise ValueError(f"Verification failed: device reported {device_bytes:,} of {size:,} bytes")
    return device_us / 1_000_000


def measure_download(port, size, pattern):
    expected = pattern * (DOWNLOAD_BATCH // BLOCK_SIZE)
    response_size = 4 + DOWNLOAD_BATCH + RESULT.size
    request = REQUEST.pack(b"DN01", DOWNLOAD_BATCH)
    retries = 0
    started = time.perf_counter()
    for offset in range(0, size, DOWNLOAD_BATCH):
        for attempt in range(DOWNLOAD_ATTEMPTS):
            write_exact(port, request)
            # Read the acknowledgement, data and result together. Separate reads leave
            # a gap in which the S31 has already started filling the serial queue.
            response = port.read(response_size)
            if len(response) < 4 + RESULT.size or response[:4] != b"OKAY":
                raise ValueError(f"Invalid USB response at byte {offset:,} ({len(response):,} bytes read)")
            payload = response[4:-RESULT.size]
            result = response[-RESULT.size:]
            if not result.startswith(b"DONE"):
                raise ValueError(f"No end-of-batch response at byte {offset:,} "
                                 f"({len(response):,} of {response_size:,} bytes read)")
            verify_result(result, DOWNLOAD_BATCH)
            if payload == expected:
                break
            if attempt + 1 == DOWNLOAD_ATTEMPTS:
                raise ValueError(f"Download verification failed at byte {offset:,} after "
                                 f"{DOWNLOAD_ATTEMPTS} attempts "
                                 f"({len(response):,} of {response_size:,} bytes read)")
            # An intact DONE record confirms the S31 is ready for a new request.
            retries += 1
    return time.perf_counter() - started, retries


def measure_upload(port, size, pattern):
    start_transfer(port, b"UP01", size)
    for _ in range(size // BLOCK_SIZE):
        write_exact(port, pattern)
    return verify_result(read_exact(port, RESULT.size), size), 0


def measure(port, direction, size, pattern, duration):
    if direction == "download":
        port.timeout = 1
        transfer = measure_download
        label = "S31 -> Jetson"
    else:
        port.timeout = 8
        transfer = measure_upload
        label = "Jetson -> S31"

    total = retries = 0
    slowest = float("inf")
    fastest = 0.0
    started = sample_started = time.perf_counter()
    while True:
        transfer_seconds, batch_retries = transfer(port, size, pattern)
        total += size
        retries += batch_retries
        if not duration:
            seconds = transfer_seconds
            break

        sample_finished = time.perf_counter()
        sample_rate = size / MIB / (sample_finished - sample_started)
        slowest = min(slowest, sample_rate)
        fastest = max(fastest, sample_rate)
        sample_started = sample_finished
        seconds = sample_finished - started
        if seconds >= duration:
            break

    summary = (f"{label}: {total / MIB:.0f} MiB verified in {seconds:.3f} s, "
               f"{total / MIB / seconds:.2f} MiB/s ({total * 8 / seconds / 1e6:.2f} Mb/s)")
    if duration:
        summary += (f", {total // size} samples of {size // MIB} MiB, "
                    f"sample range {slowest:.2f}-{fastest:.2f} MiB/s")
    if retries:
        summary += f", {retries} batch retries"
    print(summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="Jetson USB-OTG CDC serial port, e.g. /dev/ttyACM0")
    test_length = parser.add_mutually_exclusive_group()
    test_length.add_argument("--seconds", type=int, default=DEFAULT_SECONDS,
                             help=f"minimum seconds per direction (default: {DEFAULT_SECONDS})")
    test_length.add_argument("--mib", type=int, choices=range(1, 129), metavar="1-128",
                             help="fixed MiB per direction for a quick test")
    parser.add_argument("--direction", choices=("both", "download", "upload"), default="both")
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be greater than zero")

    pattern = make_pattern()
    sample_size = (args.mib if args.mib is not None else SAMPLE_MIB) * MIB
    duration = args.seconds if args.mib is None else 0
    directions = ("download", "upload") if args.direction == "both" else (args.direction,)
    try:
        with serial.Serial(args.port, timeout=8, write_timeout=8) as port:
            if os.name == "nt":
                # Keep the USB serial driver's receive queue ahead of the device's burst rate.
                port.set_buffer_size(rx_size=MIB, tx_size=4 * BLOCK_SIZE)
            for direction in directions:
                measure(port, direction, sample_size, pattern, duration)
    except (serial.SerialException, ValueError) as error:
        parser.exit(1, f"USB throughput test failed: {error}\n"
                    "Check the test firmware and its USB-OTG port; reset the board before retrying.\n")


if __name__ == "__main__":
    main()
