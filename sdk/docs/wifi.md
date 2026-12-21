# Wi-Fi

## The AP

| Property | Value |
|----------|-------|
| SSID | `ClipAP_XXXX` (4 hex of the chip id) |
| Password | **Per device** — a random 8-character string generated at first boot; read it from `AT+WIFI?` (there is no universal default) |
| Device IP | `192.168.4.1` (DHCP server for clients) |
| UDP service | port `8089` — AT commands and the binary transfer frames multiplexed on one socket |

The UDP transport is dependency-free and much faster than BLE for bulk
downloads. On battery the Wi-Fi switches itself off 5 minutes after the
last command or transfer, with a station associated too; on the charger it
stays up. `start_wifi()` brings it back at any time.

## Channel & regulatory domain

```python
channel, country = await clip.wifi_config()       # e.g. (36, "US")
await clip.set_wifi_config(6, "CN")               # 2.4 GHz ch 6
await clip.set_wifi_config(149, "CN")             # 5 GHz
```

Channels 1-13 are 2.4 GHz, 36-165 are 5 GHz. The setting is persisted
immediately but **applied on the next WiFi start** — cycle the AP to
take effect:

```python
await clip.stop_wifi()
await clip.start_wifi()
```

## BLE → Wi-Fi handoff

`clip.wifi.handoff_to_wifi()` is the one-call control-plane/data-plane
switch when you start on BLE:

1. sends `AT+WIFI=on` over BLE and reads the AP credentials;
2. joins the **host** to the AP with `nmcli` (Linux), `networksetup`
   (macOS), or `netsh` (Windows);
3. verifies the UDP route with `AT+GSTAT` on a fresh `UdpTransport`.

```python
from clip import BleTransport, ClipClient, UdpTransport
from clip.wifi import handoff_to_wifi

async with ClipClient(BleTransport(name="Clip")) as ble:
    ap = await handoff_to_wifi(ble)

async with ClipClient(UdpTransport()) as clip:   # host is now on the AP
    result = await clip.download_session(sid, "recordings")
```

Failures raising `HostWifiError` mean the host could not join (wrong
network manager, captive environment) — the device side is fine; join
manually and use `UdpTransport` directly. `clip.web` exposes the same
sequence behind its **Switch transfer to Wi-Fi** button.

## Router mode

> **Hardened branch notice.** This branch
> (`feat/wifi-sta-router-mode-secure`) is based on the official **v1.0.0**
> release (`8d85ac5`) and is a **Hardened & Authenticated Router Mode**
> edition of the official Wi-Fi STA (router) mode. The **command protocol and
> SDK method names/signatures follow official v1.0.0** (`join_router`,
> `rejoin_router`, `leave_router`, `router`, `scan_networks`,
> `set_sync_server`, `set_unattended_sync`, `clear_sync_server`); the
> **security model is ours**: `AT+AUTH=<16hex>` binds the UDP peer
> `(IP, port)`, per-session and persistent sync tokens are separate, a minimal
> UDP command allowlist keeps configuration/management/destructive commands
> on BLE/USB only, AP mode needs no `AT+AUTH` but keeps the allowlist,
> tokens/PSKs/passwords are redacted from reprs, errors and CLI output, and
> `AT+PAIR=reset`, `AT+FACTORY=confirm` and a new BLE bond erase STA/UDP
> credentials (`AT+WSTA=clear` clears STA only). Full model, compatibility
> boundaries and S5 checklist:
> [docs/guide/wifi.md](../../docs/guide/wifi.md#hardened-branch-security-model-and-boundaries).

`AT+WIFI` makes the Clip an access point that the host joins. Router mode is
the alternative: **the Clip joins a router** as a station, and the host talks
to it on that LAN — the same UDP port and frames, only the device address
differs (leased by the router). On this branch the router's LAN UDP port is
authenticated: `join_router()` / `rejoin_router()` return `auth_required=True`
and a 16-hex session `token`; the UDP client must send `AT+AUTH=<token>` from
the same socket before any other command.

```python
networks = await clip.scan_networks()         # AT+WSCAN, strongest first (BLE/USB only)
choices = [n for n in networks if n.joinable] # open and WPA2-personal only
pick = choices[0]
router = await clip.join_router(pick.ssid, "the password" if pick.needs_password else None)
# router.host / router.port / router.token (repr hides the token)

lan = await ClipClient.connect_router_udp(router)   # carries ip/port/token, sends AT+AUTH
async with lan:
    print(await lan.status())
    result = await lan.download_session(sid, "recordings")

await clip.leave_router()                     # AT+WSTA=off; the network stays saved
router = await clip.rejoin_router()           # AT+WSTA=on returns the (rotated) token
```

The explicit transport form is equivalent:

```python
async with ClipClient(UdpTransport(host=router.host, port=router.port, token=router.token)) as lan:
    print(await lan.status())
```

- **`AT+AUTH` handshake.** `UdpTransport.connect()` sends `AT+AUTH=<token>`
  when `token=` is given, retrying every 1.5 s within about 5 s (the firmware
  accepts an idempotent retry from the already-bound same source, which rides
  out the 600 ms STA power-save window). A missing, wrong or expired token
  raises `UdpAuthError` with a clear message that never includes the token.
  `token=None` keeps the official AP-mode behaviour (no `AT+AUTH`, heartbeat
  only).
- **Access point (AP) mode needs no token.** `UdpTransport(host="192.168.4.1",
  port=8089)` and `handoff_to_wifi()` work as before; the firmware still
  applies the UDP command allowlist (see the protocol docs).
- **64-hex PSK is refused locally.** A passphrase is empty (open) or 8–63
  printable ASCII characters without `"` or `\`; `wifi_password()` /
  `join_router()` raise `ValueError` for a 64-hex PSK (the firmware rejects it
  too with `64-hex PSK not supported, use 8-63 chars`).
- **Join budget.** The firmware waits up to 58 s (two 20 s association
  attempts + 15 s DHCP); `join_router()`/`rejoin_router()` allow 60 s.
  `AT+WSTA=on` on an already-running session returns the current token, or
  rotates it when a UDP peer is bound and idle.
- **`router()` / `AT+WSTA?`** never returns the PSK or token; it reports
  `running`, `mode`, `ssid`, `ip`/`port`, `configured`, `auth_bound`.
  `RouterConnection.auth_required` is inferred `True` for a running STA
  session when the query omits the field, and `token` is `None` — fetch a
  fresh token with `rejoin_router()` over BLE/USB.
- A scan powers the radio for seconds and is refused while the device's Wi-Fi
  is up, a recording runs or the battery is below the Wi-Fi floor: the
  `CommandError` says which. `AT+WSCAN` is BLE/USB-only.
- An open network takes `password=None` or `""`. The name may hold 1..32 UTF-8
  bytes and no comma, quote or backslash; a password 8..63 printable ASCII
  characters (it may hold commas).
- WPA3-only, WPA, WEP and enterprise networks are listed with their `security`
  but cannot be joined by this firmware: `.joinable` is `False`.
- Prefer a 5 GHz network (`band == "5"`): while the Clip is on a 2.4 GHz
  network its Bluetooth is slow. `rejoin_router()` at a 2.4 GHz network with
  default `ps600` benefits from the SDK's `AT+AUTH` retry.
- The `last_error` fields in `AT+WIFI?` / `AT+WSTA?` replies are kept for
  compatibility but the firmware currently returns `""`; diagnose with the
  raw command `AT+WSTA=diag` (supplicant state, counters, `fault`,
  `resetreas`).

## Phone-less sync: a server on the LAN

A computer on the same LAN can collect the recordings without a phone: the
device is told where that server listens, and announces itself there
whenever its Wi-Fi comes up.

```python
async with ClipClient(BleTransport(name="Clip")) as clip:
    sync = await clip.set_sync_server("192.168.199.10")  # AT+UDP=<ip>,<port>; 8089 by default
    sync_token = sync.token                              # returned ONCE; store it (never log it)
    await clip.join_router("Office", "the password")     # the device and the server share this LAN
    await clip.set_unattended_sync(True)                 # AT+UDP=auto,1
```

Name the server **before** the Wi-Fi comes up: the announcement is sent
when the link comes up, not when the server is named. `set_sync_server()`
returns the persistent 16-hex `sync_token` once (`SyncServer.token`,
`has_token=True`); `sync_server()` (`AT+UDP?`) only reports `has_token` and
never repeats the token. `clear_sync_server()` (`AT+UDP=off`) clears the
target (`host=None`, `port=0`, `auto=False`, `has_token=False`). `AT+UDP` is
BLE/USB-only.

The announcement is a UDP datagram to the server's port — frame type `0x40`,
then the length (2 bytes, little-endian), then JSON:
`{"event":"wifi","status":"on","dev":"<chip id>","sn":"...","fw":"1.0.0",
"mode":"sta","ip":"192.168.199.204","port":8089,"sessions":3,"bat":96}`.
Three copies leave at about 50/350/650 ms, and one `status:"off"` before the
link goes down. It contains **no token**. The server then authenticates with
the sync token (`AT+AUTH=<sync_token>`, accepted only from the configured
server IP) and pulls with `UdpTransport(token=sync_token)`:

```python
import asyncio
import json

ANNOUNCEMENT = 0x40


class Announcements(asyncio.DatagramProtocol):
    """The devices' announcements, on the port they were pointed at."""

    def __init__(self) -> None:
        self.queue: asyncio.Queue[dict] = asyncio.Queue()

    def datagram_received(self, data: bytes, address: tuple) -> None:
        if len(data) < 3 or data[0] != ANNOUNCEMENT:
            return
        length = data[1] | (data[2] << 8)
        self.queue.put_nowait(json.loads(data[3:3 + length]))


async def collect(sync_token: str) -> None:
    loop = asyncio.get_running_loop()
    _, announcements = await loop.create_datagram_endpoint(
        Announcements, local_addr=("0.0.0.0", 8089))
    while True:
        event = await announcements.queue.get()
        if event.get("status") != "on":
            continue
        async with ClipClient(
            UdpTransport(host=event["ip"], port=event["port"], token=sync_token)
        ) as device:
            for session in await device.list_all_sessions():
                await device.download_session(session.id, f"recordings/{event['dev']}")
```

- The device never uploads by itself: the server asks for every file, with
  the same CRC32 and retransmission as the phone.
- `set_unattended_sync(True)` needs a saved network and a server. The device
  then joins the router by itself after a recording stops, at boot and after
  the router dropped it — only while the card holds recordings that were not
  downloaded — and leaves again `window_seconds` (90) after the last transfer.
  Holding the physical button to start a recording during that window cancels
  the pull, closes Wi-Fi and starts recording automatically.
- In router mode the LAN UDP port requires `AT+AUTH=<16hex>` first; the
  configured server may authenticate with the persistent sync token (only
  from the configured server's IP) or the session token. On the device's own
  access point every station is served without `AT+AUTH` (per-device AP
  password), under the same UDP command allowlist.
- `clear_sync_server()` forgets the server (host `None`, port `0`, auto off,
  no token). The settings survive a reboot; `factory_reset()` / `reset_pairing()`
  and a new BLE bond clear them.
- `reset_pairing()` and `factory_reset()` acknowledge acceptance/pending only:
  the device wipes credentials, SD, bonds and SN verification in a background
  transaction and then reboots. Do not treat the return as "completed".
- **Delete over UDP is refused.** The hardened firmware allows only the UDP
  allowlist; `AT+DELETE`/`AT+FORMAT`/`AT+PURGE` are BLE/USB-only.
  `LanSyncServer(delete_after=True)` raises `ValueError` for the default UDP
  transport, and `clip.sync-server --delete` exits with a clear message
  instead of sending the command. Clean up over BLE/USB (for example
  `clip.sync --transport ble --delete`).

The SDK includes a ready-made async sync server — **`LanSyncServer`** (exported
from `clip`) and the **`clip.sync-server`** CLI:

```sh
clip.sync-server --output recordings --token <16hex> --close-wifi
# or per-device tokens:
clip.sync-server --output recordings --device-token <dev-or-sn>=<16hex> --close-wifi
```

It listens for `0x40` announcements, deduplicates the three staggered copies,
authenticates each device with the sync token (`token=` default,
`device_tokens={dev_or_sn: token}` per device; injected into `UdpTransport`,
which sends `AT+AUTH`), pulls every session via `UdpTransport` with CRC32
verification, and closes Wi-Fi right away with `--close-wifi`. The legacy
`applications/clip/tests/tools/udp_sync_server.py` still talks to AP-mode
devices but does not perform `AT+AUTH`.
