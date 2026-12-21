"""Hardened router-mode security contract: AT+AUTH handshake, tokens, redaction.

The tokens in this file are synthetic test placeholders (16 hex characters)
and are never real credentials. All sockets are fake asyncio datagram
endpoints: these tests make no device or network calls.
"""

from __future__ import annotations

import asyncio
import json
from pathlib import Path
import struct
from typing import Any

import pytest
import pytest_asyncio

from clip import (
    ClipClient,
    ClipError,
    ConnectionError,
    RouterConnection,
    SyncServer,
    UdpAuthError,
    UdpTransport,
    WifiAccessPoint,
)
from clip.policy import (
    redact_at_command,
    redact_mapping,
    router_auth_required,
    sync_server_configured,
    udp_command_allowed,
)
from clip.tools.common import to_json
from clip.tools.sync import build_parser as build_sync_parser, run as run_sync
from clip.tools.sync_server import build_parser as build_sync_server_parser, run as run_sync_server
from clip.transports.udp import DEFAULT_PORT
from clip.validation import auth_token, wifi_password

from conftest import FakeTransport

from clip import sync_server as sync_server_module

TOKEN = "0123456789abcdef"
TOKEN2 = "1111111111111111"
TOKEN3 = "2222222222222222"


class FakeDatagramTransport:
    def __init__(self) -> None:
        self.sent: list[bytes] = []
        self.closed = False
        self._closing = False

    def sendto(self, data: bytes, _addr: Any = None) -> None:
        self.sent.append(bytes(data))

    def close(self) -> None:
        self.closed = True
        self._closing = True

    def is_closing(self) -> bool:
        return self._closing

    def get_extra_info(self, _name: str) -> Any:
        return None


class FakeLoopHarness:
    """Patch ``create_datagram_endpoint`` on the running loop."""

    def __init__(self) -> None:
        self.transports: list[FakeDatagramTransport] = []
        self.protocols: list[Any] = []

    async def create(self, factory: Any, **_kwargs: Any) -> tuple[FakeDatagramTransport, Any]:
        protocol = factory()
        transport = FakeDatagramTransport()
        protocol.connection_made(transport)
        self.transports.append(transport)
        self.protocols.append(protocol)
        return transport, protocol

    @property
    def sent(self) -> list[bytes]:
        return self.transports[-1].sent if self.transports else []

    @property
    def protocol(self) -> Any:
        assert self.protocols
        return self.protocols[-1]

    def respond(self, payload: dict[str, Any]) -> None:
        raw = json.dumps(payload).encode("utf-8")
        frame = struct.pack("<BH", 0x20, len(raw)) + raw
        self.protocol.datagram_received(frame, ("192.168.1.23", 8089))


async def wait_until(predicate: Any, timeout: float = 1.0) -> None:
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout
    while not predicate():
        if loop.time() >= deadline:
            raise AssertionError("condition was not met before timeout")
        await asyncio.sleep(0.005)


@pytest_asyncio.fixture
async def fake_loop(monkeypatch: pytest.MonkeyPatch):
    loop = asyncio.get_running_loop()
    harness = FakeLoopHarness()
    monkeypatch.setattr(loop, "create_datagram_endpoint", harness.create)
    yield harness


@pytest.mark.asyncio
async def test_udp_auth_handshake_succeeds_with_token(fake_loop: FakeLoopHarness) -> None:
    transport = UdpTransport("192.168.1.23", 8089, token=TOKEN)
    task = asyncio.create_task(transport.connect())
    await wait_until(lambda: any(item.startswith(b"AT+AUTH=") for item in fake_loop.sent))
    assert fake_loop.sent[0] == f"AT+AUTH={TOKEN}".encode()
    fake_loop.respond({"ok": True, "data": {"auth": "bound"}})
    await task
    assert transport.is_connected
    assert transport.has_token is True
    # A heartbeat follows the authenticated connect (as in AP mode).
    assert any(item[:1] == b"\x30" for item in fake_loop.sent)
    await transport.disconnect()


@pytest.mark.asyncio
async def test_udp_auth_retries_until_the_bound_same_source_reply(
    monkeypatch: pytest.MonkeyPatch, fake_loop: FakeLoopHarness
) -> None:
    monkeypatch.setattr(UdpTransport, "AUTH_ATTEMPT_TIMEOUT_S", 0.03)
    monkeypatch.setattr(UdpTransport, "AUTH_TOTAL_TIMEOUT_S", 1.0)
    transport = UdpTransport("192.168.1.23", 8089, token=TOKEN)
    task = asyncio.create_task(transport.connect())
    await wait_until(lambda: sum(1 for item in fake_loop.sent if item.startswith(b"AT+AUTH=")) >= 2)
    fake_loop.respond({"ok": True, "data": {"auth": "bound"}})
    await task
    auths = [item for item in fake_loop.sent if item.startswith(b"AT+AUTH=")]
    assert len(auths) >= 2
    assert all(item == f"AT+AUTH={TOKEN}".encode() for item in auths)
    assert transport.is_connected
    await transport.disconnect()


@pytest.mark.asyncio
async def test_udp_auth_wrong_or_missing_token_times_out_without_leaking_it(
    monkeypatch: pytest.MonkeyPatch, fake_loop: FakeLoopHarness
) -> None:
    monkeypatch.setattr(UdpTransport, "AUTH_ATTEMPT_TIMEOUT_S", 0.02)
    monkeypatch.setattr(UdpTransport, "AUTH_TOTAL_TIMEOUT_S", 0.09)
    transport = UdpTransport("192.168.1.23", 8089, token=TOKEN)
    with pytest.raises(UdpAuthError) as caught:
        await transport.connect()
    message = str(caught.value)
    assert "AT+AUTH" in message
    assert TOKEN not in message
    assert transport.is_connected is False
    assert fake_loop.transports[-1].closed is True
    assert sum(1 for item in fake_loop.sent if item.startswith(b"AT+AUTH=")) >= 2


@pytest.mark.asyncio
async def test_udp_auth_device_rejection_is_clear_and_redacted(fake_loop: FakeLoopHarness) -> None:
    transport = UdpTransport("192.168.1.23", 8089, token=TOKEN)
    task = asyncio.create_task(transport.connect())
    await wait_until(lambda: any(item.startswith(b"AT+AUTH=") for item in fake_loop.sent))
    fake_loop.respond({"ok": False, "msg": "Not allowed"})
    with pytest.raises(UdpAuthError, match="rejected: Not allowed") as caught:
        await task
    assert TOKEN not in str(caught.value)
    assert transport.is_connected is False


@pytest.mark.asyncio
async def test_access_point_mode_needs_no_auth(fake_loop: FakeLoopHarness) -> None:
    transport = UdpTransport()
    await transport.connect()
    assert transport.is_connected
    assert transport.has_token is False
    assert not any(item.startswith(b"AT+AUTH=") for item in fake_loop.sent)
    assert fake_loop.sent[0][0] == 0x30  # heartbeat only, official behaviour

    task = asyncio.create_task(transport.send_command("AT+GSTAT", timeout=0.5))
    await wait_until(lambda: fake_loop.sent[-1] == b"AT+GSTAT")
    fake_loop.respond({"ok": True, "data": {"state": "IDLE"}})
    assert await task == {"ok": True, "data": {"state": "IDLE"}}
    await transport.disconnect()


@pytest.mark.asyncio
async def test_timeout_message_redacts_sensitive_commands(fake_loop: FakeLoopHarness) -> None:
    transport = UdpTransport()
    await transport.connect()
    with pytest.raises(ClipError) as caught:
        await transport.send_command("AT+WSTA=Office,secret123", timeout=0.01)
    message = str(caught.value)
    assert "AT+WSTA=<redacted>" in message
    assert "Office" not in message and "secret123" not in message
    await transport.disconnect()


@pytest.mark.asyncio
async def test_connect_router_udp_carries_ip_port_and_token(fake_loop: FakeLoopHarness) -> None:
    router = RouterConnection(
        running=True,
        ssid="Office",
        host="192.168.1.23",
        port=8089,
        token=TOKEN,
        auth_required=True,
    )
    task = asyncio.create_task(ClipClient.connect_router_udp(router))
    await wait_until(lambda: any(item.startswith(b"AT+AUTH=") for item in fake_loop.sent))
    assert fake_loop.sent[0] == f"AT+AUTH={TOKEN}".encode()
    fake_loop.respond({"ok": True, "data": {"auth": "bound"}})
    client = await task
    assert isinstance(client, ClipClient)
    assert client.is_connected
    await client.disconnect()


@pytest.mark.asyncio
async def test_connect_router_udp_refuses_missing_token_and_address(fake_loop: FakeLoopHarness) -> None:
    no_token = RouterConnection(
        running=True, ssid="Office", host="192.168.1.23", port=8089,
        token=None, auth_required=True,
    )
    with pytest.raises(UdpAuthError, match="requires a session token"):
        await ClipClient.connect_router_udp(no_token)
    assert fake_loop.transports == []

    no_address = RouterConnection(running=False, ssid="Office", host=None, port=None)
    with pytest.raises(ConnectionError, match="no IP address"):
        await ClipClient.connect_router_udp(no_address)
    assert fake_loop.transports == []


@pytest.mark.asyncio
async def test_connect_router_udp_ap_result_needs_no_auth(fake_loop: FakeLoopHarness) -> None:
    ap = RouterConnection(running=True, ssid="ClipAP_1234", host="192.168.4.1", port=8089)
    client = await ClipClient.connect_router_udp(ap)
    assert client.is_connected
    assert not any(item.startswith(b"AT+AUTH=") for item in fake_loop.sent)
    await client.disconnect()


def test_router_connection_parses_auth_fields_and_redacts_token() -> None:
    joined = RouterConnection.from_response(
        {
            "ok": True,
            "data": {
                "mode": "sta", "ssid": "Office", "ip": "192.168.1.23", "port": 8089,
                "auth_required": True, "token": TOKEN,
            },
        }
    )
    assert joined.running is True
    assert joined.auth_required is True
    assert joined.token == TOKEN
    assert TOKEN not in repr(joined)
    assert TOKEN not in str(joined)
    assert "<redacted>" in repr(joined)

    queried = RouterConnection.from_response(
        {"ok": True, "data": {"running": True, "mode": "sta", "ssid": "Office",
                              "ip": "10.0.0.9", "port": 8089, "configured": True,
                              "auth_bound": False}}
    )
    assert queried.auth_required is True
    assert queried.token is None

    off = RouterConnection.from_response(
        {"ok": True, "data": {"running": False, "mode": "ap", "ssid": "Office"}}
    )
    assert off.auth_required is False


def test_sync_server_parses_one_time_token_and_query_has_token() -> None:
    issued = SyncServer.from_response(
        {"ok": True, "data": {"host": "192.168.199.10", "port": 8089, "auto": False,
                              "window_s": 90, "token": TOKEN}}
    )
    assert issued.token == TOKEN and issued.has_token is True
    assert TOKEN not in repr(issued)
    assert "<redacted>" in repr(issued)

    queried = SyncServer.from_response(
        {"ok": True, "data": {"host": "192.168.199.10", "port": 8089, "auto": True,
                              "window_s": 90, "has_token": True}}
    )
    assert queried.token is None and queried.has_token is True

    cleared = SyncServer.from_response(
        {"ok": True, "data": {"host": "", "port": 0, "auto": False,
                              "window_s": 90, "has_token": False}}
    )
    assert cleared.host is None and cleared.port == 0 and cleared.auto is False
    assert cleared.has_token is False
    assert sync_server_configured(cleared.host, cleared.port) is False
    assert sync_server_configured(queried.host, queried.port) is True


def test_wifi_access_point_repr_redacts_password() -> None:
    ap = WifiAccessPoint(
        running=True, ssid="ClipAP_1234", password="aB3xK9mQ",
        host="192.168.4.1", port=8089, connected=True,
    )
    assert "aB3xK9mQ" not in repr(ap)
    assert "aB3xK9mQ" not in str(ap)
    assert "<redacted>" in repr(ap)


def test_udp_transport_and_sync_server_repr_redact_tokens() -> None:
    transport = UdpTransport("192.168.1.23", 8089, token=TOKEN)
    assert TOKEN not in repr(transport)
    assert "<redacted>" not in repr(transport)  # not even the value appears
    assert "has_token=True" in repr(transport)

    server = sync_server_module.LanSyncServer(
        "/tmp/unused", token=TOKEN, device_tokens={"dev1": TOKEN2}
    )
    text = repr(server)
    assert TOKEN not in text and TOKEN2 not in text
    assert "LanSyncServer" in text


def test_redaction_helpers() -> None:
    assert redact_at_command("AT+WSTA=Office,secret123") == "AT+WSTA=<redacted>"
    assert redact_at_command("AT+AUTH=0123456789abcdef") == "AT+AUTH=<redacted>"
    assert redact_at_command("AT+UDP=192.168.1.2,8089") == "AT+UDP=<redacted>"
    assert redact_at_command("AT+WIFI=on") == "AT+WIFI=<redacted>"
    assert redact_at_command("AT+WSTA?") == "AT+WSTA?"
    assert redact_at_command("AT+GSTAT") == "AT+GSTAT"
    assert redact_at_command("AT+LIST=20260716022113") == "AT+LIST=20260716022113"

    masked = redact_mapping(
        {
            "token": TOKEN,
            "has_token": True,
            "nested": {"password": "aB3xK9mQ", "psk": "secret123", "ssid": "Office"},
            "device_tokens": {"dev1": TOKEN2},
            "list": [{"token": TOKEN3}],
        }
    )
    assert masked["token"] == "<redacted>"
    assert masked["has_token"] is True
    assert masked["nested"] == {"password": "<redacted>", "psk": "<redacted>", "ssid": "Office"}
    assert masked["device_tokens"] == "<redacted>"
    assert masked["list"] == [{"token": "<redacted>"}]


def test_cli_json_serialization_masks_credentials() -> None:
    rendered = to_json(
        {
            "access_point": WifiAccessPoint(running=True, ssid="ClipAP_1", password="aB3xK9mQ"),
            "sync": SyncServer(host="192.168.1.2", port=8089, auto=False, window_seconds=90, token=TOKEN),
            "router": RouterConnection(running=True, ssid="Office", host="192.168.1.23",
                                       port=8089, token=TOKEN2, auth_required=True),
        }
    )
    assert "aB3xK9mQ" not in rendered
    assert TOKEN not in rendered
    assert TOKEN2 not in rendered
    assert "<redacted>" in rendered


def test_router_auth_required_helper() -> None:
    assert router_auth_required({"mode": "sta", "auth_required": True}) is True
    assert router_auth_required({"mode": "sta", "auth_required": False}) is False
    assert router_auth_required({"running": True, "mode": "sta"}) is True
    assert router_auth_required({"running": False, "mode": "sta"}) is False
    assert router_auth_required({"running": True, "mode": "ap"}) is False


def test_udp_command_allowlist_mirrors_firmware() -> None:
    for name in ("LIST", "MARKS", "DOWNLOAD", "CANCEL", "GSTAT", "BATT",
                 "STORAGE", "DEVICE", "VERSION", "STOP", "PAUSE", "RESUME", "AUTH"):
        assert udp_command_allowed(name) is True, name
    assert udp_command_allowed("WSTA", "off") is True
    assert udp_command_allowed("WSTA", "on") is False
    assert udp_command_allowed("WSTA", "clear") is False
    assert udp_command_allowed("WIFI", "off") is True
    assert udp_command_allowed("WIFI", "on") is False
    assert udp_command_allowed("WIFI", "?") is False
    assert udp_command_allowed("START", "rtc") is True
    assert udp_command_allowed("START", "normal") is False
    for blocked in ("DELETE", "PURGE", "GC", "FORMAT", "PAIR", "FACTORY",
                    "WSCAN", "UDP", "DFU", "REBOOT", "LOG", "USB", "SN"):
        assert udp_command_allowed(blocked) is False, blocked


@pytest.mark.asyncio
async def test_join_router_rejects_64_hex_psk_before_sending() -> None:
    transport = FakeTransport([])
    async with ClipClient(transport) as client:
        with pytest.raises(ValueError, match="64-hex PSK"):
            await client.join_router("Office", "a1" * 32)
    assert transport.commands == []


@pytest.mark.asyncio
async def test_join_router_keeps_official_signature_and_returns_security_fields() -> None:
    transport = FakeTransport(
        [
            {
                "ok": True,
                "data": {
                    "mode": "sta", "ssid": "Office", "ip": "192.168.1.23",
                    "port": 8089, "auth_required": True, "token": TOKEN,
                },
            }
        ]
    )
    async with ClipClient(transport) as client:
        router = await client.join_router("Office", "secret123")
    assert transport.commands == ["AT+WSTA=Office,secret123"]
    assert router.running is True and router.host == "192.168.1.23" and router.port == 8089
    assert router.auth_required is True and router.token == TOKEN


@pytest.mark.asyncio
async def test_set_sync_server_returns_one_time_token_and_query_does_not() -> None:
    transport = FakeTransport(
        [
            {"ok": True, "data": {"host": "192.168.199.10", "port": 8089, "auto": False,
                                   "window_s": 90, "token": TOKEN}},
            {"ok": True, "data": {"host": "192.168.199.10", "port": 8089, "auto": False,
                                   "window_s": 90, "has_token": True}},
        ]
    )
    async with ClipClient(transport) as client:
        named = await client.set_sync_server("192.168.199.10")
        queried = await client.sync_server()
    assert transport.commands == ["AT+UDP=192.168.199.10,8089", "AT+UDP?"]
    assert named.token == TOKEN and named.has_token is True
    assert queried.token is None and queried.has_token is True


def test_password_validation_matches_firmware_rules() -> None:
    assert wifi_password("") == ""
    assert wifi_password("secret123") == "secret123"
    assert wifi_password("secret,with,commas") == "secret,with,commas"
    assert wifi_password("x" * 63) == "x" * 63
    for bad in ("short", "x" * 65, "secret123\n", "秘密密码12345", 'pass"word', "pass\\word"):
        with pytest.raises(ValueError):
            wifi_password(bad)
    with pytest.raises(ValueError, match="64-hex PSK"):
        wifi_password("0123456789abcdef" * 4)
    with pytest.raises(ValueError):
        wifi_password("z" * 64)


def test_auth_token_validation_does_not_echo_value() -> None:
    assert auth_token(TOKEN) == TOKEN
    for bad in ("", "1234", "z" * 16, "0123456789abcdef0", 123):
        with pytest.raises(ValueError) as caught:
            auth_token(bad)
        if isinstance(bad, str) and bad:
            assert bad not in str(caught.value)


@pytest.mark.asyncio
async def test_firmware_errors_map_to_command_error_and_redact_the_command() -> None:
    transport = FakeTransport(
        [
            {"ok": False, "msg": "64-hex PSK not supported, use 8-63 chars"},
            {"ok": False, "msg": "Invalid SSID characters"},
        ]
    )
    async with ClipClient(transport) as client:
        with pytest.raises(Exception) as caught:
            await client.request("AT+WSTA=Office," + "a" * 64)
        assert str(caught.value) == "64-hex PSK not supported, use 8-63 chars"
        assert caught.value.command == "AT+WSTA=<redacted>"  # type: ignore[attr-defined]
        assert "a" * 64 not in caught.value.command  # type: ignore[attr-defined]
        with pytest.raises(Exception) as caught_ssid:
            await client.request("AT+WSTA=Bad\"SSID,secret123")
        assert "Invalid SSID characters" in str(caught_ssid.value)
        assert caught_ssid.value.command == "AT+WSTA=<redacted>"  # type: ignore[attr-defined]
    # The SDK's own validation refuses the same inputs before sending.
    with pytest.raises(ValueError):
        from clip.validation import wifi_ssid
        wifi_ssid("Bad,SSID")


@pytest.mark.asyncio
async def test_pair_and_factory_reset_replies_are_pending_only() -> None:
    transport = FakeTransport(
        [
            {"ok": True, "data": {"rebooting": True, "sd_erase": "pending"}},
            {"ok": True, "msg": "Factory reset accepted, rebooting...",
             "data": {"rebooting": True, "pending": True, "sd_erased": "pending"}},
        ]
    )
    async with ClipClient(transport) as client:
        pair_result = await client.reset_pairing(confirm=True)
        factory_result = await client.factory_reset(confirm=True)
    assert pair_result is None and factory_result is None
    assert transport.commands == ["AT+PAIR=reset", "AT+FACTORY=confirm"]


@pytest.mark.asyncio
async def test_sync_server_refuses_delete_over_default_udp(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="delete_after"):
        sync_server_module.LanSyncServer(tmp_path, delete_after=True)
    server = sync_server_module.LanSyncServer(tmp_path)
    assert server.delete_after is False


@pytest.mark.asyncio
async def test_sync_server_rejects_malformed_token_without_echo(tmp_path: Path) -> None:
    with pytest.raises(ValueError) as caught:
        sync_server_module.LanSyncServer(tmp_path, token="not-a-token")
    assert "not-a-token" not in str(caught.value)
    with pytest.raises(ValueError) as caught_dev:
        sync_server_module.LanSyncServer(
            tmp_path, device_tokens={"dev1": "bad-token-value"}
        )
    assert "bad-token-value" not in str(caught_dev.value)


@pytest.mark.asyncio
async def test_sync_server_injects_device_tokens(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    recorded: list[dict[str, Any]] = []

    class RecordingTransport:
        def __init__(self, host: str, port: int, *, token: str | None = None) -> None:
            self.host = host
            self.port = port
            self.token = token

    class RecordingClient:
        def __init__(self, transport: RecordingTransport, **_kwargs: Any) -> None:
            self.transport = transport
            recorded.append(
                {"host": transport.host, "port": transport.port, "token": transport.token}
            )

        async def __aenter__(self) -> "RecordingClient":
            return self

        async def __aexit__(self, *_exc: object) -> None:
            return None

        async def list_all_sessions(self) -> list[Any]:
            return []

        async def leave_router(self) -> None:
            return None

    monkeypatch.setattr(sync_server_module, "UdpTransport", RecordingTransport)
    monkeypatch.setattr(sync_server_module, "ClipClient", RecordingClient)

    server = sync_server_module.LanSyncServer(
        tmp_path,
        token=TOKEN,
        device_tokens={"dev1": TOKEN2, "SN-OK": TOKEN3},
    )
    outcome = await server.sync_device("dev1", "192.168.1.23", 8089)
    assert outcome.errors == ()
    assert recorded[-1] == {"host": "192.168.1.23", "port": 8089, "token": TOKEN2}

    await server.sync_device("dev2", "192.168.1.24", 8089)
    assert recorded[-1]["token"] == TOKEN

    assert server._token_for("devx", "SN-OK") == TOKEN3
    assert server._token_for("devx", "SN-UNKNOWN") == TOKEN
    assert server._token_for("dev1", "SN-OK") == TOKEN2


@pytest.mark.asyncio
async def test_sync_server_cli_refuses_delete_and_parses_tokens(
    capsys: pytest.CaptureFixture[str],
) -> None:
    parser = build_sync_server_parser()
    args = parser.parse_args(["--delete"])
    assert await run_sync_server(args) == 2
    err = capsys.readouterr().err
    assert "--delete is not supported over LAN UDP" in err
    assert "AT+DELETE" in err

    args = parser.parse_args(["--token", TOKEN, "--device-token", f"dev1={TOKEN2}"])
    assert args.token == TOKEN
    assert args.device_token == [f"dev1={TOKEN2}"]

    bad = parser.parse_args(["--device-token", "no-equals-sign"])
    assert await run_sync_server(bad) == 2
    assert "DEV=TOKEN" in capsys.readouterr().err


@pytest.mark.asyncio
async def test_sync_cli_refuses_delete_over_udp() -> None:
    parser = build_sync_parser()
    args = parser.parse_args(["--transport", "udp", "--delete", "--all"])
    with pytest.raises(ValueError, match="--delete over UDP"):
        await run_sync(args)


def test_default_udp_client_factory_passes_token() -> None:
    client = sync_server_module._default_client_factory(
        "192.168.1.23", DEFAULT_PORT, token=TOKEN
    )
    assert isinstance(client.transport, UdpTransport)
    assert client.transport.has_token is True
    assert TOKEN not in repr(client.transport)