"""Client-side policy for the hardened router mode (branch
``feat/wifi-sta-router-mode-secure``).

The command protocol follows the official v1.0.0 firmware (``AT+WSTA``,
``AT+WSCAN``, ``AT+UDP``, ``AT+WIFI``); the security model adds
``AT+AUTH=<16hex>`` binding a 16-hex session/sync token to the peer's
``(IP, port)`` in STA (router) mode, and a UDP command allowlist enforced by
the device.

These helpers mirror the firmware's non-secret policies on the host:

* redact credentials/tokens before they can reach a repr, log or exception;
* classify the router/sync-server fields the firmware returns;
* keep the UDP whitelist (what a client may send over the authenticated UDP
  channel) in one place for documentation and tests.
"""

from __future__ import annotations

from typing import Any

# The firmware's at_log redaction set: command arguments and response bodies
# of these commands are never logged (and never echoed by this SDK's errors).
SENSITIVE_COMMANDS = frozenset({"WSTA", "WIFI", "AUTH", "UDP"})

# Commands the hardened firmware accepts over the LAN UDP transport once the
# peer is authenticated (AP mode requires no AT+AUTH but keeps the same list).
# Everything else is BLE/USB only and answers "Not allowed over UDP".
UDP_ALLOWED_COMMANDS = frozenset(
    {
        "AUTH",
        "LIST",
        "MARKS",
        "DOWNLOAD",
        "CANCEL",
        "GSTAT",
        "BATT",
        "STORAGE",
        "DEVICE",
        "VERSION",
        "STOP",
        "PAUSE",
        "RESUME",
    }
)

# ``WIFI=off``, ``WSTA=off`` and ``START=rtc`` are the only argument forms
# accepted over UDP for those command names.
UDP_ALLOWED_ARGUMENTS = {
    "WIFI": frozenset({"off", "0"}),
    "WSTA": frozenset({"off", "0"}),
    "START": frozenset({"rtc"}),
}

REDACTED = "<redacted>"
_SENSITIVE_KEYS = frozenset({"token", "password", "psk", "device_tokens"})


def redact_at_command(command: str) -> str:
    """Return ``command`` with arguments of a sensitive AT command masked.

    ``AT+WSTA=<ssid>,<psk>`` becomes ``AT+WSTA=<redacted>`` and
    ``AT+AUTH=<16hex>`` becomes ``AT+AUTH=<redacted>``. Queries (``AT+WSTA?``)
    and commands without a sensitive name are returned unchanged. The result
    is safe for exception messages, logs and reprs.
    """
    if not isinstance(command, str):
        return REDACTED
    if not command[:3].upper() == "AT+":
        return command
    name_end = 3
    while name_end < len(command) and (
        command[name_end].isalnum() or command[name_end] in "_-"
    ):
        name_end += 1
    name = command[3:name_end].upper()
    if name in SENSITIVE_COMMANDS and "=" in command:
        return command[: command.index("=") + 1] + REDACTED
    return command


def redact_mapping(value: Any) -> Any:
    """Return a copy of ``value`` with tokens, passwords and PSKs masked.

    Walks dictionaries, lists and tuples. Keys are matched case-insensitively
    (``token``, ``password``, ``psk``, ``device_tokens``). ``None`` and boolean
    flags such as ``has_token`` are left untouched.
    """
    if isinstance(value, dict):
        result: dict[Any, Any] = {}
        for key, item in value.items():
            lowered = key.lower() if isinstance(key, str) else key
            if lowered in _SENSITIVE_KEYS and item is not None and not isinstance(item, bool):
                result[key] = REDACTED
            else:
                result[key] = redact_mapping(item)
        return result
    if isinstance(value, list):
        return [redact_mapping(item) for item in value]
    if isinstance(value, tuple):
        return tuple(redact_mapping(item) for item in value)
    return value


def router_auth_required(data: dict[str, Any]) -> bool:
    """Whether a router connection needs ``AT+AUTH``.

    Uses the explicit ``auth_required`` field when the firmware sends it
    (``AT+WSTA=<ssid>,<psk>`` and ``AT+WSTA=on``). ``AT+WSTA?`` omits the
    field: a running STA session still requires a token, so infer it from
    ``mode == "sta"`` and ``running`` (default true for connect replies).
    """
    explicit = data.get("auth_required")
    if isinstance(explicit, bool):
        return explicit
    if data.get("mode") != "sta":
        return False
    return bool(data.get("running", True))


def sync_server_configured(host: str | None, port: int) -> bool:
    """True when a sync server target is set (``AT+UDP=off`` yields host "",
    port 0)."""
    return bool(host) and isinstance(port, int) and not isinstance(port, bool) and port > 0


def udp_command_allowed(name: str, args: str | None = None) -> bool:
    """Whether the hardened firmware accepts this command over UDP.

    Mirrors ``at_cmd_udp_allowed()``. ``AUTH`` is accepted only over UDP and
    is handled by the receive layer before the AT handler.
    """
    command = (name or "").upper()
    if command == "AUTH":
        return True
    if command in UDP_ALLOWED_COMMANDS:
        return True
    allowed = UDP_ALLOWED_ARGUMENTS.get(command)
    if allowed is None:
        return False
    value = (args or "").strip().lower()
    if command == "START":
        return value == "rtc"
    return value in allowed