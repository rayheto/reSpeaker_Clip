# Wi-Fi AP and UDP transfer

The firmware starts Wi-Fi only through `AT+WIFI=on` while idle. It returns the
AP SSID, password, IP (`192.168.4.1`), and UDP port (`8089`). Do not hard-code
the returned SSID/password in a new client.

`AT+WIFI=off` stops the AP. Recording and Wi-Fi AP are mutually exclusive. The
AP uses the nRF7002 on 5 GHz; check host adapter and channel support before
diagnosing a transfer failure.

## Hardened router-mode contract (branch `feat/wifi-sta-router-mode-secure`)

Based on official v1.0.0 (`8d85ac5`); command protocol official, security
model own.

- BLE/USB-only: `AT+WSTA` except `off|0`, `AT+WSCAN`, `AT+UDP`, `AT+WIFI=on|?`,
  `AT+FORMAT`, `AT+DELETE`, `AT+PURGE`, `AT+GC`, `AT+PAIR`, `AT+FACTORY`,
  `AT+LOG`, `AT+USB`, `AT+DFU`, `AT+REBOOT`, `AT+SN`, `AT+NAME`, `AT+MODE`,
  `AT+TIME`, `AT+AUTODEL`, `AT+MARK`, `AT+BRIGHTNESS` (`Not allowed over UDP`).
  UDP allowlist: `AT+AUTH`, `AT+LIST`, `AT+MARKS`, `AT+DOWNLOAD`, `AT+CANCEL`,
  `AT+GSTAT`, `AT+BATT`, `AT+STORAGE`, `AT+DEVICE`, `AT+VERSION`, `AT+STOP`,
  `AT+PAUSE`, `AT+RESUME`, `AT+WIFI=off|0`, `AT+WSTA=off|0`, `AT+START=rtc`.
- STA UDP requires `AT+AUTH=<16hex>` from the exact `(IP, port)` as the first
  datagram; token = STA session token (`AT+WSTA` reply, `token` +
  `auth_required:true`) or persistent sync token (`AT+UDP=<ip>,<port>` reply
  once, only from the configured server IP). Wrong/missing/conflicting tokens
  are dropped silently. AP mode needs no AUTH.
- `AT+WSTA=on` on a running session returns/rotates the token; `AT+WSTA?`
  returns `configured`/`auth_bound` only; `AT+WSTA=clear` clears STA creds
  and auto-sync without SD; 64-hex PSK rejected; connect budget 58 s
  (2×20 s assoc + 15 s DHCP), STA PS 600 ms (`AT+WSTA=ps0` disables), idle
  300 s / low-battery 30 s / VBUS stays up; announcements 50/350/650 ms with
  no token.
- `AT+PAIR=reset`/`AT+FACTORY=confirm` reply pending, wipe STA/UDP creds first,
  and format SD only for the confirming boot; pending gate allows only
  `AT+REBOOT`/`AT+PAIR=reset`/`AT+FACTORY=confirm|yes`.
- `CONFIG_LOG_RUNTIME_FILTERING=n`; only ten compiled `LOG_ERR` sites;
  `AT+LOG=info|debug` cannot emit INFO/DBG; `wifi_get_last_error()` is `""`.
- FATFS no auto-format (`CONFIG_FS_FATFS_MOUNT_MKFS=n`): blank/exFAT cards
  need explicit `AT+FORMAT`; `storage_probe_media` is disk-layer only
  (`DISK_STATUS_NOMEDIA`/`-ENODEV` = absent, timeout/`-EIO` = error/park).
- GATT 4 optional features off (Device Name not writable, Read Multiple /
  filter accept list off; handle layout official); mcumgr 3 compatibility
  items restored; SMP GATT encrypted; active MTU exchange restored; Prod
  single bond cannot be overwritten by a stranger (debug overwrite enabled).

## UDP frames

All integer fields are little-endian.

| Frame | Value | Layout |
|---|---:|---|
| DATA | `0x01` | type, seq:u16, len:u16, payload_crc32:u32, payload |
| FILE_ACK | `0x03` | type, result (`0` OK, `1` NACK) |
| FILE_START | `0x10` | type, name length, logical name, size:u32 |
| FILE_END | `0x11` | type, full-file CRC32:u32 |
| TRANSFER_DONE | `0x12` | type, session length, session, count:u32 |
| AT response | `0x20` | type, JSON length:u16, JSON |
| Heartbeat | `0x30` | type, timestamp:u32 |

Send AT commands as a plain UDP datagram. The server learns the client address
from every datagram. Check each DATA payload CRC32; write only verified data.
After FILE_END, compare the accumulated file CRC32 and size, then send FILE_ACK.
NACK makes firmware retransmit the file.

## Host automatic handoff

The SDK can start Wi-Fi via BLE, join the AP on the host, verify `AT+GSTAT` over
UDP, and then transfer on Wi-Fi. The host backend is platform-specific:

| OS | Tool |
|---|---|
| Linux | NetworkManager `nmcli` |
| macOS | `networksetup` |
| Windows | `netsh wlan` |

The web browser cannot change host Wi-Fi; `clip.web` asks its local Python
backend to perform the handoff. Do not expose that local service without access
control.
