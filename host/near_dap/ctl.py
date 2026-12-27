# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""CLI utility for Near-DAP discovery, RGB LED customization, signal monitoring, and OTA."""

from __future__ import annotations

import argparse
import pathlib
import sys
import time
from typing import Optional

from .constants import WIFI_DISCOVERY_PORT
from .ota import (
    ControlError,
    SerialAtControlClient,
    WifiControlClient,
    discover_wifi_probes,
    parse_rgb_hex,
    render_rssi_bar,
)


def _print_status(st: dict, led: Optional[dict] = None) -> None:
    mode = st.get("board_mode") or st.get("saved_mode") or "?"
    mac = st.get("local_mac", "?")
    fw = st.get("fw_version") or "?"
    sha = st.get("git_sha") or ""
    ver_str = f"v{fw}/{sha}" if sha else f"v{fw}"
    print(f"Board:  {mac}  mode={mode}  fw={ver_str}  owner={st.get('swd_owner', '?')}")
    print(f"SLE:    state={st.get('link_state', '?')}  peer={st.get('peer_mac', 'NONE')}  {render_rssi_bar(st.get('sle_rssi') or 0)}")
    print(f"Wi-Fi:  state={st.get('wifi_state', '?')}  ip={st.get('wifi_ip') or '0.0.0.0'}  {render_rssi_bar(st.get('wifi_rssi') or 0)}")
    if led is not None:
        print(f"RGB:    profile={led['profile']}  brightness={led['brightness']}%  color={led['rgb']}  effect={led['effect']}")


def _cmd_discover(args: argparse.Namespace) -> int:
    probes = discover_wifi_probes(timeout_s=args.timeout, port=args.wifi_port)
    if not probes:
        print("No Near-DAP Wi-Fi probes responded on LAN.")
        return 1
    for p in probes:
        busy = "BUSY" if p.get("busy") else "FREE"
        print(
            f"{p.get('local_mac', '?')}  {p['ip']}:{p.get('port', 4441)}  "
            f"ch={p.get('channel', '?')}  {busy}  {render_rssi_bar(p.get('rssi') or 0)}"
        )
    return 0


def _cmd_status(args: argparse.Namespace) -> int:
    if args.wifi_host:
        with WifiControlClient(args.wifi_host, args.wifi_port) as cli:
            st = cli.get_status()
            led = cli.led_get()
            ota = cli.ota_info()
        _print_status(st, led)
        print(
            f"OTA:    state={ota['state']}  storage={ota['max_storage']} B  "
            f"ready={'yes' if ota['storage_ready'] else 'no'}"
        )
        return 0
    if args.port:
        with SerialAtControlClient(args.port) as cli:
            st = cli.get_status()
            led = cli.led_get()
            ota = cli.ota_status()
        _print_status(st, led)
        print(f"OTA:    state={ota['state']}  storage={ota['max_storage']} B")
        return 0
    raise ControlError("Specify --wifi-host HOST or --port COMx.")


def _cmd_led(args: argparse.Namespace) -> int:
    def _apply(cli) -> dict:
        if args.led_action == "get":
            return cli.led_get()
        if args.led_action == "peek":
            res = cli.led_peek(args.ms)
            return res if isinstance(res, dict) else {"profile": "PEEK", "brightness": 100, "rgb": "-", "effect": f"{args.ms}ms"}
        if args.led_action == "reset":
            return cli.led_reset(save=args.save)
        if args.led_action == "custom":
            rgb = parse_rgb_hex(args.color)
            return cli.led_set("CUSTOM", brightness=args.brightness, rgb=rgb, effect=args.effect, save=args.save)
        if args.led_action == "stealth":
            return cli.led_set("STEALTH", save=args.save)
        return cli.led_set(args.led_action.upper(), brightness=args.brightness, save=args.save)

    if args.wifi_host:
        with WifiControlClient(args.wifi_host, args.wifi_port) as cli:
            res = _apply(cli)
    elif args.port:
        with SerialAtControlClient(args.port) as cli:
            res = _apply(cli)
    else:
        raise ControlError("Specify --wifi-host HOST or --port COMx.")
    print(f"RGB: profile={res['profile']} brightness={res['brightness']}% color={res['rgb']} effect={res['effect']}")
    return 0


def _cmd_ota(args: argparse.Namespace) -> int:
    if not args.wifi_host:
        raise ControlError("Wi-Fi OTA requires --wifi-host HOST.")
    fw_path = pathlib.Path(args.firmware)
    if not fw_path.is_file():
        raise ControlError(f"Firmware file not found: {fw_path}")
    data = fw_path.read_bytes()
    with WifiControlClient(args.wifi_host, args.wifi_port, timeout_s=8.0) as cli:
        def _progress(sent: int, total: int, pct: int) -> None:
            print(f"\r[OTA] {pct:3d}% ({sent}/{total} bytes)", end="", flush=True)

        result = cli.ota_upload(data, reboot=not args.no_reboot, on_progress=_progress)
    print(f"\n[OTA] OK: {result['size']} bytes, crc32={result['crc32']}, reboot={result['will_reboot']}")
    return 0


def _cmd_identify(args: argparse.Namespace) -> int:
    if args.port:
        with SerialAtControlClient(args.port) as cli:
            cli.identify(args.ms)
        print(f"Identify flash triggered on {args.port} ({args.ms} ms).")
        return 0
    if args.wifi_host:
        with WifiControlClient(args.wifi_host, args.wifi_port) as cli:
            cli.led_peek(args.ms)
        print(f"RSSI peek triggered on {args.wifi_host} ({args.ms} ms).")
        return 0
    raise ControlError("Specify --port COMx or --wifi-host HOST.")


def _cmd_watch(args: argparse.Namespace) -> int:
    if not args.wifi_host and not args.port:
        raise ControlError("Specify --wifi-host HOST or --port COMx.")
    print("Watching Near-DAP telemetry (Ctrl+C to stop)...")
    try:
        while True:
            if args.wifi_host:
                with WifiControlClient(args.wifi_host, args.wifi_port) as cli:
                    st = cli.get_status()
            else:
                with SerialAtControlClient(args.port) as cli:
                    st = cli.get_status()
            mode = st.get("board_mode") or "?"
            sle = render_rssi_bar(st.get("sle_rssi") or 0)
            wifi = render_rssi_bar(st.get("wifi_rssi") or 0)
            print(f"[{time.strftime('%H:%M:%S')}] mode={mode} sle={sle} wifi={wifi} owner={st.get('swd_owner', '?')}")
            time.sleep(max(0.2, args.interval))
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Near-DAP control utility (OTA, RGB LED, discovery, RSSI watch)")
    parser.add_argument("--wifi-host", help="Target Wi-Fi probe IPv4/host")
    parser.add_argument("--wifi-port", type=int, default=WIFI_DISCOVERY_PORT, help="Wi-Fi TCP/UDP port (default: 4441)")
    parser.add_argument("--port", help="Target USB serial port (e.g. COM3)")

    sub = parser.add_subparsers(dest="command", required=True)

    p_disc = sub.add_parser("discover", help="Discover Near-DAP Wi-Fi probes on the LAN")
    p_disc.add_argument("--timeout", type=float, default=1.2, help="Discovery wait seconds")
    p_disc.set_defaults(func=_cmd_discover)

    p_stat = sub.add_parser("status", help="Show board status, RSSI, RGB config, and OTA readiness")
    p_stat.set_defaults(func=_cmd_status)

    p_led = sub.add_parser("led", help="Configure WS2812B RGB status LED")
    p_led.add_argument("led_action", choices=("get", "auto", "rssi", "stealth", "custom", "peek", "reset"))
    p_led.add_argument("--color", default="#00FF88", help="Custom RGB hex (#RRGGBB) for 'custom'")
    p_led.add_argument("--effect", choices=("SOLID", "BREATH", "RAINBOW"), default="SOLID", help="Custom LED effect")
    p_led.add_argument("--brightness", type=int, default=100, help="LED brightness 0..100%%")
    p_led.add_argument("--ms", type=int, default=3000, help="Duration in ms for 'peek'")
    p_led.add_argument("--save", action="store_true", help="Persist RGB settings to NV flash")
    p_led.set_defaults(func=_cmd_led)

    p_ota = sub.add_parser("ota", help="Upload firmware over Wi-Fi TCP OTA")
    p_ota.add_argument("firmware", help="Path to firmware image (.fwpkg / .bin)")
    p_ota.add_argument("--no-reboot", action="store_true", help="Do not automatically reboot after commit")
    p_ota.set_defaults(func=_cmd_ota)

    p_id = sub.add_parser("identify", help="Flash white LED (USB) or peek RSSI (Wi-Fi) to locate a board")
    p_id.add_argument("--ms", type=int, default=3000, help="Duration in ms")
    p_id.set_defaults(func=_cmd_identify)

    p_watch = sub.add_parser("watch", help="Live terminal RSSI & status dashboard")
    p_watch.add_argument("--interval", type=float, default=1.0, help="Poll interval seconds")
    p_watch.set_defaults(func=_cmd_watch)

    return parser


def main(argv: Optional[list[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (ControlError, ValueError, OSError) as exc:
        print(f"[near-dap-ctl] Error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
