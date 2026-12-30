# ZEVA ESP32 Cell Voltage Logger

An ESP32-S3-based logger for ZEVA BMS CAN data. It listens for ZEVA BMS and EVMS packets on CAN and logs pack and cell voltages to its internal flash, one CSV file per ride and per charge. A web page on GitHub Pages, opened in the Bluefy browser on iPhone, talks to it over Bluetooth LE: it sets the logger's clock, shows live cell voltages, syncs the stored rides and charges to Google Drive through the phone's internet (automatically while the page is open), and installs firmware updates — no WiFi needed. In normal use the logger is Bluetooth-only; its own WiFi access point with a firmware-update page comes up only as a rescue route.

## Current behavior
- uses ESP32 TWAI (native CAN) on pins `TX=IO12`, `RX=IO14` at 250 kbps
- listens for 29-bit ZEVA BMS packet IDs starting at decimal `300`, plus EVMS broadcasts: status (state, error, 12V battery, pack voltage), pack current and per-module cell counts
- merges module data into a single pack snapshot, and writes a row only when it's worth it: while riding (EVMS Running), when something has really changed, at most 4 rows a second plus a heartbeat every 5 s; while charging (EVMS Charging), one row every 30 s — see [Logging rate](#logging-rate)
- stores each ride and each charge as its own CSV on a LittleFS partition in internal flash, only once the clock has been set this boot (by NTP over home WiFi at boot, or by the phone over Bluetooth) — see [Session files](#session-files)
- deletes a session from the logger once the phone has confirmed all of it is on Drive; if flash fills up (about 11.8 MB usable), logging pauses until a sync frees space
- advertises a Bluetooth LE service (`ZEVA CAN`) for the phone page; syncing and firmware updates need a passkey-paired link — see [Bluetooth (BLE) interface](#bluetooth-ble-interface)
- is Bluetooth-only in normal use (v14+); a WiFi access point (`ZEVA CAN`, `10.1.1.1`) with a firmware-update page comes up only in safe mode or when asked for from the page — see [Rescue WiFi](#rescue-wifi-fallback-updates)
- every firmware update, over Bluetooth or WiFi, rolls back automatically if the new image isn't confirmed, and a new version that keeps failing to start reverts to the previous one by itself (v14+) — see [Automatic rollback](#automatic-rollback-ota-safety-net) and [Automatic revert](#automatic-revert-to-the-previous-firmware)
- on always-on 12V, deep-sleeps while the bike is off and wakes on CAN activity, keeping its clock — see [Power](#power)
- a watchdog resets the logger if it ever gets stuck, and after 3 failed startups in a row it starts in **safe mode** (storage skipped, Bluetooth and rescue WiFi up) so it can always be updated or have its storage erased from the page — see [Safe mode](#boot-watchdog-and-safe-mode)
- can optionally mirror boot/connectivity events (not raw telemetry) to a `/log.txt` debug file in flash — off by default, see [Debug/event log](#debugevent-log-logtxt)

Firmware before v11 also synced to Drive by itself over home WiFi when the bike sat idle at home. That was removed in v11: the phone page replaces it.

## Required hardware
- Custom board built around an ESP32-S3-WROOM-1-N16R8 module (16 MB flash, 8 MB octal PSRAM — the partition table and memory settings in `platformio.ini` assume exactly this part)
- CAN transceiver (for example MCP2562 or SN65HVD230)
- 120Ω termination resistor on each end of the CAN bus
- USB-to-serial adapter on UART0 for flashing and the serial monitor (the S3's native USB isn't used) — only needed for the very first flash or a partition change; everything else can be updated over Bluetooth or WiFi

No SD card: logs are stored in the module's internal flash.

## Wiring
### CAN transceiver
- ESP32-S3 `IO12` → CAN transceiver `TX` / `TXD`
- ESP32-S3 `IO14` → CAN transceiver `RX` / `RXD`
- CAN transceiver `CANH` and `CANL` → CAN bus lines
- Terminate the bus with 120Ω at both ends

### Power
Power the logger from the bike's **always-on 12V** (from firmware v13). The 12V on ZEVA's CAN connector is only on while the EVMS is active (bike on or charging), so a logger powered from it would start fresh — with no clock — every time, and charges away from home WiFi wouldn't be logged.

On always-on 12V the logger **deep-sleeps while the bike is off** and wakes by itself:
- **Sleeps** once CAN traffic has been seen and then stays silent for 2 minutes (`SLEEP_AFTER_CAN_QUIET_MS`) — the bike was switched off, or a charge finished and the EVMS went to sleep (after its own Sleep Delay setting, 1–6 minutes). Before sleeping it closes the current ride/charge file. It stays awake while new firmware is unconfirmed (waking counts as a reset, which would roll the update back), during a firmware update or a file stream, for the first minute after starting, until the home-WiFi check finishes, and while the phone is connected (up to 10 minutes, `SLEEP_PHONE_GRACE_MS`, so a sync after parking can finish).
- **Wakes** on CAN activity: the transceiver's RXD output (IO14) idles high and goes low with the first frame, which wakes the ESP32 (`ext0`, an RTC pin) — no extra hardware. This needs the CAN transceiver to stay powered while the ESP32 sleeps, which it does when the board is on always-on 12V. CAN TXD (IO12) is held high (recessive) through sleep so the logger can't disturb the bus.
- **The clock keeps running** through deep sleep (the logger remembers it had been set), so rows are logged straight after waking — including a charge at home or away. Every wake still tries home WiFi, so charges at home get an exact NTP time even if the sleep clock has drifted; the phone corrects it on every ride. The ESP32's sleep clock is its internal RC oscillator (no 32 kHz crystal on this board), so expect some drift over long sleeps — worth checking by comparing **Logger clock** with the phone after a few days.
- **Sleep current** is dominated by the CAN transceiver, not the ESP32 (about 0.01 mA in deep sleep). This board uses an SN65HVD230 module ("VP230"), whose Rs pin is tied to ground, so the transceiver stays in normal mode — about 6–10 mA — plus the module's power LED (1–3 mA): expect roughly 10–15 mA from 12V (0.12–0.18 W, ~0.3 Ah a day) instead of ~0.5 W awake. Measure it with **Sleep now (test)**. If that's too much for the battery: remove the module's LED, and/or lift Rs (pin 8) off ground and drive it high from a spare RTC GPIO during sleep — the SN65HVD230's standby mode (~0.4 mA) keeps the receiver listening, so CAN wake-up still works (needs a firmware change to drive that pin).
- **On the bench** (no CAN traffic since starting) it never sleeps. The page's **Sleep now (test)** button (Status card, paired) forces it, e.g. to measure the sleep current with a bench supply; it wakes on CAN traffic, or power-cycle it.

The page's Status card shows **Sleep**: "Stays awake (no CAN traffic since starting)", "Awake (bike on)", or "Sleeps in m:ss unless CAN traffic resumes".

## Flash storage
`partitions.csv` splits the 16 MB flash into two 2 MB OTA app slots (the firmware is about 1.05 MB as of v14) and an 11.875 MB LittleFS data partition holding the [session files](#session-files) in `/sessions/` and the optional `/log.txt`. The partition is formatted automatically on first boot.

The firmware stops writing rows when less than 32 KB of free space is left, logs a "Storage full" message once, and carries on printing rows to Serial. Logging resumes once a sync deletes finished sessions. At the [logging rate](#logging-rate) that's roughly 6 hours of unsynced riding, or dozens of charges.

Changing `partitions.csv` moves the data partition, so flash the board over serial (not OTA) after any partition change and expect existing logs to be lost.

## Setup
1. Copy `include/secrets.h.example` to `include/secrets.h` and fill in your real values (this file is gitignored and never committed):
   - `SECRET_AP_PASSWORD` — WPA2 password (8-63 characters) for the logger's rescue WiFi access point (`ZEVA CAN`). Anyone who joins it while it's up can flash firmware at `/update`, so don't leave it weak
   - `SECRET_HOME_SSID` / `SECRET_HOME_PASSWORD` — your home WiFi, used only to set the clock by NTP at boot (the phone also sets it whenever the page connects)
   - `SECRET_BLE_PASSKEY` — a 6-digit Bluetooth pairing passkey of your choice (a number, no quotes, not `123456`), entered on the phone the first time the web page syncs or updates. The build stops with an error if it's missing
2. Build and flash with PlatformIO (`pio run --target upload`). This board's auto-reset circuit isn't reliable — if you see `Wrong boot mode detected`, hold **BOOT**, tap **EN/RESET** once, keep holding BOOT until the upload starts connecting, then release.
3. Set up the [Google Apps Script upload endpoint](#google-apps-script-upload-endpoint) and enter its URL in the web page.

(`SECRET_UPLOAD_SCRIPT_PATH`, used by the home-WiFi sync before v11, is no longer read by the firmware; an old `secrets.h` that still defines it builds fine.)

(Before v14 the firmware also served a live dashboard over its access point, with Chart.js embedded in `include/chartjs_gz.h`; both are gone — the phone page shows live data over Bluetooth.)

### Google Apps Script upload endpoint
The web page uploads to a Google Apps Script web app, [`google-apps-script/Code.gs`](google-apps-script/Code.gs), which writes into your Drive:
- one file per ride or charge: `<your folder>/sessions/<yyyy-mm>/<yyyy-mm-dd hh.mm.ss> ride.csv` (or `charge.csv`); data moved over from firmware before v11 goes in `sessions/legacy/`
- `<your folder>/sessions/sessions-index.json`: a summary of every session (start, end, rows, cell count, lowest/highest cell, biggest cell spread, pack voltage and current range) plus per-cell [health figures](#cell-health-figures), read by the [history page](#history-page)
- `<your folder>/sessions/stats/<session>.json`: running totals each session's figures are computed from, so each upload only processes its new rows

Each upload says which session and which byte offset it starts at. The script tracks how much of each session Drive already has, so anything sent twice — say the phone lost the connection after an upload landed but before it could tell the logger — is skipped instead of duplicated, and an upload that would leave a gap is refused (the page then resends from where Drive is). A `GET` returns `UPLOAD_READY v<n>` (v3 adds the health figures; v4 reads columns by header name and records each session's temperature range and Ah remaining at start and end, for firmware v15's new columns); the page needs v4 or later before syncing, so an outdated script can't misread the newer columns or mix session data into the old single `data.csv`. **After updating `Code.gs`, deploy a new version** (Deploy > Manage deployments > pencil > New version) so the URL serves it. The old single-file upload path is still there for firmware before v11. Health figures are only computed for sessions uploaded after the script is updated to v3.

To deploy it the first time:
1. Create a new project at [script.google.com](https://script.google.com) and paste in the contents of `google-apps-script/Code.gs`.
2. Under **Project Settings > Script Properties**, add a property named `DRIVE_FOLDER_ID` with the ID of the Drive folder you want logs uploaded to (the folder ID is the part of its URL after `/folders/`). This keeps the folder ID out of the committed script.
3. **Deploy > New deployment > Web app**: execute as **Me**, who has access **Anyone** (the page posts to it without signing in). Copy the web app URL (`https://script.google.com/macros/s/…/exec`) into the page's **Drive upload** box.

**To update it after `Code.gs` changes** (keeping the same URL): paste in the new code, then **Deploy > Manage deployments**, edit (pencil) the existing deployment, choose **Version: New version**, and **Deploy**. The page's **Test connection** then reports the script version.

### Cell health figures
The point of the history is spotting cells that are wearing out. For every row, each cell is compared with the **pack median** (the middle cell): state of charge and temperature move all cells together, so what's left is how a cell differs from its neighbours. Per cell, per session, `Code.gs` works out:

| Figure | Meaning |
|---|---|
| **Resistance vs pack** (`relIR`, mΩ) | Extra sag per amp compared with the median cell — the slope of (cell − median) against pack current (needs current to vary enough: a standard deviation of at least 5% of the ride's peak). A weak cell or a bad connection to it climbs clearly above 0 |
| **Under load** (`loadMv`, mV) | Average offset from the median during the hardest part of the ride: rows at or above 60% of that ride's own peak discharge current (from Drive script v5; v4 and earlier used a fixed 30 A). Scaling with each ride means it works for any pack size, and it doesn't need a setting |
| **At rest** (`restMv`, mV) | Average offset from the median below 2 A. Persistently low suggests lost capacity or self-discharge |
| **End of session** (`endMv`, mV) | Average offset over the last 10 rows — for a charge, where each cell finished relative to the others |
| **Lowest** (`minV`, V) | Lowest voltage the cell reached |

Checked against the September 2026 ride in `CELL_HEALTH.md`: cell 26 came out at +2.74 mΩ, −377 mV under load (−446 mV with the v5 rule, which uses this ride's top 40%: 137 A and above) and −62 mV at rest, while no other cell exceeded 0.16 mΩ, −16 mV or −4 mV — and the next three it ranked (24, 14, 1) are the ones those notes flagged as worth re-checking.

### History page
A second Apps Script web app, [`google-apps-script/history/`](google-apps-script/history/), shows the history: **cells to watch** (each cell's figures over the latest 5 rides, flagged *Watch* or *Replace soon* against thresholds at the top of `History.html`, plus its resistance trend in mΩ per month), **trend charts per cell** over time for each figure (cells to watch in colour, the rest in grey), and every ride and charge (with its module temperature range and Ah used or added, for sessions from firmware v15) — tap one for its pack voltage/current and cell voltage charts and a per-cell table.

It's a **separate project** so it can be deployed with access **Only myself** (you sign in with Google to open it; nobody else can), while the upload endpoint stays open for the logger page. To set it up:
1. Create another project at [script.google.com](https://script.google.com). Replace the default `Code.gs` with the contents of `history/History.gs`, and add an HTML file named `History` with the contents of `history/History.html`.
2. **Project Settings > Script Properties**: `DRIVE_FOLDER_ID` = the same folder ID as the upload script.
3. **Deploy > New deployment > Web app**: execute as **Me**, who has access **Only myself**. Open the URL (Google asks you to authorise Drive access the first time) and bookmark it or add it to your home screen. It works in any browser — no Bluetooth needed.

The thresholds (`WATCH`, `BAD`) are rough starting points; tune them as your own history builds up.

### Importing the old `data.csv`
Firmware before v11 synced everything into one ever-growing `data.csv` in the Drive folder. `importLegacyDataCsv()` in `Code.gs` splits it into ride sessions, exactly as if each had been synced from the logger (a file per ride under `sessions/`, with health figures and index entries), so the history page includes them. A gap of more than 10 minutes between rows starts a new ride; everything is filed as a ride. Old firmware wrote each row about 30 times, so exact repeats are dropped, and stray header lines and damaged rows are skipped. `data.csv` itself is left untouched.

To run it: in the **CAN Logger** project (with the current `Code.gs` pasted in and saved), pick `importLegacyDataCsv` in the function list at the top of the editor and click **Run**. Approve the extra permissions it asks for (reading the file in pieces and scheduling its own next run). It reads `data.csv` a few MB at a time, so size doesn't matter; Apps Script stops a run after 6 minutes, so it saves its progress in `sessions/import-state.json` and schedules itself to carry on a minute later until done — follow along under **Executions** in the left sidebar, which logs the percentage, then "Import finished: … rides". Running it again afterwards does nothing; `resetLegacyImport()` forgets the progress if you ever need to start over (after deleting the imported rides).

Timestamps in rows logged before firmware v5 are an hour off for most of the year (see [Boot sequence](#boot-sequence)); that doesn't affect the health figures.

### Demo data (for trying out the history page)
`createDemoData()` in `Code.gs` (run from the CAN Logger project's editor) writes 16 weeks of **made-up** rides and charges (Sep–Dec 2026: two rides and a charge a week) through the same health-figure code a real sync uses. There's a story to find in it: cell 26 is weak and slowly worsening, cell 24 starts healthy and drifts into *Watch*, cell 7 slowly sits lower at rest, and in charges cell 26 finishes high. The history page labels these sessions "demo" and notes them in its summary line.

`removeDemoData()` deletes them all again (to Drive's Bin). It only removes sessions that are both flagged demo and have a demo ID (an 8-character suffix starting `de30`; real and imported sessions always have 4), so real data can't be touched. Running `createDemoData()` twice replaces the demo sessions rather than doubling them.

## Boot sequence
1. Start the boot watchdog; if a new firmware on probation has failed to start 3 times in a row, [revert to the previous one](#automatic-revert-to-the-previous-firmware); otherwise decide whether this is a [safe-mode](#boot-watchdog-and-safe-mode) boot.
2. Mount flash (skipped in safe mode). Nothing else touches storage during boot.
3. Initialize CAN and start Bluetooth advertising — about a second after power-on, so logging and the phone page are ready straight away.
4. Start looking for home WiFi **in the background** (from `loop()`, up to 10 s): if found, set the clock by NTP (up to 15 s). Meanwhile the phone page can already connect and set the clock itself; whichever comes first wins. Then WiFi switches off — normal operation is Bluetooth-only. (In safe mode this step is skipped and [rescue WiFi](#rescue-wifi-fallback-updates) starts instead.)
5. About 10 s after boot: storage housekeeping — delete pre-v11 files and sessions that are already fully synced.

Before v12, the home-WiFi check blocked startup, so Bluetooth and CAN only started 10–25 s after power-on (the start of a ride wasn't logged, and the page couldn't find the logger yet).

If home WiFi isn't in range at boot, the clock stays unset until the phone page connects and sends the time. Until then nothing is written to flash — CAN data still prints to Serial — since row timestamps and session names are wall-clock based. The first row after the clock is set starts a new session.

Timestamps are in local time. From firmware v16 the logger uses **the phone's timezone**: on connect the page works out the phone's rules (including daylight saving) as a POSIX TZ string and sends `tz <rules>`; the logger applies it and keeps it for every later boot. Until a phone has connected, it uses the build's default: `SECRET_TIMEZONE` in `secrets.h` if set, otherwise NSW/VIC/ACT/TAS (`AEST-10AEDT,M10.1.0,M4.1.0/3`). Firmware v5–v15 always used the NSW/VIC/ACT/TAS rules. Before firmware v5, the clock was configured with `configTime(10h, 3600)`, which expands to US daylight-saving dates — so rows logged by earlier firmware are an hour off for most of the year (one hour behind during Australian summer, one hour ahead during Australian winter).

## Logging rate
The BMS modules report one at a time, so a complete pack snapshot is ready about 30 times a second. Before firmware v10 each one became a row: about **19 MB per hour**, enough to fill the flash in roughly 36 minutes. Analysis of a real ride showed about 60% of those rows were exact repeats of the previous one, a third of cell changes were ±1 mV noise, and pack voltage and current (which show sag under load) only update a few times a second.

From v10, incoming data just updates the latest values, and `logScheduler()` in `src/main.cpp` decides when to write a row, based on the EVMS state from its status broadcast (decoded per ZEVA's *CAN bus protocol for EVMS3*, rev 1.1: ID 30, low 3 bits of byte 0):

| EVMS state | Rule |
|---|---|
| Running (riding) | A row when something has really changed — pack voltage or current at its logged precision, the cell count, or any cell by **2 mV** or more since the last row *written* (so slow drift still shows, noise doesn't) — at most every **250 ms** (the EVMS's 4 Hz broadcast rate). Plus a **heartbeat** row every **5 s** even when nothing changed, so a gap in the data always means the logger wasn't logging, and flat stretches plot as flat |
| Charging | One row every **30 s** (cell voltages change over minutes) |
| Idle, Precharging, Stopped, Setup, or no EVMS status | Riding rate, but only while current is outside the idle deadband (`CURRENT_IDLE_THRESHOLD_MA`, 500 mA) |

No rows are written at all — not even heartbeats — once pack data is more than 3 s old, so stale values are never recorded as if current. Replaying that real ride through these rules gave 2.8 rows/s instead of 31, about **1.9 MB per hour** (11× smaller) with every pack voltage and current update still recorded; a 6-hour charge is roughly 0.1 MB. The constants (`RIDE_MIN_INTERVAL_MS`, `RIDE_HEARTBEAT_MS`, `CHARGE_INTERVAL_MS`, `CELL_CHANGE_MV`, `PACK_DATA_STALE_MS`) are at the top of that section of the code.

## Session files
Each ride and each charge is its own file in `/sessions/` on the logger, named by when it started and what it is, e.g. `20261230-084512-ride-3fa9.csv` (the last part is random, so two sessions can never share a name). A new session starts when logging switches between riding and charging, at the first row after power-up, when the cell count changes, or after 10 minutes without a row (`SESSION_GAP_MS`).

Each session has a sidecar `<id>.off` file recording how many of its bytes the phone has confirmed are on Drive. It's written to a temporary file and renamed into place, so a power cut can never lose or corrupt it. A finished session is deleted once all of it is confirmed; the current one keeps growing and is synced as it goes.

From v12, a `/data.csv` left by firmware before v11 (plus its `/data.offset` and `/data.gen`) is simply deleted shortly after boot — only the per-session history matters. (v11 moved it into a `00000000-000000-legacy-xxxx` session instead; the page and Drive script still understand that name, filed under `sessions/legacy/`.)

### CSV format
```
timestamp,packV,packI,ahRem,cell1,cell2,...,cellN,temp1,...,tempM
```
Every session file (on the logger and on Drive) starts with this header, sized to the real cell count and module count. Files from firmware before v15 have no `ahRem` or `temp` columns (`timestamp,packV,packI,cell1,...,cellN`), so anything reading these files should **find columns by header name**, not position; the Drive script and history page do.
- `timestamp`: local wall-clock date/time, `YYYY-MM-DD HH:MM:SS.mmm` (milliseconds from firmware v10, since riding rows can be 250 ms apart; earlier firmware wrote whole seconds). Rows are only ever written once the clock has been set that boot, so this is always a real value
- `packV`: pack voltage in volts (raw ZEVA value is in tenths of a volt)
- `packI`: pack current in amps, rounded to 0.1 A (raw ZEVA current is a signed 24-bit value offset by 8,388,608)
- `ahRem` (v15+): the EVMS's Ah remaining (state of charge), 0.1 Ah, from bytes 1–2 of its Broadcast Status packet (ID 30). Empty when there's no EVMS status
- `cellN`: individual cell voltage in volts to 3 decimal places (raw ZEVA cell voltage is in millivolts)
- `tempM` (v15+): BMS12 module temperatures in °C, two sensors per module in module order (`temp1`/`temp2` are module 1's, `temp3`/`temp4` module 2's, and so on), from each module's 4th reply packet (ID 304, 314, …; see ZEVA's "CAN bus protocol for BMS12 V3 modules"). Empty when that sensor isn't fitted (the module reports 0)

## Bluetooth (BLE) interface
The logger advertises as `ZEVA CAN` over Bluetooth LE (NimBLE, one connection at a time) so a phone can talk to it with no WiFi involved, through a web page on GitHub Pages opened in a Web Bluetooth browser such as **Bluefy** on iPhone (iOS Safari doesn't support Web Bluetooth).

### The web page (`docs/`)
[`docs/index.html`](docs/index.html) is served by GitHub Pages at `https://soyachips.github.io/ZEVA_CAN_Logger/` (Settings > Pages: deploy from branch `main`, folder `/docs`). Open it in **Bluefy** and tap **Connect**. It sets the logger's clock from the phone, shows the bike's state, status and live cell voltages, and has:
- **Sync to Drive** — uploads every ride and charge not yet fully on Drive, each to its own file, and the logger clears finished ones. **Sync automatically every 30 s while this page is open** (on by default) keeps a ride uploading as you go. The phone needs internet (mobile data or home WiFi, not the `ZEVA CAN` access point)
- **On the logger** — every session still stored, with how much is already on Drive; **Save** reads one to the phone, then **Share** saves it to Files or sends it, without changing anything on the logger
- **Firmware update** — installs a `firmware.bin` from the phone over Bluetooth (see below)

The Apps Script URL is entered once under **Drive upload** and kept only in the phone's browser storage — the page is public, and that URL is effectively a key that can write to your Drive, so it never goes in the repo. **Test connection** checks the URL and the script version without uploading anything.

**How a sync works:** the page first writes `pair` to the Commit characteristic (iOS's pairing prompt appears the first time — enter `SECRET_BLE_PASSKEY`), so cancelling pairing never leaves data on Drive the logger doesn't know about. It checks the Apps Script version, asks the logger for its session list, then for each session with unsynced bytes: streams it from its sync offset, uploads it in ~256 KB pieces split at row boundaries, and after each piece Drive accepts writes `ack <session> <offset>` to move that session's offset forward. Drive skips anything it already has, so a piece resent after a dropped connection never duplicates rows.

Uploads are sent as `text/plain`, which keeps them a "simple" cross-origin request with no CORS preflight (Apps Script can't answer one).

### Protocol
Service `e7a10000-3c5b-4f8e-9d21-6b0f2a9c4d17`; all characteristic UUIDs share the suffix `-3c5b-4f8e-9d21-6b0f2a9c4d17`.

| Characteristic | UUID | Properties | Contents |
|---|---|---|---|
| Status | `e7a10001-…` | read | JSON, refreshed every second: `fw`, `ota` (OTA state), `safe` (safe mode, v12+), `fs` (storage mounted, v12+), `time` (clock set?), `now` (Unix time), `log` (a session file open?), `sess` (session files stored), `file` (their total size), `synced` (how much of that is confirmed on Drive), `fsFree`, `heap`, `minHeap`, `up` (seconds), `xfer` (stream running?), `mtu`, `upd` (firmware-update state), `evms` (EVMS state: 0 Idle, 1 Precharging, 2 Running, 3 Charging, 4 Stopped, 5 Setup, −1 no EVMS status for 3 s), `evmsErr` (EVMS error code, 0 = none) and `aux` (12V battery, 0.1 V). `gen` is always 0 from v11 (it was the single data file's ID before); from v13, `canAgo` (seconds since the last CAN frame, −1 if none since starting) and `sleepIn` (seconds until deep sleep, −1 if something is keeping it awake); from v14, `rescue` (rescue WiFi up) and `revertedFrom` (version the logger reverted away from, empty if none); from v15, `ah` (EVMS Ah remaining in tenths, −1 unknown) and `tLo`/`tHi` (lowest/highest module temperature in °C, −999 if none); from v16, `tz` (the timezone rules in use) |
| Control | `e7a10002-…` | write | UTF-8 text commands: `time <unix seconds UTC>` sets the clock; `tz <POSIX TZ string>` (v16+) sets and saves the timezone; `list` streams the session list on Data, one `<id>,<size>,<synced>,<1 if current>` line per session; `get <session id> <offset>` streams that session from the offset to its current size (refused — aborted — if there's no such session); `stop` cancels a stream |
| Data | `e7a10003-…` | notify | Stream packets: 4-byte little-endian offset, then the bytes at that offset. A packet with no bytes and offset equal to the total size marks the end; offset `0xFFFFFFFF` means the stream was aborted (phone disconnected, no such session, or the session was deleted meanwhile) |
| Live | `e7a10004-…` | notify | One pack snapshot per second while subscribed, split across packets as `[frame#][part][part count]` + a slice of `[u16 packV in 0.1 V][i32 packI in mA][u16 cell count][u16 cell mV …]`, all little-endian. Lossy: a frame that can't be fully sent is dropped |
| Commit | `e7a10005-…` | write, **paired only** | UTF-8 text: `pair` (no-op, used to trigger pairing up front; also confirms a `pending-verify` firmware image); `ack <session id> <offset>` — everything before `offset` of that session is safely on Drive: moves its offset forward (never back), and deletes a finished session once all of it is confirmed. Also `ota begin <size> <sha256 hex>`, `ota end`, `ota abort` (see Firmware update over Bluetooth), `erase storage` (v12+: reformat storage and restart, see [Safe mode](#boot-watchdog-and-safe-mode)), `sleep` (v13+: deep-sleep now, for testing; refused while new firmware is unconfirmed — see [Power](#power)), and `rescue wifi` (v14+: start the rescue WiFi access point and update page until restart — see [Rescue WiFi](#rescue-wifi-fallback-updates)). Requires an encrypted, passkey-authenticated (bonded) link, enforced by NimBLE |
| OTA | `e7a10006-…` | write, write without response (**paired only**), notify | Firmware image packets `[u32 offset][bytes]`. Notifies progress `[u32 bytes received][u8 state][u8 error][u32 end of last packet seen]`: state 0 idle, 1 receiving, 2 verifying, 3 installed (restarting), 4 failed |

A stream covers a session as it was when `get` arrived; rows logged meanwhile can be fetched with another `get` from where it ended. Because the commands are plain text, the protocol can be poked at with a generic BLE app such as **nRF Connect**.

All BLE work (commands, file reads, sending) happens in `loop()`, a few packets per pass so CAN reception keeps up, and never at the same time as logging. The page queues its streams too, so a session-list refresh can never interleave with a sync's file stream.

### Firmware update over Bluetooth
From v7, the page's **Firmware update** card installs a `firmware.bin` chosen from the phone's Files app — no need to join the `ZEVA CAN` WiFi. Build it as usual (`pio run -e esp32s3`), get `.pio/build/esp32s3/firmware.bin` onto the phone (e.g. via Drive), open the page in Bluefy, connect, choose the file and tap **Install** twice. It takes about 2 minutes for a 1.1 MB image (11 KB/s measured on an iPhone 11 with v9).

**The firmware file is never hosted on GitHub Pages**, even though that would save a step: `firmware.bin` has the WiFi passwords, AP password and BLE passkey from `secrets.h` compiled into it, and the repo is public.

How it works:
1. The page checks the file starts with the ESP32 image magic byte (`0xE9`) and fits the 2 MB slot, and computes its SHA-256.
2. It pairs, then sends `ota begin <size> <sha256>` on Commit. The logger refuses if the *running* firmware is still `pending-verify` — writing the other slot then would destroy the only image to roll back to.
3. It writes the image to the OTA characteristic in packets of up to 240 bytes (178 with iOS's usual MTU), in windows of 32 **without waiting for a response to each**, then waits for the logger's progress notification. The logger copies packets into a 48-deep queue from the NimBLE task and writes them to flash from `loop()` (through the same Arduino `Update` library the WiFi upload uses). It only ever accepts the packet at exactly the next expected offset; anything else — a packet lost from a burst, one dropped because the queue was full during a flash erase, a duplicate — is discarded, and the notification's "received" and "last packet seen" fields tell the page to resend from where it got to (go-back-N). A flash write error, 30 s without data or a dropped connection abort the update cleanly; the running firmware is untouched. (v7–v8 firmware has no write-without-response; the page detects that and falls back to one acknowledged write per packet, at about 3–4 KB/s.)
4. `ota end`: the logger compares the SHA-256 of what it wrote against the phone's, then `Update.end()` has ESP-IDF validate the image and switch the boot slot. It restarts 1.5 s later.
5. The new image boots `pending-verify`. The page reconnects by itself (or tap **Reconnect** within 15 minutes) and writes `pair`, which confirms it — see [Automatic rollback](#automatic-rollback-ota-safety-net).

The logger asks iOS for a fixed 15 ms connection interval and the 2M radio PHY (iOS decides whether to grant them). While an update runs, streams and live data pause; CAN logging carries on, though flash erases can briefly delay it, so update while parked — and keep the logger powered until the page says the new version is confirmed (a power cut before that rolls it back).

### Pairing and iOS's feature cache
The logger has no screen, so it uses a fixed passkey (`SECRET_BLE_PASSKEY`) as its "display". Bonds are kept in NVS, which survives OTA updates. If pairing ever gets stuck (e.g. a mistyped passkey), forget `ZEVA CAN` in iOS Settings > Bluetooth and sync again to re-pair.

iOS caches the list of services and characteristics of a bonded device, so after an update that adds a characteristic, a phone paired with the older firmware won't see it (this happened going from v6 to v7). From v8, `BLE_GATT_LAYOUT_VERSION` in `src/main.cpp` is stored in NVS; when a new build's value differs, the logger sends a Service Changed indication the next time the bonded phone reconnects with encryption, which makes iOS rediscover. **Bump it whenever a service or characteristic is added, removed or changes properties.** If the phone still can't see something, the page shows a banner with the fallback: Forget This Device, then reconnect and re-pair.

## Rescue WiFi (fallback updates)
From v14 the logger is **Bluetooth-only in normal use**: no access point, web server or on-board dashboard (less code, roughly 100 mA less while awake, no WiFi/Bluetooth memory contention). Home WiFi is still used briefly at startup to set the clock, then WiFi switches off.

WiFi comes back only as a **rescue route** for installing firmware if Bluetooth updates ever fail:
- **automatically in safe mode**, or
- **on request**: the page's **Start rescue WiFi** button (Firmware update card, paired, two taps; Commit `rescue wifi`). It stays on until the logger restarts, and the logger doesn't sleep meanwhile.

To install over rescue WiFi:
1. **Build** the firmware (`pio run -e esp32s3`) and get `.pio/build/esp32s3/firmware.bin` onto the phone's Files app (or a laptop) *before* joining, since the logger's network has no internet.
2. **Join the `ZEVA CAN` WiFi network** using `SECRET_AP_PASSWORD`. iOS may warn it has no internet; stay connected (and if the page stops loading after a restart, check iOS hasn't hopped back to home WiFi).
3. **Open `http://10.1.1.1`** (a small rescue page with the firmware status) and follow **Install firmware**, or go straight to `http://10.1.1.1/update`. Upload `firmware.bin`; the logger restarts into it.
4. **Reconnect within 15 minutes** (the Bluetooth page, or rejoin the WiFi and reload `10.1.1.1`) so the new firmware is confirmed.

The rescue WiFi network's name and addressing (`AP_SSID`, `apIP`, `apSubnet` in `src/main.cpp`): SSID `ZEVA CAN`, device at `10.1.1.1`, clients get addresses by DHCP.

### Automatic rollback (OTA safety net)
There's no USB recovery path in normal use, so a new image has to prove it still lets you back in before it's kept. The Arduino-ESP32 bootloader has app rollback enabled: a freshly flashed image boots in the `pending-verify` state, and if the chip resets while it's still pending, the bootloader goes back to the previous image.

The firmware confirms a new image only once **the web page has written `pair` over a paired Bluetooth link (or a client has loaded the rescue WiFi page or `/status`), and it has been up for 30 seconds**. (The page does that automatically whenever it connects to firmware that's still `pending-verify`, including right after a Bluetooth update.) If that hasn't happened within **15 minutes** of boot — because the image crashes, hangs, or Bluetooth doesn't work — it rolls itself back. The page's Status card shows the firmware state:

| State | Meaning |
|---|---|
| `pending-verify` | New image, not yet confirmed — it will roll back if the board resets now |
| `valid` | Confirmed |
| `new` | The bootloader doesn't support rollback — the safety net isn't active |

Bump `FW_VERSION` (top of `src/main.cpp`) for every update so you can tell images apart.

This was verified on the real board: v1 → v2 flipped `app0` → `app1` and confirmed, and a test build that never confirmed itself (`OTA_TEST_NEVER_CONFIRM = true`) went back to v2 on reboot. Keep `OTA_TEST_NEVER_CONFIRM = false` in normal builds.

**Every future build must keep the safety block** (`verifyRollbackLater()`, `otaSafetyBegin()` / `otaSafetyLoop()`, the Bluetooth `pair` command and the `otaNoteClientSeen()` calls in the rescue page handlers), or the image *after* it loses this protection. Partition-table changes still can't be done over OTA.

### Automatic revert to the previous firmware
Rollback only protects an image until it's confirmed. v11 found the gap: it ran fine and was confirmed, then a later startup hung — no rollback. From v14, a new build is **on probation until it has started cleanly 5 times** (each start running a full minute, `PROBATION_CLEAN_BOOTS`). If a build on probation fails to start 3 times in a row (watchdog or crash resets), the logger **switches back to the previous firmware** in the other OTA slot and restarts into it, instead of stopping in safe mode. The page then shows a banner: "Running the previous firmware. vN kept failing to start…" until the next install.

It only ever reverts to a slot whose firmware itself **completed its probation under this logic** (recorded as `good_<slot>` in NVS, cleared the moment an update starts overwriting that slot). So it can't revert into firmware from before v14 — for example the v11 that hung, still sitting in the other slot after a serial recovery. When there's no such slot, safe mode (below) is the fallback, as before. ESP-IDF also validates the image before switching.

### Boot watchdog and safe mode
From v12:
- **The main task is watched by the task watchdog** from the first line of `setup()`, through every `loop()`. If it's stuck for 30 s (`TASK_WDT_TIMEOUT_S`) the chip resets instead of hanging forever. Mounting or formatting storage gets 240 s (`STORAGE_WDT_TIMEOUT_S`), since formatting the 11.8 MB partition can legitimately take a minute or more.
- **Resets caused by a watchdog or crash are counted** in RTC memory, which survives resets but not power cuts — so ordinary power loss never counts. After 3 in a row (`SAFE_MODE_AFTER_FAILED_BOOTS`) — and if there's no known-good previous firmware to revert to — the logger **starts in safe mode**: storage isn't touched at all (nothing is logged), home WiFi is skipped, but Bluetooth and rescue WiFi start, so a firmware update can always get in. The count clears once a startup has run for a minute.
- **The page shows a safe-mode banner** with **Erase stored data and restart** (two taps, paired only): it reformats the storage partition (every stored session is lost) and restarts — a way out of a damaged filesystem without a cable. Over Bluetooth it's Commit `erase storage`.
- Storage housekeeping runs 10 s after startup, under the watchdog, not during it.

### Recovery over serial (USB-to-serial adapter)
Needed only when neither Bluetooth nor rescue WiFi comes up at all (as with v11 before safe mode existed). Use a 3.3V adapter (CP2102, CH340): adapter TX → board RX0, adapter RX → board TX0, GND → GND; power the board as usual.
1. **See where it stops**: `pio device monitor -p COMx -b 115200`, then reset the board (EN). The boot log shows each step.
2. **Erase stored data** (optional; all sessions are lost): `pio pkg exec -p tool-esptoolpy -- esptool.py --chip esp32s3 --port COMx erase_region 0x410000 0xBE0000` (the `spiffs` partition from `partitions.csv`). The next boot formats it.
3. **Flash firmware**: `pio run -e esp32s3 -t upload --upload-port COMx`, using the BOOT/EN sequence from [Setup](#setup) if it doesn't connect. This also resets which OTA slot boots.

## Debug/event log (`/log.txt`)
A single evergreen text file in flash storage that mirrors boot, WiFi/NTP, session and Bluetooth events (not raw telemetry) with a timestamp on each line — useful for figuring out what happened on a run with no serial monitor attached. It's opened before any WiFi activity, so it captures the whole boot sequence, including cases where NTP never syncs. Each line is prefixed `[YYYY-MM-DD HH:MM:SS]` once the clock is set, or `[boot+Nms]` before that. It is never rotated or purged.

**Off by default** (`DEBUG_LOG_ENABLED = false` in `src/main.cpp`). The file shares flash with the session files and is never synced or cleared, so leaving it on permanently slowly eats into logging space. Flip it to `true` for a specific diagnostic session and back to `false` for normal use. When disabled, every `DebugLog.*` call still prints to Serial as normal — only the file write is skipped.

## Using this on your own bike
The firmware, page and Drive scripts aren't tied to this pack:
- **Any number of BMS12 modules (up to 16, IDs 0–15) and cells (up to 12 per module).** Cell counts come from the EVMS's cell-numbers message (ID 56), or from the cells actually reporting. From v16 the module IDs don't need to start at 0 or be consecutive: a module counts as part of the pack while it has reported in the last 3 seconds. A module that drops off is left out of the rows rather than logged with stale values (which starts a new session).
- **Any number of temperature sensors**: two columns per module, left empty where a sensor isn't fitted.
- **Any timezone**: taken from the phone (v16+).
- **Any pack size for the health figures**: "under load" and the resistance figure scale with each ride's own peak current (Drive script v5+).

What each person needs:
- **The same hardware**: an ESP32-S3-WROOM-1-N16R8 with an SN65HVD230 (or similar) on GPIO 12 (TX) / 14 (RX), and this partition table. Other boards need pin and partition changes.
- **Standard ZEVA settings**: CAN at 250 kbps, BMS12 V3 modules at IDs 300+, and an EVMS3 broadcasting status (ID 30), current (ID 40) and cell numbers (ID 56). A non-default bus speed or a different master controller needs code changes.
- **Their own `include/secrets.h`** (from `secrets.h.example`): Bluetooth passkey, rescue WiFi password, home WiFi (optional), default timezone (optional). They build and flash their own firmware: a `firmware.bin` contains its builder's secrets, so never share one.
- **Their own Google side**: their own copies of both Apps Script projects and Drive folder (see [Setup](#setup)). The Bluefy page on GitHub Pages can be shared as is: each phone stores its own Apps Script URL.
- **Thresholds to suit their cells**: the *Watch* / *Replace soon* limits at the top of `History.html` are in mΩ and mV and were set for this pack (26 cells, ~230 A peaks). Resistance depends heavily on cell size and pack current, so watch where the healthy cells sit for a few rides, then set the limits a margin outside that.
- **At rest** is still a fixed "below 2 A", which is near zero for most packs.

## Known limitations
- The phone page needs a Web Bluetooth browser — Bluefy on iPhone, since no iOS browser engine supports it — and its Apps Script URL lives only in that browser's storage, so it has to be re-entered if Bluefy's website data is cleared. Syncing (and auto-sync) only happens while the page is open in the foreground; iOS suspends it in the background.
- The Apps Script rewrites a session's whole Drive file on each upload (Apps Script can't append), which is fine at a few MB per session but would slow down for an unusually long single session.
- Flash storage is limited to about 11.8 MB. If rides go unsynced for long enough, logging pauses once storage is full and those rows are lost.
- On always-on 12V, deep sleep and CAN wake-up (v13) haven't been tested on the bike yet. Sleep current depends on the board's regulator and CAN transceiver — measure it (Status card's **Sleep now (test)**). The sleep clock drifts more than the awake one; the phone corrects it each ride and home WiFi at each wake.
- After a power loss (12V battery disconnected), or if powered from the EVMS's switched 12V instead, the logger starts with no clock: rows are only logged once home WiFi (at startup) or the phone page sets it.
- Session files and the Bluetooth sync of real rows are still to be checked on the bike (verified in simulation).
- v11 hung at startup on the real board after running fine at first; the exact cause hasn't been confirmed yet (it needs the serial boot log). v12 adds the boot watchdog and safe mode so that kind of failure can't leave the board unreachable again, and does no storage housekeeping during boot.
