# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Wi-Fi TCP / AT control client for Near-DAP OTA upgrades, RGB LED control, and discovery."""

from __future__ import annotations

import os
import socket
import struct
import time
import zlib
from typing import Callable, Optional, Tuple

from .constants import (
    LED_EFFECT_NAMES,
    LED_EFFECT_VALUES,
    LED_PROFILE_NAMES,
    LED_PROFILE_VALUES,
    LED_SUBCMD_GET,
    LED_SUBCMD_PEEK,
    LED_SUBCMD_PROGRESS,
    LED_SUBCMD_RESET,
    LED_SUBCMD_SET,
    OTA_MAX_CHUNK,
    OTA_STATE_NAMES,
    OTA_STATUS_NAMES,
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
    WIFI_DISCOVERY_PORT,
    WIFI_DISCOVERY_REQUEST,
)
from .protocol import parse_at_stat_line, parse_bin_status, parse_wifi_discovery_reply

_FWPKG_MAGIC = 0xEFBEADDF


class ControlError(RuntimeError):
    """Raised when a board control, LED, or OTA operation fails."""


def parse_rgb_hex(text: str) -> Tuple[int, int, int]:
    """Parse '#RRGGBB' or 'RRGGBB' into an (r, g, b) tuple."""
    cleaned = text.strip().lstrip("#").upper()
    if len(cleaned) != 6 or any(ch not in "0123456789ABCDEF" for ch in cleaned):
        raise ValueError(f"Invalid RGB color '{text}': expected RRGGBB or #RRGGBB.")
    return (int(cleaned[0:2], 16), int(cleaned[2:4], 16), int(cleaned[4:6], 16))


def render_rssi_bar(rssi_dbm: int, width: int = 10) -> str:
    """Render a compact ASCII RSSI signal meter with quality label."""
    if rssi_dbm >= 0 or rssi_dbm <= -120:
        return f"[{'-' * width}] n/a"
    if rssi_dbm >= -60:
        quality = "EXCELLENT"
    elif rssi_dbm >= -74:
        quality = "GOOD"
    elif rssi_dbm >= -84:
        quality = "FAIR"
    else:
        quality = "WEAK"
    # Map [-95, -45] dBm -> [0, width] bars.
    clamped = max(-95, min(-45, rssi_dbm))
    filled = round((clamped + 95) * width / 50)
    return f"[{'#' * filled}{'.' * (width - filled)}] {rssi_dbm} dBm ({quality})"


def validate_ota_image(data: bytes, max_size: int = 0) -> dict:
    """Validate an OTA firmware payload and compute its IEEE 802.3 CRC-32."""
    if not data:
        raise ValueError("OTA image is empty.")
    if max_size > 0 and len(data) > max_size:
        raise ValueError(f"OTA image too large: {len(data)} bytes > max {max_size} bytes.")
    crc32 = zlib.crc32(data) & 0xFFFFFFFF
    is_fwpkg = len(data) >= 12 and struct.unpack_from("<I", data, 0)[0] == _FWPKG_MAGIC
    kind = "fwpkg" if is_fwpkg else "raw_bin"
    partitions = struct.unpack_from("<H", data, 6)[0] if is_fwpkg else 1
    return {
        "size": len(data),
        "crc32": crc32,
        "kind": kind,
        "partitions": partitions,
    }


def _parse_led_rsp(payload: bytes) -> dict:
    if len(payload) < 8:
        raise ControlError(f"Short LED control reply: {len(payload)} bytes")
    subcmd, status, profile, brightness, r, g, b, effect = struct.unpack_from("<BBBBBBBB", payload, 0)
    if status != 0:
        raise ControlError(f"LED command 0x{subcmd:02X} rejected (status={status})")
    return {
        "profile": LED_PROFILE_NAMES.get(profile, str(profile)),
        "profile_code": profile,
        "brightness": brightness,
        "rgb": f"#{r:02X}{g:02X}{b:02X}",
        "r": r,
        "g": g,
        "b": b,
        "effect": LED_EFFECT_NAMES.get(effect, str(effect)),
        "effect_code": effect,
    }


def _recv_exact(sock: socket.socket, count: int) -> bytes:
    buf = bytearray()
    while len(buf) < count:
        chunk = sock.recv(count - len(buf))
        if not chunk:
            raise ConnectionError("Peer closed TCP control connection.")
        buf.extend(chunk)
    return bytes(buf)


def discover_wifi_probes(timeout_s: float = 1.2, port: int = WIFI_DISCOVERY_PORT) -> list[dict]:
    """Broadcast NEARDAP?1 on the LAN and return unique discovered Wi-Fi probes."""
    found: dict[str, dict] = {}
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(0.2)
        sock.sendto(WIFI_DISCOVERY_REQUEST, ("255.255.255.255", port))
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                data, addr = sock.recvfrom(256)
            except socket.timeout:
                continue
            except OSError:
                break
            entry = parse_wifi_discovery_reply(data)
            if entry is not None:
                entry.setdefault("source_ip", addr[0])
                key = entry.get("local_mac") or entry["ip"]
                found[key] = entry
    finally:
        sock.close()
    return sorted(found.values(), key=lambda item: (item.get("busy", False), -(item.get("rssi") or -127)))


class WifiControlClient:
    """Direct TCP :4441 client for Near-DAP status, RGB LED control, and wireless OTA."""

    def __init__(self, host: str, port: int = WIFI_DISCOVERY_PORT, timeout_s: float = 4.0) -> None:
        self.host = host
        self.port = port
        self.timeout_s = timeout_s
        self._sock: Optional[socket.socket] = None

    def connect(self) -> None:
        if self._sock is not None:
            return
        sock = socket.create_connection((self.host, self.port), timeout=self.timeout_s)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(self.timeout_s)
        self._sock = sock

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            finally:
                self._sock = None

    def __enter__(self) -> WifiControlClient:
        self.connect()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def _exchange(self, req_type: int, expected_rsp_type: int, payload: bytes = b"") -> bytes:
        if self._sock is None:
            self.connect()
        assert self._sock is not None
        header = struct.pack("<IHBB", TCP_SIGNATURE, len(payload), req_type & 0xFF, 0)
        self._sock.sendall(header + payload)
        rsp_hdr = _recv_exact(self._sock, 8)
        sig, rsp_len, rsp_type, _reserved = struct.unpack("<IHBB", rsp_hdr)
        if sig != TCP_SIGNATURE:
            raise ControlError(f"Bad TCP signature: 0x{sig:08X}")
        rsp_payload = _recv_exact(self._sock, rsp_len) if rsp_len else b""
        if rsp_type != expected_rsp_type:
            raise ControlError(f"Unexpected TCP reply type {rsp_type} (expected {expected_rsp_type})")
        return rsp_payload

    def get_status(self) -> dict:
        payload = self._exchange(TCP_STATUS_REQ_TYPE, TCP_STATUS_RSP_TYPE, b"")
        return parse_bin_status(payload)

    def led_get(self) -> dict:
        payload = self._exchange(TCP_LED_REQ_TYPE, TCP_LED_RSP_TYPE, bytes([LED_SUBCMD_GET]))
        return _parse_led_rsp(payload)

    def led_set(
        self,
        profile: str | int,
        brightness: int = 100,
        rgb: Tuple[int, int, int] = (0, 24, 16),
        effect: str | int = "SOLID",
        save: bool = False,
    ) -> dict:
        prof_code = LED_PROFILE_VALUES[profile.upper()] if isinstance(profile, str) else int(profile)
        eff_code = LED_EFFECT_VALUES[effect.upper()] if isinstance(effect, str) else int(effect)
        if not (0 <= brightness <= 100):
            raise ValueError("Brightness must be 0..100.")
        r, g, b = rgb
        req = struct.pack(
            "<BBBBBBBB",
            LED_SUBCMD_SET,
            prof_code,
            brightness,
            r & 0xFF,
            g & 0xFF,
            b & 0xFF,
            eff_code,
            1 if save else 0,
        )
        return _parse_led_rsp(self._exchange(TCP_LED_REQ_TYPE, TCP_LED_RSP_TYPE, req))

    def led_peek(self, duration_ms: int = 3000) -> dict:
        clamped = max(0, min(10000, int(duration_ms)))
        req = struct.pack("<BH", LED_SUBCMD_PEEK, clamped)
        return _parse_led_rsp(self._exchange(TCP_LED_REQ_TYPE, TCP_LED_RSP_TYPE, req))

    def led_progress(self, active: bool | int, pct: int = 0) -> dict:
        code = 2 if active == 2 else (1 if active else 0)
        clamped = max(0, min(100, int(pct)))
        req = struct.pack("<BBB", LED_SUBCMD_PROGRESS, code, clamped)
        return _parse_led_rsp(self._exchange(TCP_LED_REQ_TYPE, TCP_LED_RSP_TYPE, req))

    def led_reset(self, save: bool = False) -> dict:
        req = bytes([LED_SUBCMD_RESET, 1 if save else 0])
        return _parse_led_rsp(self._exchange(TCP_LED_REQ_TYPE, TCP_LED_RSP_TYPE, req))

    def ota_info(self) -> dict:
        payload = self._exchange(TCP_OTA_REQ_TYPE, TCP_OTA_RSP_TYPE, bytes([OTA_SUBCMD_INFO]))
        if len(payload) < 26 or payload[0] != OTA_SUBCMD_INFO:
            raise ControlError(f"Invalid OTA_INFO reply ({len(payload)} bytes)")
        (
            _subcmd,
            status,
            proto_ver,
            state,
            max_chunk,
            max_storage,
            total_size,
            received_size,
            running_crc32,
            fw_maj,
            fw_min,
            fw_pat,
            flags,
        ) = struct.unpack_from("<BBBBHIIIIBBBB", payload, 0)
        return {
            "status": status,
            "status_name": OTA_STATUS_NAMES.get(status, str(status)),
            "proto_ver": proto_ver,
            "state": OTA_STATE_NAMES.get(state, str(state)),
            "state_code": state,
            "max_chunk": max_chunk or OTA_MAX_CHUNK,
            "max_storage": max_storage,
            "total_size": total_size,
            "received_size": received_size,
            "running_crc32": running_crc32,
            "fw_version": f"{fw_maj}.{fw_min}.{fw_pat}",
            "storage_ready": bool(flags & 0x01),
        }

    def ota_abort(self) -> dict:
        payload = self._exchange(TCP_OTA_REQ_TYPE, TCP_OTA_RSP_TYPE, bytes([OTA_SUBCMD_ABORT]))
        if len(payload) < 4:
            raise ControlError("Short OTA_ABORT reply")
        return {
            "status": payload[1],
            "status_name": OTA_STATUS_NAMES.get(payload[1], str(payload[1])),
            "state": OTA_STATE_NAMES.get(payload[2], str(payload[2])),
        }

    def ota_upload(
        self,
        data: bytes,
        *,
        reboot: bool = True,
        retries: int = 3,
        on_progress: Optional[Callable[[int, int, int], None]] = None,
        abort_flag: Optional[Callable[[], bool]] = None,
    ) -> dict:
        """Upload firmware bytes via the Near-DAP OTA state machine with CRC-32 verification."""
        info = self.ota_info()
        if not info["storage_ready"] or info["max_storage"] <= 0:
            raise ControlError(
                "Target firmware does not have WS63 UPG storage enabled (use USB/Web Flasher for initial install)."
            )
        meta = validate_ota_image(data, max_size=info["max_storage"])
        total = meta["size"]
        expected_crc = meta["crc32"]
        chunk_cap = min(OTA_MAX_CHUNK, info["max_chunk"])

        begin_req = struct.pack("<BIIB", OTA_SUBCMD_BEGIN, total, expected_crc, 0)
        begin_rsp = self._exchange(TCP_OTA_REQ_TYPE, TCP_OTA_RSP_TYPE, begin_req)
        if len(begin_rsp) < 10 or begin_rsp[1] != OTA_STATUS_OK:
            code = begin_rsp[1] if len(begin_rsp) >= 2 else -1
            raise ControlError(f"OTA_BEGIN failed: {OTA_STATUS_NAMES.get(code, code)}")

        offset = 0
        while offset < total:
            if abort_flag is not None and abort_flag():
                self.ota_abort()
                raise ControlError("OTA upload aborted by user.")
            end = min(total, offset + chunk_cap)
            chunk = data[offset:end]
            chunk_req = struct.pack("<BI", OTA_SUBCMD_CHUNK, offset) + chunk
            last_err = None
            for _attempt in range(max(1, retries)):
                rsp = self._exchange(TCP_OTA_REQ_TYPE, TCP_OTA_RSP_TYPE, chunk_req)
                if len(rsp) < 8:
                    last_err = "short OTA_CHUNK reply"
                    continue
                status, next_off, pct, _state = struct.unpack_from("<BIBB", rsp, 1)
                if status == OTA_STATUS_OK:
                    offset = next_off
                    last_err = None
                    if on_progress is not None:
                        on_progress(offset, total, pct)
                    break
                if status == OTA_STATUS_OFFSET_ERR and next_off == end:
                    offset = next_off
                    last_err = None
                    if on_progress is not None:
                        on_progress(offset, total, pct)
                    break
                last_err = OTA_STATUS_NAMES.get(status, str(status))
                if status != OTA_STATUS_OFFSET_ERR:
                    break
            if last_err is not None:
                try:
                    self.ota_abort()
                except Exception:
                    pass
                raise ControlError(f"OTA_CHUNK failed at offset {offset}: {last_err}")

        commit_req = struct.pack("<BB", OTA_SUBCMD_COMMIT, 1 if reboot else 0)
        commit_rsp = self._exchange(TCP_OTA_REQ_TYPE, TCP_OTA_RSP_TYPE, commit_req)
        if len(commit_rsp) < 8:
            raise ControlError("Short OTA_COMMIT reply")
        status, computed_crc, state, will_reboot = struct.unpack_from("<BIBB", commit_rsp, 1)
        if status != OTA_STATUS_OK:
            raise ControlError(f"OTA_COMMIT failed: {OTA_STATUS_NAMES.get(status, status)} (crc=0x{computed_crc:08X})")
        return {
            "size": total,
            "crc32": f"0x{computed_crc:08X}",
            "state": OTA_STATE_NAMES.get(state, str(state)),
            "will_reboot": bool(will_reboot),
            "kind": meta["kind"],
        }


class SerialAtControlClient:
    """115200 AT control client for RGB LED, status, identify, and mode commands over USB serial."""

    def __init__(self, port: str, baudrate: int = 115200, timeout_s: float = 1.5) -> None:
        if os.name != "nt":
            raise ControlError("Direct serial AT control currently requires Windows.")
        from .serial_win32 import Win32SerialPort

        self.port_name = port
        self._port = Win32SerialPort(port, baudrate)
        self.timeout_s = timeout_s

    def close(self) -> None:
        self._port.close()

    def __enter__(self) -> SerialAtControlClient:
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def _command(self, line: str, prefix: str = "") -> list[str]:
        self._port.read_some(4096)
        self._port.write(f"{line}\r\n".encode("ascii"))
        deadline = time.monotonic() + self.timeout_s
        buf = bytearray()
        lines: list[str] = []
        while time.monotonic() < deadline:
            chunk = self._port.read_some(1024)
            if chunk:
                buf.extend(chunk)
                while b"\n" in buf:
                    raw, _, rest = buf.partition(b"\n")
                    buf = bytearray(rest)
                    text = raw.decode("utf-8", errors="ignore").strip()
                    if not text:
                        continue
                    if text == "ERROR":
                        raise ControlError(f"Board rejected {line}")
                    if text == "OK":
                        return lines
                    if not prefix or text.startswith(prefix):
                        lines.append(text)
            else:
                time.sleep(0.01)
        raise ControlError(f"Timed out waiting for reply to {line}")

    def get_status(self) -> dict:
        lines = self._command("AT+E5STAT?", "+E5STAT:")
        if not lines:
            raise ControlError("No +E5STAT response received")
        parsed = parse_at_stat_line(lines[0])
        if parsed is None:
            raise ControlError(f"Malformed +E5STAT line: {lines[0]}")
        return parsed

    def led_get(self) -> dict:
        lines = self._command("AT+E5LED?", "+E5LED:")
        if not lines:
            raise ControlError("No +E5LED response received")
        parts = lines[0][len("+E5LED:") :].split(",")
        if len(parts) != 4:
            raise ControlError(f"Malformed +E5LED line: {lines[0]}")
        r, g, b = parse_rgb_hex(parts[2])
        return {
            "profile": parts[0],
            "brightness": int(parts[1]),
            "rgb": f"#{r:02X}{g:02X}{b:02X}",
            "r": r,
            "g": g,
            "b": b,
            "effect": parts[3],
        }

    def led_set(
        self,
        profile: str,
        brightness: int = 100,
        rgb: Tuple[int, int, int] = (0, 24, 16),
        effect: str = "SOLID",
        save: bool = False,
    ) -> dict:
        prof = profile.upper()
        if prof == "OFF":
            prof = "STEALTH"
        if prof == "CUSTOM":
            r, g, b = rgb
            cmd = f"AT+E5LED=CUSTOM,{r:02X}{g:02X}{b:02X},{effect.upper()},{int(brightness)}"
        elif prof == "STEALTH":
            cmd = "AT+E5LED=STEALTH"
        else:
            cmd = f"AT+E5LED={prof},{int(brightness)}"
        if save:
            cmd += ",SAVE"
        lines = self._command(cmd, "+E5LED:")
        if not lines:
            return self.led_get()
        parts = lines[0][len("+E5LED:") :].split(",")
        r, g, b = parse_rgb_hex(parts[2])
        return {
            "profile": parts[0],
            "brightness": int(parts[1]),
            "rgb": f"#{r:02X}{g:02X}{b:02X}",
            "r": r,
            "g": g,
            "b": b,
            "effect": parts[3],
        }

    def led_peek(self, duration_ms: int = 3000) -> None:
        self._command(f"AT+E5LED=PEEK,{max(0, min(10000, int(duration_ms)))}")

    def led_reset(self, save: bool = False) -> dict:
        self._command("AT+E5LED=RESET,SAVE" if save else "AT+E5LED=RESET", "+E5LED:")
        return self.led_get()

    def identify(self, duration_ms: int = 3000) -> None:
        self._command(f"AT+E5ID={max(0, min(10000, int(duration_ms)))}")

    def ota_status(self) -> dict:
        lines = self._command("AT+E5OTA?", "+E5OTA:")
        if not lines:
            raise ControlError("No +E5OTA response received")
        parts = lines[0][len("+E5OTA:") :].split(",")
        if len(parts) != 4:
            raise ControlError(f"Malformed +E5OTA line: {lines[0]}")
        return {
            "state": parts[0],
            "max_storage": int(parts[1]),
            "received_size": int(parts[2]),
            "total_size": int(parts[3]),
        }
