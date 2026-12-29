# ZEVA ESP32 Cell Voltage Logger

An ESP32-S3-based logger for ZEVA BMS CAN data. It listens for ZEVA BMS packets on CAN, logs pack/cell voltages as CSV to the module's internal flash, hosts its own WiFi access point with a live web dashboard, and automatically uploads whatever hasn't been synced yet to Google Drive once it detects it's parked at home. It also talks Bluetooth LE to a web page on GitHub Pages (opened in Bluefy on iPhone) that can set its clock, show live cell voltages, sync to Drive through the phone's internet, and install firmware updates — no WiFi needed.

## Current behavior
- uses ESP32 TWAI (native CAN) on pins `TX=IO12`, `RX=IO14` at 250 kbps
- listens for 29-bit ZEVA BMS packet IDs starting at decimal `300`, plus core EVMS broadcasts (pack voltage/current, per-module cell counts)
- merges module data into a single contiguous pack snapshot, and writes a row only when it's worth it: while riding (EVMS Running), when something has really changed, at most 4 rows a second plus a heartbeat every 5 s; while charging (EVMS Charging), one row every 30 s — see [Logging rate](#logging-rate)
- logs to a single file (`/data.csv`) on a LittleFS partition in internal flash, only once the clock has been set this boot (by NTP over home WiFi, or by a phone over BLE) — rows from unsynced sessions are still printed to Serial but not written to flash
- if flash storage fills up (about 11.8 MB usable), logging pauses until the next sync (home WiFi or the phone page) clears the file — see [Flash storage](#flash-storage)
- the local file is deleted only once its contents are *fully* synced to Drive, so the next row logged starts a fresh file — a backlog too big to sync in one pass instead makes incremental progress via a persistent byte offset — see [Idle-triggered Drive sync](#idle-triggered-drive-sync)
- hosts a WiFi access point (`ZEVA CAN`, device at `10.1.1.1`) serving a live dashboard (voltage/current + per-cell trend charts), plus firmware OTA updates at `/update` via ElegantOTA, with automatic rollback if a new image isn't confirmed — see [Flashing firmware over WiFi (OTA)](#flashing-firmware-over-wifi-ota)
- automatically detects when the vehicle has been idle (current within a small deadband of 0 A) for 15 seconds, and if a known home WiFi network is in range, syncs the entire not-yet-synced backlog to a persistent file on Google Drive — one bounded batch at a time (read into RAM with WiFi off, then WiFi on to upload), looping through batches until fully caught up rather than syncing only a capped amount per visit — see [Idle-triggered Drive sync](#idle-triggered-drive-sync)
- advertises a Bluetooth LE service (`ZEVA CAN`) so a phone can set the clock, read status, receive live pack data, sync `/data.csv` to Drive and install firmware updates without any WiFi; syncing and updating need a passkey-paired link — see [Bluetooth (BLE) interface](#bluetooth-ble-interface)
- can optionally mirror boot/connectivity/upload events (not raw telemetry) to a single evergreen `/log.txt` debug file in flash with per-line timestamps, so a run can be diagnosed without a serial monitor attached — off by default, see [Debug/event log](#debugevent-log-logtxt)

## Required hardware
- Custom board built around an ESP32-S3-WROOM-1-N16R8 module (16 MB flash, 8 MB octal PSRAM — the partition table and memory settings in `platformio.ini` assume exactly this part)
- CAN transceiver (for example MCP2562 or SN65HVD230)
- 120Ω termination resistor on each end of the CAN bus
- USB-to-serial adapter on UART0 for flashing and the serial monitor (the S3's native USB isn't used)

No SD card: logs are stored in the module's internal flash.

## Wiring
### CAN transceiver
- ESP32-S3 `IO12` → CAN transceiver `TX` / `TXD`
- ESP32-S3 `IO14` → CAN transceiver `RX` / `RXD`
- CAN transceiver `CANH` and `CANL` → CAN bus lines
- Terminate the bus with 120Ω at both ends

## Flash storage
`partitions.csv` splits the 16 MB flash into two 2 MB OTA app slots (the firmware is about 1.26 MB as of v9) and an 11.875 MB LittleFS data partition for `/data.csv`, `/data.offset`, `/data.gen` (the data file's ID, see [Bluetooth (BLE) interface](#bluetooth-ble-interface)) and the optional `/log.txt`. The partition is formatted automatically on first boot.

The firmware stops writing rows when less than 32 KB of free space is left, logs a "Storage full" message once, and carries on printing rows to Serial. Logging resumes once a sync (home WiFi or the phone page) deletes the fully uploaded data file.

Changing `partitions.csv` moves the data partition, so flash the board over serial (not OTA) after any partition change and expect existing logs to be lost.

## Setup
1. Copy `include/secrets.h.example` to `include/secrets.h` and fill in your real values (this file is gitignored and never committed):
   - `SECRET_AP_PASSWORD` — WPA2 password (8-63 characters) for the logger's own `ZEVA CAN` access point. Anyone who joins the AP can flash firmware at `/update`, so don't leave it weak
   - `SECRET_HOME_SSID` / `SECRET_HOME_PASSWORD` — your home WiFi, used for NTP sync and automatic data upload
   - `SECRET_UPLOAD_SCRIPT_PATH` — the path portion of your Google Apps Script Web App deployment URL (everything after `script.google.com`)
   - `SECRET_BLE_PASSKEY` — a 6-digit Bluetooth pairing passkey of your choice (a number, no quotes, not `123456`), entered on the phone the first time the web page syncs to Drive. The build stops with an error if it's missing
2. Build and flash with PlatformIO (`pio run --target upload`). This board's auto-reset circuit isn't reliable — if you see `Wrong boot mode detected`, hold **BOOT**, tap **EN/RESET** once, keep holding BOOT until the upload starts connecting, then release.

The dashboard's charting library (Chart.js) is built into the firmware and served from `/chart.js`, because the access point has no internet. It's stored gzipped in `include/chartjs_gz.h`; to change the Chart.js version, run `python tools/embed_chartjs.py <version>` and rebuild.

The access point's SSID and addressing (`AP_SSID`, `apIP`, `apSubnet`) are set near the top of `src/main.cpp`: SSID `ZEVA CAN`, subnet `10.1.1.0/24`, device at `10.1.1.1`, clients get addresses from `10.1.1.2` up by DHCP.

### Google Apps Script upload endpoint
The firmware POSTs each chunk's raw CSV body to `https://script.google.com{SECRET_UPLOAD_SCRIPT_PATH}?filename=data.csv&first=<true|false>` with `Content-Type: text/csv`. The handler in [`google-apps-script/Code.gs`](google-apps-script/Code.gs):
- reads the chunk from `e.postData.contents`
- appends it to a persistent file (default name `data.csv`) in a folder read from a `DRIVE_FOLDER_ID` script property (see setup below), creating that file on the very first-ever sync
- if `first=true` (the first chunk of a sync — the only one that can contain a CSV header line) and the file already exists, strips a leading `timestamp,...` line from the incoming chunk before appending, so headers don't end up duplicated partway through the file
- returns a response containing the exact text `UPLOAD_SUCCESS` (the firmware only logs a successful archive when that substring shows up in the response body)
- must be deployed as a Web App with access set to **Anyone**, since the ESP32 connects anonymously

To deploy it:
1. Create a new project at [script.google.com](https://script.google.com) and paste in the contents of `google-apps-script/Code.gs`.
2. Under **Project Settings > Script Properties**, add a property named `DRIVE_FOLDER_ID` with the ID of the Drive folder you want logs uploaded to (the folder ID is the part of its URL after `/folders/`). This keeps the folder ID out of the committed script, the same way `include/secrets.h` keeps credentials out of the firmware source.
3. Deploy as a Web App (execute as yourself, access: Anyone), then copy the path portion of the deployment URL into `SECRET_UPLOAD_SCRIPT_PATH` in `include/secrets.h`.

Note: the Drive file just keeps growing across every successful sync (there's no local rotation/purge of it — that's a manual housekeeping task if it ever gets unwieldy), since the local device only ever holds the not-yet-synced portion and clears it after each successful upload.

## Boot sequence
1. Try connecting to home WiFi (≤10s). If found, sync the clock via NTP, then disconnect.
2. Start the `ZEVA CAN` access point at `10.1.1.1` and the web dashboard + OTA server. The AP stays up from then on, except while an idle sync has the radio connected to home WiFi; it comes back as soon as the sync finishes.
3. Initialize CAN (flash storage is mounted at the very start of boot). If the clock was synced in step 1, open (or resume appending to) `/data.csv`. A brand-new file gets a placeholder-width header (`cell1..cell192`, covering the maximum possible module/cell configuration) so the file exists immediately — useful for bench testing without a live CAN bus — and that header is rewritten to the real cell count the moment the first actual CAN row is logged (see CSV data file format).
4. Start BLE advertising (see [Bluetooth (BLE) interface](#bluetooth-ble-interface)).

If home WiFi isn't in range at boot, the clock stays unset (the access point has no internet, so it can't provide NTP) until a phone connects over BLE and sends the time. Until then nothing is written to flash — CAN data still prints to Serial — since row timestamps are wall-clock based. The moment the phone sets the clock, `/data.csv` is opened exactly as in step 3 and logging starts. The logger is normally always powered, so one phone connection after a power loss covers everything until the next one.

Timestamps use the NSW/VIC/ACT/TAS timezone rules (`TIMEZONE` in `src/main.cpp`: AEST, AEDT from the first Sunday in October to the first Sunday in April). Before firmware v5, the clock was configured with `configTime(10h, 3600)`, which expands to US daylight-saving dates — so rows logged by earlier firmware are an hour off for most of the year (one hour behind during Australian summer, one hour ahead during Australian winter).

## Flashing firmware over WiFi (OTA)
There are two ways to update without a cable: over Bluetooth from the web page (firmware v7+, see [Firmware update over Bluetooth](#firmware-update-over-bluetooth)), or over the `ZEVA CAN` WiFi as described here. Keep the WiFi way working as the fallback.

No USB cable needed. PlatformIO doesn't push anything anywhere by itself — it only builds the `.bin` file; you upload that file manually through ElegantOTA's web page.

1. **Build (don't flash) the new firmware**: `pio run -e esp32s3`. This produces `.pio/build/esp32s3/firmware.bin` on your computer — it does not touch the ESP32.
2. **Power on the ESP32** and wait about 10 seconds (it checks for home WiFi first, then starts its access point).
3. **Join the `ZEVA CAN` WiFi network** from your computer or phone, using `SECRET_AP_PASSWORD`. Your device may warn the network has no internet; stay connected anyway.
4. **Open `http://10.1.1.1/update`** in a browser.
5. Choose `firmware.bin` on that page and upload it. The board flashes and reboots into the new firmware automatically.

**From a phone instead of a laptop**: upload `firmware.bin` to Google Drive from your computer, then on your phone download it from the Drive app to local storage (not just preview it — the browser's upload picker needs an actual file, e.g. in the Files app / Downloads). Do this *before* joining `ZEVA CAN`, since that network has no internet. Then join it, open `http://10.1.1.1/update` and upload the file the same way.

**iPhone tip**: after the board reboots, iOS may quietly switch back to a network with internet (e.g. home WiFi), leaving the dashboard stuck on "Firmware: loading...". Check you're still joined to `ZEVA CAN`, or temporarily turn off Auto-Join for your home network.

### Automatic rollback (OTA safety net)
There's no USB recovery path in normal use, so a new image has to prove it still lets you back in before it's kept. The Arduino-ESP32 bootloader has app rollback enabled: a freshly flashed image boots in the `pending-verify` state, and if the chip resets while it's still pending, the bootloader goes back to the previous image.

The firmware confirms a new image only once **a client has loaded the dashboard (or `/data` / `/status`), or the web page has written `pair` over a paired Bluetooth link, and it has been up for 30 seconds**. (The page does that automatically whenever it connects to firmware that's still `pending-verify`.) If that hasn't happened within **15 minutes** of boot — because the image crashes, hangs, or the access point doesn't come up — it rolls itself back. The home Drive sync is held off while an image is unconfirmed, so it can't take the AP down during that window.

**So after every OTA, reach the logger within 15 minutes:** either rejoin `ZEVA CAN` and open `http://10.1.1.1` (keep it open for at least 30 seconds after boot), or connect from the web page over Bluetooth, which confirms it automatically (after a Bluetooth update the page reconnects by itself). The status line under the heading shows:

| Field | Meaning |
|---|---|
| `v<N> (built <date time>)` | `FW_VERSION` near the top of `src/main.cpp` — bump it for every OTA so you can tell images apart |
| `app0` / `app1` | Which OTA slot is running; flips on every successful update |
| `pending-verify` | New image, not yet confirmed — it will roll back if the board resets now |
| `valid` | Confirmed; this is the image the board falls back to from now on |
| `new` | The bootloader doesn't support rollback — the safety net isn't active |

The dashboard also has a **Reboot Logger** button (tap twice; `POST /reboot`).

This was verified on the real board: v1 → v2 flipped `app0` → `app1` and confirmed, and a test build that never confirmed itself (`OTA_TEST_NEVER_CONFIRM = true`) went back to v2 on reboot. Keep `OTA_TEST_NEVER_CONFIRM = false` in normal builds.

**Every future build must keep the safety block** (`verifyRollbackLater()`, `otaSafetyBegin()` / `otaSafetyLoop()` and the `otaNoteClientSeen()` calls in the dashboard handlers), or the image *after* it loses this protection. It can't catch an image that runs and confirms itself but breaks something later, and partition-table changes still can't be done over OTA.

## Idle-triggered Drive sync
Once pack current has read within `CURRENT_IDLE_THRESHOLD_MA` of zero (a deadband, not an exact-zero check — current sensors have noise/offset and rarely read exactly 0 at rest) for 15 straight seconds, and the home WiFi network is actually in range, the logger loops through batches until the whole backlog is drained (or something stops progress):
1. reads how many bytes of `/data.csv` are already synced from a persistent marker file (`/data.offset`; 0 if it doesn't exist), then reads *from that offset* into a series of adaptively-sized RAM chunks (`readDataFileToChunks()`, preferred size `UPLOAD_CHUNK_SIZE` = 16KB, shrinking down to `MIN_UPLOAD_CHUNK_SIZE` = 512B if the preferred size won't allocate), stopping once it hits `MAX_UPLOAD_CHUNKS`, `MAX_BATCH_BYTES` (32KB total), or there's simply no more file left — **radio off for this step**
2. brings WiFi back up and connects to the home network
3. POSTs each chunk in turn (`uploadChunksToGoogleDrive()` / `uploadOneChunk()`) — pure network I/O, no more file access
4. if every chunk in the batch uploaded successfully: if that batch reached the end of the file, deletes the local file and offset marker (fully synced) and stops; otherwise advances `/data.offset` by however many bytes were just synced and **goes straight back to step 1 for the next batch**, radio off again for that read
5. once done (fully synced) or stopped early (read failure, lost connection mid-sync, or upload failure), disconnects/powers down the radio

This is deliberately unhurried — every CAN update gets logged (see Current behavior), and a sync will keep working through however large a backlog has built up rather than draining it a capped batch at a time across separate parking visits. The tradeoff is CAN reception stays blocked for the whole multi-batch sync, which can take a while for a large backlog; that's judged an acceptable cost against ever losing logged rows or waiting on multiple separate stop-start cycles to fully catch up.

Steps 2-3 are pure network I/O with no file access at all, and step 1 (repeated each batch) is the only file access, always done with the radio off. This split dates from the SD-card prototype, where SD I/O while WiFi was transmitting caused `sdCommand()` failures. Internal flash doesn't have that electrical problem, so streaming straight from the file during upload would now be viable and could simplify this batching/chunking machinery; the read-then-upload design was kept as-is in the move to flash.

**Why an offset, not "read the whole file every time"**: the local file accumulates everything logged since the last *fully completed* sync, which can add up across many short rides sharing one file, or across a single long one — large enough in practice to exceed total free heap, not just a single allocation (this happened during development: a 268KB backlog couldn't be held in RAM at once against ~244KB free heap, no matter how it was chunked, since every chunk has to stay resident until upload time). Chunking alone only solves needing one large *contiguous* block; it doesn't reduce the *total* memory a full-file read needs. The offset in `/data.offset` turns a sync into resumable batches instead: each batch reads/uploads as much as currently fits and records how far it got, so an oversized backlog (or a single very long ride) gets synced as a sequence of batches within one parked visit — or, if that visit ends early (see the loop's stop conditions), continued on the next one. A brand-new `/data.csv` always clears any leftover offset first (see `openDataFile()`), so a stale offset can never misapply to a different file's content.

**Why the chunk size is adaptive, not fixed**: `mallocChunkAdaptive()` tries the preferred size and, on failure, halves and retries down to `MIN_UPLOAD_CHUNK_SIZE`, reading exactly whatever size actually allocated, rather than failing outright. This is defensive breathing room for whatever the heap happens to look like at that moment — the real fix for reliably having room to work with is `MAX_BATCH_BYTES` below, not this.

**Why there's a hard cap on total batch size, separate from the chunk-count cap**: it took a long detour to find this — a series of "impossible" allocation failures where the reported largest free block was bigger than the size that had just failed to allocate. The actual cause turned out to be simple: reading as much as would successfully fit in RAM (once, 196KB across 26 chunks in one batch) meant that memory was still held, unfreed, when the code went to bring WiFi back up moments later — and WiFi failed to initialize (`wifi:create wifi task: failed to create task`) because there wasn't enough heap left for its own task/buffers. Every one of the earlier allocation failures was very likely this same underlying resource contention showing up at a smaller scale, not a heap bug. `MAX_BATCH_BYTES` (32KB) puts a firm ceiling on how much a sync will ever hold in RAM at once, independent of how much more the heap could technically provide in the moment, guaranteeing WiFi has room to start regardless of exactly how much total heap turns out to be free.

**Duplicate-row caveat**: uploading stops at the first chunk that fails rather than skipping ahead, so a mid-sync WiFi drop never leaves a gap in the data — but if some earlier chunks in that same batch had already landed on Drive before the failure, the offset isn't advanced, so the next sync re-sends the *entire batch* from its starting offset, duplicating whatever had already landed. This is a real gap, not a hidden one, and the offset mechanism actually shrinks its blast radius versus the old whole-file design: the duplication is now bounded to at most one batch (`MAX_UPLOAD_CHUNKS` worth of data) rather than the entire unsynced backlog. The consequence is extra, easily identifiable duplicate rows (every row has a real timestamp) rather than silent data loss. Building true exactly-once semantics would need staging/commit logic on the Apps Script side; it wasn't judged worth the added complexity given how rarely a batch upload will actually fail partway through.

This only runs once per idle period (it resets the next time current leaves the deadband), and it blocks CAN reception for the duration of the read/scan/connect/upload — acceptable since the vehicle is already parked by the time this triggers.

`CURRENT_IDLE_THRESHOLD_MA` defaults to 500 mA; tune it once you have the real current sensor connected and can see its actual noise floor at rest.

## Logging rate
The BMS modules report one at a time, so a complete pack snapshot is ready about 30 times a second. Before firmware v10 each one became a row: about **19 MB per hour**, enough to fill the flash in roughly 36 minutes. Analysis of a real ride showed about 60% of those rows were exact repeats of the previous one, a third of cell changes were ±1 mV noise, and pack voltage and current (which show sag under load) only update a few times a second.

From v10, incoming data just updates the latest values, and `logScheduler()` in `src/main.cpp` decides when to write a row, based on the EVMS state from its status broadcast (see [Bluetooth (BLE) interface](#bluetooth-ble-interface) for how it's decoded):

| EVMS state | Rule |
|---|---|
| Running (riding) | A row when something has really changed — pack voltage or current at its logged precision, the cell count, or any cell by **2 mV** or more since the last row *written* (so slow drift still shows, noise doesn't) — at most every **250 ms** (the EVMS's 4 Hz broadcast rate). Plus a **heartbeat** row every **5 s** even when nothing changed, so a gap in the data always means the logger wasn't logging, and flat stretches plot as flat |
| Charging | One row every **30 s** (cell voltages change over minutes) |
| Idle, Precharging, Stopped, Setup, or no EVMS status | The original rule: riding rate, but only while current is outside the idle deadband |

No rows are written at all — not even heartbeats — once pack data is more than 3 s old, so stale values are never recorded as if current. Replaying that real ride through these rules gave 2.8 rows/s instead of 31, about **1.9 MB per hour** (11× smaller) with every pack voltage and current update still recorded; a 6-hour charge is roughly 0.1 MB. The constants (`RIDE_MIN_INTERVAL_MS`, `RIDE_HEARTBEAT_MS`, `CHARGE_INTERVAL_MS`, `CELL_CHANGE_MV`, `PACK_DATA_STALE_MS`) are at the top of that section of the code.

## CSV data file format (`/data.csv` locally, appended into a persistent file on Drive)
```
timestamp,packV,packI,cell1,cell2,...,cellN
```
- `timestamp`: local wall-clock date/time, formatted `YYYY-MM-DD HH:MM:SS.mmm` (milliseconds from firmware v10, since riding rows can be 250 ms apart; earlier firmware wrote whole seconds, so older rows on Drive have no `.mmm`). Rows are only ever written once the clock has been set that boot, by NTP or by a phone over BLE (see Boot sequence), so this is always a real, human-readable value — safe to sort/plot across multiple sessions without the timestamp resetting or losing meaning
- `packV`: pack voltage in volts (raw ZEVA value is in tenths of a volt)
- `packI`: pack current in amps, rounded to 0.1 A (raw ZEVA current is a signed 24-bit value offset by 8,388,608)
- `cellN`: individual cell voltage in volts to 3 decimal places (raw ZEVA cell voltage is in millivolts); the number of cell columns in a given row depends on how many modules/cells are actually active, not a fixed count
- locally, the header row is written once each time `/data.csv` is (re)created — i.e. once per full sync cycle, since the file (and its `/data.offset` marker) are only deleted once fully synced, not after each partial batch. On Drive, Code.gs strips the header from every batch except the one starting at offset 0, so the combined file only ever has one header row at the top
- a brand-new `/data.csv` is created at boot with a placeholder-width header (`cell1..cell192`, the maximum possible across `MAX_BMS_MODULES` × 12 cells/module) so the file exists immediately even with no CAN bus connected. The moment the first real CAN row is logged, that header is discarded and rewritten to the actual cell count from that row (`cell1..cellN`) — safe because at that point the file still contains nothing but the placeholder header itself, no real rows yet. This trim only ever happens once per boot, and only for a file setup() genuinely created fresh; resuming an existing `/data.csv` (from an earlier boot this session, or an unsynced backlog) leaves its already-real header untouched (see `openDataFile()` / `trimDataFileHeaderIfNeeded()`)

## Bluetooth (BLE) interface
The logger advertises as `ZEVA CAN` over Bluetooth LE (NimBLE, one connection at a time) so a phone can talk to it with no WiFi involved, through a web page on GitHub Pages opened in a Web Bluetooth browser such as **Bluefy** on iPhone (iOS Safari doesn't support Web Bluetooth). It runs alongside the access point, WiFi OTA and home sync, which are kept as fallbacks for now; the plan is to remove them once the Bluetooth sync and updates have proven themselves on the bike.

### The web page (`docs/`)
[`docs/index.html`](docs/index.html) is served by GitHub Pages at `https://soyachips.github.io/ZEVA_CAN_Logger/` (Settings > Pages: deploy from branch `main`, folder `/docs`). Open it in **Bluefy** and tap **Connect**. It sets the logger's clock from the phone, shows status and live cell voltages, and has:
- **Sync to Drive** — uploads everything not yet on Drive to the same Apps Script endpoint the home sync uses, then the logger clears it. The phone needs internet (mobile data or home WiFi, not the `ZEVA CAN` access point)
- **Save a copy** — downloads the whole data file to the phone (share sheet / Files) without changing anything on the logger
- **Firmware update** — installs a `firmware.bin` from the phone over Bluetooth (see below)

The Apps Script URL is entered once under **Drive upload** and kept only in the phone's browser storage — the page is public, and that URL is effectively a key that can append to your Drive, so it never goes in the repo. **Test connection** checks the URL is reachable without uploading anything. Pasting just the `SECRET_UPLOAD_SCRIPT_PATH` value (`/macros/s/…/exec`) works too.

**How a sync works:** the page first writes `pair` to the Commit characteristic — even if there turns out to be nothing to upload, so pairing is set up on the first tap (iOS's pairing prompt appears once — enter `SECRET_BLE_PASSKEY`). It then reads Status, streams the file from the sync offset, then uploads it in ~256 KB pieces split at row boundaries. After each piece Drive accepts, it writes `ack <gen> <offset>`, which moves the shared `/data.offset` forward; the confirmation covering the whole file deletes it (along with the offset and ID), exactly like a completed home sync. Pairing happens *before* any upload, so cancelling it never leaves data on Drive that the logger doesn't know about. If the phone loses its connection between an upload and its confirmation, that one piece is sent again next time (a few duplicate rows, never a gap).

Uploads are sent as `text/plain`, which keeps them a "simple" cross-origin request with no CORS preflight (Apps Script can't answer one); `Code.gs` reads the body regardless of type, so it needs no changes.

Service `e7a10000-3c5b-4f8e-9d21-6b0f2a9c4d17`:

| Characteristic | UUID | Properties | Contents |
|---|---|---|---|
| Status | `e7a10001-…` | read | JSON, refreshed every second: `fw`, `ota` (OTA state), `time` (clock set?), `now` (Unix time), `log` (data file open?), `gen` (data file ID, 0 = no file), `file` (data file size), `synced` (sync offset), `fsFree`, `heap`, `minHeap`, `up` (seconds), `xfer` (stream running?), `mtu`, `upd` (firmware-update state), and from v10 `evms` (EVMS state: 0 Idle, 1 Precharging, 2 Running, 3 Charging, 4 Stopped, 5 Setup, −1 no EVMS status for 3 s), `evmsErr` (EVMS error code, 0 = none) and `aux` (12V battery, 0.1 V) — decoded from byte 0 and byte 5 of the EVMS's 4 Hz Broadcast Status packet (ID 30) per ZEVA's *CAN bus protocol for EVMS3*, rev 1.1 |
| Control | `e7a10002-…` | write | UTF-8 text commands: `time <unix seconds UTC>` sets the clock (and starts logging if it wasn't already); `get <byte offset> [gen]` streams `/data.csv` from that offset on Data — with `gen`, it's refused (aborted) if the file has been replaced since; `stop` cancels a stream |
| Data | `e7a10003-…` | notify | File stream packets: 4-byte little-endian file offset, then the bytes at that offset. A packet with no bytes and offset equal to the file size marks the end; offset `0xFFFFFFFF` means the stream was aborted (phone disconnected, a home sync started, the file was recreated, or `gen` didn't match) |
| Commit | `e7a10005-…` | write, **paired only** | UTF-8 text: `pair` (no-op, used to trigger pairing up front); `ack <gen> <offset>` — everything before `offset` is safely on Drive: moves the shared sync offset forward, or deletes the file when `offset` is its full size. Ignored if `gen` doesn't match or `offset` is past the end. Requires an encrypted, passkey-authenticated (bonded) link, enforced by NimBLE. Also `ota begin <size> <sha256 hex>`, `ota end`, `ota abort` (see Firmware update over Bluetooth) |
| OTA | `e7a10006-…` | write, write without response (v9+) (**paired only**), notify | Firmware image packets `[u32 offset][bytes]`. Notifies progress `[u32 bytes received][u8 state][u8 error][u32 end of last packet seen]` (the last field from v9): state 0 idle, 1 receiving, 2 verifying, 3 installed (restarting), 4 failed |
| Live | `e7a10004-…` | notify | One pack snapshot per second while subscribed, split across packets as `[frame#][part][part count]` + a slice of `[u16 packV in 0.1 V][i32 packI in mA][u16 cell count][u16 cell mV …]`, all little-endian. Lossy: a frame that can't be fully sent is dropped |

All the full UUIDs share the suffix `-3c5b-4f8e-9d21-6b0f2a9c4d17`. A stream covers the file as it was when `get` arrived; rows logged meanwhile can be fetched with another `get` from where it ended.

**The data file ID (`gen`)** is a random number given to each new `/data.csv` (stored in `/data.gen`) and replaced whenever the file is deleted or recreated. Offsets only mean something within one file, so the page passes the ID it saw in Status to `get` and `ack`, and the logger refuses either if its file has been replaced in between (say, a home sync finished and logging started a new file). BLE and the home sync share the same `/data.offset`, so whichever one runs next picks up where the other left off.

### Firmware update over Bluetooth
From v7, the page's **Firmware update** card installs a `firmware.bin` chosen from the phone's Files app — no need to join the `ZEVA CAN` WiFi. Build it as usual (`pio run -e esp32s3`), get `.pio/build/esp32s3/firmware.bin` onto the phone (e.g. via Drive), open the page in Bluefy, connect, choose the file and tap **Install** twice.

**The firmware file is never hosted on GitHub Pages**, even though that would save a step: `firmware.bin` has the WiFi passwords, AP password, Apps Script path and BLE passkey from `secrets.h` compiled into it, and the repo is public.

How it works:
1. The page checks the file starts with the ESP32 image magic byte (`0xE9`) and fits the 2 MB slot, and computes its SHA-256.
2. It pairs, then sends `ota begin <size> <sha256>` on Commit. The logger refuses if the *running* firmware is still `pending-verify` — writing the other slot then would destroy the only image to roll back to.
3. It writes the image to the OTA characteristic in packets of up to 240 bytes (178 with iOS's usual MTU), in windows of 32 **without waiting for a response to each**, then waits for the logger's progress notification. The logger copies packets into a 48-deep queue from the NimBLE task and writes them to flash from `loop()` (through the same Arduino `Update` library the WiFi upload uses). It only ever accepts the packet at exactly the next expected offset; anything else — a packet lost from a burst, one dropped because the queue was full during a flash erase, a duplicate — is discarded, and the notification's "received" and "last packet seen" fields tell the page to resend from where it got to (go-back-N). A flash write error, 30 s without data or a dropped connection abort the update cleanly; the running firmware is untouched. (v7–v8 firmware has no write-without-response; the page detects that and falls back to one acknowledged write per packet, windows of 12, at about 3–4 KB/s.)
4. `ota end`: the logger compares the SHA-256 of what it wrote against the phone's, then `Update.end()` has ESP-IDF validate the image and switch the boot slot. It restarts 1.5 s later.
5. The new image boots `pending-verify`. The page reconnects by itself (or tap **Reconnect** within 15 minutes) and writes `pair`, which confirms it — the same automatic rollback applies as for a WiFi update.

From v9 the logger also asks iOS for a fixed 15 ms connection interval and the 2M radio PHY (iOS decides whether to grant them). Expect it to be several times faster than v8's ~3.8 KB/s; keep the page open and the phone awake. While it runs, file streams, live data and the home sync pause. CAN logging carries on, though flash erases can briefly delay it, so update while parked.

**Pairing:** the logger has no screen, so it uses a fixed passkey (`SECRET_BLE_PASSKEY`) as its "display". Bonds are kept in NVS, which survives OTA updates. If pairing ever gets stuck (e.g. a mistyped passkey), forget `ZEVA CAN` in iOS Settings > Bluetooth and sync again to re-pair.

**iOS caches the feature list of a bonded device**, so after an update that adds a characteristic, a phone paired with the older firmware won't see it (this happened going from v6 to v7). From v8, `BLE_GATT_LAYOUT_VERSION` in `src/main.cpp` is stored in NVS; when a new build's value differs, the logger sends a Service Changed indication the next time the bonded phone reconnects with encryption, which makes iOS rediscover. **Bump it whenever a service or characteristic is added, removed or changes properties.** If the phone still can't see something, the page shows a banner with the fallback: Forget This Device, then reconnect and re-pair. Because the commands are plain text, it can be exercised with a generic BLE app such as **nRF Connect** before the web page exists.

All BLE work (commands, file reads, sending) happens in `loop()`, a few packets per pass so CAN reception keeps up, and never at the same time as logging or the home sync. The web dashboard's status line shows free heap (and the lowest it's been since boot) plus the BLE state, since BLE shares memory with WiFi and the home sync needs a healthy margin to bring WiFi up.

## Debug/event log (`/log.txt`)
A single evergreen text file in flash storage that mirrors boot, WiFi/NTP, and upload events (not raw telemetry) with a timestamp on each line — useful for figuring out what happened on a run with no serial monitor attached (e.g. battery-powered breadboard testing). It's opened before any WiFi activity, so it captures the whole boot sequence, including cases where NTP never syncs. Each line is prefixed `[YYYY-MM-DD HH:MM:SS]` once the clock is synced, or `[boot+Nms]` before that. It is never rotated or purged — it just keeps growing across boots — and it does *not* duplicate the per-row CSV telemetry or the 1-second "waiting for data" heartbeat, only connectivity/upload-relevant events (WiFi search results, NTP sync, storage errors, idle-sensor scans, upload attempts and responses).

**Off by default** (`DEBUG_LOG_ENABLED = false` in `src/main.cpp`). The file shares flash with the CSV log and is never synced or cleared, so leaving it on permanently slowly eats into logging space. Flip it to `true` for a specific diagnostic session (e.g. a blind battery test) and back to `false` for normal use. When disabled, every `DebugLog.*` call still prints to Serial as normal — only the file write is skipped.

## Known limitations
- The Google Drive upload connection doesn't validate the server's TLS certificate (`setInsecure()`), so it's not protected against a MITM on that connection.
- The access point is always on (apart from idle syncs), which adds roughly 100 mA of draw compared with the radio being off.
- Flash storage is limited to about 11.8 MB. If the vehicle runs for long stretches without a sync (home WiFi or the phone page), logging pauses once storage is full and those rows are lost (see [Flash storage](#flash-storage)).
- The phone page needs a Web Bluetooth browser — Bluefy on iPhone, since no iOS browser engine supports it — and its Apps Script URL lives only in that browser's storage, so it has to be re-entered if Bluefy's website data is cleared.
- The Bluetooth sync has only been tested on the bench (no rows to upload); a sync of real rows, and one while charging (logging and streaming at the same time), are still to be checked on the bike.
- If the phone loses the connection between an upload and its confirmation, that one ~256 KB piece is sent to Drive again next time (duplicate rows, never a gap).
- **WiFi needs a meaningful amount of free heap to initialize, and it competes directly with the idle sync's chunked read for that same memory.** This was the root cause behind a long chain of "impossible" allocation failures during development, where the reported largest free block was repeatedly bigger than the request that had just failed — reading as much of the backlog as would fit in RAM (196KB in one case) left too little heap for `WiFi.mode(WIFI_STA)` to spawn its own task afterward (`wifi:create wifi task: failed to create task`), which is a distinct failure from anything actually wrong with the read itself. `MAX_BATCH_BYTES` (see Idle-triggered Drive sync) now caps how much a sync ever holds in RAM specifically to leave WiFi enough room, regardless of how much more the heap could technically provide in the moment.
- A batch spanning more than one chunk can duplicate rows on Drive if WiFi drops partway through uploading it — see the duplicate-row caveat in Idle-triggered Drive sync. Bounded to at most one batch's worth of data since the offset mechanism was added, rather than a whole unsynced backlog.
- A big enough backlog syncs as a sequence of batches within one parked visit (see Idle-triggered Drive sync), which blocks CAN reception for as long as that takes — by design, given every CAN update is logged and nothing is throttled. If the visit ends before the backlog finishes (WiFi drops, upload fails, `MAX_BATCHES_PER_SESSION` safety backstop hit), the remainder resumes on the next idle period rather than being lost.
