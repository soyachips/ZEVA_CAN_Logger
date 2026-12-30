# Plan of work

What's done, what's been checked on real hardware, and what's still outstanding. Kept up to date as work happens; see the [README](README.md) for how everything works.

*Last updated: 31 Dec 2026. Latest firmware: v13 (built, not yet on the board).*

## Right now: the logger is unreachable
v11 ran fine and was confirmed, then hung at startup before WiFi or Bluetooth came up (steady 0.15 W, no radio) — no over-the-air way back in. Firmware v12+ adds a boot watchdog and safe mode so this can't happen again, but getting v13 onto the board needs a cable once.

- [ ] Get a USB-to-serial adapter (3.3V CP2102/CH340) — ordered; or borrow Laurence's
- [ ] Wire it: adapter TX → board RX0, adapter RX → board TX0, GND → GND
- [ ] Capture the v11 boot log (`pio device monitor -p COMx -b 115200`, press EN) to confirm where it hangs
- [ ] Erase stored data (old data isn't needed): `pio pkg exec -p tool-esptoolpy -- esptool.py --chip esp32s3 --port COMx erase_region 0x410000 0xBE0000`
- [ ] Flash v13: `pio run -e esp32s3 -t upload --upload-port COMx` (BOOT/EN sequence if needed; image also saved at `.pio/recovery/firmware-v13.bin`)
- [ ] Check it comes up: Bluetooth within ~1 s, `ZEVA CAN` WiFi within ~25 s, page connects, `v13 · valid`
- [ ] Deliberate safe-mode test (a test build that hangs at boot should come up in safe mode after 3 resets, with the page's banner and **Erase stored data** working)

## Bench tests (after recovery)
- [ ] **Sleep now (test)** on the Status card: note the sleep power on the bench supply (expect ~0.12–0.18 W with the SN65HVD230 module)
- [ ] Confirm it wakes on CAN traffic (needs a CAN source), or at least that a power-cycle brings it back
- [ ] A Bluetooth firmware update from v13 still works (install v13 again, or a version bump)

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
- [x] Upload script (CAN Logger project) on Code.gs v3, `DRIVE_FOLDER_ID` set
- [x] History page project deployed "Only myself", title "ZEVA BMS Cell Health"
- [x] Old `data.csv` imported (it held one ride: 14 Sep 2026)
- [ ] Paste the latest `Code.gs` (fast `createDemoData`) if not done yet
- [ ] **Remove the demo data when finished testing**: run `removeDemoData()` in the CAN Logger project
- [ ] Tune the history page's *Watch* / *Replace soon* thresholds once real history builds up

## Done
Verified on the real board unless noted.

- **Over-the-air updates with automatic rollback** (v1–v3): rollback proven by a test build that never confirmed itself
- **Bluetooth interface** (v5): status, clock from the phone, live data, file streaming — bench tested in Bluefy
- **Sync to Drive from the phone** (v6): passkey pairing and Bluefy-to-Apps-Script uploads verified on the bench
- **Firmware updates over Bluetooth** (v7–v9): ~11 KB/s, about 2 minutes; iOS feature-cache refresh (v8) verified
- **EVMS state and logging rules** (v10): Running / Charging / 12V decoded; ~11× less data — replayed against a real ride
- **One file per ride and charge, home WiFi sync removed** (v11): Apps Script v2, no duplicate rows — simulated end to end (v11 then hung on the board, see above)
- **Boot watchdog, safe mode, erase from the page, CAN and Bluetooth first at startup** (v12) — built, not yet on the board
- **Deep sleep on always-on 12V, wake on CAN** (v13) — built, not yet on the board
- **Cell health figures** (Code.gs v3): checked against the September ride — flags cell 26 and ranks 24, 14, 1 next, matching `CELL_HEALTH.md`
- **History page** (Apps Script web app, "Only myself"): cells to watch, per-cell trends, every ride and charge — deployed and showing the imported ride
- **Old-data import and demo data** for the history page

## Ideas, not planned
- Put the SN65HVD230 into standby during sleep (lift Rs pin 8, drive it from an RTC GPIO) to cut sleep draw from ~10–15 mA to ~1 mA; or just remove the module's power LED
- Remove the WiFi access point and on-board dashboard once Bluetooth updates and syncing have proven themselves for a while (also drops the home-WiFi clock check)
- Sliding-window Bluetooth firmware updates (~2× faster, about 1 minute)
- Rows logged before the clock is set (after a power loss), with times filled in later
