---
description: "Every AT command of the reSpeaker Clip firmware with its arguments, JSON replies and errors: recording, sessions, transfers, Wi-Fi, USB, settings, system."
---

# AT Command Reference

Every registered command of the Clip firmware, in the grammar of
[the protocol overview](index.md): `AT+XXX` (execute), `AT+XXX=<args>` (set),
`AT+XXX?` (read). Responses are JSON — success is `{"ok":true,"data":{...}}`,
failure is `{"ok":false,"msg":"..."}`. File data itself is not part of this
page: see [BLE File Transfer](ble-file-transfer.md) and
[UDP File Transfer](udp.md).

> **Branch notice — Hardened & Authenticated Router Mode.** This branch
> (`feat/wifi-sta-router-mode-secure`) is based on the official **v1.0.0**
> release (`8d85ac5`) and is a **security-hardened edition of the official
> Router Mode (Wi-Fi STA)**. The **command protocol is official v1.0.0**
> (`AT+WSTA`, `AT+WSCAN`, `AT+UDP`, `AT+WIFI`, and the official SDK method
> names/signatures); the **security model is ours**: `AT+AUTH=<16hex>` binds
> the UDP peer `(IP, port)`, session and sync tokens are separate, a minimal
> UDP allowlist keeps configuration/management/destructive commands on
> BLE/USB only, AP mode needs no `AT+AUTH` but keeps the allowlist, logs and
> errors redact credentials/tokens, `AT+PAIR=reset`, `AT+FACTORY=confirm` and
> a new BLE bond erase STA/UDP credentials, and `AT+WSTA=clear` clears the
> saved router without touching the SD card. See
> [Wi-Fi — Hardened branch](../guide/wifi.md#hardened-branch-security-model-and-boundaries)
> for the full model, compatibility boundaries and the S5 on-device checklist.

## Transport policy (hardened branch)

Commands are no longer interchangeable across all three transports:

- **BLE and USB CDC** accept every registered command except `AT+AUTH`
  (UDP-only; over BLE/USB it answers `{"ok":false,"msg":"Not allowed"}`).
- **LAN UDP** (router mode requires `AT+AUTH=<16hex>` first; AP mode needs
  no `AT+AUTH` but keeps the same allowlist) accepts only: `AT+AUTH=<16hex>`
  (SET only; the handler is UDP-only),
  `AT+LIST`, `AT+MARKS`, `AT+DOWNLOAD`, `AT+CANCEL`, `AT+GSTAT`, `AT+BATT`,
  `AT+STORAGE`, `AT+DEVICE`, `AT+VERSION`, `AT+STOP`, `AT+PAUSE`,
  `AT+RESUME`, `AT+WIFI=off|0`, `AT+WSTA=off|0`, `AT+START=rtc`.
- Any other command sent over UDP answers
  `{"ok":false,"msg":"Not allowed over UDP"}`. That includes `AT+WSTA=<ssid>,<psk>`,
  `AT+WSTA=on|clear|scan|diag|ps`, `AT+WSTA?`, `AT+WSCAN`, `AT+UDP`,
  `AT+UDP?`, `AT+WIFI=on|?`, `AT+FORMAT`, `AT+DELETE`, `AT+PURGE`, `AT+GC`,
  `AT+PAIR`, `AT+FACTORY`, `AT+LOG`, `AT+USB`, `AT+DFU`, `AT+REBOOT`,
  `AT+SN`, `AT+NAME`, `AT+MODE`, `AT+TIME`, `AT+AUTODEL`, `AT+MARK`,
  `AT+BRIGHTNESS`.
- In router mode an unauthenticated, wrong-token or conflicting-source
  datagram is dropped silently before any reply is built. `AT+AUTH` and
  `AT+WSTA` responses carry the payloads shown below; the token fields are
  redacted by the SDK repr/error/CLI output.

## Command Types (EXEC, SET, GET)

### EXEC Commands (No Parameters)
Format: `AT+XX`

Execute an operation or retrieve status:
- `AT+GSTAT` - Get device status
- `AT+DEVICE` - Get device name
- `AT+VERSION` - Get version info
- `AT+START` - Start recording (uses current mode)
- `AT+STOP` - Stop recording
- `AT+MARK` - Add bookmark
- `AT+PAUSE` - Pause recording
- `AT+RESUME` - Resume recording
- `AT+CANCEL` - Cancel transfer
- `AT+LIST` - List sessions (the default page)
- `AT+FORMAT` - Format SD card
- `AT+POWEROFF` - Power off device
- `AT+REBOOT` - Reboot device
- `AT+DFU` - Reboot into MCUboot DFU/recovery mode
- `AT+BATT` - Battery status (same as `AT+BATT?`)
- `AT+STORAGE` - SD card storage statistics
- `AT+GC` - Clean up empty session leftovers (on demand)
- `AT+PURGE` - Delete every recording on the card (synced or not)
- `AT+WSCAN` - Scan both bands and list the strongest networks (page 1) — *experimental in 1.0.0*

### SET Commands (With Parameters)
Format: `AT+XX=<value>`

Set configuration or execute with parameters:
- `AT+MODE=<normal|enhanced>` - Set recording mode (`AT+START=<mode>` additionally accepts the legacy alias `merge`)
- `AT+BRIGHTNESS=<0-255>` - Set OLED brightness
- `AT+TIME=<unix_ts>` - Set system time
- `AT+PAIR=<reset>` - Reset BLE pairing (clears bonds, erases the card, reboots)
- `AT+NAME=<name>` - Set the user-defined device name (`CLEAR` resets it)
- `AT+WIFICFG=<channel>:<country>` - Wi-Fi channel and regulatory domain
- `AT+SN=<sn>[,<mac>]` - Write product serial number (rewrite needs the MAC)
- `AT+FACTORY=<confirm>` - Factory reset
- `AT+START=<mode>` - Start recording with mode override
- `AT+DELETE=<session>` - Delete session
- `AT+LIST=<session>` - List session details (and the files, paginated: `<session>?<page>&<per_page>`)
- `AT+MARKS=<session>` - Get session bookmarks (bare `AT+MARKS` answers `Missing session_id`)
- `AT+DOWNLOAD=<session/file>` - Start the transfer (bare `AT+DOWNLOAD` answers `Missing session_id`)
- `AT+WIFI=<on|off>` - Start/stop Wi-Fi AP
- `AT+WSTA=<ssid>,<psk>` - Join a router (STA mode); `on`/`off`/`clear`/`scan`/`diag`/`ps<ms>` variants (BLE/USB only on this hardened branch) — *experimental in 1.0.0*
- `AT+UDP=<ip>,<port>` - Sync server for phone-less LAN sync; `auto,<0|1>` / `off` variants (BLE/USB only) — *experimental in 1.0.0*
- `AT+AUTH=<16hex>` - Authenticate the UDP peer with the STA session or sync token (UDP only)
- `AT+USB=<on|off>` - Enable/disable USB CDC+MSC
- `AT+LOG=<off|info|debug>` - Set SD log backend level
- `AT+AUTODEL=<days|off>` - Auto-delete policy (stored and reported; nothing is deleted — see 3.3.6)

### GET Commands (Query)
Format: `AT+XX?`

Query current configuration:
- `AT+DEVICE?` - Get device name
- `AT+NAME?` - Get user-defined device name
- `AT+MODE?` - Get current mode
- `AT+BRIGHTNESS?` - Get OLED brightness
- `AT+TIME?` - Get current time
- `AT+PAIR?` - Get pairing status
- `AT+SN?` - Get serial number + device MAC
- `AT+WIFI?` - Get Wi-Fi status (AP or STA, with `mode`, `supp`, `last_error`)
- `AT+WSTA?` - Get Wi-Fi STA status (`configured`/`auth_bound`; never the PSK or token)
- `AT+UDP?` - Get the sync server configuration (`has_token`, never the token)
- `AT+USB?` - Get USB status
- `AT+LOG?` - Get SD log backend status
- `AT+AUTODEL?` - Get the auto-delete policy
- `AT+STORAGE?` - SD card storage statistics
- `AT+LIST?<page>&<per_page>` - List sessions, paginated
- `AT+MARKS=<session>?<page>&<per_page>` - Bookmarks of a session, paginated
- `AT+WIFICFG?` - Wi-Fi channel and regulatory domain
- `AT+WSCAN?<page>` - A page of the networks found by the last `AT+WSCAN`

## JSON Message Format

All responses use JSON with consistent structure:

**Success with data:**
```json
{
  "ok": true,
  "data": {
    "key": "value"
  }
}
```

**Success without data:**
```json
{
  "ok": true
}
```

**Error:**
```json
{
  "ok": false,
  "msg": "Error message description"
}
```

**Note:** File transfer progress is communicated via binary frames on the File Data characteristic ([Section 4](ble-file-transfer.md)), not as JSON responses.

## Status Commands

### AT+GSTAT - Get Device Status

Get current device state and information.

**Request:**
```
AT+GSTAT
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "state": "IDLE",
    "recording": false,
    "session": null,
    "duration": 0,
    "battery": 85,
    "charging": true,
    "temp": 26,
    "voltage": 3980,
    "mode": "normal",
    "bitrate": 32000,
    "free_space": 1024,
    "device": "Clip"
  }
}
```

**Fields:**
- `state`: Device state — `UNINITIALIZED` (only during boot), `IDLE`, `RECORDING`, `PAUSED`, `WIFI_SYNC`. `TRANSMITTING`, `ERROR` and `OTA` exist in the firmware's state enum but are never entered: a download does not change the state
- `recording`: Whether actively recording (true/false)
- `session`: Current session ID or null — **reported only while recording**; after stop it is `null` (the last id is kept internally for the stop notification only)
- `duration`: Current recording duration in seconds — only while recording; `0` when stopped
- `battery`: Battery percentage (0-100)
- `charging`: Charging status (true/false). Reads false when the battery is full even with USB attached — VBUS presence gates power-off, not this field
- `temp`: Battery temperature in °C (NTC via NPM1300)
- `voltage`: Battery voltage in mV
- `mode`: Recording preset (normal/enhanced)
- `bitrate`: Bitrate configured for the current preset (`CONFIG_CLIP_NORMAL_BITRATE` or `CONFIG_CLIP_ENHANCED_BITRATE`, 32000 for both by default). The encoder itself always builds with the enhanced constant.
- `free_space`: Free space in MB
- `device`: Device name string

**Error Cases:**
- Never fails (always returns current state)

### AT+TIME - System Time

Get or set system time (Unix timestamp).

**Request (Set):**
```
AT+TIME=1706918430
```

**Request (Get):**
```
AT+TIME?
```

**Response (Set):**
```json
{
  "ok": true,
  "data": { "time": 1706918430 }
}
```

**Response (Get):**
```json
{
  "ok": true,
  "data": { "time": "2024-02-03T10:00:30Z", "restored": false, "uptime": 3612 }
}
```

> Set echoes the Unix timestamp back in `data.time` (integer); Get returns an
> ISO-8601 string in `data.time`. If time was never set, Get returns
> `{"ok":false,"msg":"Time not set (use AT+TIME=<timestamp>)"}`.
>
> `"restored":true` means the clock was restored from persisted settings at
> boot and no live sync has arrived since: the board has no RTC, so time
> elapsed while powered off is lost and the reported time is stale by the
> power-off duration. **Hosts should answer `restored:true` by pushing
> `AT+TIME=<ts>`** (once; the flag clears) before trusting session
> timestamps. Time is persisted at recording stop and at power-off, so the
> stale amount starts from the last of those, not from the last sync.
>
> `"uptime"` is seconds since boot — a small value on a device that has
> "been on for days" reveals a silent reboot (crash/brownout), which is how
> a stale clock can appear without anyone powering the device off.

**Error Cases:**
- `{"ok":false,"msg":"Missing timestamp"}` / `"Invalid timestamp"` / `"Invalid time"`

### AT+VERSION - Version Information

Get firmware version.

**Request:**
```
AT+VERSION
```

**Response:**
```json
{
  "ok": true,
  "firmware": "0.0.6"
}
```

**Fields:**
- `firmware`: Firmware version string (the only field returned)

### AT+BATT - Battery Status

Get the current battery status (SoC %, charging state, voltage, temperature).

**Request:**
```
AT+BATT
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "battery": 85,
    "soc_raw": 86,
    "charging": true,
    "voltage": 3980,
    "temp": 26,
    "vbus": true,
    "chg_status": 8,
    "chg_error": 0,
    "err_boot": 0,
    "trickle": false,
    "cc": true,
    "cv": false,
    "complete": false,
    "thermal_off": false,
    "i2c_fail": 0
  }
}
```

**Fields:**
- `battery`: Displayed battery percentage (0-100, directionally smoothed fuel-gauge SoC)
- `soc_raw`: Un-smoothed fuel-gauge SoC (0-100). Can be higher than `battery` while the display is rate-limited/re-anchoring; use this for diagnostics and field reports.
- `charging`: Charging status (true/false)
- `voltage`: Battery voltage in mV
- `temp`: Battery temperature in °C (NTC via NPM1300; useful for verifying the charge cutoff)
- `vbus`: USB power present
- `chg_status`: nPM1300 `BCHGCHARGESTATUS` bit mask (decimal): 1 battery detected (unreliable), 2 complete, 4 trickle, 8 CC, 16 CV
- `chg_error`: nPM1300 `BCHGERRREASON` bit mask (decimal) — latched charger-FSM error: 1 NTC sensor, 2 VBAT sensor, 4 VBAT low, 8 VTRICKLE, 16 measurement timeout, 32 charge timeout (7 h), 64 trickle timeout (10 min). A non-zero value with none of 2/4/8/16 set in `chg_status` means the charger is latched off right now. The firmware releases such a latch itself when it is one of the two safety timers with no other bit set (`CONFIG_CLIP_CHARGE_ERROR_RECOVERY`): at most 3 attempts per VBUS session, 30 s apart; a value that stays set after that, or any sensor bit, is left for a human to read — unplug and replug USB clears the latch in hardware
- `err_boot`: first non-zero `chg_error` seen during this boot (0 = none); not persisted across reboots
- `trickle` / `cc` / `cv` / `complete`: charger phase flags (decoded from `chg_status`)
- `thermal_off`: charger disabled by the firmware's thermal gate (45 °C stop / <40 °C resume, RAM flag)
- `i2c_fail`: PMIC I2C read failures counted since boot

> Values come from the battery module's periodic poll (NPM1300 + nRF Fuel Gauge); `AT+BATT` replays the last snapshot, it does not sample on demand (polls every 60 s, on PMIC events, ~3 s after VBUS appears and on UI events). Useful for field/debug thermal monitoring.

### AT+STORAGE - SD Card Storage Info

Get SD card storage statistics: `AT+STORAGE?`, bare `AT+STORAGE` and
`AT+STORAGE=?` all answer the same.

**Request:**
```
AT+STORAGE?
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "mounted": true,
    "total_mb": 15193,
    "free_mb": 14000,
    "used_mb": 1193,
    "used_pct": 7,
    "recorded_mb": 980,
    "unsynced": false
  }
}
```

**Fields:**
- `mounted`: Whether the SD card is currently mounted (see note)
- `total_mb`: Card capacity in MB
- `free_mb`: Free space in MB
- `used_mb`: Used space in MB (`total - free`)
- `used_pct`: Used percentage (0-100)
- `recorded_mb`: Total recorded audio in MB (all sessions)
- `unsynced`: The card holds recordings that were not downloaded yet — the
  state of the "not synced" symbol on the display. Read from a flag the
  device keeps, not from a walk over the card on every query

> When the SD card is idle power-gated (unmounted), the last-known
> `total_mb`/`free_mb` values and the last `unsynced` are reported with
> `"mounted": false`. `total_mb`/`free_mb` of 0 means the card was never
> seen at boot.

> A recording that a reset or an empty battery cut is never stopped, so
> nothing closes its file: the first `AT+LIST` or `AT+DOWNLOAD` that meets
> the session counts the files that reached the card and closes the record.
> It counts as `unsynced` until they are downloaded.

**Error Cases:**
- `{"ok":false,"msg":"SET not supported"}` (`AT+STORAGE=<anything>`)
- `{"ok":false,"msg":"Storage unavailable"}`

---

## Recording Control

### AT+START - Start Recording

Start a new recording session.

**Request:**
```
AT+START=normal
```

**Parameters:**
- `mode`: "normal", "enhanced", or "rtc" (legacy alias: "merge" = enhanced; case-insensitive). Omitted → current mode.
  `rtc` starts a live stream instead of an SD recording — over **BLE** (with
  the File Data characteristic subscribed) or **Wi-Fi UDP** (port `8089`,
  [Section 4.8](ble-file-transfer.md#48-rtc-live-streaming)). While Wi-Fi is up
  (AP or STA), stored SD recordings are refused, but `AT+START=rtc` is allowed
  in normal (non-enhanced) Opus mode — SpeexDSP is bypassed automatically
  without modifying `AT+MODE?` — and `AT+STOP` returns to `WIFI_SYNC`. The
  button cannot start RTC; a button hold-release always starts the SD pipeline.

**Response:**
```json
{
  "ok": true,
  "data": {
    "session": "20240203100000"
  }
}
```

RTC sessions additionally report the mode:

```json
{
  "ok": true,
  "data": {
    "session": "20240203100000",
    "mode": "rtc"
  }
}
```

> `data` contains only the `session` id (an empty object if the id isn't ready yet).

**Error Cases:**
- `{"ok":false,"msg":"invalid mode (normal/enhanced/merge/rtc)"}` (bad mode argument)
- `{"ok":false,"msg":"Battery too low, charge first"}` (critical-battery lockout; recording also refuses over the button — alert vibration and *Cannot Record* / *Battery Low* on the screen). A recording already running stops gracefully when the raw SoC crosses 3% (or 3.45V); the lockout clears on charging/VBUS or recovery to >=8%
- `{"ok":false,"msg":"Already recording or invalid state"}` / `"Audio module busy"` / `"Failed to start recording"`
- `"WiFi active, cannot record"` / `"USB MSC active, disable USB first"` (recording blocked while Wi-Fi/USB active)
- `"RTC requires BLE connected and file data notify enabled"` (RTC mode over
  BLE without a link or without notifications on the File Data characteristic)
- `"RTC over UDP requires WiFi active"` (RTC mode sent over UDP while the
  Wi-Fi is down), `"RTC streaming requires BLE or WiFi UDP"` (RTC mode over
  the USB serial transport, which carries no stream)
- `"RTC start refused (already recording or BLE not ready)"`
- `"Transfer active, stop it first"` (RTC mode only: a file transfer is running.
  The stream and file transfer share the BLE File Data characteristic)
- `"Data reset in progress, wait for the reboot"` — between `AT+PAIR=reset`
  (or `AT+FACTORY=confirm`) and the reboot that follows it; the button is
  refused the same way

> A refused `AT+START=<mode>` leaves the configured mode as it was. The mode
> used to stay switched after a refusal, so the next plain `AT+START` and the
> button recorded with it until a reboot.

**State Change:** IDLE → RECORDING (state broadcast: `"RECORDING"`, or
`"STREAMING"` for RTC sessions)

**Side Effects:**
- Creates new session directory
- Initializes session.json
- Starts audio capture
- Enables button bookmarking

### AT+STOP - Stop Recording

Stop current recording session.

**Request:**
```
AT+STOP
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "session": "20240203100000",
    "duration": 600,
    "frames": 1440000,
    "file_count": 1,
    "total_size": 3600000
  }
}
```

**Fields:**
- `session`: Session ID
- `duration`: Recording duration in seconds
- `frames`: Total audio frames captured
- `file_count`: Number of files in the session (1 for a fresh stop)
- `total_size`: Total bytes of all files

**Error Cases:**
- `{"ok":false,"msg":"No active session"}` — nothing has been recorded since the boot
- `{"ok":false,"msg":"Not recording"}` — a recording ran earlier in this boot and is
  stopped (a second `AT+STOP`, or `AT+STOP` in IDLE)

**State Change:** RECORDING → IDLE

**Side Effects:**
- Finalizes session.json
- Closes all files
- Stops audio capture
- Disables button bookmarking

### AT+MARK - Add Bookmark

Add a bookmark at the current recording position.

**Request:**
```
AT+MARK
```

**Response:**
```json
{
  "ok": true,
  "data": {
    "offset": 123
  }
}
```

**Fields:**
- `offset`: Seconds from session start

> `AT+MARK` takes no argument: the bookmark records only its offset.
> Bookmarks are stored per-session in `marks.bin`.

**Error Cases:**
- `{"ok":false,"msg":"No active session"}` — nothing has been recorded since the boot
- `{"ok":false,"msg":"Not recording"}` — a recording ran earlier in this boot and is
  stopped (bookmarks are only taken while recording or paused)
- `"Still starting, retry"` — in the first moments after `AT+START`, while the audio
  thread is still initialising / `"Failed to get recording stats"`
- `{"ok":false,"msg":"MARK not supported in RTC mode"}` (RTC sessions store nothing
  on-card; checked first, so this is also the answer right after `AT+START=RTC`)

**Side Effects:**
- Writes bookmark to marks.bin
- Sends unsolicited bookmark notification
- Triggers haptic feedback

### AT+PAUSE - Pause Recording

Pause ongoing recording. This pauses **recording only** — it is not a transfer
control (transfers are controlled with `AT+CANCEL`; [Section 4.5](ble-file-transfer.md#45-flow-control)).

**Request:**
```
AT+PAUSE
```

**Response:**
```json
{
  "ok": true,
  "data": { "paused": true }
}
```

**State Change:** RECORDING → PAUSED

**Side Effects:**
- Stops DMIC capture
- Closes current file
- Answers once the microphones are off (up to about 0.3 s later), and only
  then plays the confirmation vibration, so the motor is not recorded
- Keeps session open
- Recording can be resumed with `AT+RESUME`

> **RTC sessions:** pause stops the BLE stream and discards all buffered
> frames, but the microphone pipeline keeps running. Response carries
> `{"paused":true,"stream":true}` and the device state stays RECORDING.

**Error Cases:**
- `{"ok":false,"msg":"Not recording"}` / `"Failed to pause recording"`

### AT+RESUME - Resume Recording

Resume paused **recording** (has no effect on file transfers).

**Request:**
```
AT+RESUME
```

**Response:**
```json
{
  "ok": true,
  "data": { "resumed": true }
}
```

**State Change:** PAUSED → RECORDING

**Side Effects:**
- Creates new file with incremented index
- Resumes DMIC capture
- Continues in same session

> **RTC sessions:** resume restarts the BLE stream from the current frame.
> Response carries `{"resumed":true,"stream":true}`.

**Error Cases:**
- `{"ok":false,"msg":"Not paused"}` / `"Failed to resume recording"`

---

## Sessions and Files

### AT+LIST - List Sessions/Files

List all sessions with pagination, get session details, or list files with pagination.

**Request (All Sessions - First Page):**
```
AT+LIST
```

**Note:** Sessions are sorted newest-first (descending by session ID, which is a timestamp). Sessions are enumerated per request (no persistent cache).

**Request (Paginated Sessions):**
```
AT+LIST?2&10
```

**Request (Session Details):**
```
AT+LIST=20240203100000
```

**Request (Paginated File List):**
```
AT+LIST=20240203100000?1&20
```

**Response (All Sessions - Paginated):**
```json
{
  "ok": true,
  "data": {
    "total": 50,
    "page": 1,
    "per_page": 10,
    "sessions": [
      {"id": "20240203120000", "files": 15, "size": 2621440, "bookmarks": 0},
      {"id": "20240203100000", "files": 30, "size": 5242880, "bookmarks": 5}
    ]
  }
}
```

**Response (Session Details):**
```json
{
  "ok": true,
  "data": {
    "files": 30,
    "size": 5242880,
    "synced": 15,
    "bookmarks": 5,
    "channels": 1,
    "sample_rate": 16000,
    "mode": "mono"
  }
}
```

**Response (Paginated File List):**
```json
{
  "ok": true,
  "data": {
    "total": 200,
    "page": 1,
    "per_page": 10,
    "files": [
      "0001.opus",
      "0002.opus",
      "0003.opus"
    ]
  }
}
```

**Fields:**
- `total`: Total number of items (sessions or files)
- `page`: Current page number (default 1)
- `per_page`: Items per page (default 10; session list caps at 50, file list caps at 20).
  The session list additionally clamps `per_page` to what fits in one response
  (about 12 entries) and reports the value it used — keep paging with the
  returned `per_page` until `page * per_page >= total`
- `sessions`: Array of session objects (session list pagination)
  - `id`: Session ID
  - `files`: Total number of audio files in session
  - `size`: Total bytes of all files
  - `bookmarks`: Number of bookmarks in session
- `files`: Array of file names (file list pagination). A session without files answers a flat summary instead: `{"files":0,"size":0,"synced":0,"bookmarks":0,"channels":0,"sample_rate":0,"mode":""}`
- `synced`: Number of files successfully transferred (only in session details)
- `channels`: Audio channels — currently 1 (mono) for both presets; 2 is reserved (only in session details)
- `sample_rate`: Sample rate in Hz, e.g., 16000 (only in session details)
- `mode`: Audio-layout string written by the recorder — currently `"mono"` (`"stereo"` reserved). It does **not** identify the AT+MODE preset; the firmware currently stores the audio mode, not the normal/enhanced preset. (only in session details)

**Usage Examples:**
```
# List sessions (default: first page, 10 items per page)
AT+LIST
# → Returns {"total":50,"page":1,"per_page":10,"sessions":[...]}

# Get second page of sessions
AT+LIST?2&10
# → Returns sessions 11-20

# Get session details (including synced count and audio format)
AT+LIST=20240203100000
# → Returns files, size, synced, bookmarks, channels, sample_rate for specific session

# List files with pagination (page 1, 10 items per page)
AT+LIST=20240203100000?1&10
# → Returns first 10 files

# Resume transfer from next file after synced count
# If synced=15, resume from file 0016.opus
AT+DOWNLOAD=20240203100000:0016.opus
```

**Error Cases:**
- `{"ok":false,"msg":"Session not found"}` (when listing files) / `"Invalid session ID"` / `"SD card not mounted"` / `"Failed to list sessions"` / `"Response too large"`

### AT+DELETE - Delete Session

Delete a recording session and all its files.

**Request:**
```
AT+DELETE=20240203100000
```

**Response:**
```json
{
  "ok": true,
  "data": { "deleted": true }
}
```

**Fields:**
- `deleted`: `true` once the session directory has been removed

**Error Cases:**
- `{"ok":false,"msg":"Session not found"}` / `"Invalid session ID"` / `"cannot delete active session"` / `"Missing session_id"` / `"SD card not mounted"`
- `"Transfer active"` — the session is currently being downloaded; cancel the
  transfer first (`AT+CANCEL`). Deleting it would free the clusters under the
  transfer thread's open file.

**Side Effects:**
- Deletes the session directory and all its files

### AT+MARKS - Get Session Bookmarks

Retrieve bookmarks for a session. Supports summary and paginated formats.

**Request (Summary):**
```
AT+MARKS=20240203100000
```

**Response (Summary):**
```json
{
  "ok": true,
  "data": {
    "session": "20240203100000",
    "total": 50
  }
}
```

**Request (Paginated, page 1):**
```
AT+MARKS=20240203100000?1&10
```

**Response (Paginated):**
```json
{
  "ok": true,
  "data": {
    "total": 50,
    "page": 1,
    "per_page": 10,
    "bookmarks": [
      {"offset": 30},
      {"offset": 60}
    ]
  }
}
```

**Request (Page 2):**
```
AT+MARKS=20240203100000?2&10
```

**Fields:**
- `session`: Session ID (summary response)
- `total`: Total number of bookmarks
- `page`: Current page number (1-based)
- `per_page`: Items per page (default 20, max 100)
- `bookmarks`: Array of bookmark entries; each entry has only `offset` (seconds from session start). Notes are not stored.

**Pagination Logic:**
- Without `?`: Returns summary with total count
- With `?page&per_page`: Returns specific page
  - Default: page=1, per_page=20
  - Maximum per_page: 100
- Client increments `page` to get next page

**Error Cases:**
- `{"ok":false,"msg":"Missing session_id"}` / `"Invalid session ID"` / `"Failed to get bookmark count"` / `"Failed to get bookmarks"` / `"SD card not mounted"`

### AT+DOWNLOAD - Download File

Start file transfer from device to app. Two modes (the parser only splits on `:`):

**Request (Entire Session):**
```
AT+DOWNLOAD=<session_id>
```

**Request (Single File / Resume):**
```
AT+DOWNLOAD=<session_id>:<filename>
```

**Examples:**
```
# Download all files from session
AT+DOWNLOAD=20250225143000

# Download / resume from a specific file (skips files before it)
AT+DOWNLOAD=20250225143000:0016.opus
```

**Error Cases (before anything starts):**
- `{"ok":false,"msg":"Missing session_id"}` (also bare `AT+DOWNLOAD`) /
  `"Invalid session ID"` / `"Session or file not found"`
- `"Invalid download filename"` unless the file is exactly `NNNN.opus`
- `{"ok":false,"msg":"Data reset in progress, wait for the reboot"}` — between
  `AT+PAIR=reset` / `AT+FACTORY=confirm` and the reboot

> Only the `:` separator is parsed. A `/` separator (`session/file`) is **not**
> supported — use `:` for single-file / resume mode.

**RTC Session Case:**

If the requested session is the active RTC session (`AT+START=RTC`), the
command starts the live stream instead of a file transfer ([Section 4.8](ble-file-transfer.md#48-rtc-live-streaming)):

```json
{
  "ok": true,
  "data": { "state": "streaming", "session": "20250225143000" }
}
```

followed by `STREAM_START` / `STREAM_DATA` frames on the File Data
characteristic — or the same frames over UDP when the stream runs on the
Wi-Fi. The `session:filename` form is rejected for RTC sessions
(`"RTC session has no files"`); `AT+DOWNLOAD` must arrive on the transport
that started the stream (`"RTC stream belongs to another transport"`; over
the USB serial transport `"RTC streaming requires BLE or WiFi UDP"`), and a
download of another session is refused while the stream runs
(`"RTC stream active, stop it first"`).

**Resume Logic:**
1. Client queries session details: `AT+LIST=<session_id>`
2. Response includes `synced` count (e.g., 15 files already transferred)
3. Client calculates next file: `synced + 1` → file 0016.opus
4. Client sends: `AT+DOWNLOAD=<session_id>:0016.opus`
5. Device transfers from 0016.opus onwards

**Response (Start, whole session):**
```json
{
  "ok": true,
  "data": {
    "state": "transmitting",
    "session": "20250225143000",
    "total": 30,
    "bytes": 72000
  }
}
```

**Response (Start, single file / resume):**
```json
{
  "ok": true,
  "data": { "state": "transmitting", "session": "20250225143000", "file": "0016.opus", "total": 30, "bytes": 2400 }
}
```

- `total`: files in the session. `0` only for a session that is **being
  recorded right now** (live sync — the count is unknown until the recording
  stops; nothing is sent while a file is still open). A finished session
  reports its real count, however recently it stopped
- `bytes`: total size of the session — all of its files, in bytes
- `file`: only in the resume form; the file the transfer starts with. A start
  file the session does not have falls back to its last file instead of
  failing

**Binary Frames During Transfer:**

After the start response, the device sends binary frames on the File Data characteristic (`0x6E400004`). See [Section 4](ble-file-transfer.md) for the complete frame protocol specification.

**Data Flow:**
1. Device sends JSON start response on Response characteristic
2. For each file:
   - Device sends `FILE_START` frame (filename + size)
   - Device sends `DATA` frames (file data chunks)
   - Device sends `FILE_END` frame (full-file CRC32)
3. Device sends `TRANSFER_DONE` frame (session_id + the count of files acknowledged — the same frame ends a cancelled or failed transfer; see [Section 4.3](ble-file-transfer.md#transfer_done-frame))
4. Client can resume by sending `AT+DOWNLOAD=session:next_file`

**Disconnect/Resume Flow:**
1. During transfer, BLE disconnects
2. Device automatically cancels transfer
3. Device continues recording (if in RECORDING state)
4. Client reconnects
5. Client sends `AT+DOWNLOAD=session:last_received_file`
6. Transfer resumes from next file

**Re-issue While a Transfer Runs (idempotent):**

`AT+DOWNLOAD` for the session **already streaming over the same transport**
answers `{"ok":true}` with the current progress and changes nothing — hosts
legitimately re-send after a response timeout or UI retry, and interrupting a
running transfer for an identical request would be wrong. A re-issue for a
**different session or different transport** (e.g. the stale-BLE-leg race
during a Wi-Fi handoff) is decided at once with
`"Transfer already in progress"`; so is a re-issue while the transfer is
paused (use `AT+RESUME`). No busy path waits silently.

**AT replies during a BLE download:**

A command sent **into** a running BLE download is answered while the download
runs: the transfer thread steps aside for a reply that is waiting for an ATT
buffer (measured: `AT+GSTAT` one second into a 120 KB download was answered
0.3 s later, with the download still running). It used to hold every buffer
and outrank the AT server thread, so the reply came when the download ended
(6.5 s later on a 73 KB download). The state and mark events
(`{"event":...}`) are not delayed either. Commands that would collide with
the transfer are refused at once (`"Transfer already in progress"`,
`"Transfer active"`). Over UDP (Wi-Fi) the AT reply does not share a buffer
with the file stream.

**Error Cases:**
- `{"ok":false,"msg":"Transfer already in progress"}` (immediate — see above) / `"Session or file not found"`
- `"Missing session_id"`, `"Invalid session ID"`, or `"DOWNLOAD argument too long"`
- `"Invalid download filename"` unless the resume file is exactly
  `NNNN.opus`, from `0001.opus` through the configured maximum chunk index
- `"RTC stream active, stop it first"` — an RTC session is active; stop the
  stream before downloading a file
- `"Transfer active, stop it first"` — RTC download attempted while a file
  transfer runs
- `"Transport not available"` / `"No transport available"` — no connected
  transport to send on
- `"File data notification not enabled"` (BLE) — subscribe to the File Data
  characteristic first
- `"SD card not mounted"` / `"Failed to start transfer"` / `"Failed to start RTC stream"`

**State Change:** none — the device state stays as it was. The `"state":"transmitting"` of the response is the transfer's own status, not the device state

### AT+CANCEL - Cancel Transfer

Cancel an ongoing file transfer.

**Request:**
```
AT+CANCEL
```

**Response:**
```json
{
  "ok": true,
  "data": { "canceled": true }
}
```

**State Change:** none — a transfer does not change the device state

**Side Effects:**
- Closes file
- Discards progress

**Error Cases:**
- `{"ok":false,"msg":"No active transfer"}` / `"Failed to cancel transfer"`

---

## Storage Management

### AT+FORMAT - Format SD Card

Format the SD card using FATFS. Deletes all recordings.

On this hardened branch FATFS **never auto-formats on mount**: boot, mount and
media probing do not write the card (`CONFIG_FS_FATFS_MOUNT_MKFS=n` +
`FS_MOUNT_FLAG_NO_FORMAT`). A blank, unformatted or exFAT card must be
formatted explicitly with this command (or by a confirmed reset). The format
path powers and initialises the card itself, so it also works on a card that
was never mounted.

**Request:**
```
AT+FORMAT
```
(BLE/USB only; refused over UDP with `Not allowed over UDP`.)

**Response:**
```json
{
  "ok": true
}
```

**Error Cases:**
- `{"ok":false,"msg":"SD card not mounted"}` — no card / disk init `-ENODEV`
- `{"ok":false,"msg":"Recording or transfer active, stop first"}` — formatting
  unmounts the card and runs `f_mkfs`; it is refused while a recording or a
  file transfer still owns it. The FS log backend is stopped automatically
  before the format.
- `{"ok":false,"msg":"Format failed"}` — `f_mkfs` did not succeed
- `{"ok":false,"msg":"USB MSC active, disable USB first"}` — the card is
  mounted on the host

### AT+AUTODEL - Auto-Delete Policy

Reads and stores the auto-delete policy. Every firmware up to v0.1.4 accepted
the command and the Python SDK still sends it, so it is kept — and as it
always was, **the value is stored and reported and nothing is deleted**:
enforcing the policy was never implemented. Sessions are deleted by the host
after a verified sync (`AT+DELETE`), or reclaimed by `AT+GC`.

**Request (Set):**
```
AT+AUTODEL=7
AT+AUTODEL=off
```

**Request (Query):**
```
AT+AUTODEL?
```

**Response (Set, days):**
```json
{ "ok": true, "data": { "autodel": 7 } }
```

**Response (off, and to every query while off):**
```json
{ "ok": true, "data": { "autodel": "off" } }
```

**Parameters:**
- `0`–`30`: days (an integer; `off` and `-1` both turn it off)
- Case-insensitive (`OFF`); bare `AT+AUTODEL` is a query

**Error Cases:**
- `{"ok":false,"msg":"Missing autodel value"}` / `"Invalid autodel value"`
- `"Auto-delete must be 0-30 days or off"` / `"Failed to save setting"`

---

## Device Settings

### AT+MODE - Recording Mode

Set recording mode preset.

**Request (Set):**
```
AT+MODE=enhanced
```

**Request (Get):**
```
AT+MODE?
```

**Response (Set/Get):**
```json
{
  "ok": true,
  "data": { "mode": "enhanced" }
}
```

**Valid Values:** "normal", "enhanced"

**Mode Presets:**
- **Normal**: Mono (L+R merged); **SpeexDSP bypassed** (no noise suppression/dereverb); merge + high-pass + integer AGC; 32kbps, complexity 1; segments 60s (syncing) / 300s (idle)
- **Enhanced**: Mono (L+R merged); **SpeexDSP noise suppression + dereverb enabled** (when `noise_suppress > 0`); merge + high-pass + integer AGC; 32kbps, complexity 1; segments 60s (syncing) / 300s (idle)

Both presets are mono, and the encoder always builds with `CONFIG_CLIP_ENHANCED_BITRATE`/`COMPLEXITY`; the normal constants only appear in the `bitrate` that `AT+GSTAT` reports for `normal`. A mode change takes effect at the next recording start (the Speex enable is latched in `audio_start_recording_internal`), not mid-recording. Bitrate/complexity cannot be changed at runtime.

**Error Cases:**
- `{"ok":false,"msg":"Missing mode value"}` (bare `AT+MODE=`)
- `{"ok":false,"msg":"Mode must be normal or enhanced"}`

### AT+BRIGHTNESS - OLED Brightness

Get or set the OLED display brightness (contrast). The value is saved to NVS and applied automatically on every boot.

**Request (Set):**
```
AT+BRIGHTNESS=<value>
```

**Request (Query):**
```
AT+BRIGHTNESS?
```

**Response (Set):**
```json
{
  "ok": true,
  "data": { "brightness": 200 }
}
```

**Response (Query):**
```json
{
  "ok": true,
  "data": { "brightness": 128 }
}
```

**Parameters:**
- `brightness`: Integer 0–255 (0 = dimmest, 255 = maximum brightness, default = 32)

**Error Cases:**
- `{"ok":false,"msg":"Brightness must be 0-255"}` / `"Invalid brightness"` / `"Missing brightness value"`

### AT+DEVICE - Device Name

Get the device name and identifiers.

**Request:**
```
AT+DEVICE
```

**Request (Query):**
```
AT+DEVICE?
```

**Response:**
```json
{
  "ok": true,
  "device": "Clip A1B2",
  "dev": "0a1b2c3d4e5f6071",
  "sn": "SC24A03100012"
}
```

**Fields:**
- `device`: BLE device name (`Clip XXXX`, suffix = last 4 hex of the chip id)
- `dev`: the chip's 64-bit FICR device id as 16 lowercase hex chars — unique per
  chip, stable across firmware updates and re-flashing; the id a sync server
  sees in announcements (`AT+UDP`). Empty/`"unknown"` is never expected.
- `sn`: factory serial number (`AT+SN`), empty if never written

### AT+NAME - User-Defined Device Name

Set or query a user-defined device name. This is stored persistently and survives reboots. It does not change the BLE name (`Clip XXXX`) or the access point's network name (`ClipAP_XXXX`). It is the DHCP hostname the device sends when it joins a router, so the router lists it under this name: letters and digits kept, every other character a dash (`Clip 828B` → `Clip-828B`). Without a device name the BLE name is used.

**Request (Set):**
```
AT+NAME=My Clip
```

**Request (Clear):**
```
AT+NAME=CLEAR
```

**Request (Query):**
```
AT+NAME?
```

**Response (Set):**
```json
{
  "ok": true,
  "data": {"name": "My Clip"}
}
```

**Response (Query):**
```json
{
  "ok": true,
  "data": {"name": "My Clip"}
}
```

**Response (Empty):**
```json
{
  "ok": true,
  "data": {"name": ""}
}
```

**Validation Rules:**
- Length: 1–247 bytes — the name shares the limit of the command that carries it (`AT+NAME=` takes 8 of its 255 bytes)
- Allowed: printable UTF-8 characters (letters, digits, CJK, spaces, `-`, `_`, etc.)
- Not allowed: control characters (0x00–0x1F), empty string
- Surrounding quotes (`"..."`) are stripped from the argument, so `AT+NAME="My Clip"` is equivalent to `AT+NAME=My Clip`
- `AT+NAME=CLEAR` removes the name (sets to empty) and answers `{"ok":true,"msg":"Name cleared"}`

**Error Cases:**
- `{"ok":false,"msg":"Missing name"}` / `"Invalid characters"` / `"Name cannot be empty"` / `"Save failed"`

---

## Wi-Fi and LAN Sync

### AT+WIFI - Wi-Fi AP Control

Control the Wi-Fi Access Point for local file transfer.

**Request (Start):**
```
AT+WIFI=on
```

**Request (Stop):**
```
AT+WIFI=off
```

**Request (Query):**
```
AT+WIFI?
```

**Response (Start):**
```json
{
  "ok": true,
  "data": {
    "ssid": "ClipAP_A1B2",
    "password": "aB3xK9mQ",
    "ip": "192.168.4.1",
    "port": 8089,
    "mode": "ap"
  }
}
```

**Response (Stop):**
```json
{
  "ok": true,
  "data": { "wifi": "off" }
}
```

> **Transport (hardened branch):** `AT+WIFI=on` and `AT+WIFI?` are
> **BLE/USB-only**; over UDP they answer `{"ok":false,"msg":"Not allowed over UDP"}`.
> `AT+WIFI=off|0` is also accepted over UDP once the peer is authenticated
> (STA: `AT+AUTH`; AP: no `AT+AUTH` required). A query while STA is running
> does not return the AP password.

> Sent over UDP, the reply would travel over the Wi-Fi it turns off. It goes
> out first and the teardown follows it 300 ms later, so over UDP the reply
> means *accepted*: a client that has to know asks `AT+WIFI?` over BLE.

**Response (Query):**
```json
{
  "ok": true,
  "data": {
    "running": true,
    "ssid": "ClipAP_A1B2",
    "password": "aB3xK9mQ",
    "ip": "192.168.4.1",
    "port": 8089,
    "connected": true,
    "mode": "ap",
    "last_error": ""
  }
}
```

**Response (Query, Wi-Fi off):**
```json
{
  "ok": true,
  "data": { "running": false, "mode": "ap", "supp": "none", "last_error": "" }
}
```

**Fields:**
- `ssid`: Wi-Fi SSID (ClipAP_XXXX, last 4 hex of chip ID)
- `password`: WPA2 password — **per-device, randomly generated at first boot**
  (8 printable characters, persisted in settings; read via `AT+WIFI?` over BLE).
  There is no universal default; a device that lost its settings generates a new one
- `ip`: AP IP address (192.168.4.1)
- `port`: UDP transfer port (8089)
- `running`: Whether AP is active
- `connected`: Whether a client is connected
- `mode`: `"ap"` (this command) or `"sta"` (see [AT+WSTA](#atwsta---wi-fi-sta-join-a-router))
- `supp`: wpa_supplicant state of the interface (`SCANNING`, `COMPLETED`, `none` = interface down)
- `last_error`: retained for reply compatibility, but `wifi_get_last_error()`
  currently always returns `""` on this branch. The field is therefore always
  empty; use `AT+WSTA=diag` (`supp`, `ev`, `calls`, `fault`, `resetreas`) for
  diagnosis. Because failure messages are formatted with this empty string,
  they can show empty parentheses (`Failed to connect ()`).

All fields are additive: a host written for the pre-STA firmware can ignore
`mode`, `supp` and `last_error`. In STA mode `AT+WIFI?` omits `password`.

**State Change:** IDLE → WIFI_SYNC (on), WIFI_SYNC → IDLE (off)

**Constraints:**
- Cannot start Wi-Fi while a recording runs **or is paused** — both keep the
  codec state the Wi-Fi bring-up needs; the answer is
  `"Cannot start WiFi in current state"`. Stop the recording first
- Cannot start recording while Wi-Fi is active
- `AT+WIFI=on` always means **AP mode**: a running STA session is torn down first

**Auto-off:** on battery the Wi-Fi closes 5 minutes after the last
authenticated non-heartbeat UDP command or file frame, or an AP client joining
or leaving (`CONFIG_CLIP_WIFI_IDLE_TIMEOUT_S`, 300; 0 disables). It is the
same rule with a client associated and in STA mode
([AT+WSTA](#atwsta---wi-fi-sta-join-a-router)). While USB VBUS/charging
supplies the device the Wi-Fi stays up. Below the battery floor (raw
fuel-gauge SoC < 15 % or measured voltage < 3500 mV while discharging; the
charger/VBUS bypasses both floors) an open session closes 30 s after its last
use; a transfer or active UDP RTC stream in progress finishes first.
`AT+WSTA=diag` counts these switch-offs as `idle_offs`. The device sends
`{"event":"wifi","status":"off"}` when it closes by itself.

**Bring-up robustness:** every Wi-Fi start power-cycles the nRF7002. The first
power-on after a long idle can miss the bus driver's fixed handshake windows;
the firmware then retries once with a full RPU cold boot (~3 s more) instead
of failing.

**The BLE link during a Wi-Fi session:** for as long as the Wi-Fi is up the BLE
link runs on a relaxed timing (75–112.5 ms connection interval, 16 s
supervision timeout). A Wi-Fi start on a link that is not yet on that timing
changes it first — about 2 s longer on a connection younger than 5 s, where
Zephyr holds the parameter request back. The link can still be lost while the
nRF7002 is powered (a few percent of the starts, not resolved): then the
reply to `AT+WIFI=on` never arrives although the Wi-Fi comes up — reconnect
and ask `AT+WIFI?`. The same holds for `AT+WSTA=on` and `AT+WSTA=<ssid>,<psk>`.

**Error Cases:**
- `{"ok":false,"msg":"Missing argument (on/off)"}` / `"Invalid argument (use on/off)"`
- `"Cannot start WiFi in current state"` / `"Failed to start WiFi AP"` /
  `"Failed to stop WiFi AP"` / `"Failed to start STA"` / `"Failed to stop WiFi"`
- `{"ok":false,"msg":"Battery too low, charge first"}` — `AT+WIFI=on` and
  `AT+WSTA` are refused while discharging below
  `CONFIG_CLIP_WIFI_MIN_BATTERY_PERCENT` (default 15%, raw gauge SoC) or
  `CONFIG_CLIP_WIFI_MIN_BATTERY_MV` (default 3500 mV). Charging / USB VBUS
  bypasses both floors; an AP that is already running is reported with its
  credentials (no teardown).
- `"Not allowed over UDP"` — `AT+WIFI=on` or `AT+WIFI?` sent over Wi-Fi UDP.
- `"WiFi busy"` — an `AT+WIFI=off` arrived while a bring-up was still queued
  or in flight. The OFF was dropped (a newer ON supersedes it), not failed;
  wait for the AP to come up, then turn it off.
- `"WiFi start timed out"` — bring-up did not finish within 40 s (radio in a
  bad state); the AP is not up. Failure/success is judged from the AP's
  actual state at response time, so `ok:true` always means the SSID is
  connectable.

### AT+WSTA - Wi-Fi STA (join a router)

> **Hardened branch notice.** Based on official v1.0.0 (`8d85ac5`); command
> syntax stays official, the LAN security model is ours (`AT+AUTH=<16hex>`,
> token in `AT+WSTA` replies, BLE/USB-only configuration, UDP allowlist).
> See [Wi-Fi — Hardened branch](../guide/wifi.md#hardened-branch-security-model-and-boundaries).

> **Experimental in 1.0.0** — not part of the release's acceptance test: try it, but do not depend on it in production yet ([release notes](../release_notes/v1.0.0.md#experimental)).

`AT+WIFI` makes the Clip an Access Point that the phone joins. `AT+WSTA` is the
alternative: **the Clip joins the user's router** as a station, phone and Clip
share the LAN, and the phone keeps its internet connection (phones drop an AP
that has no internet). The UDP protocol is unchanged — same port (8089), same
frames — only the device address differs (leased by the router). To pick the
network from a list instead of typing its name, [`AT+WSCAN`](#atwscan---networks-in-range-choose-a-router-from-a-list)
(BLE/USB only) lists what is in range.

On this hardened branch every `AT+WSTA` form except `off`/`0` is **BLE/USB
only**; `AT+WSTA=off` is also accepted over authenticated UDP. Joining or
reconnecting returns a 16-hex STA session `token` and `auth_required:true`;
the LAN UDP peer must then authenticate with `AT+AUTH=<token>` from the same
socket before any other UDP command is accepted.

**Request (connect with credentials):**
```
AT+WSTA=<ssid>,<psk>
```

**Request (reconnect with the saved credentials, or re-fetch/rotate the token):**
```
AT+WSTA=on
```

**Request (leave the router — `AT+WIFI` is AP mode again):**
```
AT+WSTA=off
```

**Request (clear saved STA credentials without touching the SD card):**
```
AT+WSTA=clear
```

**Request (diagnostics):**
```
AT+WSTA=scan
AT+WSTA=diag
```

**Request (power-save stay-awake time):**
```
AT+WSTA=ps600
```

`ps<ms>` sets how long the station stays awake after a transmit — the 802.11
power-save behaviour of the router session. `0` disables power save
(`AT+WSTA=ps0` applies it to the live session); the range is 0–10000 ms, the
default 600 ms (`CONFIG_CLIP_STA_PS_TIMEOUT_MS`). It answers
`{"ok":true,"data":{"ps_timeout_ms":600}}`.

**Request (Query, BLE/USB only):**
```
AT+WSTA?
```

**Response (connect / reconnect / `AT+WSTA=on`):**
```json
{
  "ok": true,
  "data": {
    "mode": "sta",
    "ssid": "ASUS",
    "ip": "192.168.199.196",
    "port": 8089,
    "auth_required": true,
    "token": "<16hex>"
  }
}
```

**Response (Query):**
```json
{
  "ok": true,
  "data": {
    "running": true,
    "mode": "sta",
    "ssid": "ASUS",
    "ip": "192.168.199.196",
    "port": 8089,
    "supp": "COMPLETED",
    "last_error": "",
    "configured": true,
    "auth_bound": false
  }
}
```
When not running the same query omits `ip`/`port` and reports
`"running":false`, `mode` (`"sta"` or `"ap"`), the configured `ssid`, `supp`,
`last_error`, `configured` and `auth_bound`.

**Fields:**
- `ssid`: the router SSID that was configured
- `ip`: address leased by the router's DHCP — use this as the UDP target
- `port`: UDP transfer port (8089)
- `auth_required` (connect/reconnect): `true` for a STA session on this branch
- `token` (connect/reconnect): 16-hex STA session token; returned once per
  connect/`on` (redacted from SDK repr/logs and errors)
- `configured` / `auth_bound` (query): saved credentials exist / a UDP peer is
  currently bound. The query **never** returns the PSK or token.

**Semantics:**
- Arguments are split on the **first** comma: an SSID must not contain a
  comma, a PSK may. SSID 1–32 UTF-8 bytes with no control characters, comma,
  `"` or `\`. PSK is empty (open network) or 8–63 printable ASCII characters
  without `"` or `\`; a **64-hex raw PSK is rejected** (`64-hex PSK not
  supported, use 8-63 chars`). A comma-less `AT+WSTA=clear` is the clear
  subcommand; `AT+WSTA=clear,<psk>` is a normal credential command for a
  network named `clear`. Both credential fields are stored as one atomic
  CRC-protected record in settings and survive a reboot.
- A connect typically takes ~10 s (dual-band scan + association + DHCP); the
  firmware waits up to **58 s** (cold boot up to 2 s, up to two 20 s
  association attempts, 15 s DHCP; `CONFIG_CLIP_WIFI_STA_CONNECT_TIMEOUT_S=20`,
  `..._DHCP_TIMEOUT_S=15`) and the SDK allows 60 s. It blocks until it
  succeeds or definitively fails.
- **Idempotent `AT+WSTA=on`.** If STA is already operational, the link is
  kept and the current session token is returned. If a UDP peer is bound and
  no transfer/RTC stream is active, the token is rotated and the old binding
  is revoked; the reply carries the new token.
- `AT+WSTA=clear` (comma-less, BLE/USB only) stops a running STA session,
  clears the saved SSID/PSK and `wifi_auto`, persists zeroed records, and
  answers `{"configured":false,"mode":"ap"}`. It does not touch the SD card
  or the UDP server/token.
- A STA session closes by the same rule as the access point: 5 minutes
  without an authenticated UDP command/file frame on battery, 30 s below the
  battery floor, not on the charger/VBUS. Otherwise it stays up until
  `AT+WSTA=off`, until `AT+WIFI=on|off` switches back to AP mode, or until
  the router drops the device. After an unexpected link loss the worker
  retries 3 rounds with 2 s / 5 s / 10 s back-off
  (`CONFIG_CLIP_WIFI_STA_RECONNECT_MAX=3`), then tears down (and, with
  `AT+UDP=auto,1`, schedules the unattended retry).
- Compatibility: `AT+WIFI` keeps its pre-STA meaning (AP). While a STA
  session is up, `AT+WIFI=on` tears it down and brings up the AP.
- `AT+WSTA=off` over authenticated UDP is answered before the link goes down:
  `{"ok":true,"data":{"mode":"ap"}}` means *accepted*, the teardown follows
  the reply 300 ms later. The session token is cleared.
- Same battery floor as `AT+WIFI=on` (raw gauge SoC 15 % / 3500 mV unless
  charging/VBUS).
- **Recording is refused while a STA session is up**, exactly like the AP:
  `AT+START` answers `{"ok":false,"msg":"WiFi active, cannot record"}` (and
  the button shows *Cannot Record* / *WiFi Is On*). Send `AT+WSTA=off` first; the
  saved credentials reconnect with `AT+WSTA=on` afterwards.
- The reverse holds too: `AT+WSTA` is refused while a recording runs or is
  paused (`"Cannot start WiFi in current state"`).

**Error Cases:**
- `"Usage: AT+WSTA=<ssid>,<psk> | on | off"`, `"No credentials, use AT+WSTA=<ssid>,<psk>"`,
  `"Invalid SSID (1-32 chars)"`, `"Invalid SSID characters"`,
  `"Invalid PSK (8-63 chars, or empty for open)"`, `"Invalid PSK characters"`,
  `"64-hex PSK not supported, use 8-63 chars"`, `"Invalid credentials"`
- `"Battery too low, charge first"`, `"Cannot start WiFi in current state"`,
  `"Failed to start STA"`, `"WiFi busy"`, `"Failed to stop WiFi"`,
  `"WiFi busy (OTA)"`, `"Token rotation failed"`,
  `"Failed to clear credentials"`
- `"Failed to save credentials"` — the settings store refused the new network
- `"Usage: AT+WSTA=ps<ms 0-10000>"` — power-save argument out of range
- `"STA start timed out"` — the 58 s connection budget expired
- `"Auth failed (%s)"`, `"DHCP timeout (%s)"`, `"STA start timed out (%s)"`,
  `"Failed to connect (%s)"`, `"64-hex PSK not supported"` — association or
  DHCP failed. On this branch `wifi_get_last_error()` returns `""`, so the
  `%s` detail is empty and the message shows empty parentheses; use
  `AT+WSTA=diag` for `supp`/`ev`/`calls`.
- `"Not allowed over UDP"` — `AT+WSTA` forms other than `off|0` sent over UDP.
- `"Owner reset in progress"` / `"Data reset in progress, wait for the reboot"`
  — the device is in an owner/reset gate.

**Diagnostics (no console in the field):**
- `AT+WSTA=scan` — active scan of both bands while Wi-Fi is off (~4–20 s, powers
  the radio up and down again):
  `{"ok":true,"data":{"scan":"done n=57 best=-25 st=0 | ASUS rssi=-61 band=0 ch=4 sec=1 mfp=0 | 4096ms"}}`
  — `n` BSSes found, strongest RSSI seen, scan status; then the configured
  SSID's strongest BSS (`band` 0 = 2.4 GHz / 1 = 5 GHz, `ch`, `sec` 1 = WPA2-PSK,
  `mfp` 0/1/2) or `-` when the SSID is not visible. With the Wi-Fi up it does
  not scan and answers `{"scan":"busy: WiFi is running"}`.
  For a list to choose a network from, use [`AT+WSCAN`](#atwscan---networks-in-range-choose-a-router-from-a-list).
- `AT+WSTA=diag` — supplicant state, event counters (`ev` = association results /
  disconnect results / DHCP leases seen since boot), `conn_ms` (request →
  association result), `calls` (`wifi_on`/`wifi_off`/connect), `idle_offs`
  (how often the Wi-Fi closed itself for idling), system-heap
  free bytes and high-water mark, audio thread stack head-room, plus reset
  forensics: `resetreas` (nRF `RESETREAS` of the current boot, decimal — why
  the previous run ended: 1 pin reset, 2 watchdog, 4 debugger, 8 software
  request, 16 lock-up, 32 woken from off; a power cycle leaves 0; it is
  cleared once read, so it names the last reset only) and
  `fault` (what ended the previous run: `fatal <n>` for a recorded fatal
  error — `<n>` is Zephyr's reason: 0 CPU exception, 1 spurious interrupt,
  2 stack check failed, 3 kernel oops, 4 kernel panic, 16–21 memory
  management fault, 22–28 bus fault, 29–36 usage fault (30 divide by zero,
  31 unaligned access, 32 stack overflow, 36 undefined instruction), 37–44
  secure fault — or the hardware watchdog's `wdt: main loop stalled` for a
  main thread that hung; empty if none).
  Both are cleared by a power cycle. Treat `fault` as the verdict:
  `resetreas` is only a hint — the device also reads 8 after an ordinary
  `AT+REBOOT`. The record is one byte that the chip keeps across every
  reset, so it holds the reason and not the thread or the program counter:
  those are logged before the reboot (console, or the SD card when the log
  is on).

**Crash behaviour:** a CPU fault or stack overflow reboots the device (it does
not halt until power-cycled); the fault is recorded as above. If the device
simply restarts with `fault` empty, the reset was external — check
`resetreas` (pin reset, lock-up, watchdog, power cut).

**Watchdog:** a hang that is not a fault is caught by the hardware watchdog.
A main thread that makes no progress for 120 s is left to the watchdog and
the device restarts about 3 minutes after the hang began, with
`fault` = `wdt: main loop stalled` and `resetreas` 2. A device whose
interrupts stopped restarts with `resetreas` 2 and `fault` empty.

### AT+WSCAN - Networks in Range (choose a router from a list)

> **Experimental in 1.0.0** — not part of the release's acceptance test: try it, but do not depend on it in production yet ([release notes](../release_notes/v1.0.0.md#experimental)).
>
> **Hardened branch:** `AT+WSCAN` and `AT+WSCAN?<page>` are **BLE/USB only**;
> over UDP they answer `{"ok":false,"msg":"Not allowed over UDP"}`.

`AT+WSTA=<ssid>,<psk>` needs the network's name typed in. `AT+WSCAN` lists
what is in range, so a phone can offer a list instead: it scans both bands and
returns the strongest networks — one entry per SSID, strongest first — in
pages.

**Request (scan, page 1):**
```
AT+WSCAN
```

**Request (a page of that scan, without scanning again):**
```
AT+WSCAN?<page>
```

`AT+WSCAN?` and `AT+WSCAN=?` are page 1 of the last scan.

**Response:**
```json
{
  "ok": true,
  "data": {
    "total": 14,
    "page": 1,
    "per_page": 7,
    "age_s": 0,
    "networks": [
      {"ssid": "ASUS_5G", "band": "5", "ch": 149, "rssi": -37, "sec": "wpa2"},
      {"ssid": "Guest", "band": "2.4", "ch": 6, "rssi": -61, "sec": "open"}
    ]
  }
}
```

**Fields:**
- `total`: networks in the list. The 14 strongest are kept.
- `page`, `per_page`: as with `AT+LIST` — a client increments `page` until it
  has `total` networks; a page beyond the end is empty.
- `age_s`: seconds since that scan.
- `ssid`: the name to send back in `AT+WSTA=<ssid>,<psk>`
- `band`: `"2.4"`, `"5"` or `"6"`, `ch` and `rssi` (dBm): of the network's
  strongest BSS. A network that broadcasts on both bands appears once, as
  the stronger BSS
- `sec`: `"open"` — join with an empty password; `"wpa2"` — join with the
  password (a WPA2/WPA3 network is reported here: the Clip joins it as WPA2);
  `"wpa3"` — WPA3-only, which this firmware cannot join; `"wpa"`, `"wep"`,
  `"enterprise"` — not joinable either; `"other"`

**Semantics:**
- A scan powers the radio for a few seconds and parks it again: 4–8 s, the
  first one after a boot being the slowest. Allow 20 s for the command.
- Hidden networks are not listed, nor a name that is not text a phone can
  show.
- The list stays until the next scan; `AT+WSCAN?<page>` answers at once.
- The scan is refused while a recording runs or is paused and below the
  Wi-Fi battery floor, and cannot run while the Wi-Fi is up: turn it off
  first (`AT+WSTA=off` or `AT+WIFI=off`).
- Choosing a network changes nothing by itself; joining stays
  `AT+WSTA=<ssid>,<psk>`. **Prefer a 5 GHz network** (`band` is `"5"`): while
  the Clip is connected to a 2.4 GHz network its Bluetooth is slow. The Clip
  asks for a network by name, without a band, so on a network that is on both
  bands the list does not say which one it will associate on.

**Error Cases:**
- `"Usage: AT+WSCAN | AT+WSCAN?<page>"` — anything else after the `=`
- `"Recording active, stop first"`, `"Battery too low, charge first"`,
  `"WiFi is running, turn it off first"`
- `"Scan failed: <stage>"` — the radio did not come up (`ifup=<n>`, `req=<n>`)
  or the scan did not end (`timeout …`), the stages `AT+WSTA=scan` reports

### AT+UDP - Sync Server (phone-less LAN sync)

> **Hardened branch (`feat/wifi-sta-router-mode-secure`, based on official
> v1.0.0 `8d85ac5`):** command syntax stays official; the sync-token
> authentication is our security model. `AT+UDP` (all forms and `AT+UDP?`) is
> **BLE/USB only**; over UDP it answers
> `{"ok":false,"msg":"Not allowed over UDP"}`. `AT+UDP=<ip>,<port>` issues a
> persistent 16-hex `sync_token`, returned **once** in that reply; `AT+UDP?`
> only reports `has_token`.

> **Experimental in 1.0.0** — not part of the release's acceptance test: try it, but do not depend on it in production yet ([release notes](../release_notes/v1.0.0.md#experimental)).

Tells the device where a "sync server" lives so recordings can be pulled
without a phone. The device never uploads by itself: **whenever Wi-Fi comes
up** (STA or AP) it sends one announcement to the server — the same event the
phone gets over BLE, plus its id — and the server then pulls with the regular
UDP protocol (`clip.sync-server` / `LanSyncServer` in the Python SDK, or the
legacy `tests/tools/udp_sync_server.py`). CRC32, ACK and retransmission are
exactly those of the phone flow.

**Request (set the server):**
```
AT+UDP=192.168.199.10,8089
```

**Response (new token returned once):**
```json
{"ok":true,"data":{"host":"192.168.199.10","port":8089,"auto":false,"window_s":90,"token":"<16hex>"}}
```

**Request (unattended sync on/off):**
```
AT+UDP=auto,1
AT+UDP=auto,0
```

**Request (clear the server):**
```
AT+UDP=off
```

**Request (Query):**
```
AT+UDP?
```

**Response (auto / off / query — token never repeated):**
```json
{"ok":true,"data":{"host":"192.168.199.10","port":8089,"auto":true,"window_s":90,"has_token":true}}
```
After `AT+UDP=off` the reply/query shows
`{"host":"","port":0,"auto":false,"window_s":90,"has_token":false}`.

**Fields:**
- `host`: server IPv4 (dotted quad). Empty = no server; nothing is announced.
- `port`: server UDP port (1–65535, default 8089 — the device's own port);
  `0` after `AT+UDP=off`.
- `auto`: unattended sync. When set, the device joins the saved router by
  itself (`AT+WSTA` credentials) **after a recording stops**, **at boot** and
  **after the router dropped it** — but only while the card holds recordings.
  Stored recording and Wi-Fi are mutually exclusive, so such a session is a short
  window: it closes `window_s` seconds after the last transfer (a transfer or
  active RTC stream keeps it open) and the device sends the `off` event before
  leaving. Holding the physical button to start a new recording during an
  unattended window preempts the window: the device cancels any in-flight pull,
  closes Wi-Fi and starts the recording automatically (unsynced files remain on
  the card for the next window).
- `window_s`: `CONFIG_CLIP_STA_WINDOW_S` (default 90).
- `token`: 16-hex persistent sync token, present only in the reply that sets
  a server (redacted from SDK repr/logs/errors).
- `has_token`: whether a sync token is stored; always present in query/auto/off
  replies.

The server record (host, port, auto, token) is stored atomically as one
CRC-protected settings record and cleared by `AT+FACTORY` / `AT+PAIR=reset` /
a new BLE bond like the other `config/` keys. Replacing it writes a disabled
tombstone first so a power cut cannot mix old and new target/token; if the
first write fails, RAM is disabled and the command returns
`Failed to save setting`, while an old persisted record/tombstone may still
remain physically on flash (fail-closed, not claimed erased). Setting a new
server or `off` revokes the old bound UDP peer and bumps the authorization
generation, forcing a fresh `AT+AUTH`.

**Announcement (device → server, UDP frame type `0x40`):**
```json
{"event":"wifi","status":"on","dev":"0a1b2c3d4e5f6071","sn":"...",
 "fw":"1.0.0","mode":"sta","ip":"192.168.199.204","port":8089,
 "sessions":3,"bat":96}
```
`dev` is the chip's 64-bit FICR device id (16 hex chars, stable across
firmware updates; also in `AT+DEVICE?`). `sessions` is the number of
recordings on the card (`-1` if the card is not mounted). Three copies go out
at about 50/350/650 ms (`ANNOUNCE_GAP_MS=300`); `status:"off"` is sent once
before the link goes down. The announcement never contains a token and does
not change where the device sends its replies: a command that reaches it
between two copies (the server's first `AT+LIST` does) is answered to the
socket that sent it. The server learns the device's address from the
datagram's source and the `ip`/`port` fields, then pulls (see
[UDP File Transfer](udp.md)).

**Security (hardened branch):**
- In **STA mode** the LAN UDP server requires `AT+AUTH=<16hex>` from the same
  `(IP, port)` before any other datagram is accepted. A peer may authenticate
  with the STA session token or with the persistent sync token, and the sync
  token is accepted only when the datagram's source IP equals the configured
  `AT+UDP` server IP. The `(IP, port)` binding is then exact.
- In **AP mode** no `AT+AUTH` is required (phones on the ClipAP need only the
  per-device AP password), but the same UDP allowlist applies and the
  configured-server source filter does not restrict AP stations.
- `AT+UDP`, `AT+UDP?` and `AT+WSTA` credential/configuration forms are
  BLE/USB-only; a LAN host cannot retarget the sync server or read tokens.
- The SDK's `LanSyncServer(token=..., device_tokens=...)` and
  `clip.sync-server --token <16hex>` perform `AT+AUTH` with the sync token
  (per-device tokens may be keyed by device id or SN).

**Error Cases:**
- `"Usage: AT+UDP=<ip>,<port> | auto,<0|1> | off"`, `"Usage: AT+UDP=<ip>,<port> (IPv4 dotted quad)"`, `"Invalid port (1-65535)"`
- `"No server, use AT+UDP=<ip>,<port> first"` — `auto,1` needs a target
- `"Usage: AT+UDP=auto,<0|1>"` / `"Failed to save setting"` /
  `"Token generation failed"` / `"Failed to restart UDP server"` /
  `"UDP restart failed"` / `"WiFi busy"` / `"Failed to stop WiFi"`
- `"Not allowed over UDP"` — any `AT+UDP` form sent over LAN UDP

### AT+AUTH - UDP Session Authentication

> **Hardened branch (`feat/wifi-sta-router-mode-secure`, based on official
> v1.0.0 `8d85ac5`):** `AT+AUTH=<16hex>` is our security addition on top of
> the official command protocol; it binds the UDP peer `(IP, port)` in STA
> mode to a session or sync token. BLE/USB configuration and all official
> Router Mode commands keep their official forms.

Authenticates the sender of a UDP datagram in STA (router) mode and binds the
device to that exact peer `(IP, port)`. **UDP-only**: over BLE/USB it answers
`{"ok":false,"msg":"Not allowed"}`.

**Request (first datagram from the UDP socket):**
```
AT+AUTH=<16hex>
```
The value is the STA session token returned by `AT+WSTA=<ssid>,<psk>` /
`AT+WSTA=on`, or the persistent sync token returned once by
`AT+UDP=<ip>,<port>` (the sync token is accepted only from the configured
server IP). Optional CR/LF is accepted; the exact 16 hex characters are
compared in constant time (case-insensitive).

**Response (STA mode, valid token):**
```json
{"ok":true,"data":{"auth":"bound"}}
```

**Response (AP mode):**
```json
{"ok":true,"data":{"auth":"not_required"}}
```

**Semantics:**
- The token is validated in the UDP receive layer *before* the AT handler:
  a missing, malformed, wrong, expired or conflicting-source `AT+AUTH` is
  silently dropped (no reply). Until a valid `AT+AUTH` arrives in STA mode,
  every other UDP datagram — including heartbeats and AT commands — is
  dropped.
- Once bound, only datagrams from the exact bound `(IP, port)` are accepted.
  A valid `AT+AUTH` repeated from the already-bound peer is accepted
  (idempotent retry; the SDK retries every 1.5 s for about 5 s to ride out
  802.11 power save). A valid `AT+AUTH` from a different peer while a binding
  exists is dropped (`WIFI_UDP_AUTH_BIND_CONFLICT`); the firmware rotates the
  token and revokes the old binding on `AT+WSTA=on` (idle session) or on a
  new sync-server configuration.
- `AT+WSTA=off`, `AT+WIFI=off`, link loss and teardown clear the session
  token and revoke the binding. `AT+AUTH` is redacted from logs and from SDK
  error messages; the token itself is never echoed.
- The SDK performs this handshake automatically when `UdpTransport(...,
  token=...)` connects or when `ClipClient.connect_router_udp(router)` is
  used; `token=None` keeps the official AP-mode behaviour (heartbeat only, no
  `AT+AUTH`).
- See [Wi-Fi — Hardened branch](../guide/wifi.md#hardened-branch-security-model-and-boundaries)
  and [UDP File Transfer — STA authentication](udp.md#sta-authentication-hardened-branch).

### AT+WIFICFG - Wi-Fi Channel / Regulatory Domain

Configure the Wi-Fi AP channel and 2-letter regulatory domain (applied on the
next Wi-Fi start). Valid channels: **1–13 (2.4 GHz) or 36–165 (5 GHz)**.

**Request (Set):**
```
AT+WIFICFG=36:US
```

**Request (Get):**
```
AT+WIFICFG?
```

**Response (Set):**
```json
{
  "ok": true,
  "msg": "Saved (apply on next WiFi start)",
  "data": { "channel": 36, "reg_domain": "US" }
}
```

> Set is the only command that returns both a `"msg"` (informational) and a
> `"data"` echo.

**Response (Get):**
```json
{
  "ok": true,
  "data": { "channel": 36, "reg_domain": "US" }
}
```

**Error Cases:**
- `{"ok":false,"msg":"Missing argument (format: channel:CC)"}` / `"usage: channel:CC e.g. 36:US"` (no colon / domain not 2 letters)
- `"channel: 1-13 (2.4G) or 36-165 (5G)"` (invalid channel)
- `"reg domain: 2-letter country"` (non-letters)

> A lowercase reg domain is accepted and auto-uppercased (`36:us` → `US`).

---

## USB and Logging

### AT+USB - USB CDC+MSC Control

Enable or disable USB CDC (serial console) and MSC (mass storage / SD card access).

**Request (Enable):**
```
AT+USB=on
```

**Request (Disable):**
```
AT+USB=off
```

**Request (Query):**
```
AT+USB?
```

**Response (Enable/Disable):**
```json
{
  "ok": true,
  "data": {"status": "on"}
}
```

**Response (Query):**
```json
{
  "ok": true,
  "data": {"status": "on"}
}
```

or

```json
{
  "ok": true,
  "data": {"status": "off"}
}
```

**Auto-disable behavior:**
- USB automatically disables on cable unplug
- USB automatically disables after 10 minutes without a USB cable connected

**SD-card exclusivity:** while USB MSC is enabled the card is handed to the
host and unmounted from the application. AT commands that need the card
(`LIST`, `DOWNLOAD`, `DELETE`, `MARKS`, `FORMAT`, `FACTORY`, `PAIR=reset`,
`LOG=info|debug`) are refused with
`{"ok":false,"msg":"USB MSC active, disable USB first"}`. `AT+USB=off`
remounts the card for the firmware.

### AT+LOG - SD Log Backend Control

Control the SD card log backend (`/SD:/LOG`, rotating files). Useful for post-mortem
debugging on a device without the UART console (e.g. the production image).

> **Hardened branch reality:** `CONFIG_LOG_RUNTIME_FILTERING=n` and every
> module is compiled at `LOG_LEVEL_ERR` or `LOG_LEVEL_NONE`. The image keeps
> only ten `LOG_ERR` call sites (config settings-load stuck, ble pairing
> without bond, wifi AP password unavailable, at_commands reset erase and
> Factory reset config, wifi_udp UDP socket failed, audio start, storage SD
> resume, transfer SD down, battery charge-error clear failed). `AT+LOG=info`
> / `debug` activate the SD backend and report the requested mode, but they
> **cannot raise compiled-out INFO/DBG records** — expect only those ten ERR
> records. `AT+LOG=off|info|debug` is BLE/USB-only.

**Request (Set):**
```
AT+LOG=off
AT+LOG=info
AT+LOG=debug
```

**Request (Query):**
```
AT+LOG?
```

**Response (Set):**
```json
{
  "ok": true,
  "data": {"log": "info"}
}
```

**Response (Query):**
```json
{
  "ok": true,
  "data": {"log": "off"}
}
```

**Modes:**
| Mode | Behavior |
|------|----------|
| `off` | Deactivates the FS log backend; the SD card is then free to idle power-gate (lowest idle current) |
| `info` | Ensures the SD is mounted, activates the FS backend and requests INF filtering. On this branch the compiled modules are at ERR/NONE, so only the ten compile-time ERR records can be emitted |
| `debug` | Same as `info` but requests DBG filtering. **Debug image only**; production rejects it because DBG records are not compiled (`CONFIG_LOG_MAX_LEVEL=3`). On the debug image it is accepted and reported as `debug`, but no DBG records exist to emit |

**Notes:**
- Boot default follows the build: the **debug** image activates the FS
  backend at boot; the **production** image defaults to `off`. `AT+LOG`
  overrides this at runtime.
- The production image has UART disabled; use `AT+LOG=info` when you want the
  ten compiled ERR records written to `/SD:/LOG` (128KB × 20, circular
  overwrite). `AT+LOG=debug` returns `Debug log not available in this build`
  there.
- Enabling the backend (`info`) keeps the SD mounted, which raises idle
  current — use for diagnostics, then set `off` to restore low-power idle.
- The query reports the active backend mode: `off`, `info`, or `debug`.
- **Redaction:** the pure-C `at_log` helpers mask arguments/response bodies of
  `WSTA`, `WIFI`, `AUTH` and `UDP` (only the `{"ok":true|false}` envelope),
  but on this branch the firmware does not emit those log calls; sensitive
  command arguments and responses are not written to the SD log. Unknown
  commands are logged without their arguments. The SDK applies the same
  redaction to reprs, exceptions and CLI JSON output.

**Error Cases:**
- `{"ok":false,"msg":"Missing log mode"}` / `"Log mode must be off, info or debug"`
- `{"ok":false,"msg":"Debug log not available in this build"}` when
  `AT+LOG=debug` is used on a production image (DBG compiled out)
- `"SD card not available"` / `"FS log backend unavailable"` when enabling
  (`info`/`debug`) fails

---

## System

### AT+POWEROFF - Power Off

Shut down the device (enters ship mode for ultra-low power).

**Request:**
```
AT+POWEROFF
```

**Response:**
```json
{
  "ok": true,
  "data": {"poweroff": "shutting down"}
}
```

**Error Cases:**
- `{"ok":false,"msg":"USB power present — unplug USB first"}` — the PMIC refuses ship mode whenever VBUS is present, even with a full battery (the gate is VBUS, not the `charging` flag)

**Side Effects:**
- Displays power off animation
- Stops any active recording (files flush first) and cancels transfers
- Enters PMIC ship mode (requires physical button press to wake)
- All unsaved data is preserved
- If ship mode is rejected, the device recovers — status screen restored,
  buttons re-enabled, `{"event":"poweroff","status":"failed"}` pushed; an
  8-second failsafe reboot guards the whole sequence

### AT+PAIR - Bluetooth Pairing

**Request (Query):**
```
AT+PAIR?
```

**Response (paired):**
```json
{
  "ok": true,
  "data": { "value": "paired", "addr": "AA:BB:CC:DD:EE:FF" }
}
```

**Response (unpaired):**
```json
{
  "ok": true,
  "data": { "value": "unpaired" }
}
```

`addr` is the bonded peer's identity address: the host the device will let
connect. (The payload used to be passed where a message belongs, which
produced `{"ok":true,"msg":""paired","addr":".."."}` — not JSON, so the reply
failed to parse on every client.)

**Request (Reset):**
```
AT+PAIR=reset
```

**Response (Reset — accepted/pending, never "completed"):**
```json
{
  "ok": true,
  "data": { "rebooting": true, "sd_erase": "pending" }
}
```

**Values:**
- "paired": Bonded to a host
- "unpaired": Not bonded

**Hardened branch reset behaviour:** `AT+PAIR=reset` is BLE/USB-only (refused
over UDP). A persisted crash-recoverable reset transaction
(`config/reset_txn`: op/gen/phase + SD media state) is written first, the radio
is forced off, and the reply **acknowledges acceptance only**. The worker then
runs the phases in order — (1) wipe STA SSID/PSK, UDP host/port (to `0`),
`auto` and sync token with volatile writes + zeroed persisted records, flush,
regenerate the AP password, wipe the owner marker; (2) SD step (below);
(3) clear and verify every BLE bond and its persisted keys; (4) verify the
fixed-page SN A/B backup and rebuild the LittleFS settings filesystem last,
rewriting the reset transaction/marker as its first record; (5) finish the
transaction and reboot. Failures keep the gate active and retry in the
background (2 s), and the recovery set (`AT+REBOOT`, `AT+PAIR=reset`,
`AT+FACTORY=confirm|yes`) stays reachable; all other commands answer
`Owner reset in progress` / `Data reset in progress, wait for the reboot`.
While the gate is active `AT+START`, the button and `AT+DOWNLOAD` are refused.

**SD step on this branch:** only the explicitly confirming boot may format
the card. The worker probes the slot at the disk layer (`disk_access_init` +
sector-0 CRC32 fingerprint). A card present is bound to the transaction before
formatting; a card that differs (or appears later) parks as `MISMATCH`,
revokes the RAM authorization and requires an explicit re-confirmation by
issuing `AT+PAIR=reset` (or `AT+FACTORY=confirm`) again. Only
`DISK_STATUS_NOMEDIA`/`-ENODEV` from init counts as no card
(`sd_no_card=true`, which means **not erased**); timeouts/`-EIO` are probe
errors/park, never "no card". A reboot before the SD phase completes parks the
transaction as `MISMATCH` too. The fingerprint hashes only sector 0, so a card
swapped in the same boot with identical sector-0 content is indistinguishable.
The old measured timings (reply 0.2 s, reset start 0.5 s, link drop 1.4 s,
settings rebuild + card format ~14 s) remain the reference order of
magnitude; a full card can take minutes to format. The PAIR settings rebuild
has a millisecond power-loss window between the LittleFS superblock erase and
the first rewritten transaction record (credentials, SD and bonds are already
done before the rebuild).

> Pairing is still accepted while the card is being erased. A bond made in
> that window sits in the settings area that is rebuilt right after it, so it
> may not survive: pair once the device is back after its reboot.

**Error Cases:**
- `{"ok":false,"msg":"Use AT+PAIR=reset"}` — any other argument
- `"Recording or transfer active, stop first"` / `"USB MSC active, disable USB first"` — the guards
- `"Failed to schedule SD erase"` / `"Failed to arm reset"` /
  `"Failed to schedule reset worker"` — the reset did not start
- `"WiFi busy"` / `"Failed to stop WiFi"` — the radio could not be forced off
- `"Reset failed"` — a repeated pending confirmation failed (re-authorization
  persist failure)
- `"Not allowed over UDP"` — sent via LAN UDP
- `{"ok":true,"msg":"Pair reset pending","data":{"rebooting":true,"sd_erase":"pending"}}`
  — repeated while the same transaction is pending

### AT+GC - Cleanup Empty Sessions (on demand)

Reclaims two classes of sessions and prunes empty REC/date/hour/minute
directories:

- **empty leftovers**: no audio bytes on disk (power-cut starts, husks with
  a 0-byte chunk, stale-json phantoms — the on-disk walk is the authority).
  Bookmarks never block reclamation: a mark is a position inside audio, and
  without the audio it points at nothing
- **fully synced sessions**: every file already transferred to a host
  (`synced >= files` in session.json); the app deletes on merge, leftovers
  are reclaimed here

Never deletes a session with unsynced audio bytes, the current session, or
a session being created. Refused while recording, transferring, USB MSC is
enabled, an OTA is in progress, or a data reset (`AT+PAIR=reset`,
`AT+FACTORY=confirm`) is on its way. A card that the idle power-gate has
switched off is mounted again first.

**Request:**
```
AT+GC
```

**Response:**
```json
{ "ok": true, "data": { "removed": 5, "empty": 2, "synced": 3 } }
```

**Error Cases:**
- `{"ok":false,"msg":"Recording active, stop first"}` / `"Transfer active, wait for it to finish"` / `"USB MSC active, eject first"` / `"OTA in progress"`
- `"SD not mounted"` / `"Audio file open, retry in a moment"` / `"Cleanup failed"`

### AT+PURGE - Delete Every Recording

Deletes every session on the card, synced or not — what the app's *Purge*
sends. (`AT+GC` keeps the unsynced ones; `AT+FORMAT` also recreates the
filesystem.) There is no confirm argument, so nothing else may ever be
named like it. The device answers when the last session is gone — on the
bench 47 recordings took 6.4 s, about 0.14 s each — so a card with many
keeps the command busy for a while: wait longer than a default command
timeout. While it runs the card is not switched off for idling.

Refused by the same rules as `AT+GC`: while a recording runs, is paused or
is still starting, while a transfer is active, USB MSC is enabled, an OTA is
in progress, or a data reset is pending.

**Request:**
```
AT+PURGE
```

**Response:**
```json
{ "ok": true, "data": { "purged": 12, "failed": 0 } }
```
`failed` counts the sessions the device would not delete (a start still being
created, an I/O error); the card is empty only while it is 0.

**Error Cases:**
- `{"ok":false,"msg":"Recording active, stop first"}` / `"Transfer active, wait for it to finish"` / `"USB MSC active, eject first"` / `"OTA in progress"` / `"Data reset in progress, wait for the reboot"`
- `"SD not mounted"` / `"Purge failed"`

### AT+SN - Product Serial Number

Factory-written device serial number. On this branch the authoritative copies
are the fixed-page A/B pair at the top of flash (separate from the settings
filesystem), mirrored best-effort to `/lfs/sn.bin`, with the LittleFS
settings `sn` key as the tertiary copy/migration source. The fixed pair
survives `AT+FACTORY`, `AT+PAIR=reset` (whose settings rebuild erases the
LittleFS superblock, so the `sn.bin`/settings copies alone are not trusted),
app reflash and MCUboot erase-settings; an unprogrammed (empty) SN stays
empty. Resets verify that at least one fixed-page slot matches the SN before
and after the destructive steps and fail closed if it cannot be preserved.
`AT+SN` itself is BLE/USB-only.

The query also returns the device's BLE MAC (`bt_id_get` identity address) so
a factory station can read the MAC, look up the SN bound to it in its own
system, and write it back — one query drives the whole station flow.

**Write (first time, SN empty):**
```
AT+SN=SC24A03100012
```

**Rewrite (SN already set):** append the device's own MAC as proof —
ordinary users cannot produce it (phones do not show BLE MACs), while the
station already holds it from its `AT+SN?` query. Colon separators optional,
case-insensitive:
```
AT+SN=SC24A03100042,aabbccddeeff
```

**Query:**
```
AT+SN?
```

**Response (Set):**
```json
{ "ok": true, "data": { "sn": "SC24A03100012" } }
```

**Response (Get):**
```json
{ "ok": true, "data": { "mac": "AA:BB:CC:DD:EE:FF", "sn": "SC24A03100012" } }
```
`"sn":null` when not yet written; `mac` is empty before the BLE stack
provides an identity.

**Format:** SN is 1-32 chars, `[A-Za-z0-9._-]` only. A MAC supplied on a
first write is verified too (catches a station addressing the wrong device).

**Error Cases:**
- `{"ok":false,"msg":"Missing argument (SN)"}` / `"Invalid SN"` / `"SN write failed"`
- `"SN locked (rewrite needs ,<mac>)"` / `"MAC mismatch"` / `"MAC unavailable"`

> The MAC proof guards against accidental overwrites, not adversaries —
> anyone able to run `AT+SN?` can read the MAC. USB note: the USB
> serial-number string descriptor is hwinfo chip-id derived (unique per
> device) and is **not** the product SN.

### AT+FACTORY - Factory Reset

Restore all settings to factory defaults. **BLE/USB-only** on this hardened
branch.

**Request:**
```
AT+FACTORY=confirm
```
`confirm` and `yes` (case-insensitive) are accepted.

**Response (accepted/pending — the reply never claims completion):**
```json
{
  "ok": true,
  "msg": "Factory reset accepted, rebooting...",
  "data": { "rebooting": true, "pending": true, "sd_erased": "pending" }
}
```

**The reset runs as a persisted transaction (same machinery as `AT+PAIR=reset`,
`clip_reset_txn`):**
- Clears all configuration, including STA SSID/PSK, UDP host/port (to `0`),
  `auto` and sync token, and regenerates the AP password
- Clears and verifies BLE pairing/bonds
- Formats the SD card only under the explicit-confirmation media authorization
  rules (SD step, mismatch/re-confirm and `sd_no_card` semantics above)
- Verifies the SN fixed-page A/B backup survives
- Reboots the device

Failures in the background keep the gate active (`Owner reset in progress` /
`Data reset in progress, wait for the reboot`) and retry; only the recovery
set (`AT+REBOOT`, `AT+PAIR=reset`, `AT+FACTORY=confirm|yes`) is accepted while
the reset is pending. Repeating the command while the same transaction is
pending accepts it (after re-authorization) and replies a pending message
again (or `Reset failed` if re-authorization cannot be persisted).

> From the start of the reset until the reboot nothing can write to the card:
> `AT+START`, the button and `AT+DOWNLOAD` answer `"Data reset in progress,
> wait for the reboot"`.

**Error Cases:**
- `{"ok":false,"msg":"Add 'confirm' or 'yes' to proceed"}`
- `{"ok":false,"msg":"Recording or transfer active, stop first"}`
- `"USB MSC active, disable USB first"` / `"Factory reset failed (SD format) — recordings NOT erased"`
  (legacy wording; current code reports `"Factory reset: config %d"` /
  `"Factory reset incomplete, retrying"` and keeps the gate)
- `"Failed to arm reset"` / `"Failed to schedule reset worker"` /
  `"Failed to stop WiFi"` / `"WiFi busy"` / `"Reset failed"`
- `"Not allowed over UDP"`

**Warning:** Requires the `confirm` (or `yes`) parameter to prevent accidental
execution.

### AT+REBOOT - Reboot Device

Restart the device.

**Request:**
```
AT+REBOOT
```

**Response:**
```json
{
  "ok": true,
  "data": { "reboot": "restarting" }
}
```

**Side Effects:**
- Terminates current recording (if any)
- Stops file transfer (if any)
- Reboots device

### AT+DFU - Enter DFU/Recovery Mode

Set the boot-mode retention register and reboot into MCUboot serial recovery
(for USB/BLE firmware upgrade).

**Request:**
```
AT+DFU
```

**Response:**
```json
{
  "ok": true,
  "data": { "dfu": "rebooting" }
}
```

**Error Cases:**
- `{"ok":false,"msg":"Failed to set boot mode"}`

**Side Effects:**
- Writes `BOOT_MODE_TYPE_BOOTLOADER` to the retention register
- Reboots into MCUboot serial recovery (~500 ms after the response)

---

## Appendix A: Complete Command Reference

### Quick Reference Table

Every command links to its section on this page.

| Command | Type | Purpose |
|---------|------|---------|
| [AT+GSTAT](#atgstat---get-device-status) | EXEC | Device status |
| [AT+TIME](#attime---system-time) | SET/QUERY/EXEC | System time |
| [AT+VERSION](#atversion---version-information) | EXEC | Version information |
| [AT+BATT](#atbatt---battery-status) | QUERY/EXEC | Battery: %, mV, temperature, charger diagnostics |
| [AT+STORAGE](#atstorage---sd-card-storage-info) | QUERY/EXEC | SD card storage statistics |
| [AT+START](#atstart---start-recording) | EXEC/SET | Start a recording (`=<mode>` overrides the mode) |
| [AT+STOP](#atstop---stop-recording) | EXEC | Stop the recording |
| [AT+MARK](#atmark---add-bookmark) | EXEC | Add a bookmark |
| [AT+PAUSE](#atpause---pause-recording) | EXEC | Pause the recording |
| [AT+RESUME](#atresume---resume-recording) | EXEC | Resume the recording |
| [AT+LIST](#atlist---list-sessionsfiles) | SET/QUERY/EXEC | Sessions, session details, file list |
| [AT+DELETE](#atdelete---delete-session) | SET | Delete a session |
| [AT+MARKS](#atmarks---get-session-bookmarks) | SET/QUERY/EXEC | Bookmarks of a session |
| [AT+DOWNLOAD](#atdownload---download-file) | SET/EXEC | Start a file transfer |
| [AT+CANCEL](#atcancel---cancel-transfer) | EXEC | Cancel the transfer |
| [AT+FORMAT](#atformat---format-sd-card) | EXEC | Format the SD card |
| [AT+AUTODEL](#atautodel---auto-delete-policy) | SET/QUERY/EXEC | Auto-delete policy (stored, never enforced) |
| [AT+MODE](#atmode---recording-mode) | SET/QUERY/EXEC | Recording mode |
| [AT+BRIGHTNESS](#atbrightness---oled-brightness) | SET/QUERY/EXEC | OLED brightness |
| [AT+DEVICE](#atdevice---device-name) | QUERY/EXEC | Advertised device name |
| [AT+NAME](#atname---user-defined-device-name) | SET/QUERY | User-defined device name |
| [AT+WIFI](#atwifi---wi-fi-ap-control) | SET/QUERY | Access-point mode (`<on|off>`); bare `AT+WIFI` asks for the argument |
| [AT+WSTA](#atwsta---wi-fi-sta-join-a-router) | SET/QUERY/EXEC | Router mode: join a network, `on`/`off`/`clear`/`scan`/`diag`/`ps<ms>` (BLE/USB only except `off`) — *experimental in 1.0.0* |
| [AT+WSCAN](#atwscan---networks-in-range-choose-a-router-from-a-list) | SET/QUERY/EXEC | The networks in range, strongest first, in pages (`?<page>`); BLE/USB only — *experimental in 1.0.0* |
| [AT+UDP](#atudp---sync-server-phone-less-lan-sync) | SET/QUERY/EXEC | Sync server for phone-less LAN sync; emits the sync token once; BLE/USB only — *experimental in 1.0.0* |
| [AT+AUTH](#atauth---udp-session-authentication) | SET | Authenticate the UDP peer with a 16-hex session/sync token (UDP only) |
| [AT+WIFICFG](#atwificfg---wi-fi-channel--regulatory-domain) | SET/QUERY | Wi-Fi channel and regulatory domain |
| [AT+USB](#atusb---usb-cdcmsc-control) | SET/QUERY | USB CDC and mass storage (`<on|off>`); bare `AT+USB` asks for the argument |
| [AT+LOG](#atlog---sd-log-backend-control) | SET/QUERY/EXEC | SD log backend level (this branch retains only ten compile-time ERR records) |
| [AT+POWEROFF](#atpoweroff---power-off) | EXEC | Power off |
| [AT+PAIR](#atpair---bluetooth-pairing) | SET/QUERY | Bluetooth pairing |
| [AT+GC](#atgc---cleanup-empty-sessions-on-demand) | EXEC | Remove empty session leftovers |
| [AT+PURGE](#atpurge---delete-every-recording) | EXEC | Delete every recording, synced or not |
| [AT+SN](#atsn---product-serial-number) | SET/QUERY | Product serial number |
| [AT+FACTORY](#atfactory---factory-reset) | SET/EXEC | Factory reset |
| [AT+REBOOT](#atreboot---reboot-device) | EXEC | Reboot |
| [AT+DFU](#atdfu---enter-dfurecovery-mode) | EXEC | Reboot into MCUboot recovery |

## Appendix B: Example Sessions

### Session 1: First Time Setup

```
App: AT+GSTAT
Device: {"ok":true,"data":{"state":"IDLE","battery":100,"charging":false,...}}

App: AT+TIME=1706918430
Device: {"ok":true,"data":{"time":1706918430}}

App: AT+MODE=enhanced
Device: {"ok":true,"data":{"mode":"enhanced"}}
```

### Session 2: Recording and Transfer

```
App: AT+START
Device: {"ok":true,"data":{"session":"20240203100000",...}}
Device: {"event":"state","state":"RECORDING","session":"20240203100000"}

[Recording in progress, Audio Vis data streaming on char 0x6E400005...]

App: AT+MARK
Device: {"ok":true,"data":{"offset":45}}
Device: {"event":"mark","session":"20240203100000","mark_count":1}

App: AT+STOP
Device: {"ok":true,"data":{"duration":600,...}}
Device: {"event":"state","state":"IDLE","session":"20240203100000","duration":600}

App: AT+LIST
Device: {"ok":true,"data":{"total":1,"sessions":[...]}}

App: AT+DOWNLOAD=20240203100000
Device: {"ok":true,"data":{"state":"transmitting","session":"20240203100000","total":30,"bytes":2400}}
Device: <FILE_START "0001.opus" size=2400>
Device: <DATA seq=0 len=239 payload=...>
Device: <DATA seq=1 len=239 payload=...>
...
Device: <FILE_END crc32=0xA1B2C3D4>
Device: <FILE_START "0002.opus" size=2400>
Device: <DATA seq=0 ...>
...
Device: <FILE_END crc32=...>
Device: <TRANSFER_DONE "20240203100000" count=30>
```

## Appendix C: Performance Characteristics

### BLE Transfer Rates

| MTU | Throughput | 1MB Time |
|-----|------------|----------|
| 23 | ~8 KB/s | ~2m 5s |
| 247 | ~22 KB/s | ~46s |
| 517 | ~28 KB/s | ~36s |

**Optimal Configuration:** MTU 517

### Wi-Fi UDP Transfer Rates

| Scenario | Throughput | 1MB Time |
|----------|------------|----------|
| Typical Wi-Fi | ~500 KB/s | ~2s |

### Memory Usage

The 1.0.0 application image, measured (the tables behind these figures and
how they were taken are in the firmware architecture,
[Threads and Memory](../firmware/architecture/threads-and-memory.md)):

| Resource | Figure |
|----------|--------|
| Flash | 928 012 B signed (debug image) out of the 950 272 B the SN page leaves |
| SRAM | 440 KB region, about 2.3 KB free at link time |
| System heap | 70 912 B (`CONFIG_HEAP_MEM_POOL_SIZE`) |
| A recording, normal mode | 15.2 KB of the heap — the Opus encoder |
| A recording, enhanced mode | 51.7 KB — the Opus encoder and the SpeexDSP preprocessor |
| Wi-Fi access point on | 36.2 KB |
| Joined to a router | 21.6 KB |
| A download | nothing — its buffers are static |
