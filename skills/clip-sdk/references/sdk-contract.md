# SDK contract

## Package layout

- Distribution: `respeaker-clip-sdk`; import name: `clip`.
- Editable install: `cd sdk && python -m pip install -e '.[dev,ble]'` (the
  tests also need `dfu` and `web`: `'.[dev,ble,dfu,web]'`).
- Extras: `ble` installs Bleak; `dfu` installs pyserial (for `clip.dfu`);
  `web` installs FastAPI/Uvicorn; `examples` installs numpy and opuslib.
  `wifi` has no Python dependency because it selects the host's native
  network utility.
- Console commands: `clip-sdk`, `clip.terminal`, `clip.sync`,
  `clip.sync-server`, `clip.record`, `clip.stream`, `clip.web`, `clip.wifi`
  and `clip.dfu`.

## Current API boundaries

- `ClipClient` serializes commands and raises `CommandError` from `msg`.
- BLE and UDP return JSON command responses independently from binary transfer
  frames.
- Session IDs are 14 digits. Protocol filenames are logical `NNNN.opus` names,
  not device paths.
- `FileReceiver` writes to a `.part` file, checks size and CRC32, and uses an
  atomic rename. UDP emits FILE_ACK only after full-file verification.
- `TRANSFER_DONE` carries no status (the device sends it after a cancel or a
  failed file too): a `download_session()` is complete only when every file the
  session lists was verified, otherwise it raises `TransferError`. `--delete`
  paths stand on that.
- `LanSyncServer` (`clip.sync-server`) listens for the device's `0x40`
  announcements and pulls sessions over UDP; the device never uploads by itself.

## Hardened router mode (branch `feat/wifi-sta-router-mode-secure`)

- Based on official v1.0.0 (`8d85ac5`); command protocol and method names are
  official, the security model adds `AT+AUTH=<16hex>` binding the UDP peer
  `(IP, port)` in STA mode, a minimal UDP allowlist (no `AT+DELETE`,
  `AT+FORMAT`, `AT+WSTA=<ssid>,<psk>`, `AT+UDP`, `AT+WIFI=on|?` over UDP),
  credential redaction, and STA/UDP credential erasure on reset/new bond.
- `UdpTransport(host, port, *, token=None)`: with a token, `connect()` sends
  `AT+AUTH=<token>` (1.5 s attempt timeout, ~5 s total, retried from the same
  socket) and raises `UdpAuthError` on failure; without a token AP mode is
  unchanged (heartbeat only). `repr()` shows `has_token`, never the token.
- `RouterConnection(running, ssid, host, port, token=None, auth_required=False)`;
  `SyncServer(host, port, auto, window_seconds, token=None, has_token=False)`.
  `set_sync_server()` returns the persistent sync token once; `sync_server()`
  only reports `has_token`; `clear_sync_server()` yields host `None`, port
  `0`, `auto=False`. `AT+WSTA?` never returns token/PSK; `auth_required` is
  inferred for a running STA query.
- `ClipClient.connect_router_udp(router)` builds
  `ClipClient(UdpTransport(host=router.host, port=router.port, token=router.token))`
  and connects; raises `UdpAuthError` if a token is required but missing.
- `LanSyncServer(..., token=..., device_tokens={dev_or_sn: token},
  delete_after=False)`: the default factory injects the per-device token
  (device id, then SN, then default). `delete_after=True` with the default
  UDP factory raises `ValueError`; `clip.sync-server --delete` exits with a
  message instead of sending `AT+DELETE`; `clip.sync --transport udp --delete`
  raises before connecting. Use BLE/USB for cleanup.
- Validation: passphrase empty or 8–63 printable ASCII (no `"`/`\`); 64-hex
  PSK raises `ValueError` before sending. Tokens are validated as exactly 16
  hex and never echoed. `CommandTimeoutError`/`CommandError`/CLI JSON/model
  `repr` redact `WSTA/WIFI/AUTH/UDP` arguments and `token`/`password`/`psk`
  fields. `reset_pairing()`/`factory_reset()` replies are pending-only.
- CLI tools (`clip.*` and `clip-sdk`) accept `--token` for UDP; `clip.web`
  takes `--token`; `clip.sync-server` adds `--token` / `--device-token DEV=TOKEN`.

## Wi-Fi handoff

`handoff_to_wifi()` sends `AT+WIFI=on` through an existing BLE client, uses the
returned credentials to join the host OS to the Clip AP, then verifies the UDP
route with `AT+GSTAT`.

| Host OS | Native connector |
|---|---|
| Linux | NetworkManager `nmcli` |
| macOS | `networksetup` |
| Windows | `netsh wlan` |

The browser cannot join Wi-Fi directly. `clip.web` asks its local Python
backend to perform the handoff, then replaces its BLE client with a UDP client.
The Clip AP is 5 GHz; verify the host adapter and regulatory channel support.
