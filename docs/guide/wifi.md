---
description: "Wi-Fi on the reSpeaker Clip: its own access point for fast sync, hardened router mode (STA) with AT+AUTH, the network names and passwords, and when it switches itself off."
---

# Wi-Fi

Bluetooth is enough for control and small transfers. Wi-Fi is there for bulk:
a long recording downloads many times faster over Wi-Fi than over Bluetooth.
The Clip has two Wi-Fi modes.

## The two modes

<figure>
  <img src="../assets/diagrams/wifi-modes.svg" alt="Two panels: access-point mode, where a phone joins the Clip’s own network; router mode, where the Clip and the clients share a router">
  <figcaption>In access-point mode the Clip is the network; in router mode it is one of its clients.</figcaption>
</figure>


| | Access-point mode (default) | Router mode (experimental in 1.0.0) |
|---|---|---|
| What it is | The Clip is its own access point | The Clip joins your router, like a phone or a laptop |
| Network name | `ClipAP_XXXX` — the same four characters as the Bluetooth name `Clip XXXX` | Your network |
| Address of the Clip | `192.168.4.1` | Assigned by the router |
| Who reaches it | One client that has joined the Clip's network | Anything on the same network |
| Who uses it | The phone app's Fast Sync; computers and tools that join the Clip | Computers, servers and your own clients — nothing has to leave its network |
| Switches itself off | Five minutes after the last sync or command — not on the charger | The same rule; otherwise until `AT+WSTA=off`, or when the router is gone |
| Status bar icon | Hotspot rings (concentric arcs around a dot) | Standard Wi-Fi fan |
| Firmware | Always | 1.0.0 and later |

The UDP port is `8089` in both modes and the transfer protocol is the same —
see [UDP File Transfer](../protocol/udp.md).

<figure>
  <img src="../assets/diagrams/wifi-power-policy.svg" alt="Decision flow: a client asks for Wi-Fi; on battery under 15 percent or 3500 mV it is refused; otherwise it comes up — on the charger until it is switched off, on battery for five minutes after the last activity">
  <figcaption>When Wi-Fi is refused and when it closes itself — the same rules in both modes.</figcaption>
</figure>

## Access-point mode

- **Network name and password.** The name is `ClipAP_` followed by the four
  characters of the device, for example `ClipAP_EAE0`. The password is
  generated per device at first boot — eight characters, different for every
  Clip. The app reads it over Bluetooth and joins by itself; you can look it
  up with `AT+WIFI?` over BLE/USB.
- **On and off.** The app switches the access point on when it needs it. From
  a computer: `AT+WIFI=on`, `AT+WIFI=off`, and `AT+WIFI?` for the state and
  the password. On this hardened branch `AT+WIFI=on` and `AT+WIFI?` are
  BLE/USB-only; over UDP only `AT+WIFI=off` is accepted (after `AT+AUTH` in
  STA mode). In STA mode `AT+WIFI?` does not return the AP password.
- **Battery.** Wi-Fi refuses to start below 15 % battery or 3.5 V. On the
  charger this limit does not apply. (The check uses the raw fuel-gauge SoC
  and the measured voltage; charging/VBUS bypasses both floors.)
- **Recording.** Stored SD-card recordings and Wi-Fi are mutually exclusive:
  `AT+START` (normal/enhanced) is refused while Wi-Fi is up, and `AT+WIFI=on`
  (or `AT+WSTA`) is refused while a recording runs or is paused. Stop the
  recording first. Live streaming (`AT+START=rtc`) is the one exception: it
  runs in normal (non-enhanced) mode beside Wi-Fi and streams over UDP or BLE —
  see [RTC Live Streaming](../developers/rtc-streaming.md).
- **Timeout.** On battery the Wi-Fi switches itself off five minutes
  (`CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S`, 300) after the last authenticated UDP
  command or file frame — also with a phone still connected. Below the Wi-Fi
  battery floor it closes 30 seconds after its last use, and a transfer or
  active UDP RTC stream finishes first. On USB power (VBUS/charging) it stays
  on. Switch it on again from the app or with `AT+WIFI=on` / `AT+WSTA=on`.
- **Bluetooth during a Wi-Fi start.** The Clip slows its Bluetooth link down
  while Wi-Fi is up. In a few starts out of a hundred the Bluetooth link is
  lost when the Wi-Fi radio is switched on, although the Wi-Fi itself comes
  up: the command's reply never arrives. Reconnect and ask `AT+WIFI?` rather
  than sending the command again.
- **Switching off over Wi-Fi.** An `AT+WIFI=off` (or `AT+WSTA=off`) that
  arrives over the Wi-Fi itself is answered first and carried out 300 ms
  later; the reply confirms the request, not the result.
- **Channel.** 5 GHz, channel 36 by default. `AT+WIFICFG=<channel>:<country>`
  changes the channel and the regulatory domain for the next start — channels
  1–13 for 2.4 GHz, 36–165 for 5 GHz, for example `AT+WIFICFG=36:DE`.
- **One client.** The access point hands out a single address, so one device can be connected at a time.

## Router mode

> **Hardened branch notice.** This branch (`feat/wifi-sta-router-mode-secure`)
> is based on the official **v1.0.0** release (`8d85ac5`) and is a
> **Hardened & Authenticated Router Mode** edition of the official Wi-Fi STA
> (router) mode. The **command protocol is official v1.0.0** (`AT+WSTA`,
> `AT+WSCAN`, `AT+UDP`, `AT+WIFI`, and the official SDK method names and
> signatures); the **security model is ours**: `AT+AUTH=<16hex>` binds the
> UDP peer `(IP, port)`, the STA session and persistent sync tokens are
> separate, only a minimal UDP allowlist is accepted, configuration,
> management and destructive commands stay on BLE/USB, access-point mode needs
> no `AT+AUTH` but keeps the allowlist, logs/errors never expose credentials,
> and `AT+PAIR=reset`, `AT+FACTORY=confirm` and a new BLE bond erase STA/UDP
> credentials. `AT+WSTA=clear` clears the saved router.

> **Experimental in 1.0.0** — not part of the release's acceptance test: try it, but do not depend on it in production yet ([release notes](../release_notes/v1.0.0.md#experimental)).

In router mode the Clip joins a network instead of creating one. Phones,
computers and servers on that network can then reach it at the address the
router gives it — which is what a sync server needs, see below. The LAN UDP
port is **authenticated**: after joining, the device returns a 16-hex session
`token` once; the client must send `AT+AUTH=<token>` from the same socket
before any other UDP command is accepted (the SDK does this for you when you
pass `token=` or use `ClipClient.connect_router_udp(router)`).

**In the app:** device page → **Wi-Fi Router** → the app lists the networks
in range, you tap one and type its password ([Device Management](
../app/device.md)). The rest of this section is the same without the app.

1. Store the network and join it:

   ```
   AT+WSTA=<ssid>,<psk>
   ```

   Everything except `off` is BLE/USB-only. The answer contains the leased
   address and the 16-hex session token:
   `{"mode":"sta","ssid":"...","ip":"192.168.1.23","port":8089,"auth_required":true,"token":"<16hex>"}`.
   The firmware budget is **58 seconds** (cold boot up to 2 s, up to two
   20-second association attempts, 15 s DHCP); the SDK allows 60 s. The
   passphrase is empty (open network) or 8–63 printable ASCII characters;
   **64-hex raw PSKs are refused** (`64-hex PSK not supported, use 8-63
   chars`) because the NCS supplicant quotes `psk`. To pick the network from
   a list instead of typing its name, `AT+WSCAN` (BLE/USB-only) shows what is
   in range — the strongest first, with their security — and the chosen name
   goes into the command above.
2. Ask for the state at any time with `AT+WSTA?` (BLE/USB-only) — running or
   not, the network, the address and the port, plus `configured` and
   `auth_bound`. It never returns the PSK or token.
3. Re-fetch or reconnect with `AT+WSTA=on` (BLE/USB-only). An already
   operational session keeps its link: the reply returns the current token,
   or rotates it and revokes the old binding when a UDP peer was bound and no
   transfer/RTC is active.
4. Clear the saved router credentials without touching the SD card with
   `AT+WSTA=clear` (BLE/USB-only): `{"configured":false,"mode":"ap"}`.
5. Leave with `AT+WSTA=off` (BLE/USB, or authenticated UDP; over UDP the
   reply is sent first and the teardown follows 300 ms later).

Notes:

- **Prefer a 5 GHz network.** A Clip on a 2.4 GHz network competes with its
  own Bluetooth: commands get slow and some are lost. On 5 GHz both work
  together. 802.11 power save is enabled in STA mode with a 600 ms
  stay-awake timeout (`CONFIG_CLIP_STA_PS_TIMEOUT_MS`); `AT+WSTA=ps0`
  disables it, `AT+WSTA=ps<ms>` sets 0–10000 ms (applied to the live session
  or the next association; the default is 600).
- **Open and WPA2 networks can be joined; a WPA3-only network cannot.**
  A WPA2/WPA3 mixed network counts as WPA2. `AT+WSCAN` marks the networks
  that cannot be used (`wpa3`, `wpa`, `wep`, `enterprise`).
- **The Clip appears in the router under its name.** The device name
  (`AT+NAME`; `Clip XXXX` until it is changed) is sent as the DHCP hostname:
  letters and digits are kept, every other character becomes a dash, so
  `Clip 828B` shows as `Clip-828B`. The STA MAC is derived deterministically
  from the FICR chip ID (`02:43:<id tail>`) so it survives updates.
- **The credentials are saved.** `AT+WSTA=on` reconnects with the stored
  network. `AT+WSTA=clear` clears only the STA credentials and unattended
  auto-sync; `AT+FACTORY=confirm` / `AT+PAIR=reset` / a new BLE bond wipe
  both STA and UDP credentials.
- **Stored recording is refused** while the Clip is connected to a router
  (live streaming with `AT+START=rtc` is allowed in non-enhanced mode over UDP
  or BLE). During an unattended auto-sync window (`AT+UDP=auto,1`), holding
  the button to start a new recording automatically closes Wi-Fi first and
  starts recording.
- **Timeouts.** On battery the same 5-minute idle rule and 30-second
  below-floor rule as the access point apply (`AT+WSTA=diag` counts idle
  switch-offs as `idle_offs`). After an unexpected link loss the worker
  retries in the foreground with 2 s / 5 s / 10 s back-off (up to 3 rounds,
  `CONFIG_CLIP_WIFI_STA_RECONNECT_MAX`); `AT+WSTA=on` brings it back manually.
- `AT+WIFI` keeps meaning the access point: `AT+WIFI=on` ends a router session
  first. `AT+WIFI=on|?` is BLE/USB-only; `AT+WIFI=off` is also accepted over
  authenticated UDP.
- `AT+WSTA=off` and `AT+WIFI=off` sent over the Wi-Fi are answered first and
  carried out 300 ms later; the reply confirms the request, not the result.
- **Diagnostics.** `AT+WSTA=scan` scans both bands and says whether the
  configured network is visible and how strong it is; it does not list the
  other networks. `AT+WSTA=diag` reports the supplicant state, counters,
  free memory, audio thread stack head-room and reset forensics (`fault`,
  `resetreas`). `AT+WST?` is not a command. `last_error` is retained in
  `AT+WIFI?`/`AT+WSTA?` replies but currently always `""`; failure messages
  can therefore show empty parentheses such as `Failed to connect ()` — use
  `AT+WSTA=diag` to diagnose.
- The SenseCraft Voice app sets router mode on its **Wi-Fi Router** page;
  its fast sync still goes over the access-point mode.

## Sync without a phone

> **Experimental in 1.0.0** — not part of the release's acceptance test: try it, but do not depend on it in production yet ([release notes](../release_notes/v1.0.0.md#experimental)).

A computer or a server on the same network can pull recordings by itself. The
device never pushes files: it announces itself, and the server does the
pulling with the regular protocol. The [Python SDK](../developers/python-sdk.md)
ships `clip.sync-server` (`LanSyncServer`), and a legacy script
(`udp_sync_server.py`) also lives in the
[Python library and tools](../developers/python-lib.md); both listen for the
announcements and download every recording of every device that shows up.

`AT+UDP` is BLE/USB-only on this branch.

1. Tell the Clip where the server listens: `AT+UDP=<ip>,<port>` — in the
   [Python SDK](../developers/python-sdk.md), `set_sync_server(host, port)`.
   The reply carries the newly issued persistent 16-hex `sync_token` **once**
   (field `token`); `AT+UDP?` only says `has_token`.
2. Start the server on a computer on the same LAN, with that token:

   ```sh
   clip.sync-server --output recordings --token <16hex> --close-wifi
   ```

   (`--token` authenticates the server to the device with `AT+AUTH`; use
   `--device-token DEV=TOKEN` for different tokens per device. `--delete` is
   refused over LAN UDP on this branch: the firmware does not accept
   `AT+DELETE` over UDP — clean up over BLE or USB. `--close-wifi` sends
   `AT+WSTA=off` right after pulling so the Clip does not wait out the
   90-second window.)
3. Whenever its Wi-Fi comes up, the Clip sends its announcement to that
   address — three copies at about 50/350/650 ms, each with its ID, its
   firmware, its address and the number of recordings. The announcement never
   contains a token.
4. The server authenticates with the sync token (accepted only from the
   configured server's IP) and downloads the recordings.

With `AT+UDP=auto,1` the Clip does this unattended: after a recording stops,
at boot and after the router dropped it, it joins the saved router by itself —
only while the card holds recordings that were not downloaded — and leaves
again 90 seconds after the last transfer. If you hold the button to start a
new recording while that unattended window is open, the Clip cancels the
window, closes Wi-Fi and starts recording automatically (anything not yet
synced stays on the card for the next window). `AT+UDP=off` clears the server
(host `""`, port `0`, `auto=false`, no token), `AT+UDP?` shows the setting.

## Hardened branch: security model and boundaries

This section documents the security model added on
`feat/wifi-sta-router-mode-secure` and the differences from the official
v1.0.0 (`8d85ac5`) build. Everything here is offline-verified (host tests +
static checks + Debug/Production builds); the real-device checklist is in
[S5 on-device checklist](#s5-on-device-checklist).

### Security model

- **STA UDP authentication (`AT+AUTH`).** The first UDP datagram from a
  client in STA mode must be exactly `AT+AUTH=<16hex>` (optional CR/LF;
  UDP-only — over BLE/USB it answers `{"ok":false,"msg":"Not allowed"}`).
  The device compares the token in constant time and binds the peer
  `(IP, port)`. Until then every other datagram — including heartbeats and
  commands — is silently dropped. A wrong, malformed, expired or conflicting
  token gets no reply; a second datagram from another source is dropped until
  the binding is revoked or rotated. `AT+AUTH` from an already-bound
  `(IP, port)` with the same valid token succeeds (idempotent retry), which is
  what the SDK's 1.5 s retry (about 5 s total) relies on. `AT+AUTH` in AP mode
  answers `{"ok":true,"data":{"auth":"not_required"}}`.
- **Session token lifecycle.** `AT+WSTA=<ssid>,<psk>` and `AT+WSTA=on` return
  the 16-hex STA session token (`auth_required:true`, `token`). `AT+WSTA?`
  never returns it or the PSK; it reports `configured` and `auth_bound`.
  `AT+WSTA=on` on a running session returns the current token, or rotates it
  and revokes the old binding when a peer was bound and no transfer/RTC is
  active. `AT+WSTA=off`, link loss and teardown wipe the token.
- **Persistent sync token.** `AT+UDP=<ip>,<port>` issues a persistent 16-hex
  `sync_token`, returned once in that reply and persisted; `AT+UDP?` returns
  only `has_token`. A datagram from the configured server's IP may authenticate
  with the sync token as well as the session token; a datagram from any other
  source IP cannot use it. The `0x40` announcement never contains a token.
- **UDP command allowlist.** In STA mode (after `AT+AUTH`) and in AP mode (no
  `AT+AUTH` needed, official compatibility for phones on the ClipAP), UDP
  accepts only: `AT+AUTH`, `AT+LIST`, `AT+MARKS`, `AT+DOWNLOAD`, `AT+CANCEL`,
  `AT+GSTAT`, `AT+BATT`, `AT+STORAGE`, `AT+DEVICE`, `AT+VERSION`, `AT+STOP`,
  `AT+PAUSE`, `AT+RESUME`, `AT+WIFI=off|0`, `AT+WSTA=off|0`, `AT+START=rtc`.
  Everything else — `AT+WSTA=<ssid>,<psk>`, `AT+WSTA=on|clear|scan|diag|ps`,
  `AT+WSTA?`, `AT+WSCAN`, `AT+UDP`, `AT+UDP?`, `AT+WIFI=on|?`, `AT+FORMAT`,
  `AT+DELETE`, `AT+PURGE`, `AT+GC`, `AT+PAIR`,
  `AT+FACTORY`, `AT+LOG`, `AT+USB`, `AT+DFU`, `AT+REBOOT`, `AT+SN`,
  `AT+NAME`, `AT+MODE`, `AT+TIME`, `AT+AUTODEL`, `AT+MARK`,
  `AT+BRIGHTNESS` — is BLE/USB-only and answers
  `{"ok":false,"msg":"Not allowed over UDP"}` (BLE/USB rejection of `AT+AUTH`
  is `{"ok":false,"msg":"Not allowed"}`).
- **Credential and token handling.** No repr, log line, exception message or
  JSON CLI output prints a token, PSK or AP password: `RouterConnection`,
  `SyncServer`, `WifiAccessPoint`, `UdpTransport` and `LanSyncServer` redact
  them in `repr`/`str`; `CommandTimeoutError`/`CommandError` mask arguments of
  `WSTA/WIFI/AUTH/UDP`; `clip.*` tools and `clip-sdk` redact `token`,
  `password`, `psk` fields when serialising; firmware `at_log` helpers apply
  the same `{WSTA, WIFI, AUTH, UDP}` redaction set and unknown commands are
  logged without arguments.
- **Credential erasure.** `AT+PAIR=reset` (owner credentials before
  `config_reformat_settings()`), `AT+FACTORY=confirm`, and a new BLE bond
  (`owner_handoff` after a persisted marker) synchronously wipe with volatile
  writes the STA SSID/PSK, UDP host, UDP port (to `0`), `auto` flag and sync
  token, clear their dirty bits, write zeroed records, flush settings,
  regenerate the AP password and keep the serial-number backups intact.
  `AT+WSTA=clear` clears STA credentials and auto-sync without touching the SD
  card. A persisted owner-reset marker gates queries/commands across a
  reboot; only the recovery set (`AT+REBOOT`, `AT+PAIR=reset`,
  `AT+FACTORY=confirm|yes`) is accepted while the gate is active.
- **BLE and LAN trust boundaries.** Pairing is LE Secure Connections **Just
  Works** (no passkey, no display): physical contact at pairing time is the
  authorization boundary; the first pairing takes ownership. Production locks
  the single bond (`CONFIG_BT_KEYS_OVERWRITE_OLDEST=n`): a new phone cannot
  evict the owner, a full key slot is disconnected with `AUTH_FAIL`. The
  debug image allows overwrite for testing (`CONFIG_BT_KEYS_OVERWRITE_OLDEST=y`),
  and such a new bond triggers the owner handoff cleanup. SMP GATT management
  requires an encrypted link; mcumgr relies on the single bond and link
  encryption (Zephyr's mcumgr has no application-level owner hook). The LAN is
  assumed trusted for availability: tokens authenticate commands and file
  transfers but UDP traffic itself is not encrypted.

### Compatibility boundaries and S4 disclosures

- **Logging (`AT+LOG`).** `CONFIG_LOG_RUNTIME_FILTERING=n`; every module is
  compiled at `LOG_LEVEL_ERR` or `LOG_LEVEL_NONE`. The image retains only ten
  `LOG_ERR` call sites (`config` settings-load stuck, `ble` pairing without
  bond, `wifi` AP password unavailable, `at_commands` reset erase and Factory
  reset config, `wifi_udp` UDP socket failed, `audio` start,
  `storage` SD resume, `transfer` SD down, `battery` charge-error clear
  failed). `AT+LOG=info` activates the SD FS backend and reports `info`;
  `AT+LOG=debug` is accepted on the debug image (`LOG_MAX_LEVEL` allows DBG)
  and reported as `debug`, but rejected on production (`CONFIG_LOG_MAX_LEVEL=3`).
  Neither setting can raise a compiled-out INFO/DBG record: **expect only the
  ten ERR records**, not per-module debug output. The pure-C redaction helpers
  (`at_log.c`) and their host tests remain, but the firmware does not log
  sensitive AT arguments/responses; no plaintext PSK/token reaches the SD log.
- **`last_error` is empty.** `wifi_get_last_error()` returns `""`; the
  `last_error` field is kept for reply compatibility, and failure messages
  such as `Failed to connect ()` can show empty parentheses. Use
  `AT+WSTA=diag` (`supp`, `ev`, `conn_ms`, `calls`, `idle_offs`, `heap_free`,
  `heap_max_used`, `audio_stack_free`, `fault`, `resetreas`).
- **FATFS never auto-formats.** `CONFIG_FS_FATFS_MOUNT_MKFS=n` plus
  `FS_MOUNT_FLAG_NO_FORMAT`: boot, mount, `storage_ensure_mounted()` and
  `storage_probe_media()` never write the card. A blank, unformatted, exFAT
  (e.g. a ≥64 GB SDXC card) or damaged-FAT card needs an explicit
  `AT+FORMAT` (or a confirmed reset) before recording. `storage_probe_media()`
  uses only `disk_access_init("SD")` and a sector-0 read: only
  `DISK_STATUS_NOMEDIA`/`-ENODEV` from init means the slot is empty; a timeout
  or `-EIO` is a probe error, not "no card".
- **Reset SD authorization and media identity.** Only the boot/command that
  explicitly confirmed `AT+PAIR=reset` / `AT+FACTORY=confirm` may format the
  card. A reset whose SD phase did not complete before a reboot parks as
  `MISMATCH` and needs an explicit re-confirmation of the card now present
  (even if its fingerprint would match). The fingerprint is the IEEE CRC32 of
  sector 0, so a card swapped in the same boot for another card with the same
  sector-0 content is indistinguishable. This board's SPI SD slot has no card-
  detect pin: a physically absent card may read as timeout/`-EIO` and parks
  safely instead of formatting; `sd_no_card=true` records "SD phase done with
  no card present" and **does not mean the card was erased**. A `MISMATCH` or
  first-binding write failure revokes the RAM authorization; automatic retries
  only re-persist the park and never probe/format a different card until the
  user re-confirms.
- **Reset replies are pending.** `AT+PAIR=reset` replies
  `{"rebooting":true,"sd_erase":"pending"}`; `AT+FACTORY=confirm` replies
  `{"ok":true,"msg":"Factory reset accepted, rebooting...","data":{"rebooting":true,"pending":true,"sd_erased":"pending"}}`.
  The worker clears credentials, SD, bonds and SN verification in the
  background and reboots; the reply never means "completed". While the gate is
  active only the recovery set (`AT+REBOOT`, `AT+PAIR=reset`,
  `AT+FACTORY=confirm|yes`) is accepted; other commands answer
  `Owner reset in progress` or `Data reset in progress, wait for the reboot`.
  The PAIR settings rebuild erases the LittleFS superblock and rewrites the
  transaction record/marker first; a millisecond power-cut window between the
  superblock erase and that first rewrite remains (credentials, SD and bonds
  are already handled before the rebuild on this branch). The serial number
  is kept in the independent fixed-page A/B pair (authoritative, checked before
  and after reset), the `/lfs/sn.bin` mirror and the settings copy; an
  unprogrammed SN stays empty.
- **`AT+UDP=off` semantics.** The reply and `AT+UDP?` show `host:""`,
  `port:0`, `auto:false`, no token. Replacing a configured record writes a
  disabled tombstone before the new record; if the first flash write fails,
  RAM stays disabled and the command returns an error, but an old persisted
  record (or tombstone) can remain physically on flash — the device fails
  closed and never claims the record was erased. `AT+UDP=auto,1` without a
  server answers `No server, use AT+UDP=<ip>,<port> first`.
- **BLE/GATT/mcumgr compatibility.** The optional GATT features
  `CONFIG_BT_FILTER_ACCEPT_LIST`, `CONFIG_BT_DEVICE_NAME_GATT_WRITABLE`,
  `CONFIG_BT_GATT_READ_MULTIPLE` and `CONFIG_BT_GATT_READ_MULT_VAR_LEN` stay
  **off** for the flash budget (the Device Name characteristic is not
  writable; Read Multiple and the filter accept list are off; the GATT
  attribute handle layout remains the official v1.0.0 one). The three mcumgr
  compatibility options (`CONFIG_MCUMGR_SMP_SUPPORT_ORIGINAL_PROTOCOL`,
  `CONFIG_MCUMGR_GRP_OS_ECHO`, `CONFIG_MCUMGR_GRP_OS_BOOTLOADER_INFO`) are
  restored, and SMP GATT requires link encryption. Active ATT MTU negotiation
  (`bt_gatt_exchange_mtu`) is restored (normal phones negotiate 517; MTU 23
  still transfers files slowly, while RTC `STREAM_DATA` frames that exceed
  MTU 23 are dropped rather than fragmented).
- **`AT+FACTORY=confirm` and `AT+PAIR=reset`** are BLE/USB-only; both are
  refused over UDP even after `AT+AUTH`.
- **Password rules.** Open networks use an empty PSK. WPA2 passphrases are
  8–63 printable ASCII characters without `"` or `\`. A 64-hex raw PSK is
  rejected with `64-hex PSK not supported, use 8-63 chars`; the SDK rejects it
  locally before sending.
- **Clients must authenticate STA UDP.** An unmodified official v1.0.0 client
  that sends UDP commands/files in router mode without a valid `AT+AUTH` is
  silently dropped (no reply). Clients either implement `AT+AUTH` (the Python
  SDK in this branch does with `token=` / `connect_router_udp()`) or use
  access-point mode, which needs no `AT+AUTH`.

### S5 on-device checklist

Nothing in this branch has been validated on real hardware yet (the S1–S4
work is offline: Host C unit tests, static checks, Debug/Production builds).
The following must be verified on a device in S5 before release:

1. **SD media and reset**: blank / exFAT (≥64 GB SDXC) / FAT32 / corrupt /
   half-formatted / absent cards across boot, `AT+FORMAT` (including the 3 s
   delayed unsynced-save work), `AT+PAIR=reset`, `AT+FACTORY=confirm`
   (`CONFIG`/`SD`/`BONDS`/`DONE`), power loss during `f_mkfs` and resume,
   `MISMATCH` park and manual re-confirmation, settings write-failure
   injection, same-boot card swap, no-CD slot timeout park, `sd_no_card=true`
   semantics, SN A/B retention.
2. **Owner handoff fault injection**: power cut at each phase, `settings_delete`
   failure retry, old-address re-pair and settings read edge cases.
3. **Wi-Fi STA/AP, UDP and RTC**: association/DHCP timing and errors, low-
   battery 30 s idle / 5 min idle / VBUS behavior, 2.4 GHz 600 ms PS (`ps600`
   / `ps0`), early/late `FILE_ACK`, NACK repair, `TRANSFER_DONE`/ERROR ending,
   duplicate/foreign `AT+START=rtc`, auto-sync window preemption and 90 s
   timer, `AT+AUTH` retry under 600 ms DTIM.
4. **BLE compatibility and dual-core OTA**: upgrading an already-bonded
   official v1.0.0 Android/iOS/Flutter app and nRF Connect device (Service
   Changed / Database Hash refresh, MTU 23 and normal negotiation), SMP v1 /
   ECHO / BOOTLOADER_INFO, dual-core (App+Net) BLE OTA, production full-slot
   stranger disconnect without bond eviction, debug overwrite policy.
5. **Runtime resources and power**: stack high-water marks (`audio` 30720,
   `clip_maint` 3072, `bt_rx` 3072, `sys_work_q` 3072, `wifi_worker` 6144,
   `supplicant` 9216), watchdog behavior over >4 minutes, idle/SD power-off
   current.

## Troubleshooting

`AT+WIFI?` and `AT+WSTA?` show what the Wi-Fi is doing. The field
`last_error` is kept for compatibility but currently always returns `""`; use
`AT+WSTA=diag` (`supp`, `ev`, `calls`, `fault`, `resetreas`) to diagnose.
The common cases are in the [Device FAQ](faq.md#wi-fi-does-not-come-on).

- A UDP client in STA mode gets no replies: send `AT+AUTH=<token>` first from
  the same socket, using the token returned by `AT+WSTA=<ssid>,<psk>` or
  `AT+WSTA=on` (the SDK does this with `token=`).
- `AT+WSTA=<ssid>,<psk>` answers `64-hex PSK not supported, use 8-63 chars`:
  use an 8–63 character passphrase.
- Commands over LAN UDP answer `Not allowed over UDP`: they are BLE/USB-only
  (see the allowlist above).
- A card that was never formatted shows no sessions and cannot record: run
  `AT+FORMAT` (this branch never auto-formats on mount).
- A reset interrupted during its SD phase parks as `MISMATCH`: re-issue the
  explicit `AT+PAIR=reset` / `AT+FACTORY=confirm` to confirm the card now
  present.
