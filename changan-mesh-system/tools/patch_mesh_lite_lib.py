"""Relabel the prebuilt ESP32-C61 Mesh-Lite core for the ESP32-S31 toolchain.

The public mesh_lite component ships no ESP32-S31 build and its core is
closed-source. Both chips are RV32 RISC-V and the C61 archive calls only
generic ESP-IDF APIs, but the S31 toolchain uses the ilp32f (single-float)
ABI while the C61 archive is soft-float, which GNU ld refuses to mix.

This rewrites the ELF float-ABI flag and drops the frozen .riscv.attributes
section, so an S31 build can link the same mesh core. Remove this step once
Espressif publishes an official ESP32-S31 Mesh-Lite library.
"""
import argparse
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

EF_RISCV_FLOAT_ABI_SINGLE = 0x2
E_FLAGS_OFFSET = 36


def patch_object(path):
    image = bytearray(path.read_bytes())
    if image[:4] != b'\x7fELF' or image[4] != 1 or image[5] != 1:
        raise ValueError(f'{path}: expected a little-endian 32-bit ELF object')
    flags = struct.unpack_from('<I', image, E_FLAGS_OFFSET)[0]
    struct.pack_into('<I', image, E_FLAGS_OFFSET, flags | EF_RISCV_FLOAT_ABI_SINGLE)
    path.write_bytes(image)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path, required=True, help='Source prebuilt archive')
    parser.add_argument('--output', type=Path, required=True, help='Generated S31 archive')
    parser.add_argument('--ar', required=True, help='Target ar tool')
    parser.add_argument('--objcopy', required=True, help='Target objcopy tool')
    args = parser.parse_args()
    if not args.archive.is_file():
        parser.error(f'Missing source archive: {args.archive}')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as work:
        work = Path(work)
        subprocess.run([args.ar, 'x', str(args.archive.resolve())], cwd=work, check=True)
        objects = sorted(work.glob('*.obj')) + sorted(work.glob('*.o'))
        if not objects:
            parser.error(f'{args.archive}: archive contains no object files')
        for obj in objects:
            patch_object(obj)
            subprocess.run([args.objcopy, '--remove-section=.riscv.attributes', str(obj)], check=True)
        if args.output.exists():
            args.output.unlink()
        subprocess.run([args.ar, 'rc', str(args.output.resolve())] + [p.name for p in objects],
                       cwd=work, check=True)
    print(f'Mesh-Lite: relabelled {args.archive.name} for esp32s31 -> {args.output}', flush=True)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(f'Mesh-Lite S31 library preparation failed: {exc}')
