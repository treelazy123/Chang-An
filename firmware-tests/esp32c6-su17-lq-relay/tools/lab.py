"""ESP32-C6 bench firmware. Match ChangAn role and inventory names, with separate test credentials."""
import argparse
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / ".local"
INVENTORY = ROOT.parent.parent / "changan-mesh-system" / "config" / "nodes.json"
DEFAULT_IDS = {"uav": "uav-001", "micro_uav": "micro-001"}
ALIASES = {"micro": "micro_uav", "relay": "uav"}


def read_inventory(path):
    data = json.loads(path.read_text(encoding="utf-8-sig"))
    if data.get("schema") != 2 or not isinstance(data.get("nodes"), list):
        raise ValueError(f"Expected schema 2 with a nodes list in {path}")
    entries = {node["node_id"]: node for node in data["nodes"]}
    if len(entries) != len(data["nodes"]):
        raise ValueError("Duplicate node_id in inventory")
    return entries


def check_node(role, node_id, entries):
    prefix = "micro" if role == "micro_uav" else "uav"
    if not re.fullmatch(prefix + "-[0-9]{3}", node_id):
        raise ValueError(f"Expected {prefix}-NNN for {role}, got {node_id}")
    if entries is not None:
        node = entries.get(node_id)
        if not node or node["role"] != role or not node.get("enabled", True):
            raise ValueError(f"Missing, disabled or mismatched inventory entry for {role} {node_id}")


def plan(role, node_id, parent_id, entries):
    check_node(role, node_id, entries)
    if role == "uav" and parent_id is not None:
        raise ValueError("--parent-id is only for micro_uav")
    ap_id = node_id if role == "uav" else (parent_id or DEFAULT_IDS["uav"])
    check_node("uav", ap_id, entries)
    if entries is not None and entries[node_id]["root_id"] != entries[ap_id]["root_id"]:
        raise ValueError("Parent and child have different root_id values")
    variant = role if role == "uav" else f"{role}-to-{ap_id}"
    build = ROOT / "build" / "lq_udp" / "nodes" / node_id / variant
    settings = [f"CONFIG_APP_ROLE_{role.upper()}=y", f'CONFIG_APP_NODE_ID="{node_id}"',
                f'CONFIG_APP_AP_NODE_ID="{ap_id}"']
    if role == "micro_uav":
        settings.append(f"CONFIG_APP_NODE_NUMBER={int(node_id[-3:])}")
    return build, settings, f"ChangAn-{ap_id.upper()}"


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--role", choices=DEFAULT_IDS)
    p.add_argument("--node-id")
    p.add_argument("--parent-id", help="UAV SoftAP node_id for micro_uav (default uav-001)")
    p.add_argument("--inventory", type=Path, help="Read-only schema 2 inventory")
    p.add_argument("--dry-run", action="store_true", help="Validate and print without writing or building")
    p.add_argument("--port", "-p")
    p.add_argument("--channel", type=int, choices=range(1, 12), help="UAV AP channel, retained locally")
    p.add_argument("action", nargs="?", default="build", choices=["build", "flash"])
    p.add_argument("legacy_role", nargs="?", help=argparse.SUPPRESS)
    args = p.parse_args(argv)
    role = args.role
    if args.legacy_role:
        if role:
            p.error("Specify a role only once")
        role = ALIASES.get(args.legacy_role, args.legacy_role)
        if role not in DEFAULT_IDS:
            p.error("Use --role uav or --role micro_uav")
    if (args.node_id or args.parent_id) and not role:
        p.error("--node-id and --parent-id require a role")
    if args.action == "flash" and not (role and args.port):
        p.error("flash requires a role and --port COMx")
    if args.channel is not None and role == "micro_uav":
        p.error("Only uav selects the AP channel")

    try:
        inventory = args.inventory or (INVENTORY if INVENTORY.is_file() else None)
        entries = read_inventory(inventory) if inventory else None
        plans = []
        for selected in ([role] if role else DEFAULT_IDS):
            node_id = args.node_id or DEFAULT_IDS[selected]
            build, settings, ssid = plan(selected, node_id, args.parent_id, entries)
            cfg = build / "sdkconfig"
            if cfg.exists():
                lines = cfg.read_text(encoding="utf-8").splitlines()
                if not all(setting in lines for setting in settings):
                    p.error(f"Role or node identity mismatch in {cfg}")
            print(f"{args.action} role={selected} node_id={node_id} ssid={ssid} "
                  f"build={build.relative_to(ROOT).as_posix()}", flush=True)
            plans.append((build, cfg, settings))
    except (ValueError, KeyError, OSError, TypeError) as exc:
        p.error(str(exc))
    if args.dry_run:
        return
    idf = Path(os.environ.get("IDF_PATH", "")) / "tools" / "idf.py"
    if not idf.is_file():
        p.error("Use ESP-IDF 6.1 PowerShell")
    LOCAL.mkdir(exist_ok=True)
    key = LOCAL / "profile.h"
    if not key.exists():
        if (ROOT / "build").exists() and role:
            p.error("Missing paired profile. Restore .local or rebuild both roles")
        with key.open("x", encoding="ascii") as f:
            f.write(f'#define AP_PASSWORD "{secrets.token_hex(12)}"\n')
    channel = LOCAL / "channel.h"
    if not channel.exists() or args.channel is not None:
        channel.write_text(f"#define AP_CHANNEL {args.channel or 6}\n", encoding="ascii")
    env = dict(os.environ, IDF_TARGET="esp32c6", IDF_COMPONENT_MANAGER="0")
    env.pop("SDKCONFIG_DEFAULTS", None)
    for build, cfg, settings in plans:
        build.mkdir(parents=True, exist_ok=True)
        if not cfg.exists():
            cfg.write_text("\n".join(settings) + "\n", encoding="ascii")
        cmd = [sys.executable, str(idf.resolve()), "-B", str(build),
               "-D", "SDKCONFIG=" + cfg.as_posix()]
        if args.action == "flash":
            cmd.extend(["-p", args.port])
        status = subprocess.run(cmd + [args.action], env=env, cwd=ROOT)
        if status.returncode:
            raise SystemExit(status.returncode)


if __name__ == "__main__":
    main()
