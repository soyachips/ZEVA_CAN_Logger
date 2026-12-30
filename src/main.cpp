#include <Arduino.h>
#include <LittleFS.h>
#include <driver/twai.h>
#include <time.h>
#include <esp_sntp.h>

#include <WiFi.h>
#include <WebServer.h>
#include <ElegantOTA.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <NimBLEDevice.h>
#include "nimble/nimble/host/services/gatt/include/services/gatt/ble_svc_gatt.h" // ble_svc_gatt_changed()
#include <Update.h>
#include <mbedtls/sha256.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>

#include "secrets.h"

// --- FIRMWARE VERSION ---
// Bump on every OTA so the dashboard shows which image is actually running.
// The build timestamp distinguishes rebuilds even if the version isn't bumped.
static const char *FW_VERSION = "16";
static const char *FW_BUILD = __DATE__ " " __TIME__;

// --- NETWORK CREDENTIAL MANAGEMENT ---
// Real values live in include/secrets.h (gitignored) — see include/secrets.h.example
const char* home_ssid = SECRET_HOME_SSID;
const char* home_password = SECRET_HOME_PASSWORD;

// --- TIMEZONE CONFIGURATION ---
const char* ntpServer = "pool.ntp.org";
// POSIX TZ string for NSW/VIC/ACT/TAS: AEST (UTC+10), AEDT (UTC+11) from the
// first Sunday in October to the first Sunday in April. Applied at boot so
// local timestamps are right whichever way the clock gets set (NTP or phone).
// (The old configTime(10h, 3600) form produced "UTC-10DST", which newlib
// expands with *US* DST dates — so timestamps were an hour off most of the year.)
// From v16 this is only the default: the page sends the phone's own rules
// ("tz <POSIX string>") on connect, and the logger keeps them (NVS "cfg"/"tz")
// for every later boot. A build can set its own default with SECRET_TIMEZONE.
#ifdef SECRET_TIMEZONE
static const char *TIMEZONE = SECRET_TIMEZONE;
#else
static const char *TIMEZONE = "AEST-10AEDT,M10.1.0,M4.1.0/3";
#endif
static char currentTz[64] = "";

static bool validTzString(const char *tz) {
	size_t n = strlen(tz);
	if (n < 4 || n >= sizeof(currentTz)) return false;
	for (size_t i = 0; i < n; ++i) {
		char c = tz[i];
		if (!(isalnum((unsigned char)c) || strchr("+-,.:/<>", c))) return false;
	}
	return isalpha((unsigned char)tz[0]) || tz[0] == '<';
}

static void applyTimezone(const char *tz) {
	strlcpy(currentTz, tz, sizeof(currentTz));
	setenv("TZ", currentTz, 1);
	tzset();
}

// At boot: the saved timezone if there is one, otherwise the default
static void loadTimezone() {
	Preferences prefs;
	String saved;
	if (prefs.begin("cfg", true)) {
		saved = prefs.getString("tz", "");
		prefs.end();
	}
	applyTimezone(saved.length() && validTzString(saved.c_str()) ? saved.c_str() : TIMEZONE);
}

// "tz <POSIX string>" from the page: apply and remember it (if it changed)
static void setTimezoneFromPhone(const char *tz) {
	if (!validTzString(tz)) {
		Serial.printf("[TZ] Ignored invalid timezone: %s\n", tz);
		return;
	}
	if (strcmp(tz, currentTz) == 0) return;
	applyTimezone(tz);
	Preferences prefs;
	if (prefs.begin("cfg", false)) {
		prefs.putString("tz", tz);
		prefs.end();
	}
	Serial.printf("[TZ] Timezone set from phone: %s\n", tz);
}


static const gpio_num_t CAN_TX_PIN = GPIO_NUM_12;
static const gpio_num_t CAN_RX_PIN = GPIO_NUM_14;
static const uint32_t CAN_SPEED = 250000;
static const uint32_t BMS_BASE_ID = 300;
static const uint8_t MAX_BMS_MODULES = 16;

// ZEVA CAN IDs (from ZEVA EVMS Common.h)
static const uint32_t CAN_BASE_ID = 30;
static const uint32_t CORE_BROADCAST_STATUS = CAN_BASE_ID;
static const uint32_t CORE_SEND_CELL_NUMS = 56; // ZEVA core -> monitor explicit module cell counts
#define CAN_CURRENT_SENSOR_ID 40

struct BmsModuleState {
	bool seen[4];
	uint16_t volts[12];
	uint8_t temps[2]; // packet 4 (BMS12 V3 doc): °C + 40, 0 = no sensor fitted
};

static BmsModuleState bmsModules[MAX_BMS_MODULES];
static bool moduleReady[MAX_BMS_MODULES] = { false };
// When each module last sent anything (0 = never). A module counts as part
// of the pack while it has reported within MODULE_PRESENT_MS, so module IDs
// needn't start at 0 or be consecutive (v16; before, a gap in the IDs meant
// nothing was ever logged).
static uint32_t moduleLastSeenMs[MAX_BMS_MODULES] = { 0 };
static uint32_t firstBmsPacketMs = 0;
static const uint32_t MODULE_PRESENT_MS = 3000;
// After the first BMS packet, wait this long before the first snapshot so
// every module has had a chance to report (otherwise the first row could
// hold only the modules that happened to answer first)
static const uint32_t MODULE_SETTLE_MS = 2000;

static bool modulePresent(int m) {
	return moduleLastSeenMs[m] != 0 && millis() - moduleLastSeenMs[m] <= MODULE_PRESENT_MS;
}
static uint8_t bmsCellCounts[MAX_BMS_MODULES] = { 0 };
static bool haveBmsCellCounts = false;

// EVMS-level values
static int packVoltage = 0;     // raw ZEVA value in tenths of a volt
static long packCurrent = 0;    // raw current in milliamps after offset correction

// CAN activity, for deciding when the bike is off (see POWER: DEEP SLEEP)
static bool canSeenSinceBoot = false;
static uint32_t lastCanFrameMs = 0;

// Survives deep sleep (not power loss): whether the clock was set before
// sleeping. The RTC keeps time through deep sleep, so after waking the
// clock is still good and logging can start straight away.
RTC_DATA_ATTR static bool rtcClockValid = false;

// EVMS state, from byte 0 of its 4 Hz Broadcast Status packet (ID 30, see
// the ZEVA "CAN bus protocol for EVMS3" doc, rev 1.1): low 3 bits are the
// status, top 5 bits the pending error code. Used to tell riding from
// charging. Treated as unknown if no status packet for EVMS_STATUS_STALE_MS.
enum EvmsStatus : uint8_t {
	EVMS_IDLE = 0, EVMS_PRECHARGING = 1, EVMS_RUNNING = 2, EVMS_CHARGING = 3,
	EVMS_STOPPED = 4, EVMS_SETUP = 5, EVMS_UNKNOWN = 0xFF,
};
static const uint32_t EVMS_STATUS_STALE_MS = 3000;
static uint8_t evmsStatusRaw = EVMS_UNKNOWN;
static uint8_t evmsError = 0;
static uint8_t evmsAuxVoltage = 0; // 12V / aux battery, 0.1 V resolution
static uint16_t evmsAhRemaining = 0; // Broadcast Status bytes 1-2, 0.1 Ah (state of charge)
static bool haveEvmsAh = false;
static uint32_t evmsStatusMs = 0;

static uint8_t evmsStatus() {
	if (evmsStatusRaw == EVMS_UNKNOWN || millis() - evmsStatusMs > EVMS_STATUS_STALE_MS) return EVMS_UNKNOWN;
	return evmsStatusRaw;
}

// Sensor noise/offset means packCurrent will rarely read exactly 0 at rest;
// treat anything within this deadband as idle. Tune to your current sensor's
// actual noise floor once real hardware is connected.
static const long CURRENT_IDLE_THRESHOLD_MA = 500;

static bool isPackIdle() {
	return labs(packCurrent) < CURRENT_IDLE_THRESHOLD_MA;
}

static void appendPackVoltageValue(char *buffer, size_t size, int &len, int rawVoltage) {
	int whole = rawVoltage / 10;
	int frac = abs(rawVoltage % 10);
	len += snprintf(buffer + len, size - len, ",%d.%d", whole, frac);
}

static void appendPackCurrentValue(char *buffer, size_t size, int &len, long rawCurrent) {
	bool negative = rawCurrent < 0;
	long absCurrent = negative ? -rawCurrent : rawCurrent;
	long currentTenths = (absCurrent + 50) / 100; // round to 0.1 A
	long whole = currentTenths / 10;
	int frac = currentTenths % 10;
	len += snprintf(buffer + len, size - len, ",%s%ld.%d", negative ? "-" : "", whole, frac);
}

static void appendCellVoltageValue(char *buffer, size_t size, int &len, uint16_t rawVoltage) {
	int whole = rawVoltage / 1000;
	int frac = rawVoltage % 1000;
	len += snprintf(buffer + len, size - len, ",%d.%03d", whole, frac);
}

// Logs live in a LittleFS partition on the module's internal flash (see
// partitions.csv) — this board has no SD card.
//
// --- SESSION FILES ---
// Each ride and each charge is its own CSV in SESSION_DIR, named by when it
// started and what it is, e.g. /sessions/20261230-084512-ride-3fa9.csv (the
// last part is random, so two sessions can never share a name). Each has its
// own header row and its own sync offset in a sidecar <id>.off file: how many
// bytes the phone has confirmed are safely on Drive. A finished session is
// deleted once all of it is confirmed; the current one keeps growing.
//
// A new session starts when logging switches between riding and charging,
// at the first row after power-up, when the cell count changes, or after
// SESSION_GAP_MS without a row.
enum LogMode { LOG_OFF, LOG_RIDING, LOG_CHARGING };
static const char *SESSION_DIR = "/sessions";
static const uint32_t SESSION_GAP_MS = 10UL * 60 * 1000;
static const size_t SESSION_ID_MAX = 40;
static File logFile;                              // the current session's file, open for append
static char currentSessionId[SESSION_ID_MAX] = ""; // "" = no session open
static LogMode currentSessionMode = LOG_OFF;
static int currentSessionCells = -1;
static int currentSessionTemps = -1;
static uint32_t lastFlashRowMs = 0;
// Files written by firmware before v11: one /data.csv plus its sync offset
// and ID. No longer used: deleted shortly after boot (see removeLegacyDataFiles()).
static const char *LEGACY_DATA_PATH = "/data.csv";
static const char *LEGACY_OFFSET_PATH = "/data.offset";
static const char *LEGACY_GEN_PATH = "/data.gen";
static bool fsMounted = false;
// Free space kept in reserve: LittleFS needs a few spare blocks for its own
// copy-on-write metadata, and running it completely full risks failed writes
// leaving a half-written row at the end of the CSV.
static const size_t STORAGE_RESERVE_BYTES = 32 * 1024;
// Checking free space walks the filesystem, so it's re-checked at most this often.
static const uint32_t STORAGE_CHECK_INTERVAL_MS = 10000;
// Only true once NTP has synced this boot; gates whether we write rows to flash
// at all, since log timestamps are wall-clock based and meaningless without it.
static bool timeSynced = false;

// --- DEBUG/EVENT LOG ---
// A single evergreen text file that mirrors boot/connectivity/upload events
// (not raw telemetry) to flash with a timestamp on each line, so a run can be
// inspected afterward with no serial monitor attached (e.g. battery testing).
// Off by default: it shares the same flash as the CSV log and is never synced
// or cleared, so it would slowly eat into logging space. Flip to true to
// enable — nothing else needs to change, DebugLog just falls through to
// Serial-only while this is off.
static const bool DEBUG_LOG_ENABLED = false;
static const char *DEBUG_LOG_PATH = "/log.txt";
static File debugFile;

static bool openDebugLogFile() {
	if (!DEBUG_LOG_ENABLED || !fsMounted) return false;
	if (debugFile) debugFile.close();
	debugFile = LittleFS.open(DEBUG_LOG_PATH, FILE_APPEND);
	return (bool)debugFile;
}

static void formatDebugTimestamp(char *buf, size_t size) {
	// Check the clock directly rather than the timeSynced flag: configTime()
	// takes effect immediately, before the caller gets a chance to set that
	// flag, so this is accurate even for the sync-succeeded message itself.
	time_t now = time(nullptr);
	if (now > 24 * 3600) {
		struct tm timeinfo;
		localtime_r(&now, &timeinfo);
		strftime(buf, size, "%Y-%m-%d %H:%M:%S", &timeinfo);
	} else {
		// Clock isn't synced yet (or never syncs this boot) — still useful to
		// know when in the boot timeline something happened.
		snprintf(buf, size, "boot+%lums", (unsigned long)millis());
	}
}

// Mirrors Print output to both the real Serial port and the debug log file.
// Writes go to the file immediately (nothing sits buffered in RAM waiting for a
// future newline), but flushing is rate-limited: a WiFi search/connect loop
// calls print(".") up to ~20 times over 10s, and forcing a physical flash
// write on every single one of those adds needless flash wear. So
// we always flush when a line starts (a crash still records that something
// began) and when a line completes, but a run of dots in between only forces
// a flush if it's been a while, as a safety net for a genuine stall.
class TeeLogger : public Print {
public:
	size_t write(uint8_t c) override {
		if (writeByte(c)) doFlush();
		return Serial.write(c);
	}

	size_t write(const uint8_t *buffer, size_t size) override {
		bool shouldFlush = false;
		for (size_t i = 0; i < size; ++i) {
			if (writeByte(buffer[i])) shouldFlush = true;
		}
		if (shouldFlush) doFlush();
		return Serial.write(buffer, size);
	}

private:
	bool atLineStart = true;
	uint32_t lastFlushMs = 0;
	static const uint32_t MAX_FLUSH_INTERVAL_MS = 3000;

	// Returns true if this byte is a point worth flushing at.
	bool writeByte(uint8_t c) {
		if (!debugFile) return false;
		if (c == '\r') return false; // normalize CRLF -> LF
		if (c == '\n') {
			if (!atLineStart) {
				debugFile.write((uint8_t)'\n');
				atLineStart = true;
				return true; // line completed
			}
			return false; // blank line, swallowed
		}
		bool lineJustStarted = false;
		if (atLineStart) {
			char stamp[24];
			formatDebugTimestamp(stamp, sizeof(stamp));
			debugFile.printf("[%s] ", stamp);
			atLineStart = false;
			lineJustStarted = true;
		}
		debugFile.write(c);
		if (lineJustStarted) return true; // line started
		return (millis() - lastFlushMs) >= MAX_FLUSH_INTERVAL_MS; // stall safety net
	}

	void doFlush() {
		debugFile.flush();
		lastFlushMs = millis();
	}
};

static TeeLogger DebugLog;

// --- OTA SAFETY NET (automatic rollback) ---
// There's no USB cable for recovery, so a freshly OTA'd image has to prove it
// still lets us back in before it's kept. The bootloader (Arduino-ESP32 2.x
// prebuilt, CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y) boots a new image in the
// PENDING_VERIFY state; if the chip resets while it's still pending, the
// bootloader reverts to the previous image.
//
// A new image is confirmed only once a client has actually loaded the
// dashboard over the access point (proving AP + web server work) and it has
// been up for OTA_CONFIRM_MIN_UPTIME_MS (so a crash shortly after boot, e.g.
// on the first CAN rows, still rolls back). If that hasn't happened within
// OTA_CONFIRM_DEADLINE_US — including because setup()/loop() hung — the image
// rolls itself back. The deadline runs on the esp_timer task, so it still
// fires if the loop task is stuck.
//
// Every future build must keep this block, or the image after it loses the
// protection.
static const uint32_t OTA_CONFIRM_MIN_UPTIME_MS = 30000;
static const uint64_t OTA_CONFIRM_DEADLINE_US = 15ULL * 60 * 1000000; // 15 minutes
// TEMPORARY rollback test (build 3): never confirm, so a reboot must bring
// back the previous image. MUST be false in every normal build.
static const bool OTA_TEST_NEVER_CONFIRM = false;
static bool otaPendingVerify = false;
static bool otaClientSeen = false;
static esp_timer_handle_t otaDeadlineTimer = nullptr;

// Tells the Arduino core not to auto-confirm the image at startup (see
// initArduino() in esp32-hal-misc.c); we confirm it ourselves below.
extern "C" bool verifyRollbackLater() { return true; }

static const char *otaRunningStateName() {
	esp_ota_img_states_t state;
	if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) {
		return "unknown"; // e.g. image flashed over USB, no OTA state recorded
	}
	switch (state) {
		case ESP_OTA_IMG_NEW:            return "new";
		case ESP_OTA_IMG_PENDING_VERIFY: return "pending-verify";
		case ESP_OTA_IMG_VALID:          return "valid";
		case ESP_OTA_IMG_INVALID:        return "invalid";
		case ESP_OTA_IMG_ABORTED:        return "aborted";
		case ESP_OTA_IMG_UNDEFINED:      return "undefined";
		default:                         return "unknown";
	}
}

static void otaDeadlineExpired(void *) {
	esp_ota_img_states_t state;
	if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK
		&& state == ESP_OTA_IMG_PENDING_VERIFY) {
		Serial.println("[OTA] Image never confirmed; rolling back to previous firmware.");
		// Reboots on success; returns only if there's no valid image to go back to.
		esp_ota_mark_app_invalid_rollback_and_reboot();
		Serial.println("[OTA] Rollback failed: no previous valid image. Staying on this one.");
	}
}

// Call first thing in setup().
static void otaSafetyBegin() {
	const esp_partition_t *running = esp_ota_get_running_partition();
	Serial.printf("[OTA] Firmware v%s (built %s), running from %s, state %s\n",
		FW_VERSION, FW_BUILD, running ? running->label : "?", otaRunningStateName());

	esp_ota_img_states_t state;
	if (esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
		otaPendingVerify = true;
		esp_timer_create_args_t args = {};
		args.callback = &otaDeadlineExpired;
		args.name = "ota_deadline";
		if (esp_timer_create(&args, &otaDeadlineTimer) == ESP_OK) {
			esp_timer_start_once(otaDeadlineTimer, OTA_CONFIRM_DEADLINE_US);
		}
		Serial.println("[OTA] New image pending verification: open the dashboard within 15 min to keep it.");
	}
}

// Call from every dashboard request handler.
static void otaNoteClientSeen() {
	otaClientSeen = true;
}

// Call every loop().
static void otaSafetyLoop() {
	if (OTA_TEST_NEVER_CONFIRM) return;
	if (!otaPendingVerify || !otaClientSeen || millis() < OTA_CONFIRM_MIN_UPTIME_MS) return;
	if (otaDeadlineTimer) {
		esp_timer_stop(otaDeadlineTimer);
	}
	if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
		DebugLog.println("[OTA] New firmware confirmed; rollback cancelled.");
	} else {
		DebugLog.println("[OTA] Failed to mark firmware valid.");
	}
	otaPendingVerify = false;
}

// --- BOOT WATCHDOG AND SAFE MODE ---
// The rollback safety net above only protects an image until it's confirmed.
// v11 showed the gap: it ran fine, was confirmed, then a later boot hung in
// its storage code before WiFi or Bluetooth started — no radio, no way to
// update, no rollback. So:
//   - The main task (setup() and loop()) is watched by the task watchdog
//     from the first line of setup(). Stuck for TASK_WDT_TIMEOUT_S, and the
//     chip resets instead of hanging forever.
//   - Resets caused by a watchdog or crash are counted in RTC memory, which
//     survives resets but not power cuts (so ordinary key-off power loss
//     never counts). After SAFE_MODE_AFTER_FAILED_BOOTS of them in a row,
//     the logger starts in safe mode: storage is never touched, but WiFi
//     and Bluetooth still start, so a firmware update — or "erase stored
//     data" from the page — can always get in.
//   - The count clears once a boot has run for BOOT_COMPLETE_MS.
// Mounting or formatting storage can legitimately take a minute or more on
// an 11.8 MB partition, so those get STORAGE_WDT_TIMEOUT_S instead.
static const uint32_t TASK_WDT_TIMEOUT_S = 30;
static const uint32_t STORAGE_WDT_TIMEOUT_S = 240;
static const uint32_t BOOT_COMPLETE_MS = 60000;
static const uint32_t SAFE_MODE_AFTER_FAILED_BOOTS = 3;
static const uint32_t BOOT_FAIL_MAGIC = 0x5AFE0B07;
RTC_NOINIT_ATTR static uint32_t bootFailMagic;
RTC_NOINIT_ATTR static uint32_t bootFailCount;
static bool safeMode = false;
static bool bootMarkedComplete = false;

static bool resetWasFailure(esp_reset_reason_t reason) {
	return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT
		|| reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
}

// Call first thing in setup()
// --- Automatic revert to the previous firmware ---
// The OTA rollback net only covers an image until it's confirmed; v11 failed
// after that. So a newly installed build is "on probation" until it has
// completed PROBATION_CLEAN_BOOTS clean startups (each reaching
// BOOT_COMPLETE_MS). If a build on probation hits the safe-mode threshold of
// failed startups, the logger switches back to the previous image — still in
// the other OTA slot — and restarts into it, instead of stopping in safe mode.
// ESP-IDF validates that image before switching; if it can't (no valid
// previous image), safe mode is the fallback as before. Kept in NVS ("fw").
static const uint32_t PROBATION_CLEAN_BOOTS = 5;
static String revertedFrom; // loaded at startup, for Status

static bool firmwareOnProbation() {
	Preferences prefs;
	if (!prefs.begin("fw", true)) return true; // never recorded: treat as new
	bool same = prefs.getString("build", "") == String(FW_BUILD);
	uint32_t ok = prefs.getUInt("okBoots", 0);
	prefs.end();
	return !same || ok < PROBATION_CLEAN_BOOTS;
}

// "good_<slot>" marks an OTA slot whose firmware completed its probation
// under this logic. Only such a slot is ever reverted to: an image from
// before v14 (say the v11 that hung, still sitting in the other slot after a
// serial recovery) is never a revert target. The mark is cleared as soon as
// an update starts overwriting that slot.
static String goodKeyFor(const esp_partition_t *p) {
	return String("good_") + (p ? p->label : "?");
}

// Called once per clean startup (from bootGuardLoop)
static void noteCleanBoot() {
	Preferences prefs;
	if (!prefs.begin("fw", false)) return;
	if (prefs.getString("build", "") != String(FW_BUILD)) {
		prefs.putString("build", FW_BUILD);
		prefs.putUInt("okBoots", 0);
	}
	uint32_t ok = prefs.getUInt("okBoots", 0);
	if (ok < PROBATION_CLEAN_BOOTS) {
		prefs.putUInt("okBoots", ++ok);
		if (ok == PROBATION_CLEAN_BOOTS) {
			prefs.putString(goodKeyFor(esp_ota_get_running_partition()).c_str(), FW_BUILD);
			DebugLog.printf("[Boot] v%s has started cleanly %u times: known good, a safe target to revert to.\n",
				FW_VERSION, (unsigned)ok);
		}
	}
	prefs.end();
}

// Call when an update starts writing the other slot
static void forgetGoodOtherSlot() {
	Preferences prefs;
	if (!prefs.begin("fw", false)) return;
	prefs.remove(goodKeyFor(esp_ota_get_next_update_partition(nullptr)).c_str());
	prefs.end();
}

// Version this logger reverted away from, if any (shown on the phone page
// until the next firmware install)
static String revertedFromVersion() {
	Preferences prefs;
	if (!prefs.begin("fw", true)) return String();
	String v = prefs.getString("revertedFrom", "");
	prefs.end();
	return v;
}

static void clearRevertedFrom() {
	Preferences prefs;
	if (!prefs.begin("fw", false)) return;
	prefs.remove("revertedFrom");
	prefs.end();
}

// Doesn't return if it switches; returns false if there's nothing valid to
// go back to.
static bool revertToPreviousFirmware() {
	const esp_partition_t *running = esp_ota_get_running_partition();
	const esp_partition_t *other = esp_ota_get_next_update_partition(nullptr);
	if (!other || other == running) return false;
	{
		Preferences prefs;
		bool known = prefs.begin("fw", true) && prefs.getString(goodKeyFor(other).c_str(), "").length() > 0;
		prefs.end();
		if (!known) {
			Serial.println("[Boot] No known-good previous firmware to revert to; staying in safe mode.");
			return false;
		}
	}
	esp_ota_img_states_t state;
	if (esp_ota_get_state_partition(other, &state) == ESP_OK
		&& (state == ESP_OTA_IMG_INVALID || state == ESP_OTA_IMG_ABORTED)) {
		return false; // that one already failed
	}
	if (esp_ota_set_boot_partition(other) != ESP_OK) return false; // validates the image
	Preferences prefs;
	if (prefs.begin("fw", false)) {
		prefs.putString("revertedFrom", FW_VERSION);
		prefs.end();
	}
	Serial.printf("[Boot] v%s keeps failing to start: reverting to the previous firmware in %s.\n", FW_VERSION, other->label);
	Serial.flush();
	delay(100);
	esp_restart();
	return true;
}

static void bootGuardBegin() {
	esp_reset_reason_t reason = esp_reset_reason();
	if (bootFailMagic != BOOT_FAIL_MAGIC) { // first boot after power-on: RTC memory is random
		bootFailMagic = BOOT_FAIL_MAGIC;
		bootFailCount = 0;
	}
	bootFailCount = resetWasFailure(reason) ? bootFailCount + 1 : 0;
	if (bootFailCount >= SAFE_MODE_AFTER_FAILED_BOOTS && firmwareOnProbation()) {
		// Restarts into the previous image if it can (a software restart, so
		// that image starts with a fresh count); otherwise on to safe mode
		revertToPreviousFirmware();
	}
	safeMode = bootFailCount >= SAFE_MODE_AFTER_FAILED_BOOTS;

	esp_task_wdt_init(TASK_WDT_TIMEOUT_S, true); // reconfigures the already-running watchdog to reset on timeout
	esp_task_wdt_add(nullptr);                   // watch this task (setup, then loop)
	Serial.printf("[Boot] Reset reason %d, failed boots in a row: %u%s\n", (int)reason, (unsigned)bootFailCount,
		safeMode ? " -> SAFE MODE (storage skipped)" : "");
}

static void feedWatchdog() {
	esp_task_wdt_reset();
}

// For storage work that can legitimately take minutes; pass false to restore
static void allowSlowStorageWork(bool slow) {
	esp_task_wdt_init(slow ? STORAGE_WDT_TIMEOUT_S : TASK_WDT_TIMEOUT_S, true);
	esp_task_wdt_reset();
}

// Call every loop()
static void bootGuardLoop() {
	esp_task_wdt_reset();
	if (!bootMarkedComplete && millis() >= BOOT_COMPLETE_MS) {
		bootMarkedComplete = true;
		bootFailCount = 0;
		if (!safeMode) noteCleanBoot(); // counts towards this build's probation
	}
}

// --- RESCUE WIFI (safe mode, or on request) ---
// From v14 the logger is Bluetooth-only in normal use: no access point, web
// server or dashboard. WiFi comes up as a rescue route only — automatically
// in safe mode, or when the phone page asks for it (Commit "rescue wifi") —
// so a firmware update can still get in if Bluetooth updates ever fail:
// join "ZEVA CAN", open http://10.1.1.1/update. It stays up until restart.
static const char *AP_SSID = "ZEVA CAN";
static const char *AP_PASSWORD = SECRET_AP_PASSWORD;
IPAddress apIP(10, 1, 1, 1);
IPAddress apSubnet(255, 255, 255, 0);
WebServer server(80);
static bool rescueWifiActive = false;

static const char rescue_html[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html><head><meta name="viewport" content="width=device-width, initial-scale=1"><title>ZEVA logger rescue</title>
<style>body{font-family:-apple-system,Arial,sans-serif;background:#121212;color:#e0e0e0;padding:16px;max-width:600px;margin:0 auto}
a{color:#2e8df3}.card{background:#1e1e1e;border:1px solid #333;border-radius:10px;padding:14px;margin:12px 0}code{color:#efe52c}</style></head>
<body><h1>ZEVA logger: rescue WiFi</h1>
<div class="card" id="st">Loading status…</div>
<div class="card"><b><a href="/update">Install firmware (WiFi)</a></b><br>Choose <code>firmware.bin</code>; the logger restarts into it.
After it restarts, reconnect (Bluetooth page, or rejoin this WiFi and reload) within 15 minutes so the new firmware is confirmed.</div>
<script>fetch('/status').then(r=>r.json()).then(s=>{document.getElementById('st').textContent=
'Firmware v'+s.version+' ('+s.otaState+', '+s.partition+')'+(s.safe?' · SAFE MODE':'')+' · up '+s.uptimeS+' s';}).catch(()=>{});</script>
</body></html>)rawliteral";

static void startAccessPoint() {
	if (WiFi.getMode() == WIFI_AP) return;
	WiFi.disconnect(true);
	WiFi.mode(WIFI_AP);
	WiFi.softAPConfig(apIP, apIP, apSubnet);
	if (WiFi.softAP(AP_SSID, AP_PASSWORD)) {
		Serial.printf("Access point \"%s\" up at %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
	} else {
		Serial.println("Failed to start access point.");
	}
}

// Brings up the access point and the WiFi update page; idempotent. A page
// load or /status counts as "a client reached the logger" for the rollback
// safety net, just as before.
static void startRescueWifi(const char *why) {
	if (rescueWifiActive) return;
	rescueWifiActive = true;
	startAccessPoint();
	server.on("/", HTTP_GET, [](){
		otaNoteClientSeen();
		server.sendHeader("Cache-Control", "no-store");
		server.send_P(200, "text/html", rescue_html);
	});
	server.on("/status", HTTP_GET, [](){
		otaNoteClientSeen();
		const esp_partition_t *running = esp_ota_get_running_partition();
		String json = "{";
		json += "\"version\":\"" + String(FW_VERSION) + "\",";
		json += "\"build\":\"" + String(FW_BUILD) + "\",";
		json += "\"partition\":\"" + String(running ? running->label : "?") + "\",";
		json += "\"otaState\":\"" + String(otaRunningStateName()) + "\",";
		json += "\"safe\":" + String(safeMode ? "true" : "false") + ",";
		json += "\"uptimeS\":" + String(millis() / 1000);
		json += "}";
		server.send(200, "application/json", json);
	});
	server.on("/reboot", HTTP_POST, [](){ // POST only, so a prefetch can't trigger it
		server.send(200, "text/plain", "Rebooting");
		delay(500);
		ESP.restart();
	});
	ElegantOTA.begin(&server);
	ElegantOTA.onStart([]() {
		forgetGoodOtherSlot(); // that slot is about to be overwritten
	});
	ElegantOTA.onEnd([](bool success) {
		if (success) clearRevertedFrom(); // a new install supersedes any earlier revert notice
	});
	server.begin();
	DebugLog.printf("[Rescue] WiFi rescue up (%s): join \"%s\", open http://10.1.1.1/update\n", why, AP_SSID);
}

// Call every loop()
static void rescueWifiLoop() {
	if (!rescueWifiActive) return;
	server.handleClient();
	ElegantOTA.loop();
}

static void writeLogHeader(File &file, int totalCellCount, int tempCount);
static void bleAbortTransferIfSession(const char *id); // BLE section below

static void sessionCsvPath(const char *id, char *out, size_t size) { snprintf(out, size, "%s/%s.csv", SESSION_DIR, id); }
static void sessionOffsetPath(const char *id, char *out, size_t size) { snprintf(out, size, "%s/%s.off", SESSION_DIR, id); }

// Session IDs only ever contain digits, lowercase letters and '-', so they
// can't escape SESSION_DIR or break the text commands they travel in.
static bool isValidSessionId(const char *id) {
	size_t len = strlen(id);
	if (len < 8 || len >= SESSION_ID_MAX) return false;
	for (size_t i = 0; i < len; ++i) {
		char c = id[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '-')) return false;
	}
	return true;
}

static bool sessionExists(const char *id) {
	char path[64];
	sessionCsvPath(id, path, sizeof(path));
	return LittleFS.exists(path);
}

// Bytes of the session the phone has confirmed are on Drive (0 if none yet)
static size_t readSessionOffset(const char *id) {
	char path[64];
	sessionOffsetPath(id, path, sizeof(path));
	if (!LittleFS.exists(path)) return 0;
	File f = LittleFS.open(path, FILE_READ);
	if (!f) return 0;
	char buf[16] = {0};
	size_t n = f.read((uint8_t *)buf, sizeof(buf) - 1);
	f.close();
	buf[n] = '\0';
	long val = atol(buf);
	return val > 0 ? (size_t)val : 0;
}

// Written to a temporary file and renamed into place, so a power cut can
// never leave the offset missing or half-written (which would re-send the
// whole session to Drive).
static void writeSessionOffset(const char *id, size_t offset) {
	char path[64], tmp[64];
	sessionOffsetPath(id, path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s/%s.tmp", SESSION_DIR, id);
	File f = LittleFS.open(tmp, FILE_WRITE);
	if (!f) return;
	f.print(offset);
	f.close();
	if (!LittleFS.rename(tmp, path)) {
		// Some filesystems refuse to rename over an existing file
		LittleFS.remove(path);
		LittleFS.rename(tmp, path);
	}
}

static size_t sessionFileSize(const char *id) {
	if (logFile && strcmp(id, currentSessionId) == 0) {
		logFile.flush();
		return logFile.size();
	}
	char path[64];
	sessionCsvPath(id, path, sizeof(path));
	File f = LittleFS.open(path, FILE_READ);
	if (!f) return 0;
	size_t size = f.size();
	f.close();
	return size;
}

static void removeSession(const char *id) {
	bleAbortTransferIfSession(id);
	char path[64];
	sessionCsvPath(id, path, sizeof(path));
	LittleFS.remove(path);
	sessionOffsetPath(id, path, sizeof(path));
	if (LittleFS.exists(path)) LittleFS.remove(path);
}

// Closes the current session; deletes it if the phone already confirmed all of it.
static void closeCurrentSession() {
	if (currentSessionId[0] == '\0') return;
	if (logFile) {
		logFile.flush();
		logFile.close();
	}
	char id[SESSION_ID_MAX];
	strlcpy(id, currentSessionId, sizeof(id));
	currentSessionId[0] = '\0';
	currentSessionCells = -1;
	currentSessionTemps = -1;
	size_t size = sessionFileSize(id);
	if (size > 0 && readSessionOffset(id) >= size) {
		removeSession(id);
		DebugLog.printf("[Sessions] %s closed; already fully synced, so deleted.\n", id);
	} else {
		DebugLog.printf("[Sessions] %s closed (%u bytes).\n", id, (unsigned)size);
	}
}

// Starts a session for `mode` with a header for `cellCount` cells. Only
// called once the clock is set, so the name always carries a real time.
static bool startNewSession(LogMode mode, int cellCount, int tempCount) {
	closeCurrentSession();
	LittleFS.mkdir(SESSION_DIR); // no-op if it already exists

	time_t now = time(nullptr);
	struct tm t;
	localtime_r(&now, &t);
	char stamp[20];
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &t);
	char id[SESSION_ID_MAX];
	snprintf(id, sizeof(id), "%s-%s-%04x", stamp, mode == LOG_CHARGING ? "charge" : "ride",
		(unsigned)(esp_random() & 0xFFFF));

	char path[64];
	sessionCsvPath(id, path, sizeof(path));
	logFile = LittleFS.open(path, FILE_APPEND);
	if (!logFile) {
		DebugLog.printf("[Sessions] Couldn't create %s.\n", path);
		return false;
	}
	writeLogHeader(logFile, cellCount, tempCount);
	logFile.flush();
	strlcpy(currentSessionId, id, sizeof(currentSessionId));
	currentSessionMode = mode;
	currentSessionCells = cellCount;
	currentSessionTemps = tempCount;
	DebugLog.printf("[Sessions] Started %s.\n", id);
	return true;
}

// Calls fn(id, size, synced) for every session file. Not in any particular order.
template <typename Fn>
static void forEachSession(Fn fn) {
	File dir = LittleFS.open(SESSION_DIR);
	if (!dir || !dir.isDirectory()) return;
	for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
		const char *name = f.name();
		const char *slash = strrchr(name, '/'); // older cores return the full path
		if (slash) name = slash + 1;
		size_t len = strlen(name);
		if (len > 4 && strcmp(name + len - 4, ".csv") == 0 && len - 4 < SESSION_ID_MAX) {
			char id[SESSION_ID_MAX];
			memcpy(id, name, len - 4);
			id[len - 4] = '\0';
			size_t size = f.size();
			f.close();
			if (strcmp(id, currentSessionId) == 0) size = sessionFileSize(id);
			fn(id, size, readSessionOffset(id));
		} else {
			f.close();
		}
	}
}

// Deletes the single /data.csv (and its offset and ID files) left by
// firmware before v11. Older data isn't kept: only the per-session history
// from v11 on matters. Runs from storageMaintenance(), not during boot.
static void removeLegacyDataFiles() {
	const char *paths[] = { LEGACY_DATA_PATH, LEGACY_OFFSET_PATH, LEGACY_GEN_PATH };
	for (const char *p : paths) {
		if (LittleFS.exists(p)) {
			LittleFS.remove(p);
			DebugLog.printf("[Sessions] Removed old %s.\n", p);
		}
	}
}

// Shortly after boot: delete sessions that are already fully synced, plus stray sidecar
// files whose session is gone.
static void cleanUpSessions() {
	char done[16][SESSION_ID_MAX];
	int doneCount = 0;
	forEachSession([&](const char *id, size_t size, size_t synced) {
		if (size > 0 && synced >= size && doneCount < 16) strlcpy(done[doneCount++], id, SESSION_ID_MAX);
	});
	for (int i = 0; i < doneCount; ++i) removeSession(done[i]);

	File dir = LittleFS.open(SESSION_DIR);
	if (!dir || !dir.isDirectory()) return;
	char stray[16][64];
	int strayCount = 0;
	for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
		const char *name = f.name();
		const char *slash = strrchr(name, '/');
		if (slash) name = slash + 1;
		size_t len = strlen(name);
		f.close();
		if (len < 5 || len - 4 >= SESSION_ID_MAX || strayCount >= 16) continue;
		const char *ext = name + len - 4;
		if (strcmp(ext, ".off") != 0 && strcmp(ext, ".tmp") != 0) continue;
		char id[SESSION_ID_MAX];
		memcpy(id, name, len - 4);
		id[len - 4] = '\0';
		if (strcmp(ext, ".tmp") == 0 || !sessionExists(id)) {
			snprintf(stray[strayCount++], 64, "%s/%s", SESSION_DIR, name);
		}
	}
	for (int i = 0; i < strayCount; ++i) LittleFS.remove(stray[i]);
}

// True if there's room for another row. When storage fills up, logging simply
// pauses (rows still go to Serial) until a sync clears finished sessions.
static bool storageHasRoom() {
	static bool checkedOnce = false;
	static uint32_t lastCheckMs = 0;
	static bool hasRoom = true;
	static bool warnedFull = false;
	if (checkedOnce && millis() - lastCheckMs < STORAGE_CHECK_INTERVAL_MS) return hasRoom;
	checkedOnce = true;
	lastCheckMs = millis();

	size_t total = LittleFS.totalBytes();
	size_t used = LittleFS.usedBytes();
	hasRoom = used + STORAGE_RESERVE_BYTES < total;
	if (!hasRoom && !warnedFull) {
		DebugLog.printf("Storage full (%u of %u bytes used); logging paused until next sync.\n", (unsigned)used, (unsigned)total);
		warnedFull = true;
	} else if (hasRoom) {
		warnedFull = false;
	}
	return hasRoom;
}

static uint8_t countUsedModuleCells(const BmsModuleState &state) {
	const uint16_t threshold = 1000; // assume unused cells are near 0
	uint8_t count = 0;
	for (int i = 0; i < 12; ++i) {
		if (state.volts[i] >= threshold)
			++count;
		else
			break;
	}
	return count;
}

// Most cells the pack can report (16 modules x 12 cells)
static const int MAX_TOTAL_CELL_COUNT = MAX_BMS_MODULES * 12;

// Cells a module contributes: 0 if it isn't currently reporting, so a module
// that drops off the bus isn't logged with stale voltages
static uint8_t getModuleCellCount(uint8_t moduleId) {
	if (!modulePresent(moduleId)) return 0;
	if (haveBmsCellCounts)
		return bmsCellCounts[moduleId];
	return countUsedModuleCells(bmsModules[moduleId]);
}

// A complete snapshot: every module currently reporting has sent a full set
// of packets since the last snapshot. Works for any set of module IDs.
static bool packSnapshotComplete() {
	if (millis() - firstBmsPacketMs < MODULE_SETTLE_MS) return false;
	bool any = false;
	for (int i = 0; i < MAX_BMS_MODULES; ++i) {
		if (!modulePresent(i)) continue;
		if (!moduleReady[i]) return false;
		any = true;
	}
	return any;
}

static void clearReadyModules() {
	for (int i = 0; i < MAX_BMS_MODULES; ++i) moduleReady[i] = false;
}

// Columns (v15): timestamp, packV, packI, ahRem, cell1..cellN, temp1..tempM.
// ahRem is the EVMS's Ah remaining (state of charge); temp<2k-1> and temp<2k>
// are module k's two temperature sensors in °C. Either is left empty when not
// known (no EVMS status / sensor not fitted). Readers find columns by header
// name, since older files have no ahRem or temp columns.
static void writeLogHeader(File &file, int totalCellCount, int tempCount) {
	file.print("timestamp,packV,packI,ahRem");
	for (int i = 1; i <= totalCellCount; ++i) {
		file.print(",cell");
		file.print(i);
	}
	for (int i = 1; i <= tempCount; ++i) {
		file.print(",temp");
		file.print(i);
	}
	file.println();
}

// --- LOGGING RATE ---
// The BMS modules report one at a time, so a complete pack snapshot is ready
// ~30 times a second — and before v10 each one became a row (~19 MB/hour,
// filling flash in ~36 minutes). Most of those rows were exact repeats or
// differed only by ±1 mV cell noise, while pack voltage and current (what
// shows sag under load) only update a few times a second. So incoming data
// now just updates the latest values, and logScheduler() decides when a row
// is worth writing:
//   Riding (EVMS Running): a row when something has really changed — pack
//     voltage or current at logged precision, the cell count, or any cell by
//     CELL_CHANGE_MV or more since the last row *written* (so slow drift
//     still shows) — at most every RIDE_MIN_INTERVAL_MS (the EVMS's 4 Hz
//     broadcast rate), plus a heartbeat row every RIDE_HEARTBEAT_MS so a gap
//     in the data always means the logger wasn't logging.
//   Charging (EVMS Charging): one row every CHARGE_INTERVAL_MS.
//   Any other EVMS state, or no EVMS status: the original rule — riding
//     rate, but only while current is outside the idle deadband.
// No rows at all (not even heartbeats) once pack data is PACK_DATA_STALE_MS
// old, so stale values are never written as if they were current.
static const uint32_t RIDE_MIN_INTERVAL_MS = 250;
static const uint32_t RIDE_HEARTBEAT_MS = 5000;
static const uint32_t CHARGE_INTERVAL_MS = 30000;
static const uint16_t CELL_CHANGE_MV = 2;
static const uint32_t PACK_DATA_STALE_MS = 3000;

static bool havePackData = false;   // a complete snapshot has arrived at least once
static uint32_t lastPackDataMs = 0;
static bool haveLastRow = false;
static uint32_t lastRowMs = 0;
static int lastRowPackV = 0;
static long lastRowPackITenths = 0;
static int lastRowCellCount = -1;
static uint16_t lastRowCells[MAX_TOTAL_CELL_COUNT];

static LogMode currentLogMode() {
	uint8_t s = evmsStatus();
	if (s == EVMS_CHARGING) return LOG_CHARGING;
	if (s == EVMS_RUNNING) return LOG_RIDING;
	return isPackIdle() ? LOG_OFF : LOG_RIDING;
}

// Current at the precision it's logged (0.1 A, rounded half away from zero)
static long currentTenthsOfAmp(long milliamps) {
	long absTenths = (labs(milliamps) + 50) / 100;
	return milliamps < 0 ? -absTenths : absTenths;
}

// Fills `cells` (up to MAX_TOTAL_CELL_COUNT) and returns the count
static int collectCells(uint16_t *cells) {
	int count = 0;
	for (int m = 0; m < MAX_BMS_MODULES; ++m) {
		uint8_t used = getModuleCellCount(m);
		for (int c = 0; c < used && count < MAX_TOTAL_CELL_COUNT; ++c) {
			cells[count++] = bmsModules[m].volts[c];
		}
	}
	return count;
}

// Fills `temps` with the raw temperature bytes (°C + 40, 0 = not fitted) of
// every module that has cells, two per module, and returns the count
static int collectTemps(uint8_t *temps) {
	int count = 0;
	for (int m = 0; m < MAX_BMS_MODULES; ++m) {
		if (getModuleCellCount(m) == 0) continue;
		temps[count++] = bmsModules[m].temps[0];
		temps[count++] = bmsModules[m].temps[1];
	}
	return count;
}

static bool packChangedSinceLastRow(const uint16_t *cells, int cellCount) {
	if (!haveLastRow) return true;
	if (packVoltage != lastRowPackV) return true;
	if (currentTenthsOfAmp(packCurrent) != lastRowPackITenths) return true;
	if (cellCount != lastRowCellCount) return true;
	for (int i = 0; i < cellCount; ++i) {
		int diff = (int)cells[i] - (int)lastRowCells[i];
		if (diff >= CELL_CHANGE_MV || diff <= -(int)CELL_CHANGE_MV) return true;
	}
	return false;
}

// Writes one row of the latest values: to Serial always, and to flash once
// the clock is set. Timestamps carry milliseconds, since riding rows can be
// as close as 250 ms apart.
static void writePackRow(LogMode mode, const uint16_t *cells, int cellCount, const uint8_t *temps, int tempCount) {
	struct timeval tv;
	gettimeofday(&tv, nullptr);
	time_t rawTime = tv.tv_sec;
	struct tm timeinfo;
	localtime_r(&rawTime, &timeinfo);
	char timeStr[32];
	size_t n = strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeinfo);
	snprintf(timeStr + n, sizeof(timeStr) - n, ".%03d", (int)(tv.tv_usec / 1000));

	char buffer[2048];
	int len = snprintf(buffer, sizeof(buffer), "%s", timeStr);
	appendPackVoltageValue(buffer, sizeof(buffer), len, packVoltage);
	appendPackCurrentValue(buffer, sizeof(buffer), len, packCurrent);
	if (haveEvmsAh && evmsStatus() != EVMS_UNKNOWN) {
		len += snprintf(buffer + len, sizeof(buffer) - len, ",%u.%u",
			(unsigned)(evmsAhRemaining / 10), (unsigned)(evmsAhRemaining % 10));
	} else {
		len += snprintf(buffer + len, sizeof(buffer) - len, ",");
	}
	for (int i = 0; i < cellCount; ++i) {
		appendCellVoltageValue(buffer, sizeof(buffer), len, cells[i]);
	}
	for (int i = 0; i < tempCount; ++i) {
		if (temps[i]) len += snprintf(buffer + len, sizeof(buffer) - len, ",%d", (int)temps[i] - 40);
		else len += snprintf(buffer + len, sizeof(buffer) - len, ",");
	}

	// Always output to the Serial Terminal for instant debugging
	Serial.println(buffer);

	// Only write to flash once the clock is set (timestamps are wall-clock
	// based, and session names carry the start time)
	if (fsMounted && timeSynced && storageHasRoom()) {
		bool newSession = currentSessionId[0] == '\0' || !logFile
			|| mode != currentSessionMode
			|| cellCount != currentSessionCells
			|| tempCount != currentSessionTemps
			|| millis() - lastFlashRowMs > SESSION_GAP_MS;
		if (!newSession || startNewSession(mode, cellCount, tempCount)) {
			logFile.println(buffer);
			logFile.flush(); // Safely saves data to the flash sector
			lastFlashRowMs = millis();
		}
	}

	haveLastRow = true;
	lastRowMs = millis();
	lastRowPackV = packVoltage;
	lastRowPackITenths = currentTenthsOfAmp(packCurrent);
	lastRowCellCount = cellCount;
	memcpy(lastRowCells, cells, sizeof(uint16_t) * cellCount);
}

// Call every loop(): writes a row when one is due (see LOGGING RATE above)
static void logScheduler() {
	if (!havePackData || millis() - lastPackDataMs > PACK_DATA_STALE_MS) return;
	LogMode mode = currentLogMode();
	if (mode == LOG_OFF) return;

	uint32_t sinceLastRow = millis() - lastRowMs;
	uint16_t cells[MAX_TOTAL_CELL_COUNT];
	int cellCount = collectCells(cells);
	uint8_t temps[MAX_BMS_MODULES * 2];
	int tempCount = collectTemps(temps);

	bool due;
	if (mode == LOG_CHARGING) {
		due = !haveLastRow || sinceLastRow >= CHARGE_INTERVAL_MS;
	} else {
		if (haveLastRow && sinceLastRow < RIDE_MIN_INTERVAL_MS) return;
		due = !haveLastRow || sinceLastRow >= RIDE_HEARTBEAT_MS || packChangedSinceLastRow(cells, cellCount);
	}
	if (due) writePackRow(mode, cells, cellCount, temps, tempCount);
}

bool setupCAN() {
	const twai_timing_config_t timing_config = TWAI_TIMING_CONFIG_250KBITS();
	const twai_filter_config_t filter_config = TWAI_FILTER_CONFIG_ACCEPT_ALL();
	const twai_general_config_t general_config = TWAI_GENERAL_CONFIG_DEFAULT(CAN_TX_PIN, CAN_RX_PIN, TWAI_MODE_NORMAL);

	esp_err_t err = twai_driver_install(&general_config, &timing_config, &filter_config);
	if (err != ESP_OK) {
		DebugLog.printf("TWAI driver install failed: %d\n", err);
		return false;
	}

	err = twai_start();
	if (err != ESP_OK) {
		DebugLog.printf("TWAI start failed: %d\n", err);
		return false;
	}

	DebugLog.printf("CAN initialized at %u kbps\n", CAN_SPEED / 1000);
	return true;
}

// --- HOME WIFI CLOCK CHECK (in the background) ---
// After power-up, if home WiFi is in range, connect briefly to set the clock
// by NTP, then disconnect and start the access point. This runs from loop()
// as a small state machine rather than blocking setup(), so CAN logging and
// Bluetooth are up within about a second of power-on: the phone page can
// connect (and set the clock itself) while this is still looking, and
// whichever sets the clock first wins. Then WiFi is switched off (v14+:
// normal operation is Bluetooth-only), unless rescue WiFi has been asked
// for meanwhile.
enum HomeWifiState { HOME_WIFI_CONNECTING, HOME_WIFI_NTP, HOME_WIFI_DONE };
static const uint32_t HOME_WIFI_CONNECT_TIMEOUT_MS = 10000;
static const uint32_t HOME_WIFI_NTP_TIMEOUT_MS = 15000;
static HomeWifiState homeWifiState = HOME_WIFI_DONE;
static uint32_t homeWifiStepMs = 0;
static volatile bool ntpSynced = false; // set from the SNTP task

static void onNtpSync(struct timeval *tv) {
	ntpSynced = true;
}

// Call from setup(). Skipped in safe mode: straight to the access point.
static void homeWifiBegin() {
	if (safeMode) {
		startRescueWifi("safe mode");
		homeWifiState = HOME_WIFI_DONE;
		return;
	}
	WiFi.mode(WIFI_STA);
	WiFi.begin(home_ssid, home_password);
	homeWifiState = HOME_WIFI_CONNECTING;
	homeWifiStepMs = millis();
	DebugLog.println("Looking for home WiFi in the background (10 s)...");
}

static void homeWifiFinish(const char *why) {
	DebugLog.println(why);
	if (sntp_enabled()) sntp_stop();
	if (rescueWifiActive) {
		startAccessPoint();     // rescue was asked for meanwhile: back to the access point
	} else {
		WiFi.disconnect(true);
		WiFi.mode(WIFI_OFF);    // Bluetooth-only from here
	}
	homeWifiState = HOME_WIFI_DONE;
}

// Call every loop()
static void homeWifiLoop() {
	switch (homeWifiState) {
		case HOME_WIFI_CONNECTING:
			if (WiFi.status() == WL_CONNECTED) {
				DebugLog.println("Home WiFi found; setting the clock by NTP...");
				ntpSynced = false;
				sntp_set_time_sync_notification_cb(onNtpSync);
				configTzTime(currentTz, ntpServer);
				homeWifiState = HOME_WIFI_NTP;
				homeWifiStepMs = millis();
			} else if (millis() - homeWifiStepMs > HOME_WIFI_CONNECT_TIMEOUT_MS) {
				homeWifiFinish("Home WiFi not found.");
			}
			break;
		case HOME_WIFI_NTP:
			if (ntpSynced) {
				timeSynced = true; rtcClockValid = true; // the next row logged starts a session if none is open
				homeWifiFinish("Clock set by NTP.");
			} else if (millis() - homeWifiStepMs > HOME_WIFI_NTP_TIMEOUT_MS) {
				homeWifiFinish("NTP timed out.");
			}
			break;
		case HOME_WIFI_DONE:
			break;
	}
}


// --- BLE INTERFACE (phase 1) ---
// Lets a phone page (Web Bluetooth, e.g. the Bluefy browser on iPhone) talk
// to the logger directly, with no WiFi involved. Phase 1 adds this alongside
// the existing AP / OTA / home sync without changing them, and nothing here
// deletes data or moves the sync offset (that will need BLE pairing first).
//
// One custom service, four characteristics:
//   Status  (read)    compact JSON snapshot, refreshed every second
//   Control (write)   UTF-8 text commands:
//                       "time <unix seconds, UTC>"  set the clock (starts logging)
//                       "get <byte offset>"         stream /data.csv from that offset
//                       "stop"                      cancel a stream
//   Data    (notify)  file stream packets: [u32 offset][bytes...]. A packet
//                     with no bytes and offset == file size marks the end;
//                     offset 0xFFFFFFFF means the stream was aborted.
//   Live    (notify)  one pack snapshot per second, split across packets:
//                     [u8 frame#][u8 part][u8 part count] + a slice of
//                     [u16 packV in 0.1 V][i32 packI in mA][u16 n][n x u16 cell mV]
// All multi-byte values are little-endian. Text commands make it easy to
// poke at with a generic BLE app (e.g. nRF Connect) before the page exists.
//
// BLE callbacks run in the NimBLE host task, so they only flag events and
// queue commands; all file access and sending happens in loop() via
// bleLoop(), never concurrently with logging or the home sync.
static const char *BLE_DEVICE_NAME = "ZEVA CAN";
#define BLE_SERVICE_UUID "e7a10000-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_STATUS_UUID  "e7a10001-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_CONTROL_UUID "e7a10002-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_DATA_UUID    "e7a10003-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_LIVE_UUID    "e7a10004-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_COMMIT_UUID  "e7a10005-3c5b-4f8e-9d21-6b0f2a9c4d17"
#define BLE_OTA_UUID     "e7a10006-3c5b-4f8e-9d21-6b0f2a9c4d17"

// Commit writes need an encrypted, authenticated (passkey-paired) link: they
// can make the logger delete data. iOS shows its pairing prompt the first
// time the page writes to it; after that the phone stays bonded.
#ifndef SECRET_BLE_PASSKEY
#error "Add #define SECRET_BLE_PASSKEY <6 digits> to include/secrets.h (see secrets.h.example)"
#endif
static_assert(SECRET_BLE_PASSKEY >= 0 && SECRET_BLE_PASSKEY <= 999999 && SECRET_BLE_PASSKEY != 123456,
	"SECRET_BLE_PASSKEY must be 6 digits and not 123456 (NimBLE treats that as unset)");

// First byte of each queued command says which characteristic it came from
static const char BLE_SRC_CONTROL = 'c';
static const char BLE_SRC_COMMIT = 'k';

static const uint32_t BLE_STATUS_INTERVAL_MS = 1000;
static const uint32_t BLE_LIVE_INTERVAL_MS = 1000;
// Bounds the time each loop() spends on BLE, so CAN reception keeps up.
static const int BLE_MAX_PACKETS_PER_LOOP = 4;
// Leave some NimBLE buffers free for the stack's own traffic; when fewer
// are free the stream just waits for the next loop (natural flow control).
static const int BLE_MIN_FREE_MBUFS = 4;
// Largest value sent per notification: fits one link-layer packet with
// data length extension (251 - 4 L2CAP - 3 ATT).
static const uint16_t BLE_MAX_VALUE_LEN = 244;
static const uint32_t BLE_STREAM_ABORTED = 0xFFFFFFFF;
static const size_t BLE_COMMAND_MAX = 128; // "ota begin <size> <64 hex chars>" is ~82

static NimBLECharacteristic *bleStatusChr = nullptr;
static NimBLECharacteristic *bleDataChr = nullptr;
static NimBLECharacteristic *bleLiveChr = nullptr;
static QueueHandle_t bleCommandQueue = nullptr;
static bool bleReady = false;

// Written by the NimBLE task, read by loop()
static volatile bool bleConnected = false;
static volatile uint16_t bleConnHandle = 0;
static volatile uint16_t blePeerMtu = 23;
static volatile bool bleLiveSubscribed = false;
static volatile bool bleConnectEvent = false;
static uint32_t bleConnectedSinceMs = 0; // loop() only
static volatile bool bleDisconnectEvent = false;
static volatile int bleAuthEvent = 0; // 1 = paired/encrypted, -1 = pairing failed

// --- GATT layout version ---
// iOS caches a bonded device's services and characteristics and only
// rediscovers them when told the layout changed. NimBLE only says so for
// changes made while running, not for new firmware that boots with a
// different layout — so a phone paired with older firmware wouldn't see
// newly added characteristics until "Forget This Device".
//
// BUMP THIS whenever a service or characteristic is added, removed or
// changes properties. When the stored value differs, the logger sends a
// Service Changed indication the next time a bonded phone reconnects with
// encryption, then stores the new value.
// 2 = v7: Status, Control, Data, Live, Commit, OTA
// 3 = v9: OTA also accepts write-without-response
static const uint32_t BLE_GATT_LAYOUT_VERSION = 3;
static bool bleGattLayoutChanged = false;

class BleServerCallbacks : public NimBLEServerCallbacks {
	void onConnect(NimBLEServer *server, ble_gap_conn_desc *desc) override {
		bleConnHandle = desc->conn_handle;
		blePeerMtu = 23;
		bleLiveSubscribed = false;
		bleConnected = true;
		bleConnectEvent = true;
		// Ask for a fixed 15 ms connection interval — iOS's fastest, and allowed
		// by Apple's rules when min == max == 15 ms — plus the 2M radio PHY
		// where the phone supports it. Both are requests; iOS decides.
		server->updateConnParams(desc->conn_handle, 12, 12, 0, 400);
		ble_gap_set_prefered_le_phy(desc->conn_handle,
			BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_2M_MASK,
			BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_2M_MASK, 0);
	}
	void onDisconnect(NimBLEServer *server, ble_gap_conn_desc *desc) override {
		bleConnected = false;
		bleLiveSubscribed = false;
		bleDisconnectEvent = true;
		// NimBLEServer restarts advertising on disconnect by default
	}
	void onMTUChange(uint16_t mtu, ble_gap_conn_desc *desc) override {
		blePeerMtu = mtu;
	}
	void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
		bleAuthEvent = (desc->sec_state.encrypted && desc->sec_state.authenticated) ? 1 : -1;
	}
};

// Hands a written command to loop(), tagged with where it came from
static void bleQueueCommand(char source, NimBLECharacteristic *chr) {
	NimBLEAttValue value = chr->getValue();
	char cmd[BLE_COMMAND_MAX] = {0};
	cmd[0] = source;
	size_t n = value.length() < BLE_COMMAND_MAX - 2 ? value.length() : BLE_COMMAND_MAX - 2;
	memcpy(cmd + 1, value.data(), n);
	xQueueSend(bleCommandQueue, cmd, 0); // dropped if loop() is backed up
}

class BleControlCallbacks : public NimBLECharacteristicCallbacks {
	void onWrite(NimBLECharacteristic *chr, ble_gap_conn_desc *desc) override {
		bleQueueCommand(BLE_SRC_CONTROL, chr);
	}
};

// NimBLE itself refuses writes here unless the link is paired with the
// passkey (WRITE_ENC | WRITE_AUTHEN), so anything arriving is trusted.
class BleCommitCallbacks : public NimBLECharacteristicCallbacks {
	void onWrite(NimBLECharacteristic *chr, ble_gap_conn_desc *desc) override {
		bleQueueCommand(BLE_SRC_COMMIT, chr);
	}
};

class BleLiveCallbacks : public NimBLECharacteristicCallbacks {
	void onSubscribe(NimBLECharacteristic *chr, ble_gap_conn_desc *desc, uint16_t subValue) override {
		bleLiveSubscribed = (subValue & 0x0001) != 0;
	}
};

// --- Firmware update over BLE: state shared with the NimBLE task ---
// The phone writes [u32 offset][bytes] packets to the OTA characteristic —
// without response (fast) where it can, so several go out per connection
// interval. The callback only copies each one into a queue; loop() writes
// them to flash (see bleOtaLoop()). The phone sends a bounded window, then
// waits for a progress notification.
//
// Only the packet at exactly the next expected offset is ever accepted, so
// the image can't be assembled wrong. Anything else — a packet iOS dropped
// from a burst, a queue overflow during a flash erase, a duplicate — is just
// discarded, and the progress notification tells the phone where to resend
// from (go-back-N). The SHA-256 check at the end backs that up.
enum BleOtaState : uint8_t { OTA_IDLE = 0, OTA_RECEIVING = 1, OTA_VERIFYING = 2, OTA_DONE = 3, OTA_FAILED = 4 };
enum BleOtaError : uint8_t {
	OTA_ERR_NONE = 0, OTA_ERR_BEGIN = 1, OTA_ERR_SEQUENCE = 2, OTA_ERR_OVERFLOW = 3, OTA_ERR_WRITE = 4,
	OTA_ERR_SIZE = 5, OTA_ERR_HASH = 6, OTA_ERR_FINISH = 7, OTA_ERR_TIMEOUT = 8, OTA_ERR_DISCONNECTED = 9,
	OTA_ERR_UNCONFIRMED = 10,
};
struct BleOtaChunk {
	uint32_t offset;
	uint16_t len;
	uint8_t data[BLE_MAX_VALUE_LEN];
};
static const int BLE_OTA_QUEUE_DEPTH = 48;            // the page's window is 32 packets (~12 KB of RAM)
static const uint32_t BLE_OTA_IDLE_TIMEOUT_MS = 30000;
static QueueHandle_t bleOtaQueue = nullptr;
static volatile uint32_t bleOtaQueueDrops = 0;       // packets dropped because the queue was full
static volatile BleOtaState bleOtaState = OTA_IDLE;
static NimBLECharacteristic *bleOtaChr = nullptr;

// Writable only over a passkey-paired link, like Commit (NimBLE enforces it).
class BleOtaCallbacks : public NimBLECharacteristicCallbacks {
	void onWrite(NimBLECharacteristic *chr, ble_gap_conn_desc *desc) override {
		if (bleOtaState != OTA_RECEIVING) return;
		NimBLEAttValue value = chr->getValue();
		if (value.length() <= 4 || value.length() > 4 + BLE_MAX_VALUE_LEN) return; // malformed: ignore
		BleOtaChunk chunk;
		const uint8_t *p = value.data();
		chunk.offset = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
		chunk.len = value.length() - 4;
		memcpy(chunk.data, p + 4, chunk.len);
		// Full: drop it; the phone resends from the reported offset
		if (xQueueSend(bleOtaQueue, &chunk, 0) != pdTRUE) bleOtaQueueDrops++;
	}
};

static uint16_t bleMaxValueLen() {
	uint16_t mtuValue = blePeerMtu > 3 ? blePeerMtu - 3 : 20;
	return mtuValue < BLE_MAX_VALUE_LEN ? mtuValue : BLE_MAX_VALUE_LEN;
}

// Returns false if it couldn't be sent right now (no connection, or the
// stack is out of buffers) — the caller decides whether to retry.
static bool bleNotify(NimBLECharacteristic *chr, const uint8_t *buf, uint16_t len) {
	if (!bleConnected || !chr) return false;
	if (os_msys_num_free() < BLE_MIN_FREE_MBUFS) return false;
	struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, len);
	if (!om) return false;
	// Consumes om whether or not it succeeds
	return ble_gattc_notify_custom(bleConnHandle, chr->getHandle(), om) == 0;
}

static void putLE16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void putLE32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (v >> (8 * i)) & 0xFF; }

// --- Stream state (loop() only) ---
// A stream sends either a session file ("get") or the session list ("list",
// built as text in RAM) over the Data characteristic, with the same framing.
static struct {
	bool active;
	bool abortPending;   // tell the phone a stream it asked for was cut short
	File file;           // set for a session stream
	char sessionId[SESSION_ID_MAX];
	String text;         // set for a list stream
	bool fromText;
	size_t next;         // next offset to send
	size_t end;          // size when the stream started
	uint8_t buf[2048];   // read-ahead, so each packet isn't its own flash read
	size_t bufStart;
	size_t bufLen;
} bleXfer;

static void bleAbortTransfer() {
	if (!bleXfer.active) return;
	if (bleXfer.file) bleXfer.file.close();
	bleXfer.text = String();
	bleXfer.active = false;
	bleXfer.abortPending = bleConnected;
	DebugLog.printf("[BLE] Stream aborted at offset %u.\n", (unsigned)bleXfer.next);
}

// Called before a session file is deleted
static void bleAbortTransferIfSession(const char *id) {
	if (bleXfer.active && !bleXfer.fromText && strcmp(bleXfer.sessionId, id) == 0) bleAbortTransfer();
}

static void bleResetStream() {
	bleAbortTransfer();
	bleXfer.abortPending = false;
	bleXfer.next = 0;
	bleXfer.end = 0;
	bleXfer.bufStart = 0;
	bleXfer.bufLen = 0;
	bleXfer.fromText = false;
	bleXfer.sessionId[0] = '\0';
}

// "get <session id> <offset>": streams that session from `offset` to its
// size right now. Rows logged meanwhile aren't included; the phone can ask
// again from where the stream ended. Refused (aborted) if there's no such
// session, e.g. it was already synced and deleted.
static void bleStartSessionStream(const char *id, size_t offset) {
	bleResetStream();
	if (!fsMounted || !isValidSessionId(id) || !sessionExists(id)) {
		DebugLog.printf("[BLE] Stream refused: no session %s.\n", id);
		bleXfer.abortPending = true;
		return;
	}
	size_t size = sessionFileSize(id); // flushes the current session first
	char path[64];
	sessionCsvPath(id, path, sizeof(path));
	bleXfer.file = LittleFS.open(path, FILE_READ);
	if (!bleXfer.file) {
		DebugLog.printf("[BLE] Couldn't open %s for streaming.\n", path);
		bleXfer.abortPending = true;
		return;
	}
	strlcpy(bleXfer.sessionId, id, sizeof(bleXfer.sessionId));
	bleXfer.end = size;
	bleXfer.next = offset < size ? offset : size;
	bleXfer.file.seek(bleXfer.next);
	bleXfer.active = true;
	DebugLog.printf("[BLE] Streaming %s from %u to %u.\n", id, (unsigned)bleXfer.next, (unsigned)bleXfer.end);
}

// "list": streams one line per session, "<id>,<size>,<synced>,<1 if current>\n".
static void bleStartListStream() {
	bleResetStream();
	String text;
	if (fsMounted) {
		forEachSession([&](const char *id, size_t size, size_t synced) {
			text += id;
			text += ',';
			text += (unsigned)size;
			text += ',';
			text += (unsigned)synced;
			text += strcmp(id, currentSessionId) == 0 ? ",1\n" : ",0\n";
		});
	}
	bleXfer.text = text;
	bleXfer.fromText = true;
	bleXfer.end = bleXfer.text.length();
	bleXfer.active = true;
}

static void bleTransferStep() {
	uint8_t pkt[BLE_MAX_VALUE_LEN];

	if (bleXfer.abortPending) {
		putLE32(pkt, BLE_STREAM_ABORTED);
		if (bleNotify(bleDataChr, pkt, 4)) bleXfer.abortPending = false;
		return;
	}
	if (!bleXfer.active) return;

	const uint16_t maxPayload = bleMaxValueLen() - 4;
	for (int sent = 0; sent < BLE_MAX_PACKETS_PER_LOOP; ++sent) {
		if (bleXfer.next >= bleXfer.end) {
			putLE32(pkt, (uint32_t)bleXfer.end); // end marker
			if (!bleNotify(bleDataChr, pkt, 4)) return; // retry next loop
			if (bleXfer.file) bleXfer.file.close();
			bleXfer.text = String();
			bleXfer.active = false;
			if (!bleXfer.fromText) {
				DebugLog.printf("[BLE] Stream of %s complete (%u bytes).\n", bleXfer.sessionId, (unsigned)bleXfer.end);
			}
			return;
		}

		// Refill the read-ahead buffer when `next` has run past it
		if (bleXfer.next >= bleXfer.bufStart + bleXfer.bufLen) {
			size_t want = bleXfer.end - bleXfer.next;
			if (want > sizeof(bleXfer.buf)) want = sizeof(bleXfer.buf);
			size_t got;
			if (bleXfer.fromText) {
				memcpy(bleXfer.buf, bleXfer.text.c_str() + bleXfer.next, want);
				got = want;
			} else {
				got = bleXfer.file.read(bleXfer.buf, want);
			}
			if (got == 0) {
				DebugLog.println("[BLE] Data file read failed.");
				bleAbortTransfer();
				return;
			}
			bleXfer.bufStart = bleXfer.next;
			bleXfer.bufLen = got;
		}

		size_t inBuf = bleXfer.bufStart + bleXfer.bufLen - bleXfer.next;
		uint16_t n = inBuf < maxPayload ? (uint16_t)inBuf : maxPayload;
		putLE32(pkt, (uint32_t)bleXfer.next);
		memcpy(pkt + 4, bleXfer.buf + (bleXfer.next - bleXfer.bufStart), n);
		if (!bleNotify(bleDataChr, pkt, 4 + n)) return; // same offset again next loop
		bleXfer.next += n;
	}
}

static void bleSendLive() {
	static uint8_t frame[2 + 4 + 2 + 2 * MAX_TOTAL_CELL_COUNT];
	static uint8_t frameNo = 0;

	putLE16(frame, (uint16_t)packVoltage);
	putLE32(frame + 2, (uint32_t)(int32_t)packCurrent);
	size_t len = 8;
	uint16_t cellCount = 0;
	for (int m = 0; m < MAX_BMS_MODULES; ++m) {
		uint8_t used = getModuleCellCount(m);
		for (int c = 0; c < used && cellCount < MAX_TOTAL_CELL_COUNT; ++c) {
			putLE16(frame + len, bmsModules[m].volts[c]);
			len += 2;
			cellCount++;
		}
	}
	putLE16(frame + 6, cellCount);

	// Lossy by design: if any part can't go out, drop the frame — the next
	// one is only a second away.
	const uint16_t slice = bleMaxValueLen() - 3;
	uint8_t parts = (uint8_t)((len + slice - 1) / slice);
	uint8_t pkt[BLE_MAX_VALUE_LEN];
	for (uint8_t p = 0; p < parts; ++p) {
		size_t start = (size_t)p * slice;
		uint16_t n = (len - start) < slice ? (uint16_t)(len - start) : slice;
		pkt[0] = frameNo;
		pkt[1] = p;
		pkt[2] = parts;
		memcpy(pkt + 3, frame + start, n);
		if (!bleNotify(bleLiveChr, pkt, 3 + n)) break;
	}
	frameNo++;
}

// Session totals for Status, refreshed every few seconds (walking the
// directory and reading each offset every second would be wasteful)
static struct { uint32_t atMs; bool valid; unsigned count; size_t bytes; size_t synced; } sessionTotals;
// Set once storageMaintenance() has run after boot: nothing walks the
// session directory before then, so boot itself does minimal storage work.
static bool storageReady = false;

static void refreshSessionTotals(bool force) {
	if (!force && sessionTotals.valid && millis() - sessionTotals.atMs < 10000) return;
	unsigned count = 0;
	size_t bytes = 0, synced = 0;
	if (fsMounted && storageReady) {
		forEachSession([&](const char *id, size_t size, size_t done) {
			count++;
			bytes += size;
			synced += done < size ? done : size;
		});
	}
	sessionTotals.count = count;
	sessionTotals.bytes = bytes;
	sessionTotals.synced = synced;
	sessionTotals.atMs = millis();
	sessionTotals.valid = true;
}

static long sleepCountdownS(); // POWER: DEEP SLEEP, below
static void enterDeepSleep(const char *why);

static void bleUpdateStatus() {
	refreshSessionTotals(false);
	size_t fsFree = fsMounted ? LittleFS.totalBytes() - LittleFS.usedBytes() : 0;
	long canAgo = canSeenSinceBoot ? (long)((millis() - lastCanFrameMs) / 1000) : -1;

	// "sess" = session files on the logger; "file"/"synced" = their total
	// size and how much of that is confirmed on Drive. ("gen" stays 0 so a
	// page from before v11 just reports nothing to upload.) "canAgo" =
	// seconds since the last CAN frame (-1: none since boot); "sleepIn" =
	// seconds until deep sleep (-1: not counting down). "ah" = Ah remaining
	// in tenths (-1: unknown); "tLo"/"tHi" = lowest/highest module
	// temperature in Â°C (-999: none fitted or no pack data).
	long ahTenths = (haveEvmsAh && evmsStatus() != EVMS_UNKNOWN) ? (long)evmsAhRemaining : -1;
	int tLo = -999, tHi = -999;
	if (havePackData && millis() - lastPackDataMs <= PACK_DATA_STALE_MS) {
		uint8_t temps[MAX_BMS_MODULES * 2];
		int n = collectTemps(temps);
		for (int i = 0; i < n; ++i) {
			if (!temps[i]) continue;
			int t = (int)temps[i] - 40;
			if (tLo == -999 || t < tLo) tLo = t;
			if (tHi == -999 || t > tHi) tHi = t;
		}
	}
	char json[704];
	int len = snprintf(json, sizeof(json),
		"{\"fw\":\"%s\",\"ota\":\"%s\",\"time\":%s,\"now\":%ld,\"log\":%s,"
		"\"gen\":0,\"sess\":%u,\"file\":%u,\"synced\":%u,\"fsFree\":%u,\"heap\":%u,\"minHeap\":%u,"
		"\"up\":%lu,\"xfer\":%s,\"mtu\":%u,\"upd\":%u,\"evms\":%d,\"evmsErr\":%u,\"aux\":%u,"
		"\"safe\":%s,\"fs\":%s,\"canAgo\":%ld,\"sleepIn\":%ld,\"rescue\":%s,\"revertedFrom\":\"%s\",\"ah\":%ld,\"tLo\":%d,\"tHi\":%d,\"tz\":\"%s\"}",
		FW_VERSION, otaRunningStateName(), timeSynced ? "true" : "false",
		(long)time(nullptr), logFile ? "true" : "false",
		sessionTotals.count, (unsigned)sessionTotals.bytes, (unsigned)sessionTotals.synced, (unsigned)fsFree,
		(unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
		(unsigned long)(millis() / 1000), bleXfer.active ? "true" : "false",
		(unsigned)blePeerMtu, (unsigned)bleOtaState,
		evmsStatus() == EVMS_UNKNOWN ? -1 : (int)evmsStatus(), (unsigned)evmsError, (unsigned)evmsAuxVoltage,
		safeMode ? "true" : "false", fsMounted ? "true" : "false", canAgo, sleepCountdownS(),
		rescueWifiActive ? "true" : "false", revertedFrom.c_str(), ahTenths, tLo, tHi, currentTz);
	if (len > 0 && len < (int)sizeof(json)) {
		bleStatusChr->setValue((uint8_t *)json, (size_t)len);
	}
}

// "ack <session id> <offset>": the phone has stored everything before
// <offset> of that session on Drive. Moves its sync offset forward (never
// back); a finished session is deleted once all of it is confirmed, while
// the current one just records progress and keeps growing.
static void bleHandleAck(const char *id, size_t offset) {
	if (!fsMounted || !isValidSessionId(id) || !sessionExists(id)) {
		DebugLog.printf("[BLE] Confirm ignored: no session %s.\n", id);
		return;
	}
	size_t size = sessionFileSize(id);
	if (offset > size) {
		DebugLog.printf("[BLE] Confirm ignored: offset %u is past the end of %s (%u).\n", (unsigned)offset, id, (unsigned)size);
		return;
	}
	if (offset <= readSessionOffset(id)) return; // already recorded
	bool isCurrent = strcmp(id, currentSessionId) == 0;
	if (offset == size && !isCurrent) {
		removeSession(id);
		DebugLog.printf("[BLE] All of %s (%u bytes) is on Drive; deleted.\n", id, (unsigned)size);
	} else {
		writeSessionOffset(id, offset);
		DebugLog.printf("[BLE] %u of %u bytes of %s are on Drive.\n", (unsigned)offset, (unsigned)size, id);
	}
	refreshSessionTotals(true);
}

// --- Firmware update over BLE (loop() side) ---
// Flow: Commit "ota begin <size> <sha256 hex>" -> OTA packets -> Commit
// "ota end". The image goes through the same Arduino Update path as the WiFi
// upload, so it's validated by ESP-IDF and boots pending-verify under the
// rollback safety net. The SHA-256 additionally proves the phone's file
// arrived intact before anything is activated.
static struct {
	BleOtaError error;
	size_t size;
	size_t received;
	size_t lastSeenEnd;   // end offset of the last packet looked at, accepted or not
	uint32_t discarded;   // packets dropped as out of sequence (for the log)
	uint8_t expectedHash[32];
	mbedtls_sha256_context sha;
	bool shaActive;
	uint32_t lastDataMs;
	uint32_t restartAtMs;
	uint32_t lastNotifyMs;
	bool notifyPending;
} bleOta;

static bool bleOtaBusy() {
	return bleOtaState == OTA_RECEIVING || bleOtaState == OTA_VERIFYING || bleOtaState == OTA_DONE;
}

static void bleOtaReleaseHash() {
	if (bleOta.shaActive) {
		mbedtls_sha256_free(&bleOta.sha);
		bleOta.shaActive = false;
	}
}

static void bleOtaFail(BleOtaError error, const char *why) {
	if (Update.isRunning()) Update.abort();
	bleOtaReleaseHash();
	bleOtaState = OTA_FAILED;
	bleOta.error = error;
	bleOta.notifyPending = true;
	DebugLog.printf("[BLE OTA] Failed (%d): %s\n", (int)error, why);
}

// Progress notification: [u32 bytes received][u8 state][u8 error]
// [u32 end of the last packet looked at]. When that last field has reached
// the end of the phone's window but "received" hasn't, a packet went missing
// and the phone resends from "received".
static void bleOtaNotify() {
	uint8_t pkt[10];
	putLE32(pkt, (uint32_t)bleOta.received);
	pkt[4] = (uint8_t)bleOtaState;
	pkt[5] = (uint8_t)bleOta.error;
	putLE32(pkt + 6, (uint32_t)bleOta.lastSeenEnd);
	if (bleNotify(bleOtaChr, pkt, sizeof(pkt))) {
		bleOta.notifyPending = false;
		bleOta.lastNotifyMs = millis();
	}
}

static bool parseHexHash(const char *hex, uint8_t out[32]) {
	if (strlen(hex) != 64) return false;
	for (int i = 0; i < 32; ++i) {
		char byteStr[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
		char *end = nullptr;
		long v = strtol(byteStr, &end, 16);
		if (*end != 0) return false;
		out[i] = (uint8_t)v;
	}
	return true;
}

static void bleOtaBegin(size_t size, const char *hashHex) {
	if (Update.isRunning()) Update.abort();
	bleOtaReleaseHash();
	bleOta.error = OTA_ERR_NONE;
	bleOta.size = size;
	bleOta.received = 0;
	bleOta.lastSeenEnd = 0;
	bleOta.discarded = 0;
	bleOta.restartAtMs = 0;

	// Writing the other slot would destroy the only image to roll back to
	if (otaPendingVerify) {
		bleOtaFail(OTA_ERR_UNCONFIRMED, "the running firmware isn't confirmed yet");
		return;
	}
	if (!parseHexHash(hashHex, bleOta.expectedHash)) {
		bleOtaFail(OTA_ERR_BEGIN, "bad SHA-256");
		return;
	}
	const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
	if (!next || size == 0 || size > next->size) {
		bleOtaFail(OTA_ERR_SIZE, "image size doesn't fit the update slot");
		return;
	}

	bleAbortTransfer();
	bleXfer.abortPending = false;
	xQueueReset(bleOtaQueue);
	bleOtaQueueDrops = 0;
	forgetGoodOtherSlot(); // that slot is about to be overwritten
	if (!Update.begin(size)) {
		bleOtaFail(OTA_ERR_BEGIN, Update.errorString());
		return;
	}
	mbedtls_sha256_init(&bleOta.sha);
	mbedtls_sha256_starts_ret(&bleOta.sha, 0);
	bleOta.shaActive = true;
	bleOta.lastDataMs = millis();
	bleOtaState = OTA_RECEIVING;
	bleOta.notifyPending = true;
	DebugLog.printf("[BLE OTA] Receiving %u-byte firmware into %s.\n", (unsigned)size, next->label);
}

static void bleOtaEnd() {
	if (bleOtaState != OTA_RECEIVING) {
		DebugLog.println("[BLE OTA] \"ota end\" ignored: no update in progress.");
		return;
	}
	if (bleOta.received != bleOta.size) {
		bleOtaFail(OTA_ERR_SIZE, "ended before the whole image arrived");
		return;
	}
	bleOtaState = OTA_VERIFYING;
	uint8_t hash[32];
	mbedtls_sha256_finish_ret(&bleOta.sha, hash);
	bleOtaReleaseHash();
	if (memcmp(hash, bleOta.expectedHash, sizeof(hash)) != 0) {
		bleOtaFail(OTA_ERR_HASH, "SHA-256 mismatch: the image was corrupted in transfer");
		return;
	}
	if (!Update.end()) { // ESP-IDF validates the image and switches the boot slot
		bleOtaFail(OTA_ERR_FINISH, Update.errorString());
		return;
	}
	bleOtaState = OTA_DONE;
	clearRevertedFrom(); // a new install supersedes any earlier revert notice
	bleOta.notifyPending = true;
	bleOta.restartAtMs = millis() + 1500; // time for the phone to hear "done"
	DebugLog.printf("[BLE OTA] Firmware verified and installed (%u packets resent, %u dropped on a full queue); restarting.\n",
		(unsigned)bleOta.discarded, (unsigned)bleOtaQueueDrops);
}

static void bleOtaAbort(const char *why) {
	if (bleOtaState == OTA_RECEIVING || bleOtaState == OTA_VERIFYING) {
		if (Update.isRunning()) Update.abort();
		bleOtaReleaseHash();
		DebugLog.printf("[BLE OTA] Cancelled: %s\n", why);
	}
	bleOtaState = OTA_IDLE;
	bleOta.error = OTA_ERR_NONE;
	bleOta.notifyPending = true;
}

// Writes queued packets to flash, a bounded number per loop() so CAN
// reception keeps going, and reports progress.
static void bleOtaLoop() {
	if (bleOtaState == OTA_RECEIVING) {
		BleOtaChunk chunk;
		for (int i = 0; i < 8 && xQueueReceive(bleOtaQueue, &chunk, 0) == pdTRUE; ++i) {
			bleOta.lastSeenEnd = chunk.offset + chunk.len;
			bleOta.notifyPending = true;
			if (chunk.offset != bleOta.received || bleOta.received + chunk.len > bleOta.size) {
				bleOta.discarded++; // not the next expected bytes: the phone will resend
				continue;
			}
			if (Update.write(chunk.data, chunk.len) != chunk.len) {
				bleOtaFail(OTA_ERR_WRITE, Update.errorString());
				break;
			}
			mbedtls_sha256_update_ret(&bleOta.sha, chunk.data, chunk.len);
			bleOta.received += chunk.len;
			bleOta.lastDataMs = millis();
		}
		if (bleOtaState == OTA_RECEIVING && millis() - bleOta.lastDataMs > BLE_OTA_IDLE_TIMEOUT_MS) {
			bleOtaFail(OTA_ERR_TIMEOUT, "no data for 30 s");
		}
	}

	// Report once the queue has drained (the phone is waiting on that) — at
	// most every 30 ms so notifications don't crowd out the phone's writes —
	// or every 250 ms during a long burst
	if (bleOta.notifyPending && bleConnected) {
		uint32_t sinceLast = millis() - bleOta.lastNotifyMs;
		bool drained = uxQueueMessagesWaiting(bleOtaQueue) == 0;
		if ((drained && sinceLast >= 30) || sinceLast >= 250 || bleOtaState != OTA_RECEIVING) {
			bleOtaNotify();
		}
	}

	if (bleOtaState == OTA_DONE && bleOta.restartAtMs && (int32_t)(millis() - bleOta.restartAtMs) >= 0) {
		ESP.restart();
	}
}

static void bleHandleCommand(char source, const char *cmd) {
	if (source == BLE_SRC_COMMIT) {
		unsigned long offset = 0, size = 0;
		char hashHex[65] = {0};
		char id[SESSION_ID_MAX] = {0};
		if (strcmp(cmd, "pair") == 0) {
			// The page writes this before uploading (to get pairing out of the
			// way) and on connect when new firmware is pending: a working
			// paired link confirms the new image, like a dashboard visit.
			otaNoteClientSeen();
			DebugLog.println("[BLE] Paired link confirmed.");
		} else if (sscanf(cmd, "ack %39s %lu", id, &offset) == 2) {
			bleHandleAck(id, (size_t)offset);
		} else if (sscanf(cmd, "ota begin %lu %64s", &size, hashHex) == 2) {
			bleOtaBegin((size_t)size, hashHex);
		} else if (strcmp(cmd, "ota end") == 0) {
			bleOtaEnd();
		} else if (strcmp(cmd, "ota abort") == 0) {
			bleOtaAbort("cancelled from the phone");
		} else if (strcmp(cmd, "rescue wifi") == 0) {
			// Fallback if Bluetooth firmware updates ever fail: start the
			// access point and WiFi update page until the next restart
			startRescueWifi("requested from the phone");
		} else if (strcmp(cmd, "sleep") == 0) {
			// For testing (e.g. measuring sleep power on the bench): sleep now.
			// It wakes on CAN activity, or power-cycle it. Refused while new
			// firmware is unconfirmed: waking would roll the update back.
			if (otaPendingVerify) {
				DebugLog.println("[Power] Sleep refused: new firmware isn't confirmed yet.");
			} else {
				enterDeepSleep("requested from the phone");
			}
		} else if (strcmp(cmd, "erase storage") == 0) {
			// Way out of safe mode (or a damaged filesystem) without a cable:
			// reformat the storage partition — every stored session is lost —
			// and restart. Formatting the whole partition can take minutes.
			DebugLog.println("[BLE] Erasing all stored data on request, then restarting.");
			bleAbortTransfer();
			if (logFile) logFile.close();
			currentSessionId[0] = '\0';
			if (fsMounted) LittleFS.end();
			fsMounted = false;
			allowSlowStorageWork(true);
			bool ok = LittleFS.format();
			Serial.printf("[BLE] Storage erase %s.\n", ok ? "done" : "FAILED");
			delay(300);
			ESP.restart(); // a software reset: doesn't count towards safe mode
		} else {
			DebugLog.printf("[BLE] Unknown commit command: %s\n", cmd);
		}
		return;
	}

	if (strncmp(cmd, "time ", 5) == 0) {
		long long epoch = atoll(cmd + 5);
		if (epoch < 1700000000LL) { // before Nov 2023: not a real clock
			DebugLog.printf("[BLE] Ignored implausible time: %s\n", cmd + 5);
			return;
		}
		struct timeval tv = { (time_t)epoch, 0 };
		settimeofday(&tv, nullptr);
		timeSynced = true; rtcClockValid = true; // the next row logged starts a session if none is open
		DebugLog.printf("[BLE] Clock set from phone (%lld).\n", epoch);
	} else if (strncmp(cmd, "tz ", 3) == 0) {
		setTimezoneFromPhone(cmd + 3);
	} else if (strcmp(cmd, "list") == 0) {
		bleStartListStream();
	} else if (strncmp(cmd, "get ", 4) == 0) {
		// "get <session id> <offset>"
		char id[SESSION_ID_MAX] = {0};
		unsigned long offset = 0;
		if (sscanf(cmd + 4, "%39s %lu", id, &offset) >= 1) {
			bleStartSessionStream(id, (size_t)offset);
		} else {
			bleResetStream();
			bleXfer.abortPending = true;
		}
	} else if (strcmp(cmd, "stop") == 0) {
		bleAbortTransfer();
		bleXfer.abortPending = false; // the phone asked; no need to tell it
	} else {
		DebugLog.printf("[BLE] Unknown command: %s\n", cmd);
	}
}

// Call at the end of setup(), after the access point is up. A failure here
// only loses BLE; the AP, dashboard and OTA carry on regardless.
static void bleBegin() {
	{
		Preferences prefs;
		if (prefs.begin("ble", true)) { // read-only; fails (harmlessly) if never written
			bleGattLayoutChanged = prefs.getUInt("gattLayout", 0) != BLE_GATT_LAYOUT_VERSION;
			prefs.end();
		} else {
			bleGattLayoutChanged = true;
		}
	}

	bleCommandQueue = xQueueCreate(4, BLE_COMMAND_MAX);
	bleOtaQueue = xQueueCreate(BLE_OTA_QUEUE_DEPTH, sizeof(BleOtaChunk));
	if (!bleCommandQueue || !bleOtaQueue) {
		DebugLog.println("[BLE] Couldn't create queues; BLE disabled.");
		return;
	}

	NimBLEDevice::init(BLE_DEVICE_NAME);
	NimBLEDevice::setMTU(BLE_MAX_VALUE_LEN + 3);
	// Passkey pairing: the logger has no screen, so it "displays" a fixed
	// passkey that the phone's user types in. Bonded, so it's asked once.
	NimBLEDevice::setSecurityAuth(true, true, true); // bonding, MITM protection, LE Secure Connections
	NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
	NimBLEDevice::setSecurityPasskey(SECRET_BLE_PASSKEY);

	NimBLEServer *server = NimBLEDevice::createServer();
	server->setCallbacks(new BleServerCallbacks());

	NimBLEService *service = server->createService(BLE_SERVICE_UUID);
	bleStatusChr = service->createCharacteristic(BLE_STATUS_UUID, NIMBLE_PROPERTY::READ);
	NimBLECharacteristic *control = service->createCharacteristic(BLE_CONTROL_UUID,
		NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
	control->setCallbacks(new BleControlCallbacks());
	bleDataChr = service->createCharacteristic(BLE_DATA_UUID, NIMBLE_PROPERTY::NOTIFY);
	bleLiveChr = service->createCharacteristic(BLE_LIVE_UUID, NIMBLE_PROPERTY::NOTIFY);
	bleLiveChr->setCallbacks(new BleLiveCallbacks());
	NimBLECharacteristic *commit = service->createCharacteristic(BLE_COMMIT_UUID,
		NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN);
	commit->setCallbacks(new BleCommitCallbacks());
	bleOtaChr = service->createCharacteristic(BLE_OTA_UUID,
		NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN
		| NIMBLE_PROPERTY::NOTIFY);
	bleOtaChr->setCallbacks(new BleOtaCallbacks());
	service->start();

	NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
	adv->addServiceUUID(BLE_SERVICE_UUID);
	adv->setScanResponse(true); // device name goes in the scan response
	bool advertising = adv->start();

	bleReady = true;
	bleUpdateStatus();
	DebugLog.printf("[BLE] \"%s\" %s. Free heap now %u (largest block %u).\n",
		BLE_DEVICE_NAME, advertising ? "advertising" : "failed to start advertising",
		(unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

// Call every loop().
static void bleLoop() {
	if (!bleReady) return;

	if (bleConnectEvent) {
		bleConnectEvent = false;
		DebugLog.println("[BLE] Phone connected.");
		bleConnectedSinceMs = millis();
	}
	if (bleDisconnectEvent) {
		bleDisconnectEvent = false;
		bleAbortTransfer();
		bleXfer.abortPending = false; // nobody to tell
		if (bleOtaState == OTA_RECEIVING) {
			bleOtaFail(OTA_ERR_DISCONNECTED, "phone disconnected mid-update");
		}
		DebugLog.println("[BLE] Phone disconnected.");
	}
	if (bleAuthEvent != 0) {
		DebugLog.println(bleAuthEvent > 0 ? "[BLE] Phone paired (encrypted link)." : "[BLE] Pairing failed.");
		if (bleAuthEvent > 0 && bleGattLayoutChanged) {
			// Bonded phone back on an encrypted link: tell it to rediscover.
			// NimBLE delivers the indication if the phone subscribed to
			// Service Changed (iOS does for bonded devices).
			ble_svc_gatt_changed(0x0001, 0xFFFF);
			Preferences prefs;
			if (prefs.begin("ble", false)) {
				prefs.putUInt("gattLayout", BLE_GATT_LAYOUT_VERSION);
				prefs.end();
			}
			bleGattLayoutChanged = false;
			DebugLog.println("[BLE] Told the phone the service layout changed.");
		}
		bleAuthEvent = 0;
	}

	char cmd[BLE_COMMAND_MAX];
	while (xQueueReceive(bleCommandQueue, cmd, 0) == pdTRUE) {
		bleHandleCommand(cmd[0], cmd + 1);
	}

	bleOtaLoop();

	static uint32_t lastStatusMs = 0;
	if (millis() - lastStatusMs >= BLE_STATUS_INTERVAL_MS) {
		lastStatusMs = millis();
		bleUpdateStatus();
	}

	if (!bleConnected) return;
	if (bleOtaBusy()) return; // keep the link free for the update

	bleTransferStep();

	static uint32_t lastLiveMs = 0;
	if (bleLiveSubscribed && millis() - lastLiveMs >= BLE_LIVE_INTERVAL_MS) {
		lastLiveMs = millis();
		bleSendLive();
	}
}

// --- POWER: DEEP SLEEP (for an always-on 12V supply) ---
// On constant 12V the logger sleeps while the bike is off, so it doesn't
// drain the battery, and its clock keeps running between rides and charges.
//
// It goes to sleep once CAN traffic has been seen and then stays silent for
// SLEEP_AFTER_CAN_QUIET_MS (the bike is off, or a charge finished and the
// EVMS went to sleep) — but not while new firmware is unconfirmed (waking is
// a reset, which would roll it back), during a firmware update or a file
// stream, in the first minute after starting, before the home WiFi check
// has finished, or while the phone is connected (for up to
// SLEEP_PHONE_GRACE_MS, so a sync after parking can finish).
//
// It wakes on CAN activity: the transceiver's RXD output (IO14, an RTC pin)
// idles high (recessive) and goes low with the first dominant bit of any
// frame — that needs the transceiver to stay powered while the ESP32
// sleeps, which it is when the board itself is on constant 12V. CAN TXD
// (IO12) is held high (recessive) through sleep so the logger can't disturb
// the bus. With no CAN traffic since starting (e.g. on the bench) it never
// sleeps; the Commit command "sleep" forces it, for testing.
static const uint32_t SLEEP_AFTER_CAN_QUIET_MS = 120000;
static const uint32_t SLEEP_PHONE_GRACE_MS = 600000;

// Seconds until sleep, or -1 if something is keeping it awake
static long sleepCountdownS() {
	if (!canSeenSinceBoot || otaPendingVerify || bleOtaBusy() || bleXfer.active || rescueWifiActive) return -1;
	if (!bootMarkedComplete || homeWifiState != HOME_WIFI_DONE) return -1;
	uint32_t quietMs = millis() - lastCanFrameMs;
	long waitMs = (long)SLEEP_AFTER_CAN_QUIET_MS - (long)quietMs;
	if (bleConnected) {
		long phoneMs = (long)SLEEP_PHONE_GRACE_MS - (long)(millis() - bleConnectedSinceMs);
		if (phoneMs > waitMs) waitMs = phoneMs;
	}
	return waitMs > 0 ? (waitMs + 999) / 1000 : 0;
}

static void enterDeepSleep(const char *why) {
	DebugLog.printf("[Power] Going to deep sleep (%s); wakes on CAN activity.\n", why);
	closeCurrentSession();           // flushes it; the next wake starts a new session
	if (debugFile) debugFile.close();
	if (fsMounted) LittleFS.end();
	twai_stop();
	twai_driver_uninstall();
	WiFi.mode(WIFI_OFF);

	// Hold CAN TXD recessive (high) so the transceiver can't drive the bus
	rtc_gpio_init(CAN_TX_PIN);
	rtc_gpio_set_direction(CAN_TX_PIN, RTC_GPIO_MODE_OUTPUT_ONLY);
	rtc_gpio_set_level(CAN_TX_PIN, 1);
	rtc_gpio_hold_en(CAN_TX_PIN);
	// Wake when CAN RXD goes low (a frame on the bus); pulled up so it can't
	// float low if the transceiver were ever unpowered
	rtc_gpio_init(CAN_RX_PIN);
	rtc_gpio_set_direction(CAN_RX_PIN, RTC_GPIO_MODE_INPUT_ONLY);
	rtc_gpio_pullup_en(CAN_RX_PIN);
	rtc_gpio_pulldown_dis(CAN_RX_PIN);
	esp_sleep_enable_ext0_wakeup(CAN_RX_PIN, 0);

	Serial.flush();
	esp_deep_sleep_start();          // doesn't return: waking runs setup() again
}

// Call every loop()
static void sleepLoop() {
	if (sleepCountdownS() == 0) enterDeepSleep("no CAN traffic for 2 minutes");
}

// Call early in setup(): undo the sleep-time pin setup, and carry the clock over
static void wakeFromSleep() {
	esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
	if (cause == ESP_SLEEP_WAKEUP_UNDEFINED) {
		rtcClockValid = false;       // power-on or reset: the RTC's time isn't real
		return;
	}
	rtc_gpio_hold_dis(CAN_TX_PIN);
	rtc_gpio_deinit(CAN_TX_PIN);
	rtc_gpio_deinit(CAN_RX_PIN);
	if (rtcClockValid) timeSynced = true;
	Serial.printf("[Power] Woke from deep sleep (cause %d); clock %s.\n", (int)cause,
		rtcClockValid ? "kept" : "not set");
}

void setup() {
	Serial.begin(115200);
	bootGuardBegin(); // the watchdog covers everything from here on
	wakeFromSleep();  // releases the CAN pins held during sleep; keeps the clock
	revertedFrom = revertedFromVersion();
	if (revertedFrom.length()) {
		Serial.printf("[Boot] Running the previous firmware: v%s kept failing to start and was reverted.\n", revertedFrom.c_str());
	}
	delay(100);
	otaSafetyBegin(); // before anything that could hang, so the rollback deadline covers it

	// Local time rules apply however the clock ends up being set (NTP or phone)
	loadTimezone();

	// Mount flash storage and the debug log first, before any WiFi activity,
	// so the boot/connectivity sequence below gets captured to /log.txt even
	// with no serial monitor attached. formatOnFail=true: a fresh (or erased)
	// partition is blank and needs formatting, which can take a minute or
	// more — hence the longer watchdog allowance. Nothing else touches
	// storage during boot: cleanup runs shortly after (storageMaintenance()).
	// In safe mode storage isn't touched at all (see BOOT WATCHDOG AND SAFE MODE).
	if (safeMode) {
		DebugLog.println("SAFE MODE: the last few startups failed, so storage is skipped and logging is off. Install a fix, or erase stored data from the page.");
	} else {
		allowSlowStorageWork(true);
		if (!LittleFS.begin(true)) {
			Serial.println("Flash filesystem mount failed. Check the partition table includes a 'spiffs' data partition.");
		} else {
			fsMounted = true;
			Serial.printf("Flash filesystem mounted (%u of %u bytes used).\n", (unsigned)LittleFS.usedBytes(), (unsigned)LittleFS.totalBytes());
			if (!openDebugLogFile()) {
				if (DEBUG_LOG_ENABLED) {
					Serial.println("Failed to open debug log file; continuing with Serial only.");
				} else {
					Serial.println("Debugging turned off.");
				}
			}
		}
		allowSlowStorageWork(false);
	}

	// CAN and Bluetooth first, so logging and the phone page are ready about
	// a second after power-on.
	DebugLog.println("ZEVA ESP32 CAN cell voltage logger");
	memset(bmsModules, 0, sizeof(bmsModules));
	if (!setupCAN()) {
		DebugLog.println("CAN initialization failed. Check CAN wiring and transceiver.");
	}
	feedWatchdog();
	bleBegin();
	feedWatchdog();

	// Then WiFi: look for home WiFi in the background to set the clock, then
	// switch WiFi off. In safe mode, rescue WiFi starts instead.
	// See HOME WIFI CLOCK CHECK and RESCUE WIFI.
	homeWifiBegin();
	feedWatchdog();

	// Normal operation is Bluetooth-only: no web server (see RESCUE WIFI)
	DebugLog.println("Ready. Waiting for CAN data; rows are logged once the clock is set (home WiFi or the phone).");
	feedWatchdog();

	Serial.printf("[Heap] End of setup — free: %u, largest block: %u\n",
		(unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

// Storage housekeeping, run once STORAGE_MAINTENANCE_DELAY_MS after boot
// rather than during it: the radios are already up by then, and the
// watchdog still covers it (a hang here resets the chip and counts towards
// safe mode). Deletes old pre-v11 files and fully synced sessions.
static const uint32_t STORAGE_MAINTENANCE_DELAY_MS = 10000;

static void storageMaintenance() {
	static bool done = false;
	if (done || !fsMounted || millis() < STORAGE_MAINTENANCE_DELAY_MS) return;
	done = true;
	removeLegacyDataFiles();
	feedWatchdog();
	cleanUpSessions();
	feedWatchdog();
	storageReady = true;
	refreshSessionTotals(true);
	DebugLog.printf("[Sessions] Storage ready: %u session(s), %u bytes.\n", sessionTotals.count, (unsigned)sessionTotals.bytes);
}


void processBmsMessage(uint32_t packetId, const uint8_t data[8], size_t length) {
	if (packetId >= BMS_BASE_ID) {
		uint32_t index = packetId - BMS_BASE_ID;
		uint8_t moduleId = index / 10;
		uint8_t packetType = index % 10;

		if (moduleId >= MAX_BMS_MODULES) {
			return;
		}

		BmsModuleState &state = bmsModules[moduleId];
		if (packetType >= 1 && packetType <= 4) {
			if (firstBmsPacketMs == 0) firstBmsPacketMs = millis();
			moduleLastSeenMs[moduleId] = millis();
		}

		switch (packetType) {
		case 1:
			for (int i = 0; i < 4 && i * 2 + 1 < length; ++i) {
				state.volts[i] = (uint16_t(data[i * 2]) << 8) | data[i * 2 + 1];
			}
			state.seen[0] = true;
			break;
		case 2:
			for (int i = 0; i < 4 && i * 2 + 1 < length; ++i) {
				state.volts[4 + i] = (uint16_t(data[i * 2]) << 8) | data[i * 2 + 1];
			}
			state.seen[1] = true;
			break;
		case 3:
			for (int i = 0; i < 4 && i * 2 + 1 < length; ++i) {
				state.volts[8 + i] = (uint16_t(data[i * 2]) << 8) | data[i * 2 + 1];
			}
			state.seen[2] = true;
			break;
		case 4:
			if (length >= 2) {
				state.temps[0] = data[0];
				state.temps[1] = data[1];
			}
			state.seen[3] = true;
			break;
		default:
			return;
	}

	if (state.seen[0] && state.seen[1] && state.seen[2] && state.seen[3]) {
		moduleReady[moduleId] = true;
		if (packSnapshotComplete()) {
			// A complete snapshot: logScheduler() decides whether it's a row
			havePackData = true;
			lastPackDataMs = millis();
			clearReadyModules();
		}
	}
	return;
	}

	// Handle EVMS/core messages (IDs below BMS_BASE_ID)
	switch (packetId) {
		case CORE_BROADCAST_STATUS:
			// Byte 0: error code (top 5 bits) + status (low 3 bits)
			if (length >= 1) {
				evmsStatusRaw = data[0] & 0x07;
				evmsError = data[0] >> 3;
				evmsStatusMs = millis();
			}
			// Bytes 1..2: Ah remaining, 0.1 Ah (big-endian) — state of charge
			if (length >= 3) {
				evmsAhRemaining = (uint16_t(data[1]) << 8) | data[2];
				haveEvmsAh = true;
			}
			// Pack voltage is stored in bytes 3..4 (big-endian) per ZEVA EVMS
			if (length >= 5) {
				packVoltage = (int(data[3]) << 8) | data[4];
			}
			if (length >= 6) {
				evmsAuxVoltage = data[5];
			}
			break;
		case CORE_SEND_CELL_NUMS:
			if (length >= 8) {
				for (int i = 0; i < 8; ++i) {
					uint8_t byte = data[i];
					bmsCellCounts[i*2] = byte & 0x0F;
					bmsCellCounts[i*2 + 1] = byte >> 4;
				}
				haveBmsCellCounts = true;
			}
			break;
		case CAN_CURRENT_SENSOR_ID:
			// 24-bit value with offset; replicate ZEVA behavior: value - 8388608
			if (length >= 3) {
				unsigned long raw = ((unsigned long)data[0] << 16) | ((unsigned long)data[1] << 8) | (unsigned long)data[2];
				packCurrent = (long)raw - 8388608L;
			}
			break;
		default:
			// Other messages not handled here
			break;
	}
}

// (Before v11 a home-WiFi sync lived here: once the bike sat idle within
// range of home WiFi, the logger uploaded its data file to Drive itself,
// blocking CAN reception while it did. The phone page's Sync to Drive over
// Bluetooth replaces it.)

void loop() {
	bootGuardLoop(); // feeds the watchdog; clears the failed-boot count once this boot has run a minute
	homeWifiLoop();
	storageMaintenance();

	// 1. Continuous high-speed CAN packet processing
	twai_message_t message;
	if (twai_receive(&message, 0) == ESP_OK) {
		canSeenSinceBoot = true;
		lastCanFrameMs = millis();
		if (message.extd) {
			processBmsMessage(message.identifier, message.data, message.data_length_code);
		}
	}
	logScheduler();

	// 2. Rescue WiFi (only when up), the OTA rollback safety net, and the
	// Bluetooth interface
	rescueWifiLoop();
	otaSafetyLoop();
	bleLoop();
	sleepLoop();
}
