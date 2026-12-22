"""Create one local AP profile for both targets; never edit the normal C6 sdkconfig."""
import argparse
import os
from pathlib import Path
import secrets
import subprocess
import sys

HERE = Path(__file__).resolve().parent
LOCAL = HERE / ".local"


def prepare():
    LOCAL.mkdir(exist_ok=True)
    shared = LOCAL / "ap.defaults"
    if not shared.exists():
        if any(LOCAL.glob("sdkconfig.*")):
            raise SystemExit("Missing ap.defaults; restore the local profile before building.")
        with shared.open("x", encoding="ascii") as f:
            f.write(f'CONFIG_SU17_SSID="SU17-S31-{secrets.token_hex(3).upper()}"\n'
                    f'CONFIG_SU17_PASSWORD="{secrets.token_hex(12)}"\n'
                    'CONFIG_SU17_PORT=5600\n')
    settings = shared.read_text(encoding="ascii")
    for chip in ("s31", "c6"):
        config = LOCAL / f"sdkconfig.{chip}"
        if not config.exists():
            # Preseed only our Kconfig options. IDF also reads the project's sdkconfig.defaults.
            with config.open("x", encoding="ascii") as f:
                f.write(settings)
                if chip == "c6":
                    f.write('CONFIG_SU17_RECEIVER="192.168.4.1"\n')
        lines = config.read_text(encoding="utf-8").splitlines()
        if not all(line in lines for line in settings.splitlines() if line):
            raise SystemExit(f"AP settings mismatch in {config}. Check .local before flashing.")
        if chip == "c6" and 'CONFIG_SU17_RECEIVER="192.168.4.1"' not in lines:
            raise SystemExit("C6 destination must be the S31 AP at 192.168.4.1")
    print("Local AP profile ready in s31/.local", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["init", "build", "flash", "menuconfig"])
    parser.add_argument("chip", nargs="?", choices=["s31", "c6"])
    parser.add_argument("-p", "--port", help="USB programming port for the selected board")
    args = parser.parse_args()
    if args.action == "flash" and (not args.chip or not args.port):
        parser.error("flash requires a chip and -p PORT")
    if args.action == "menuconfig" and not args.chip:
        parser.error("menuconfig requires a chip")
    prepare()
    if args.action == "init":
        return
    idf = Path(os.environ.get("IDF_PATH", "")) / "tools" / "idf.py"
    if not idf.is_file():
        parser.error("Run this in ESP-IDF 6.1 PowerShell")
    for chip in ([args.chip] if args.chip else ["s31", "c6"]):
        cwd = HERE if chip == "s31" else HERE.parent
        build = HERE / "build" if chip == "s31" else LOCAL / "air"
        cmd = [sys.executable, str(idf.resolve()), "--preview", "-B", str(build),
               "-D", "SDKCONFIG=" + (LOCAL / f"sdkconfig.{chip}").as_posix()]
        if args.action == "flash":
            cmd.extend(["-p", args.port])
        env = os.environ.copy()
        env["IDF_TARGET"] = "esp32" + chip
        env["IDF_COMPONENT_MANAGER"] = "0"
        env.pop("SDKCONFIG_DEFAULTS", None)
        result = subprocess.run(cmd + [args.action], cwd=cwd, env=env)
        if result.returncode:
            sys.exit(result.returncode)


if __name__ == "__main__":
    main()
