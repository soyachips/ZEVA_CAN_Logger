# Plan of work

What's done, what's been checked on real hardware, and what's still outstanding. Kept up to date as work happens; see the [README](README.md) for how everything works.

*Last updated: 31 Dec 2026. Latest firmware: v16 (built, not yet on the board).*

## Right now: the logger is unreachable
v11 ran fine and was confirmed, then hung at startup before WiFi or Bluetooth came up (steady 0.15 W, no radio) — no over-the-air way back in. Firmware v12+ adds a boot watchdog and safe mode so this can't happen again, but getting v13 onto the board needs a cable once.

- [ ] Get a USB-to-serial adapter (3.3V CP2102/CH340) — ordered; or borrow Laurence's
- [ ] Wire it: adapter TX → board RX0, adapter RX → board TX0, GND → GND
- [ ] Capture the v11 boot log (`pio device monitor -p COMx -b 115200`, press EN) to confirm where it hangs
- [ ] Erase stored data (old data isn't needed): `pio pkg exec -p tool-esptoolpy -- esptool.py --chip esp32s3 --port COMx erase_region 0x410000 0xBE0000`
- [ ] Flash v16: `pio run -e esp32s3 -t upload --upload-port COMx` (BOOT/EN sequence if needed; image also saved at `.pio/recovery/firmware-v16.bin`)
- [ ] Check it comes up: Bluetooth within ~1 s, page connects, `v16 · valid`, and the page logs "Logger timezone set from this phone"; WiFi is off in normal use (rescue WiFi only on request or in safe mode)
- [ ] Deliberate safe-mode test (a test build that hangs at boot should come up in safe mode after 3 resets, with the page's banner and **Erase stored data** working)

## Bench tests (after recovery)
- [ ] **Sleep now (test)** on the Status card: note the sleep power on the bench supply (expect ~0.12–0.18 W with the SN65HVD230 module)
- [ ] Confirm it wakes on CAN traffic (needs a CAN source), or at least that a power-cycle brings it back
- [ ] A Bluetooth firmware update from v16 still works (install v16 again, or a version bump)
- [ ] **Start rescue WiFi** from the page: `ZEVA CAN` appears, `10.1.1.1` shows the rescue page, a WiFi install via `/update` works and confirms
- [ ] Automatic revert: once v16 has started cleanly 5 times (known good), install a test build that hangs at boot — after 3 watchdog resets it should switch back to v16 by itself, and the page should show "Running the previous firmware"

## Bike tests
- [ ] Wire the logger to the bike's always-on 12V (check the board's input is rated for automotive 12V; add a TVS diode if unsure)
- [ ] **Bike** row shows Running when riding, Charging when charging; **12V battery** reading looks right
- [ ] A ride logs a session; while riding with the page open, auto-sync keeps it uploading; the ride appears in Drive (`sessions/<month>/… ride.csv`) and on the history page with health figures
- [ ] A charge logs its own session (a row every 30 s) and syncs on the next ride
- [ ] Logging rate looks right in a synced file: rows ~250 ms apart while riding, at least every 5 s when stationary, every 30 s while charging
- [ ] Sleep: ~2 minutes after switching off, **Sleep** counts down and the logger goes quiet; key-on or plugging in the charger wakes it, and the clock is still right
- [ ] Clock drift after a day or two asleep (compare **Logger clock** with the phone)
- [ ] Sync while charging (logging and streaming at the same time)
- [ ] Note the end-of-charge behaviour so the history's **End of charge** figures make sense

## Google side
- [x] Upload script (CAN Logger project) on Code.gs v4, `DRIVE_FOLDER_ID` set — **Test connection** shows v4 (31 Dec 2026)
- [ ] Update the upload script to Code.gs v5 (paste, Deploy > Manage deployments > New version): "under load" and resistance scale with each ride's peak current. Not required to sync, but sessions uploaded before it keep the old fixed-threshold figures
- [x] History project updated to the v15 `History.html` (temperature and Ah in the session list and detail) — deployed 31 Dec 2026
- [ ] Paste the updated `History.html` (new "Under load" note and threshold guidance) and deploy a new version
- [x] History page project deployed "Only myself", title "ZEVA BMS Cell Health"
- [x] Old `data.csv` imported (it held one ride: 14 Sep 2026)
- [ ] Paste the latest `Code.gs` (fast `createDemoData`) if not done yet
- [ ] **Remove the demo data when finished testing**: run `removeDemoData()` in the CAN Logger project
- [ ] Tune the history page's *Watch* / *Replace soon* thresholds once real history builds up

## Architecture improvements
From the 31 Dec 2026 design review, in suggested order. The goal behind all of them: the long-term per-cell health history, with firmware that's simpler and can't leave the board unreachable.

**1. Find the v11 root cause** (with the recovery above)
- [ ] Read the v11 boot log and fix the actual cause, rather than relying only on safe mode to contain it

**2. Safe mode reverts to the previous firmware by itself**
- [x] If a recently installed version fails to start 3 times in a row, switch back to the previous image (still in the other OTA slot), even though the new one was confirmed — or at least offer **Revert to previous firmware** in safe mode. Closes the gap v11 fell through: rollback currently only protects an image until it's confirmed — **built in v14**: a new build is on probation until 5 clean starts; 3 failed starts in a row revert to the previous slot, but only if that slot completed its own probation (so never into pre-v14 firmware like the v11 that hung); otherwise safe mode. Not yet tested on the board

**3. Bluetooth as the only radio in normal use**
- [x] Keep the WiFi access point and WiFi update page only as a rescue mode inside safe mode — **built in v14** (rescue WiFi starts in safe mode, or from the page's **Start rescue WiFi** button)
- [x] Remove the on-board dashboard and embedded Chart.js from normal operation (less code; ~100 mA less while awake; no WiFi/Bluetooth memory contention or radio sharing; no startup WiFi state machine) — **built in v14** (firmware 1.13 → 1.05 MB; `include/chartjs_gz.h` and `tools/embed_chartjs.py` removed)
- [ ] If sleep clock drift turns out small, drop the home-WiFi clock check too (the phone sets the time every ride) — also takes the home WiFi password out of the firmware

**4. Record more of what matters for cell health**
- [x] Add state of charge (EVMS Broadcast Status bytes 1–2, Ah remaining) to every row, so cells can be compared at similar charge levels — **built in v15** (`ahRem` column; Status card **Charge left**). Not yet on the board
- [x] Decode the BMS modules' temperature packet (BPID+4, 2 bytes: two sensors per module, °C + 40, 0 = no sensor) and log one column per sensor, so winter vs summer doesn't look like degradation — **built in v15** (`temp1..tempM`, empty if not fitted; Status card **Module temps**). Drive script v4 reads columns by header name and records each session's temperature range and Ah at start/end; history page shows them. Parsing checked in headless Chrome: identical health figures for the real September ride in old and v15 layouts. Not yet on the board
- [ ] Use temperature in the health figures (e.g. only compare resistance across sessions at similar temperatures) once real data shows how much it matters
- [ ] Per-charge capacity estimate: each cell's voltage rise per Ah during a steady charge (a cell that's lost capacity rises faster) — the clearest "replace it" signal
- [ ] `rebuildIndex()` in the upload script to recompute every session's figures from the stored CSVs when a figure's definition changes

**5. Make firmware changes testable away from the bike**
- [ ] Replay test mode: the logger feeds a recorded ride into itself as if from CAN (started from the page), to bench-test logging, sessions, sync and sleep without the bike
- [ ] Off-board unit tests for the pure logic (logging rules, session boundaries, sync offsets) with PlatformIO's `native` environment
- [ ] Commit the headless-browser test harnesses used for the page and Apps Script into `tests/`, so they can be re-run

**6. Tidy the firmware**
- [ ] Split `src/main.cpp` (~2,400 lines) into modules — `can`, `logging`, `sessions`, `ble`, `ota`, `power`, `safety` — with no behaviour change; pairs naturally with item 3
- [ ] Generate `FW_VERSION` from git at build time so it can't be forgotten

**7. Smaller items**
- [ ] Protect the Apps Script upload URL with a secret token (Script Properties on the Google side, stored on the phone with the URL) — today anyone with the URL can write to the Drive folder
- [ ] Measure Bluetooth file-download speed (never measured); consider a compact binary file format only if long rides sync slowly
- [ ] Split `sessions-index.json` per year if it ever gets slow (about 1 MB after a few years)

**Open questions**
- [x] Find ZEVA's BMS12 CAN protocol document — supplied 31 Dec 2026: packet 4 is two module temperatures (°C + 40, 0 = not fitted). With the EVMS3 document, that covers state of charge (Broadcast Status bytes 1–2, Ah remaining) and module temperatures
- [x] Confirm it's OK to lose the WiFi dashboard and WiFi updates in normal use (kept only as safe-mode rescue) — confirmed 31 Dec 2026

Suggested order: recovery (with 1) → 2 + 3 as one release → bike tests → 4 → 5 and 6 alongside.

## Done
Verified on the real board unless noted.

- **Over-the-air updates with automatic rollback** (v1–v3): rollback proven by a test build that never confirmed itself
- **Bluetooth interface** (v5): status, clock from the phone, live data, file streaming — bench tested in Bluefy
- **Sync to Drive from the phone** (v6): passkey pairing and Bluefy-to-Apps-Script uploads verified on the bench
- **Firmware updates over Bluetooth** (v7–v9): ~11 KB/s, about 2 minutes; iOS feature-cache refresh (v8) verified
- **EVMS state and logging rules** (v10): Running / Charging / 12V decoded; ~11× less data — replayed against a real ride
- **One file per ride and charge, home WiFi sync removed** (v11): Apps Script v2, no duplicate rows — simulated end to end (v11 then hung on the board, see above)
- **Ready to share with other ZEVA owners** (v16, Code.gs v5): module IDs needn't start at 0 or be consecutive; timezone comes from the phone (checked against 12 real zones); "under load" and the resistance figure scale with each ride's peak current (checked on the real ride and the same ride scaled to a tenth of the current); README "Using this on your own bike" — built and simulated, not yet on the board
- **Module temperatures and state of charge in every row** (v15, Code.gs v4) — built and simulated, not yet on the board
- **Bluetooth-only with rescue WiFi, and automatic revert to the previous firmware** (v14) — built, not yet on the board
- **Boot watchdog, safe mode, erase from the page, CAN and Bluetooth first at startup** (v12) — built, not yet on the board
- **Deep sleep on always-on 12V, wake on CAN** (v13) — built, not yet on the board
- **Cell health figures** (Code.gs v3): checked against the September ride — flags cell 26 and ranks 24, 14, 1 next, matching `CELL_HEALTH.md`
- **History page** (Apps Script web app, "Only myself"): cells to watch, per-cell trends, every ride and charge — deployed and showing the imported ride
- **Old-data import and demo data** for the history page

## Ideas, not planned
- Put the SN65HVD230 into standby during sleep (lift Rs pin 8, drive it from an RTC GPIO) to cut sleep draw from ~10–15 mA to ~1 mA; or just remove the module's power LED
- Sliding-window Bluetooth firmware updates (~2× faster, about 1 minute)
- Rows logged before the clock is set (after a power loss), with times filled in later
