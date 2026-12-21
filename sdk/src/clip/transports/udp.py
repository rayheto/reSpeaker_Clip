"""Dependency-free Wi-Fi UDP transport for the Clip firmware."""

from __future__ import annotations

import asyncio
import json
import struct
import time
from typing import Any

from ..exceptions import (
    CommandTimeoutError,
    ConnectionError,
    ProtocolError,
    UdpAuthError,
)
from ..policy import redact_at_command
from ..validation import auth_token
from ..protocol import (
    FRAME_AT_RESPONSE,
    FRAME_DATA,
    FRAME_EVENT,
    FRAME_FILE_ACK,
    FRAME_FILE_END,
    FRAME_FILE_START,
    FRAME_HEARTBEAT,
    FRAME_STREAM_DATA,
    FRAME_STREAM_END,
    FRAME_STREAM_START,
    FRAME_TRANSFER_DONE,
    decode_udp_event_frame,
)
from .base import BaseTransport

DEFAULT_HOST = "192.168.4.1"
DEFAULT_PORT = 8089


class _UdpProtocol(asyncio.DatagramProtocol):
    def __init__(self, owner: "UdpTransport") -> None:
        self.owner = owner

    def connection_made(self, transport: asyncio.BaseTransport) -> None:
        self.owner._datagram_transport = transport  # type: ignore[assignment]

    def datagram_received(self, data: bytes, _address: Any) -> None:
        self.owner._on_datagram(data)

    def error_received(self, exc: Exception) -> None:
        self.owner._last_error = exc

    def connection_lost(self, _exc: Exception | None) -> None:
        self.owner._connected = False


class UdpTransport(BaseTransport):
    """Transport for the Clip UDP service (AP `192.168.4.1:8089` or STA LAN IP).

    In access-point mode no token is needed (official v1.0.0 behaviour).
    In STA/router mode the hardened firmware requires ``AT+AUTH=<16hex>``
    before it accepts any other datagram: pass the session or sync token as
    ``token=`` and :meth:`connect` performs that handshake, retrying every
    :attr:`AUTH_ATTEMPT_TIMEOUT_S` seconds (to ride out 802.11 power-save)
    within about :attr:`AUTH_TOTAL_TIMEOUT_S` seconds. The token is never
    included in ``repr`` or error messages.
    """

    # 1.5 s per attempt tolerates the 600 ms STA power-save DTIM window; the
    # total ~5 s gives the bound-same-source retry time to succeed.
    AUTH_ATTEMPT_TIMEOUT_S = 1.5
    AUTH_TOTAL_TIMEOUT_S = 5.0

    def __init__(
        self,
        host: str = DEFAULT_HOST,
        port: int = DEFAULT_PORT,
        *,
        token: str | None = None,
    ) -> None:
        super().__init__()
        if not isinstance(port, int) or not 1 <= port <= 65535:
            raise ValueError("port must be in range 1..65535")
        self.host = host
        self.port = port
        self._token = None if token is None else auth_token(token, name="token")
        self._datagram_transport: asyncio.DatagramTransport | None = None
        self._responses: asyncio.Queue[dict[str, Any]] = asyncio.Queue()
        self._command_lock = asyncio.Lock()
        self._connected = False
        self._desynchronized = False
        self._last_error: Exception | None = None

    @property
    def has_token(self) -> bool:
        return self._token is not None

    def __repr__(self) -> str:
        return (
            f"UdpTransport(host={self.host!r}, port={self.port!r}, "
            f"has_token={self.has_token!r})"
        )

    __str__ = __repr__

    @property
    def is_connected(self) -> bool:
        return self._connected and self._datagram_transport is not None and not self._datagram_transport.is_closing()

    @property
    def uses_udp_file_frames(self) -> bool:
        return True

    async def connect(self) -> None:
        if self.is_connected:
            return
        loop = asyncio.get_running_loop()
        try:
            await loop.create_datagram_endpoint(
                lambda: _UdpProtocol(self), remote_addr=(self.host, self.port)
            )
        except OSError as exc:
            raise ConnectionError(f"could not open UDP transport to {self.host}:{self.port}: {exc}") from exc
        self._connected = True
        self._desynchronized = False
        self._last_error = None
        self._drain_responses()
        try:
            if self._token is not None:
                await self._authenticate()
            # The firmware learns the client address from every datagram. A
            # heartbeat makes command responses routable before the first AT
            # command in AP mode (STA is already bound by AT+AUTH above).
            self._send_heartbeat()
        except BaseException:
            await self.disconnect()
            raise

    async def _authenticate(self) -> None:
        """Send ``AT+AUTH=<token>`` until the device acknowledges or time out.

        An invalid token, a conflicting binding or an unauthenticated source
        is silently dropped by the firmware, so a wrong token surfaces as a
        timeout. Retrying from the same socket is safe: the firmware treats
        a well-formed AUTH from an already bound ``(IP, port)`` as an
        idempotent retry. The error message never contains the token.
        """
        loop = asyncio.get_running_loop()
        deadline = loop.time() + float(self.AUTH_TOTAL_TIMEOUT_S)
        command = f"AT+AUTH={self._token}"
        while True:
            remaining = deadline - loop.time()
            if remaining <= 0:
                break
            timeout = min(float(self.AUTH_ATTEMPT_TIMEOUT_S), remaining)
            self._drain_responses()
            transport = self._datagram_transport
            if transport is None:
                raise ConnectionError("UDP transport is not connected")
            transport.sendto(command.encode("utf-8"))
            try:
                response = await asyncio.wait_for(self._responses.get(), timeout=timeout)
            except asyncio.TimeoutError:
                continue
            if not isinstance(response, dict):
                raise ProtocolError("transport returned a non-object command response")
            if response.get("ok") is True:
                return
            message = response.get("msg", "device rejected AT+AUTH")
            raise UdpAuthError(f"UDP authentication rejected: {message}")
        raise UdpAuthError(
            "UDP authentication failed: no response to AT+AUTH "
            "(missing, wrong or expired token; request a fresh token over BLE/USB)"
        )

    async def disconnect(self) -> None:
        self._connected = False
        self._desynchronized = False
        self._drain_responses()
        transport = self._datagram_transport
        self._datagram_transport = None
        if transport is not None:
            transport.close()

    async def send_command(self, command: str, *, timeout: float) -> dict[str, Any]:
        async with self._command_lock:
            if not self.is_connected:
                raise ConnectionError("UDP transport is not connected")
            if self._desynchronized:
                raise ConnectionError("a previous UDP command timed out; disconnect and reconnect before retrying")
            if self._last_error is not None:
                raise ConnectionError(f"UDP transport error: {self._last_error}")
            self._drain_responses()
            assert self._datagram_transport is not None
            self._datagram_transport.sendto(command.encode("utf-8"))
            try:
                return await asyncio.wait_for(self._responses.get(), timeout=timeout)
            except asyncio.TimeoutError as exc:
                self._desynchronized = True
                safe_command = redact_at_command(command)
                raise CommandTimeoutError(f"no response to {safe_command}") from exc

    def _on_datagram(self, data: bytes) -> None:
        if not data:
            return
        frame_type = data[0]
        if frame_type == FRAME_AT_RESPONSE:
            self._on_at_response(data)
        elif frame_type in (
            FRAME_DATA,
            FRAME_FILE_START,
            FRAME_FILE_END,
            FRAME_TRANSFER_DONE,
            FRAME_STREAM_START,
            FRAME_STREAM_DATA,
            FRAME_STREAM_END,
        ):
            self._emit_file_frame(data)
        elif frame_type == FRAME_HEARTBEAT:
            return
        elif frame_type == FRAME_EVENT:
            try:
                self._emit_event(decode_udp_event_frame(data))
            except ProtocolError:
                return

    def _on_at_response(self, frame: bytes) -> None:
        if len(frame) < 3:
            self._desynchronized = True
            return
        payload_size = struct.unpack_from("<H", frame, 1)[0]
        if len(frame) != 3 + payload_size:
            self._desynchronized = True
            return
        try:
            response = json.loads(frame[3:].decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self._desynchronized = True
            return
        if not isinstance(response, dict):
            self._desynchronized = True
        elif "event" in response:
            self._emit_event(response)
        else:
            self._responses.put_nowait(response)

    def _send_heartbeat(self) -> None:
        if self._datagram_transport is None:
            return
        timestamp = int(time.monotonic() * 1000) & 0xFFFFFFFF
        self._datagram_transport.sendto(struct.pack("<BI", FRAME_HEARTBEAT, timestamp))

    def send_file_ack(self, success: bool) -> None:
        if self.is_connected:
            assert self._datagram_transport is not None
            self._datagram_transport.sendto(bytes((FRAME_FILE_ACK, 0 if success else 1)))

    def _drain_responses(self) -> None:
        while True:
            try:
                self._responses.get_nowait()
            except asyncio.QueueEmpty:
                return
