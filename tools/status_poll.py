#!/usr/bin/env python3
# =============================================================================
# tools/status_poll.py - Poller for the ESP32 /status endpoint
# =============================================================================
#
# Polls https://<device>:<port>/status periodically and prints every
# metric, grouped by category.
#
# Usage:
#   python tools/status_poll.py
#   python tools/status_poll.py --device <IP>
#   python tools/status_poll.py --device <IP> --interval 2
#   python tools/status_poll.py --once        # print once and exit
#   python tools/status_poll.py --json        # raw output (for pipes / jq)
#
# Prerequisites:
#   - Python 3.8+
#   - No external dependencies (stdlib only)
# =============================================================================

import argparse
import json
import socket
import ssl
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime


# =============================================================================
# Formatting
# =============================================================================

# Field order per category. Each tuple: (key, label, suffix).
CATEGORIES = [
    ("General", [
        ("state",           "State",           ""),
        ("uptime_ms",       "Uptime",          "ms"),
        ("running",         "Partition",       ""),
        ("next",            "Next OTA",        ""),
        ("pending_verify",  "Pending verify",  ""),
    ]),
    ("Wi-Fi", [
        ("wifi_connected", "Connected", ""),
        ("wifi_rssi",      "RSSI",      "dBm"),
    ]),
    ("MQTT", [
        ("mqtt_connected",  "Connected",  ""),
        ("mqtt_published",  "Published",  ""),
        ("mqtt_received",   "Received",   ""),
        ("mqtt_dropped",    "Dropped",    ""),
    ]),
    ("Queues", [
        ("queue_comm_msg",     "comm_msg",     ""),
        ("queue_camera_cmd",   "camera_cmd",   ""),
        ("queue_actuator_cmd", "actuator_cmd", ""),
    ]),
    ("Images", [
        ("images_captured",          "Captured",      ""),
        ("images_sent",              "Sent",          ""),
        ("images_rejected_quality",  "Rej. quality",  ""),
        ("images_rejected_network",  "Rej. network",  ""),
    ]),
    ("Quality", [
        ("avg_brightness", "Avg brightness", ""),
        ("avg_sharpness",  "Avg sharpness",  ""),
    ]),
    ("Result", [
        ("last_result", "Last",         ""),
        ("last_error",  "Last error",   ""),
    ]),
    ("Features", [
        ("hmac_enabled",           "HMAC",            ""),
        ("quality_filter_enabled", "Quality filter",  ""),
    ]),
]


def _format_value(v, suffix: str) -> str:
    """Formats a value for display."""
    if isinstance(v, bool):
        return "yes" if v else "no"
    if v is None:
        return "-"
    if isinstance(v, int):
        s = f"{v}"
    elif isinstance(v, float):
        s = f"{v:.1f}"
    else:
        s = str(v)
    if suffix and s != "-":
        s += f" {suffix}"
    return s


def print_status(data: dict) -> None:
    """Prints the /status JSON formatted by category."""
    ts = datetime.now().strftime("%H:%M:%S")

    print()
    print("=" * 60)
    print(f"  /status  -  {ts}")
    print("=" * 60)

    for category, fields in CATEGORIES:
        header = f"+-- {category} " + "-" * max(0, 55 - len(category))
        print(f"\n{header}")
        for key, label, suffix in fields:
            if key in data:
                val = _format_value(data[key], suffix)
                print(f"| {label:22s} {val}")
        print("+" + "-" * 58)


# =============================================================================
# HTTP client
# =============================================================================

def fetch_status(url: str, timeout: float) -> dict:
    ctx = ssl.create_default_context()
    # The ESP32 uses a self-signed certificate (see certs.h on the firmware
    # side). Accept it without verification - intended for LAN / bench use.
    # Do NOT reuse this in code that talks to arbitrary public servers.
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE

    with urllib.request.urlopen(url, context=ctx, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


# =============================================================================
# CLI
# =============================================================================

def build_argparser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Poller for the ESP32 /status endpoint",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--device", default="10.198.76.23",
                   help="ESP32 IP address")
    p.add_argument("--port", type=int, default=8443,
                   help="HTTPS port of the OTA server")
    p.add_argument("--interval", type=float, default=5.0,
                   help="Seconds between polls")
    p.add_argument("--timeout", type=float, default=5.0,
                   help="HTTP connection timeout (seconds)")
    p.add_argument("--once", action="store_true",
                   help="Run once and exit")
    p.add_argument("--json", action="store_true",
                   help="Print raw JSON instead of formatting")
    p.add_argument("--compact", action="store_true",
                   help="Compact format (one line per poll)")
    return p


def main() -> int:
    args = build_argparser().parse_args()
    url = f"https://{args.device}:{args.port}/status"

    while True:
        ok = True

        try:
            data = fetch_status(url, args.timeout)

            if args.json:
                print(json.dumps(data, ensure_ascii=False))
            elif args.compact:
                ts = datetime.now().strftime("%H:%M:%S")
                print(f"[{ts}] state={data.get('state','?'):10s} "
                      f"sent={data.get('images_sent',0):4d} "
                      f"rej_q={data.get('images_rejected_quality',0):3d} "
                      f"rej_n={data.get('images_rejected_network',0):3d} "
                      f"rssi={data.get('wifi_rssi',-127):4d}dBm "
                      f"bright={data.get('avg_brightness',0):3d} "
                      f"sharp={data.get('avg_sharpness',0):4d}")
            else:
                print_status(data)

        except urllib.error.HTTPError as exc:
            ok = False
            print(f"[{datetime.now():%H:%M:%S}] HTTP {exc.code} {exc.reason}",
                  file=sys.stderr)
        except urllib.error.URLError as exc:
            ok = False
            print(f"[{datetime.now():%H:%M:%S}] Connection error: {exc.reason}",
                  file=sys.stderr)
        except (socket.timeout, TimeoutError):
            ok = False
            print(f"[{datetime.now():%H:%M:%S}] Timeout after "
                  f"{args.timeout}s", file=sys.stderr)
        except KeyboardInterrupt:
            print("\nExiting.")
            return 0
        except Exception as exc:  # noqa: BLE001 - catch-all for robustness in a long-running loop
            ok = False
            print(f"[{datetime.now():%H:%M:%S}] Error: {exc}", file=sys.stderr)

        if args.once:
            return 0 if ok else 1

        try:
            time.sleep(args.interval)
        except KeyboardInterrupt:
            print("\nExiting.")
            return 0


if __name__ == "__main__":
    sys.exit(main())