# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Unit tests for Near-DAP OTA upgrade, RGB LED control, discovery, and CLI."""

from __future__ import annotations

import json
import socket
import struct
import sys
import threading
import time
import unittest
import urllib.error
import urllib.request
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
sys.path.insert(0, str(ROOT / "tools"))

from near_dap.constants import (  # noqa: E402
    LED_SUBCMD_GET,
    LED_SUBCMD_PEEK,
    LED_SUBCMD_PROGRESS,
    LED_SUBCMD_RESET,
    LED_SUBCMD_SET,
    OTA_MAX_CHUNK,
    OTA_STATUS_CRC_ERR,
    OTA_STATUS_OFFSET_ERR,
    OTA_STATUS_OK,
    OTA_SUBCMD_ABORT,
    OTA_SUBCMD_BEGIN,
    OTA_SUBCMD_CHUNK,
    OTA_SUBCMD_COMMIT,
    OTA_SUBCMD_INFO,
    TCP_LED_REQ_TYPE,
    TCP_LED_RSP_TYPE,
    TCP_OTA_REQ_TYPE,
    TCP_OTA_RSP_TYPE,
    TCP_SIGNATURE,
    TCP_STATUS_REQ_TYPE,
    TCP_STATUS_RSP_TYPE,
)
from near_dap.ctl import build_parser  # noqa: E402
from near_dap.ota import (  # noqa: E402
    ControlError,
    WifiControlClient,
    parse_rgb_hex,
    render_rssi_bar,
    validate_ota_image,
)
import serve_web_flasher  # noqa: E402


def _recv_exact(conn: socket.socket, n: int) -> bytes:
    out = bytearray()
    while len(out) < n:
        chunk = conn.recv(n - len(out))
        if not chunk:
            raise ConnectionError("closed")
        out.extend(chunk)
    return bytes(out)


class _MockProbeServer:
    def __init__(self, max_storage: int = 8192, inject_offset_err_once: bool = False) -> None:
        self.max_storage = max_storage
        self.inject_offset_err_once = inject_offset_err_once
        self.led = [0, 100, 0x00, 0x18, 0x10, 0]
        self.ota_buf = bytearray()
        self.ota_total = 0
        self.ota_expected_crc = 0
        self.ota_state = 0
        self.committed_bytes = b""
        self.last_progress: tuple[int, int] | None = None
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.stop_event.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(timeout=2.0)

    def _send(self, conn: socket.socket, rsp_type: int, payload: bytes) -> None:
        conn.sendall(struct.pack("<IHBB", TCP_SIGNATURE, len(payload), rsp_type, 0) + payload)

    def _serve(self) -> None:
        self.sock.settimeout(0.2)
        while not self.stop_event.is_set():
            try:
                conn, _addr = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                conn.settimeout(2.0)
                while not self.stop_event.is_set():
                    try:
                        hdr = _recv_exact(conn, 8)
                    except (ConnectionError, OSError):
                        break
                    sig, length, req_type, _res = struct.unpack("<IHBB", hdr)
                    assert sig == TCP_SIGNATURE
                    payload = _recv_exact(conn, length) if length else b""
                    if req_type == TCP_STATUS_REQ_TYPE:
                        st = bytearray(58)
                        st[0] = 4
                        st[1] = 0xC7
                        struct.pack_into("<H", st, 2, 1024)
                        struct.pack_into("<I", st, 4, 2000000)
                        st[8] = 3  # WIFI
                        st[43] = 3  # READY
                        st[44] = (-58) & 0xFF
                        st[54:58] = socket.inet_aton("127.0.0.1")
                        self._send(conn, TCP_STATUS_RSP_TYPE, bytes(st))
                    elif req_type == TCP_LED_REQ_TYPE:
                        sub = payload[0]
                        if sub == LED_SUBCMD_SET:
                            self.led = list(payload[1:7])
                        elif sub == LED_SUBCMD_RESET:
                            self.led = [0, 100, 0x00, 0x18, 0x10, 0]
                        elif sub == LED_SUBCMD_PROGRESS:
                            self.last_progress = (payload[1], payload[2])
                        elif sub == LED_SUBCMD_PEEK:
                            pass
                        elif sub != LED_SUBCMD_GET:
                            self._send(conn, TCP_LED_RSP_TYPE, bytes([sub, 1] + self.led))
                            continue
                        self._send(conn, TCP_LED_RSP_TYPE, bytes([sub, 0] + self.led))
                    elif req_type == TCP_OTA_REQ_TYPE:
                        sub = payload[0]
                        if sub == OTA_SUBCMD_INFO:
                            rsp = struct.pack(
                                "<BBBBHIIIIBBBB",
                                sub,
                                OTA_STATUS_OK,
                                1,
                                self.ota_state,
                                OTA_MAX_CHUNK,
                                self.max_storage,
                                self.ota_total,
                                len(self.ota_buf),
                                zlib.crc32(self.ota_buf) & 0xFFFFFFFF,
                                0,
                                4,
                                0,
                                1,
                            )
                            self._send(conn, TCP_OTA_RSP_TYPE, rsp)
                        elif sub == OTA_SUBCMD_BEGIN:
                            self.ota_total, self.ota_expected_crc, _flags = struct.unpack_from("<IIB", payload, 1)
                            self.ota_buf = bytearray()
                            self.ota_state = 1
                            rsp = struct.pack("<BBHIBB", sub, OTA_STATUS_OK, OTA_MAX_CHUNK, self.max_storage, 0, 1)
                            self._send(conn, TCP_OTA_RSP_TYPE, rsp)
                        elif sub == OTA_SUBCMD_CHUNK:
                            off = struct.unpack_from("<I", payload, 1)[0]
                            data = payload[5:]
                            if self.inject_offset_err_once and off > 0:
                                self.inject_offset_err_once = False
                                pct = len(self.ota_buf) * 100 // self.ota_total
                                self._send(conn, TCP_OTA_RSP_TYPE, struct.pack("<BBIBB", sub, OTA_STATUS_OFFSET_ERR, len(self.ota_buf), pct, 1))
                                continue
                            if off != len(self.ota_buf):
                                self._send(conn, TCP_OTA_RSP_TYPE, struct.pack("<BBIBB", sub, OTA_STATUS_OFFSET_ERR, len(self.ota_buf), 0, 1))
                                continue
                            self.ota_buf.extend(data)
                            pct = len(self.ota_buf) * 100 // self.ota_total
                            self._send(conn, TCP_OTA_RSP_TYPE, struct.pack("<BBIBB", sub, OTA_STATUS_OK, len(self.ota_buf), pct, 1))
                        elif sub == OTA_SUBCMD_COMMIT:
                            calc = zlib.crc32(self.ota_buf) & 0xFFFFFFFF
                            if calc != self.ota_expected_crc:
                                self.ota_state = 0
                                self._send(conn, TCP_OTA_RSP_TYPE, struct.pack("<BBIBB", sub, OTA_STATUS_CRC_ERR, calc, 0, 0))
                            else:
                                self.committed_bytes = bytes(self.ota_buf)
                                self.ota_state = 2
                                self._send(conn, TCP_OTA_RSP_TYPE, struct.pack("<BBIBB", sub, OTA_STATUS_OK, calc, 2, payload[1]))
                        elif sub == OTA_SUBCMD_ABORT:
                            self.ota_buf = bytearray()
                            self.ota_state = 0
                            self._send(conn, TCP_OTA_RSP_TYPE, bytes([sub, OTA_STATUS_OK, 0, 0]))


class OtaAndLedTests(unittest.TestCase):
    def test_helpers(self) -> None:
        self.assertEqual(parse_rgb_hex("#00ff88"), (0x00, 0xFF, 0x88))
        self.assertEqual(parse_rgb_hex("112233"), (0x11, 0x22, 0x33))
        with self.assertRaises(ValueError):
            parse_rgb_hex("xyz")
        self.assertIn("EXCELLENT", render_rssi_bar(-52))
        self.assertIn("GOOD", render_rssi_bar(-68))
        self.assertIn("FAIR", render_rssi_bar(-79))
        self.assertIn("WEAK", render_rssi_bar(-90))
        self.assertIn("n/a", render_rssi_bar(0))

        meta = validate_ota_image(b"\xDF\xAD\xBE\xEF\x00\x00\x02\x00\x00\x00\x00\x00abcd", max_size=64)
        self.assertEqual(meta["kind"], "fwpkg")
        self.assertEqual(meta["partitions"], 2)
        with self.assertRaises(ValueError):
            validate_ota_image(b"", max_size=64)
        with self.assertRaises(ValueError):
            validate_ota_image(b"x" * 100, max_size=64)

    def test_wifi_client_status_led_and_ota_roundtrip(self) -> None:
        srv = _MockProbeServer(max_storage=8192, inject_offset_err_once=True)
        try:
            with WifiControlClient("127.0.0.1", srv.port) as cli:
                st = cli.get_status()
                self.assertEqual(st["board_mode"], "WIFI")
                self.assertEqual(st["wifi_rssi"], -58)

                led = cli.led_set("CUSTOM", brightness=75, rgb=(0xAA, 0xBB, 0xCC), effect="RAINBOW", save=True)
                self.assertEqual(led["profile"], "CUSTOM")
                self.assertEqual(led["brightness"], 75)
                self.assertEqual(led["rgb"], "#AABBCC")
                self.assertEqual(led["effect"], "RAINBOW")
                self.assertEqual(cli.led_get()["rgb"], "#AABBCC")
                cli.led_progress(True, 42)
                self.assertEqual(srv.last_progress, (1, 42))
                cli.led_peek(1500)
                self.assertEqual(cli.led_reset(save=True)["profile"], "AUTO")

                fw = bytes((i * 19 + 7) & 0xFF for i in range(2500))
                progress_events: list[int] = []
                res = cli.ota_upload(fw, reboot=True, on_progress=lambda _s, _t, p: progress_events.append(p))
                self.assertEqual(res["size"], len(fw))
                self.assertTrue(res["will_reboot"])
                self.assertEqual(srv.committed_bytes, fw)
                self.assertEqual(progress_events[-1], 100)
        finally:
            srv.close()

    def test_cli_parser_help(self) -> None:
        parser = build_parser()
        args = parser.parse_args(["--wifi-host", "192.168.1.5", "led", "custom", "--color", "#FF8800", "--effect", "BREATH", "--brightness", "60", "--save"])
        self.assertEqual(args.led_action, "custom")
        self.assertEqual(args.brightness, 60)
        self.assertTrue(args.save)

    def test_web_flasher_wifi_api_auth_and_roundtrip(self) -> None:
        probe = _MockProbeServer(max_storage=8192)
        httpd = serve_web_flasher.FlasherServer(0, ["COM9"])
        t = threading.Thread(target=httpd.serve_forever, daemon=True)
        t.start()
        try:
            # Missing key rejected.
            req = urllib.request.Request(
                f"{httpd.origin}/api/wifi/status",
                data=json.dumps({"host": "127.0.0.1", "port": probe.port}).encode(),
                headers={"Origin": httpd.origin, "Content-Type": "application/json"},
                method="POST",
            )
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                urllib.request.urlopen(req, timeout=3)
            self.assertEqual(ctx.exception.code, 403)

            # Authenticated LED set works.
            req_led = urllib.request.Request(
                f"{httpd.origin}/api/wifi/led",
                data=json.dumps({
                    "host": "127.0.0.1",
                    "port": probe.port,
                    "action": "set",
                    "profile": "RSSI",
                    "brightness": 80,
                }).encode(),
                headers={
                    "Origin": httpd.origin,
                    "X-Near-DAP-Key": httpd.key,
                    "Content-Type": "application/json",
                },
                method="POST",
            )
            with urllib.request.urlopen(req_led, timeout=3) as resp:
                body = json.loads(resp.read().decode())
            self.assertEqual(body["led"]["profile"], "RSSI")
            self.assertEqual(body["led"]["brightness"], 80)

            # Authenticated Wi-Fi OTA completes cleanly.
            fw = b"NEAR-DAP-OTA-TEST" * 100
            req_ota = urllib.request.Request(
                f"{httpd.origin}/api/wifi/ota/start",
                data=fw,
                headers={
                    "Origin": httpd.origin,
                    "X-Near-DAP-Key": httpd.key,
                    "X-Near-DAP-Host": "127.0.0.1",
                    "X-Near-DAP-Port": str(probe.port),
                    "X-Near-DAP-Reboot": "0",
                },
                method="POST",
            )
            with urllib.request.urlopen(req_ota, timeout=3) as resp:
                self.assertEqual(resp.status, 200)
            for _ in range(40):
                p_req = urllib.request.Request(
                    f"{httpd.origin}/api/wifi/ota/progress",
                    headers={"X-Near-DAP-Key": httpd.key},
                )
                with urllib.request.urlopen(p_req, timeout=3) as resp:
                    st = json.loads(resp.read().decode())
                if st["state"] in ("done", "error"):
                    break
                time.sleep(0.05)
            self.assertEqual(st["state"], "done")
            self.assertEqual(probe.committed_bytes, fw)
        finally:
            httpd.shutdown()
            httpd.server_close()
            t.join(timeout=2.0)
            probe.close()


if __name__ == "__main__":
    unittest.main()
