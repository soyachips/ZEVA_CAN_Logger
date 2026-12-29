#include <Arduino.h>
#include <LittleFS.h>
#include <driver/twai.h>
#include <time.h>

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

#include "secrets.h"
#include "chartjs_gz.h"

// --- FIRMWARE VERSION ---
// Bump on every OTA so the dashboard shows which image is actually running.
// The build timestamp distinguishes rebuilds even if the version isn't bumped.
static const char *FW_VERSION = "10";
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
static const char *TIMEZONE = "AEST-10AEDT,M10.1.0,M4.1.0/3";
static const int NTP_SYNC_MAX_ATTEMPTS = 3;
static const uint32_t NTP_SYNC_TIMEOUT_MS = 4000; // 1000ms was too short for a real DNS lookup + UDP round trip
// WiFi is busiest right after association (DHCP, ARP) in its own background
// task, independent of our sequential code — a brief pause lets DHCP finish
// before NTP and other network traffic starts.
static const uint32_t WIFI_SETTLE_DELAY_MS = 500;

// --- PROXIMITY ENGINE TRACKING VARIABLES ---
static uint32_t zeroCurrentStartTime = 0;
static bool trackingZeroCurrent = false;
static bool hasScannedThisIdleSession = false;

const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <title>ZEVA BMS Cell Monitor</title>
    <!-- Served by the logger itself: the access point has no internet -->
    <script src="/chart.js"></script>
    <style>
        body { font-family: Arial, sans-serif; background: #121212; color: #e0e0e0; padding: 10px; margin: 0; text-align: center; }
        h1 { color: #cccccc; font-size: 22px; margin: 10px 0 5px 0; }
        .summary-container { display: flex; justify-content: center; gap: 15px; margin-bottom: 10px; }
        .card { background: #1e1e1e; padding: 10px; border-radius: 8px; width: 130px; border: 1px solid #333; }
        .reading { font-size: 18px; font-weight: bold; }
        .v-text { color: #2e8df3; }
        .i-text { color: #efe52c; }
        .chart-box { max-width: 750px; margin: 10px auto; background: #1e1e1e; padding: 10px; border-radius: 10px; border: 1px solid #333; }
        .chart-title { font-size: 15px; margin-bottom: 8px; color: #909090; font-weight: bold; text-align: left; }
        .cell-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(75px, 1fr)); gap: 6px; max-width: 750px; margin: 15px auto; padding: 5px; }
        .cell-badge { background: #1e1e1e; border: 1px solid #333; border-radius: 4px; padding: 4px; font-size: 11px; text-align: center; font-weight: bold; }
        .color-dot { display: inline-block; width: 8px; height: 8px; border-radius: 5px; margin-right: 4px; }
        .cell-v { color: #ffffff; display: block; font-size: 13px; margin-top: 2px; }
        .btn { display: inline-block; background: #333; color: #fff; padding: 8px 16px; text-decoration: none; border-radius: 5px; margin-top: 10px; font-size: 13px; }
        .btn:hover { background: #444; }
        .fw-status { font-size: 12px; color: #909090; margin-bottom: 10px; }
        .fw-pending { color: #efa22c; }
        .fw-valid { color: #4caf50; }
    </style>
</head>
<body>
    <h1>ZEVA BMS Dashboard</h1>
    <div class="fw-status" id="fwStatus">Firmware: loading...</div>

    <div class="summary-container">
        <div class="card"><div>Pack Voltage</div><div class="reading v-text"><span id="packV">0.0</span>V</div></div>
        <div class="card"><div>Pack Current</div><div class="reading i-text"><span id="packI">0.0</span>A</div></div>
    </div>

    <!-- CHART 1: Overall Vehicle Load Profile (Dual Axis) -->
    <div class="chart-box">
        <div class="chart-title">Pack Dynamics (Voltage & Current)</div>
        <div style="position: relative; height: 220px; width: 100%;">
            <canvas id="packLoadChart"></canvas>
        </div>
    </div>

    <!-- CHART 2: Per-Cell Voltage Matrix Layer -->
    <div class="chart-box">
        <div class="chart-title" id="dynamic-title">Cell Voltages</div>
        <div style="position: relative; height: 380px; width: 100%;">
            <canvas id="cellTrendChart"></canvas>
        </div>
    </div>

    <div class="cell-grid" id="liveCellGrid"></div>

    <a href="/update" class="btn">Go to Firmware Update</a>
    <a href="#" class="btn" id="rebootBtn">Reboot Logger</a>

    <script>
        function refreshFwStatus() {
            fetch('/status').then(res => res.json()).then(s => {
                const el = document.getElementById('fwStatus');
                const stateClass = s.otaState === 'valid' ? 'fw-valid'
                    : (s.otaState === 'pending-verify' ? 'fw-pending' : '');
                el.innerHTML = `Firmware v${s.version} (built ${s.build}) &middot; ${s.partition} &middot; `
                    + `<span class="${stateClass}">${s.otaState}</span> &middot; up ${s.uptimeS}s`
                    + `<br>Heap ${Math.round(s.heap / 1024)} KB free (lowest ${Math.round(s.minHeap / 1024)} KB) &middot; BLE ${s.ble}`;
            }).catch(() => {});
        }
        refreshFwStatus();
        setInterval(refreshFwStatus, 5000);

        // Two taps to reboot, so a stray tap doesn't restart the logger
        let rebootArmed = false;
        document.getElementById('rebootBtn').addEventListener('click', e => {
            e.preventDefault();
            const btn = e.target;
            if (!rebootArmed) {
                rebootArmed = true;
                btn.innerText = 'Tap again to reboot';
                setTimeout(() => { rebootArmed = false; btn.innerText = 'Reboot Logger'; }, 4000);
                return;
            }
            btn.innerText = 'Rebooting...';
            fetch('/reboot', { method: 'POST' }).catch(() => {});
        });

        let cellChart = null;
        let packLoadChart = null;
        let isInitialized = false;

        // Initialize the separate Top Pack Chart instantly
        const ctxLoad = document.getElementById('packLoadChart').getContext('2d');
        packLoadChart = new Chart(ctxLoad, {
            type: 'line',
            data: {
                labels: [],
                datasets: [
                    {
                        label: 'Pack Volts',
                        data: [],
                        borderColor: '#2e8df3',
                        borderWidth: 2,
                        pointRadius: 0,
                        yAxisID: 'yVolts'
                    },
                    {
                        label: 'Pack Amps',
                        data: [],
                        borderColor: '#efe52c',
                        borderWidth: 2,
                        pointRadius: 0,
                        yAxisID: 'yAmps'
                    }
                ]
            },
            options: {
                responsive: true,
                maintainAspectRatio: false,
                scales: {
                    x: { grid: { color: '#252525' }, ticks: { color: '#aaa', font: { size: 10 }, maxTicksLimit: 6 } },
                    yVolts: { type: 'linear', display: true, position: 'left', grid: { color: '#252525' }, ticks: { color: '#909090', font: { size: 10 } } },
                    yAmps: { type: 'linear', display: true, position: 'right', grid: { drawOnChartArea: false }, ticks: { color: '#909090', font: { size: 10 } } }
                },
                plugins: { legend: { display: false } }
            }
        });

        function initializeCellDashboard(cellCount) {
            const cellDatasets = [];
            const gridContainer = document.getElementById('liveCellGrid');
            gridContainer.innerHTML = ''; 
            
            document.getElementById('dynamic-title').innerText = `Cell Voltages (${cellCount} Cells Detected)`;

            const tableau20 = [
                '#1f77b4', '#aec7e8', '#ff7f0e', '#ffbb78', '#2ca02c', 
                '#98df8a', '#d62728', '#ff9896', '#9467bd', '#c5b0d5', 
                '#8c564b', '#c49c94', '#e377c2', '#f7b6d2', '#7f7f7f', 
                '#c7c7c7', '#bcbd22', '#dbdb8d', '#17becf', '#9edae5'
            ];

            for (let i = 0; i < cellCount; i++) {
                let colorString = tableau20[i % 20];
                cellDatasets.push({
                    label: `Cell ${i+1}`,
                    data: [],
                    borderColor: colorString,
                    borderWidth: 1.2,
                    pointRadius: 0,
                    tension: 0.1,
                    fill: false
                });

                gridContainer.innerHTML += `
                    <div class="cell-badge">
                        <span class="color-dot" style="background-color: ${colorString}"></span>C${i+1}
                        <span class="cell-v" id="grid-v-${i}">0.00V</span>
                    </div>`;
            }

            const ctxCell = document.getElementById('cellTrendChart').getContext('2d');
            cellChart = new Chart(ctxCell, {
                type: 'line',
                data: { labels: [], datasets: cellDatasets },
                options: {
                    responsive: true,
                    maintainAspectRatio: false,
                    scales: {
                        x: { grid: { color: '#252525' }, ticks: { color: '#aaa', font: { size: 10 }, maxTicksLimit: 6 } },
                        y: { 
                            grid: { color: '#252525' }, 
                            ticks: { color: '#aaa', font: { size: 10 } }, 
                            title: { display: true, text: 'Voltage (V)', color: '#aaa' },
                            min: 2.5,
                            max: 4.5
                        }
                    },
                    plugins: { legend: { display: false } }
                }
            });
            isInitialized = true;
        }

        setInterval(function() {
            fetch('/data').then(res => res.json()).then(data => {
                let liveV = data.voltage / 10;
                let liveI = data.current / 1000;
                
                document.getElementById('packV').innerText = liveV.toFixed(1);
                document.getElementById('packI').innerText = liveI.toFixed(1);

                const timeNow = new Date().toLocaleTimeString([], { hour12: false });

                // 1. Update the overall Pack Load profile trend graph
                packLoadChart.data.labels.push(timeNow);
                packLoadChart.data.datasets[0].data.push(liveV);
                packLoadChart.data.datasets[1].data.push(liveI);

                if (packLoadChart.data.labels.length > 300) {
                    packLoadChart.data.labels.shift();
                    packLoadChart.data.datasets[0].data.shift();
                    packLoadChart.data.datasets[1].data.shift();
                }
                packLoadChart.update('none');

                // 2. Update the isolated cell matrix trend graph
                if (data.cells && data.cells.length > 0) {
                    if (!isInitialized) {
                        initializeCellDashboard(data.cells.length);
                    }

                    cellChart.data.labels.push(timeNow);

                    data.cells.forEach((mvValue, i) => {
                        if (cellChart.data.datasets[i]) {
                            let actualVolts = mvValue / 1000;
                            cellChart.data.datasets[i].data.push(actualVolts);
                            document.getElementById(`grid-v-${i}`).innerText = actualVolts.toFixed(2) + 'V';
                        }
                    });

                    if (cellChart.data.labels.length > 300) {
                        cellChart.data.labels.shift();
                        cellChart.data.datasets.forEach(dataset => dataset.data.shift());
                    }
                    cellChart.update('none');
                }
            });
        }, 1000);
    </script>
</body>
</html>
)rawliteral";


// --- ACCESS POINT (dashboard / OTA) ---
// The logger hosts its own WiFi network; clients get 10.1.1.x by DHCP.
static const char *AP_SSID = "ZEVA CAN";
static const char *AP_PASSWORD = SECRET_AP_PASSWORD;
IPAddress apIP(10, 1, 1, 1);
IPAddress apSubnet(255, 255, 255, 0);

// Global definition of your web server
WebServer server(80);

// Brings up (or restores) the access point. Safe to call when it's already
// running. The idle sync switches the radio to station mode to reach home
// WiFi, which drops the AP, so the sync calls this again when it's done.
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
};

static BmsModuleState bmsModules[MAX_BMS_MODULES];
static bool moduleReady[MAX_BMS_MODULES] = { false };
static uint8_t bmsCellCounts[MAX_BMS_MODULES] = { 0 };
static bool haveBmsCellCounts = false;

// EVMS-level values
static int packVoltage = 0;     // raw ZEVA value in tenths of a volt
static long packCurrent = 0;    // raw current in milliamps after offset correction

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
static File logFile;
// A single generic data file rather than one per day: the backend now
// appends every sync onto one persistent Drive file regardless of when the
// data came from, so there's no need to distinguish local files by date —
// the local file only ever holds whatever hasn't been synced yet, and gets
// deleted once a sync fully succeeds (see the idle-sync block in loop()).
static const char *DATA_FILE_PATH = "/data.csv";
// Persists how many bytes of DATA_FILE_PATH have already been successfully
// synced. A backlog (long ride, or several unsynced short ones) can exceed
// what fits in RAM at once, so a sync only has to read/upload as much as
// currently fits, then record how far it got here — the next idle period
// picks up from this offset instead of needing the whole file to fit in one
// pass. Only ever reset (deleted) once the file is fully drained, or when a
// brand-new data file is created (see openDataFile()) since a stale offset
// from a previous file's lifetime can't apply to a new one.
static const char *SYNC_OFFSET_PATH = "/data.offset";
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

static void writeLogHeader(File &file, int totalCellCount);

static size_t readSyncOffset() {
	if (!LittleFS.exists(SYNC_OFFSET_PATH)) return 0; // avoids a noisy vfs_api.cpp error for the common no-offset-yet case
	File f = LittleFS.open(SYNC_OFFSET_PATH, FILE_READ);
	if (!f) return 0;
	char buf[16] = {0};
	size_t n = f.read((uint8_t *)buf, sizeof(buf) - 1);
	f.close();
	buf[n] = '\0';
	long val = atol(buf);
	return val > 0 ? (size_t)val : 0;
}

// Removes and recreates the offset file rather than overwriting in place —
// FILE_WRITE doesn't truncate, so a shorter new value (e.g. "512" replacing
// "268729") would otherwise leave trailing digits from the old one behind.
static void writeSyncOffset(size_t offset) {
	if (LittleFS.exists(SYNC_OFFSET_PATH)) LittleFS.remove(SYNC_OFFSET_PATH);
	File f = LittleFS.open(SYNC_OFFSET_PATH, FILE_WRITE);
	if (!f) return;
	f.print(offset);
	f.close();
}

static void clearSyncOffset() {
	if (LittleFS.exists(SYNC_OFFSET_PATH)) LittleFS.remove(SYNC_OFFSET_PATH);
}

// --- Data file generation ---
// A random ID given to each /data.csv when it's created, so a phone that
// streamed one file can't later confirm (or resume) offsets against a
// different file that replaced it — e.g. after a home sync deleted it and
// logging started a new one. 0 means "no data file".
static const char *DATA_GEN_PATH = "/data.gen";
static uint32_t dataFileGen = 0;

static void newDataFileGen() {
	dataFileGen = esp_random() | 1; // never 0
	if (LittleFS.exists(DATA_GEN_PATH)) LittleFS.remove(DATA_GEN_PATH);
	File f = LittleFS.open(DATA_GEN_PATH, FILE_WRITE);
	if (!f) return;
	f.print(dataFileGen);
	f.close();
}

static void clearDataFileGen() {
	dataFileGen = 0;
	if (LittleFS.exists(DATA_GEN_PATH)) LittleFS.remove(DATA_GEN_PATH);
}

// At boot: pick up the existing file's ID, give one to a file left by older
// firmware that didn't have IDs, or clear a stale one.
static void loadDataFileGen() {
	if (!LittleFS.exists(DATA_FILE_PATH)) {
		clearDataFileGen();
		return;
	}
	if (LittleFS.exists(DATA_GEN_PATH)) {
		File f = LittleFS.open(DATA_GEN_PATH, FILE_READ);
		if (f) {
			char buf[16] = {0};
			size_t n = f.read((uint8_t *)buf, sizeof(buf) - 1);
			f.close();
			buf[n] = '\0';
			dataFileGen = strtoul(buf, nullptr, 10);
			if (dataFileGen != 0) return;
		}
	}
	newDataFileGen();
}

static void bleAbortTransfer(); // BLE section below

// Deletes the data file once everything in it is safely on Drive, along with
// its sync offset and ID. The next row logged starts a fresh file.
static void removeDataFile() {
	bleAbortTransfer();
	if (logFile) logFile.close();
	LittleFS.remove(DATA_FILE_PATH);
	clearSyncOffset();
	clearDataFileGen();
}

// Current size of /data.csv, including every row logged so far.
static size_t dataFileSize() {
	if (logFile) {
		logFile.flush();
		return logFile.size();
	}
	if (!fsMounted || !LittleFS.exists(DATA_FILE_PATH)) return 0;
	File f = LittleFS.open(DATA_FILE_PATH, FILE_READ);
	if (!f) return 0;
	size_t size = f.size();
	f.close();
	return size;
}

// True if there's room for another row. When storage fills up, logging simply
// pauses (rows still go to Serial) until a home sync clears the data file.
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

// True for the rest of this boot after setup() eagerly creates a brand-new
// /data.csv with a placeholder-width header (MAX_TOTAL_CELL_COUNT, so the
// file exists immediately for bench testing without real CAN data) — cleared
// once the first real CAN row rewrites that header to the true cell count
// (see trimDataFileHeaderIfNeeded()). Never set when resuming an existing
// file, since its header (from whenever it was first created) is already
// meaningful and shouldn't be touched again.
static bool dataFileNeedsHeaderTrim = false;

// totalCellCount only matters if this call ends up creating a brand-new
// file — it becomes the header's cell1..cellN width.
static bool openDataFile(int totalCellCount) {
	if (!fsMounted) return false;
	if (logFile) return true; // already open

	bool isNewFile = !LittleFS.exists(DATA_FILE_PATH);

	logFile = LittleFS.open(DATA_FILE_PATH, FILE_APPEND);
	if (!logFile) {
		return false;
	}

	if (isNewFile) {
		writeLogHeader(logFile, totalCellCount);
		clearSyncOffset(); // a leftover offset can't apply to this new file
		newDataFileGen();
	}
	return true;
}

// Called once the real cell count is known (the first CAN row of this
// boot). If setup() created /data.csv fresh with the MAX_TOTAL_CELL_COUNT
// placeholder header, that file so far contains nothing but that one header
// line (data rows only start once real CAN current is flowing) — safe to
// discard and recreate with the header it should have had all along.
static void trimDataFileHeaderIfNeeded(int totalCellCount) {
	if (!dataFileNeedsHeaderTrim) return;
	dataFileNeedsHeaderTrim = false;
	bleAbortTransfer(); // the file is about to be deleted and recreated
	if (logFile) logFile.close();
	LittleFS.remove(DATA_FILE_PATH);
	logFile = LittleFS.open(DATA_FILE_PATH, FILE_APPEND);
	if (logFile) {
		writeLogHeader(logFile, totalCellCount);
		newDataFileGen(); // different contents, so offsets into the old one no longer apply
	}
	// If this reopen failed for some reason, logFile is left invalid and the
	// normal openDataFile() call right after this naturally recreates the
	// file (correctly, since it no longer exists) instead of getting stuck.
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

// Placeholder header width used only for the eager boot-time file creation
// (see setup()) — trimmed down to the real cell count on the first CAN row.
static const int MAX_TOTAL_CELL_COUNT = MAX_BMS_MODULES * 12;

static uint8_t getModuleCellCount(uint8_t moduleId) {
	if (haveBmsCellCounts)
		return bmsCellCounts[moduleId];
	return countUsedModuleCells(bmsModules[moduleId]);
}

static bool readyPackIsContiguous() {
	int maxModule = -1;
	for (int i = 0; i < MAX_BMS_MODULES; ++i) {
		if (moduleReady[i]) maxModule = i;
	}
	if (maxModule < 0) return false;
	for (int i = 0; i <= maxModule; ++i) {
		if (!moduleReady[i]) return false;
	}
	return true;
}

static void clearReadyModules() {
	for (int i = 0; i < MAX_BMS_MODULES; ++i) moduleReady[i] = false;
}

static void writeLogHeader(File &file, int totalCellCount) {
	file.print("timestamp,packV,packI");
	for (int i = 1; i <= totalCellCount; ++i) {
		file.print(",cell");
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

enum LogMode { LOG_OFF, LOG_RIDING, LOG_CHARGING };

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
static void writePackRow(const uint16_t *cells, int cellCount) {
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
	for (int i = 0; i < cellCount; ++i) {
		appendCellVoltageValue(buffer, sizeof(buffer), len, cells[i]);
	}

	// Always output to the Serial Terminal for instant debugging
	Serial.println(buffer);

	// Only write to flash once the clock is set (timestamps are wall-clock based)
	if (fsMounted && timeSynced && storageHasRoom()) {
		trimDataFileHeaderIfNeeded(cellCount);
		if (openDataFile(cellCount)) {
			logFile.println(buffer);
			logFile.flush(); // Safely saves data to the flash sector
		} else {
			DebugLog.println("Failed to open data file.");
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

	bool due;
	if (mode == LOG_CHARGING) {
		due = !haveLastRow || sinceLastRow >= CHARGE_INTERVAL_MS;
	} else {
		if (haveLastRow && sinceLastRow < RIDE_MIN_INTERVAL_MS) return;
		due = !haveLastRow || sinceLastRow >= RIDE_HEARTBEAT_MS || packChangedSinceLastRow(cells, cellCount);
	}
	if (due) writePackRow(cells, cellCount);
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

static bool syncTimeFromNTP() {
	for (int attempt = 1; attempt <= NTP_SYNC_MAX_ATTEMPTS; ++attempt) {
		DebugLog.printf("Syncing calendar time from internet NTP (attempt %d/%d)...\n", attempt, NTP_SYNC_MAX_ATTEMPTS);
		// Re-issued each attempt, not just re-waited on: a single lost NTP
		// packet would otherwise leave nothing to retry within the timeout.
		configTzTime(TIMEZONE, ntpServer);

		struct tm timeinfo;
		if (getLocalTime(&timeinfo, NTP_SYNC_TIMEOUT_MS)) {
			DebugLog.println("System time synchronized successfully!");
			return true;
		}

		if (attempt < NTP_SYNC_MAX_ATTEMPTS) {
			delay(500);
		}
	}
	DebugLog.println("NTP Sync timed out after multiple attempts.");
	return false;
}

// Opens (or resumes appending to) the data file once the clock is known —
// at boot after NTP, or later when the phone sets the time over BLE. A
// brand-new file gets a placeholder-width header so it exists immediately
// (useful for bench testing without real CAN data); the header gets trimmed
// to the real cell count on the first CAN row actually logged (see
// trimDataFileHeaderIfNeeded()) — only when this call is the one creating
// the file fresh, not when resuming an existing one that already has a
// meaningful header.
static void enableDataLogging() {
	if (!fsMounted) return;
	bool wasNewFile = !LittleFS.exists(DATA_FILE_PATH);
	if (openDataFile(MAX_TOTAL_CELL_COUNT)) {
		if (wasNewFile) {
			dataFileNeedsHeaderTrim = true;
		}
		DebugLog.printf("Logging enabled: %s\n", DATA_FILE_PATH);
		logFile.flush();
	} else {
		DebugLog.println("Failed to open data file for writing.");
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

// --- File stream state (loop() only) ---
static struct {
	bool active;
	bool abortPending; // tell the phone a stream it asked for was cut short
	File file;
	size_t next;       // next file offset to send
	size_t end;        // file size when the stream started
	uint8_t buf[2048]; // read-ahead, so each packet isn't its own flash read
	size_t bufStart;
	size_t bufLen;
} bleXfer;

static void bleAbortTransfer() {
	if (!bleXfer.active) return;
	if (bleXfer.file) bleXfer.file.close();
	bleXfer.active = false;
	bleXfer.abortPending = bleConnected;
	DebugLog.printf("[BLE] File stream aborted at offset %u.\n", (unsigned)bleXfer.next);
}

// expectedGen: the data file ID the phone saw in Status, or 0 to stream
// whatever file is there. If the file has been replaced since, the stream is
// refused (aborted) so the phone can't mix offsets from two different files.
static void bleStartTransfer(size_t offset, uint32_t expectedGen) {
	bleAbortTransfer();
	bleXfer.abortPending = false;
	bleXfer.next = 0;
	bleXfer.end = 0;
	bleXfer.bufStart = 0;
	bleXfer.bufLen = 0;

	if (expectedGen != 0 && expectedGen != dataFileGen) {
		DebugLog.println("[BLE] Stream refused: the data file has changed since the phone last checked.");
		bleXfer.abortPending = true;
		return;
	}

	if (fsMounted && LittleFS.exists(DATA_FILE_PATH)) {
		if (logFile) logFile.flush(); // so the snapshot includes every row so far
		bleXfer.file = LittleFS.open(DATA_FILE_PATH, FILE_READ);
		if (!bleXfer.file) {
			DebugLog.println("[BLE] Couldn't open data file for streaming.");
			bleXfer.abortPending = true;
			return;
		}
		// Rows appended after this point aren't included; the phone can
		// ask again from where this stream ends.
		bleXfer.end = bleXfer.file.size();
	}
	bleXfer.next = offset < bleXfer.end ? offset : bleXfer.end;
	if (bleXfer.file) bleXfer.file.seek(bleXfer.next);
	bleXfer.active = true; // a missing file streams as an empty one: just the end marker
	DebugLog.printf("[BLE] Streaming data file from %u to %u.\n", (unsigned)bleXfer.next, (unsigned)bleXfer.end);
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
			bleXfer.active = false;
			DebugLog.printf("[BLE] File stream complete (%u bytes).\n", (unsigned)bleXfer.end);
			return;
		}

		// Refill the read-ahead buffer when `next` has run past it
		if (bleXfer.next >= bleXfer.bufStart + bleXfer.bufLen) {
			size_t want = bleXfer.end - bleXfer.next;
			if (want > sizeof(bleXfer.buf)) want = sizeof(bleXfer.buf);
			size_t got = bleXfer.file.read(bleXfer.buf, want);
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

static void bleUpdateStatus() {
	size_t fileSize = dataFileSize();
	size_t fsFree = fsMounted ? LittleFS.totalBytes() - LittleFS.usedBytes() : 0;

	char json[384];
	int len = snprintf(json, sizeof(json),
		"{\"fw\":\"%s\",\"ota\":\"%s\",\"time\":%s,\"now\":%ld,\"log\":%s,"
		"\"gen\":%u,\"file\":%u,\"synced\":%u,\"fsFree\":%u,\"heap\":%u,\"minHeap\":%u,"
		"\"up\":%lu,\"xfer\":%s,\"mtu\":%u,\"upd\":%u,\"evms\":%d,\"evmsErr\":%u,\"aux\":%u}",
		FW_VERSION, otaRunningStateName(), timeSynced ? "true" : "false",
		(long)time(nullptr), logFile ? "true" : "false",
		(unsigned)dataFileGen, (unsigned)fileSize, (unsigned)readSyncOffset(), (unsigned)fsFree,
		(unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
		(unsigned long)(millis() / 1000), bleXfer.active ? "true" : "false",
		(unsigned)blePeerMtu, (unsigned)bleOtaState,
		evmsStatus() == EVMS_UNKNOWN ? -1 : (int)evmsStatus(), (unsigned)evmsError, (unsigned)evmsAuxVoltage);
	if (len > 0 && len < (int)sizeof(json)) {
		bleStatusChr->setValue((uint8_t *)json, (size_t)len);
	}
}

// "ack <gen> <offset>": the phone has stored everything before <offset> on
// Drive. Moves the shared sync offset forward (the home sync uses the same
// one), or deletes the file once all of it is confirmed.
static void bleHandleAck(uint32_t gen, size_t offset) {
	if (dataFileGen == 0 || !fsMounted || !LittleFS.exists(DATA_FILE_PATH)) {
		DebugLog.println("[BLE] Confirm ignored: there's no data file.");
		return;
	}
	if (gen != dataFileGen) {
		DebugLog.println("[BLE] Confirm ignored: the data file has changed since it was streamed.");
		return;
	}
	size_t size = dataFileSize();
	if (offset > size) {
		DebugLog.printf("[BLE] Confirm ignored: offset %u is past the end of the file (%u).\n", (unsigned)offset, (unsigned)size);
		return;
	}
	if (offset == size) {
		removeDataFile();
		DebugLog.printf("[BLE] Phone confirmed all %u bytes are on Drive; data file cleared.\n", (unsigned)size);
	} else if (offset > readSyncOffset()) {
		writeSyncOffset(offset);
		DebugLog.printf("[BLE] Phone confirmed %u of %u bytes are on Drive.\n", (unsigned)offset, (unsigned)size);
	}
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
		unsigned long gen = 0, offset = 0, size = 0;
		char hashHex[65] = {0};
		if (strcmp(cmd, "pair") == 0) {
			// The page writes this before uploading (to get pairing out of the
			// way) and on connect when new firmware is pending: a working
			// paired link confirms the new image, like a dashboard visit.
			otaNoteClientSeen();
			DebugLog.println("[BLE] Paired link confirmed.");
		} else if (sscanf(cmd, "ack %lu %lu", &gen, &offset) == 2) {
			bleHandleAck((uint32_t)gen, (size_t)offset);
		} else if (sscanf(cmd, "ota begin %lu %64s", &size, hashHex) == 2) {
			bleOtaBegin((size_t)size, hashHex);
		} else if (strcmp(cmd, "ota end") == 0) {
			bleOtaEnd();
		} else if (strcmp(cmd, "ota abort") == 0) {
			bleOtaAbort("cancelled from the phone");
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
		bool wasSynced = timeSynced;
		timeSynced = true;
		DebugLog.printf("[BLE] Clock set from phone (%lld).\n", epoch);
		if (!wasSynced) {
			enableDataLogging();
		}
	} else if (strncmp(cmd, "get ", 4) == 0) {
		// "get <offset>" or "get <offset> <gen>"
		unsigned long offset = 0, gen = 0;
		sscanf(cmd + 4, "%lu %lu", &offset, &gen);
		bleStartTransfer((size_t)offset, (uint32_t)gen);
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

void setup() {
	Serial.begin(115200);
	delay(1000);
	otaSafetyBegin(); // before anything that could hang, so the rollback deadline covers it

	// Local time rules apply however the clock ends up being set (NTP or phone)
	setenv("TZ", TIMEZONE, 1);
	tzset();

	// Mount flash storage and the debug log first, before any WiFi activity,
	// so the boot/connectivity sequence below gets captured to /log.txt even
	// with no serial monitor attached. formatOnFail=true: a fresh board's
	// partition is blank and needs formatting on first boot.
	if (!LittleFS.begin(true)) {
		Serial.println("Flash filesystem mount failed. Check the partition table includes a 'spiffs' data partition.");
	} else {
		fsMounted = true;
		loadDataFileGen();
		Serial.printf("Flash filesystem mounted (%u of %u bytes used).\n", (unsigned)LittleFS.usedBytes(), (unsigned)LittleFS.totalBytes());
		if (!openDebugLogFile()) {
			if (DEBUG_LOG_ENABLED) {
				Serial.println("Failed to open debug log file; continuing with Serial only.");
			} else {
				Serial.println("Debugging turned off.");
			}
		}
	}

	WiFi.mode(WIFI_STA);

	// 0. If we're already in range of home Wi-Fi (e.g. starting the ride from
	// home), connect briefly just to sync the clock before the data file for
	// this session gets named further down.
	DebugLog.print("Checking for Home Wi-Fi (10s timeout)");
	WiFi.begin(home_ssid, home_password);

	int homeAttemptCounter = 0;
	while (WiFi.status() != WL_CONNECTED && homeAttemptCounter < 20) {
		delay(500);
		DebugLog.print(".");
		homeAttemptCounter++;
	}

	if (WiFi.status() == WL_CONNECTED) {
		DebugLog.println("\nHome Wi-Fi found.");
		delay(WIFI_SETTLE_DELAY_MS); // let association/DHCP traffic settle
		timeSynced = syncTimeFromNTP();
		WiFi.disconnect();
		delay(200);
	} else {
		DebugLog.println("\nHome Wi-Fi not found at boot.");
	}

	// 1. Host our own access point for the dashboard and OTA updates. It stays
	// up from here on, except while an idle sync has the radio on home WiFi.
	startAccessPoint();

	// 2. Mount local system web routes
	server.on("/", HTTP_GET, [](){
		otaNoteClientSeen();
		// Never cache: after an OTA the browser must fetch the new page
		server.sendHeader("Cache-Control", "no-store");
		server.send_P(200, "text/html", index_html);
	});

	// Firmware identity + OTA state, shown on the dashboard
	server.on("/status", HTTP_GET, [](){
		otaNoteClientSeen();
		const esp_partition_t *running = esp_ota_get_running_partition();
		String json = "{";
		json += "\"version\":\"" + String(FW_VERSION) + "\",";
		json += "\"build\":\"" + String(FW_BUILD) + "\",";
		json += "\"partition\":\"" + String(running ? running->label : "?") + "\",";
		json += "\"otaState\":\"" + String(otaRunningStateName()) + "\",";
		json += "\"uptimeS\":" + String(millis() / 1000) + ",";
		json += "\"heap\":" + String(ESP.getFreeHeap()) + ",";
		json += "\"minHeap\":" + String(ESP.getMinFreeHeap()) + ",";
		json += "\"ble\":\"" + String(!bleReady ? "off" : (bleConnected ? "connected" : "advertising")) + "\"";
		json += "}";
		server.send(200, "application/json", json);
	});

	// POST only, so a browser prefetch or stray link can't trigger it
	server.on("/reboot", HTTP_POST, [](){
		server.send(200, "text/plain", "Rebooting");
		delay(500); // let the response go out
		ESP.restart();
	});

	// Chart.js for the dashboard, stored gzipped (see tools/embed_chartjs.py)
	server.on("/chart.js", HTTP_GET, [](){
		server.sendHeader("Content-Encoding", "gzip");
		server.sendHeader("Cache-Control", "max-age=86400");
		server.send_P(200, "application/javascript", (const char *)CHARTJS_GZ, CHARTJS_GZ_LEN);
	});

	server.on("/data", HTTP_GET, [](){
		otaNoteClientSeen();
		String json = "{";
		json += "\"voltage\":" + String(packVoltage) + ",";
		json += "\"current\":" + String(packCurrent) + ",";
		json += "\"cells\":[";

		bool firstCell = true;
		for (int m = 0; m < MAX_BMS_MODULES; m++) {
			uint8_t cellsInThisModule = getModuleCellCount(m);
			for (int c = 0; c < cellsInThisModule; c++) {
				if (!firstCell) json += ",";
				json += String(bmsModules[m].volts[c]);
				firstCell = false;
			}
		}
		json += "]}";
		server.send(200, "application/json", json);
	});

	// 3. Initialize the WebOTA Dashboard Interface and Start Server
	ElegantOTA.begin(&server);
	server.begin();
	DebugLog.println("Web Server initialized.");

	DebugLog.println("ZEVA ESP32 CAN cell voltage logger");
	DebugLog.println("Waiting for CAN data...");

	if (!setupCAN()) {
		DebugLog.println("CAN initialization failed. Check CAN wiring and transceiver.");
	}

	// Flash storage is already mounted (see top of setup()); open the data
	// file now if NTP set the clock, otherwise once the phone sets it over BLE.
	if (fsMounted) {
		if (timeSynced) {
			enableDataLogging();
		} else {
			DebugLog.println("Time not synced at boot; logging starts once a phone sets the clock over BLE.");
		}
	}

	memset(bmsModules, 0, sizeof(bmsModules));

	bleBegin();

	Serial.printf("[Heap] End of setup — free: %u, largest block: %u\n",
		(unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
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
			state.seen[3] = true;
			break;
		default:
			return;
	}

	if (state.seen[0] && state.seen[1] && state.seen[2] && state.seen[3]) {
		moduleReady[moduleId] = true;
		if (readyPackIsContiguous()) {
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

#include <HTTPClient.h>
#include <WiFiClientSecure.h>

// A ride's worth of data can exceed what fits in one RAM allocation (seen in
// practice: many short rides sharing one growing file). Reading/uploading in
// chunks instead of one big buffer avoids needing a single large contiguous
// allocation.
//
// The chunk size is adaptive rather than fixed: testing showed a 32KB
// malloc() fail with 244KB free heap and a 110KB largest block reported
// available, and — after shrinking to 16KB specifically to stay under a
// ~40KB floor observed during that failure — a 16KB malloc() then ALSO fail
// with a 40KB largest block still reported available. In both cases the
// reported "largest free block" was comfortably bigger than the request that
// failed, so it isn't a reliable predictor of what will actually succeed
// here. Rather than continuing to guess a fixed "safe" size against numbers
// that don't seem to line up with reality, mallocChunkAdaptive() just tries
// the preferred size and halves it on failure until something works (or a
// floor is hit), and reads exactly that much — so chunk sizes vary at
// runtime based on what's actually available, not a static guess.
static const size_t UPLOAD_CHUNK_SIZE = 16384;
static const size_t MIN_UPLOAD_CHUNK_SIZE = 512;
static const int MAX_UPLOAD_CHUNKS = 128;
// Hard cap on total bytes read into RAM in one batch, independent of how
// much more memory is technically available. Found the real cause of every
// "mystery" heap failure chased earlier: reading everything that would fit
// (once, 196KB across 26 chunks) starved WiFi of the memory it needs to
// initialize its own task/buffers on the way back up afterward
// (`wifi:create wifi task: failed to create task`). Capping how much we ever
// hold at once guarantees WiFi has room to start regardless of exactly how
// much total heap turns out to be available at that moment.
static const size_t MAX_BATCH_BYTES = 32768;

struct UploadChunk {
    uint8_t *data;
    size_t length;
};

// Tries `desired` bytes, halving on failure down to MIN_UPLOAD_CHUNK_SIZE.
// Returns the buffer and sets *outSize to whatever size actually succeeded,
// or returns nullptr if even the floor size failed.
static uint8_t *mallocChunkAdaptive(size_t desired, size_t *outSize) {
    size_t trySize = desired;
    while (trySize >= MIN_UPLOAD_CHUNK_SIZE) {
        uint8_t *buf = (uint8_t *)malloc(trySize);
        if (buf) {
            *outSize = trySize;
            return buf;
        }
        trySize /= 2;
    }
    *outSize = 0;
    return nullptr;
}

// Single-attempt chunked read (see readDataFileToChunks() for the retry
// wrapper), starting at startOffset (bytes already synced from a previous
// batch). *outBytesRead is the total across all chunks in this batch;
// *outReachedEOF says whether this batch reached the end of the file (i.e.
// nothing will remain unsynced once this batch uploads), or stopped early
// (hit the chunk cap, or ran out of memory) with more left for next time —
// CAN reception is blocked for the whole sync attempt, so the file can't
// grow out from under this read mid-way.
//
// Returns the chunk count (>= 0, possibly 0 at genuine EOF) on any run that
// made progress or found nothing left to do. Only returns -1 — a real
// failure worth retrying via readDataFileToChunks() — for an
// actual I/O problem (open/seek/short-read), or hitting the memory ceiling
// before a single chunk could be read at all. Running out of memory *after*
// reading at least one chunk is treated as a normal stopping point, not a
// failure: whatever was read is still good data, worth uploading and
// resuming from rather than discarding and starting over.
static int readDataFileToChunksOnce(UploadChunk *chunks, int maxChunks, size_t startOffset, size_t *outBytesRead, bool *outReachedEOF) {
    File fileToStream = LittleFS.open(DATA_FILE_PATH, FILE_READ);
    if (!fileToStream) {
        DebugLog.println("[Uploader] Failed to open data file for reading.");
        return -1;
    }
    if (startOffset > 0 && !fileToStream.seek(startOffset)) {
        DebugLog.println("[Uploader] Failed to seek to sync offset.");
        fileToStream.close();
        return -1;
    }

    int chunkCount = 0;
    size_t totalBytes = 0;
    bool ioFailure = false;
    while (fileToStream.available() > 0) {
        if (chunkCount >= maxChunks) {
            // Not a failure — upload what we have and continue from here next sync.
            DebugLog.printf("[Uploader] Batch limit (%d chunks) reached; remaining data will sync next time.\n", maxChunks);
            break;
        }
        if (totalBytes >= MAX_BATCH_BYTES) {
            // Not a failure either — deliberately stop well short of "everything
            // that fits" so WiFi has enough free heap left to start up afterward.
            DebugLog.printf("[Uploader] Batch size cap (%u bytes) reached; remaining data will sync next time.\n", (unsigned)MAX_BATCH_BYTES);
            break;
        }

        size_t desired = (size_t)fileToStream.available();
        if (desired > UPLOAD_CHUNK_SIZE) desired = UPLOAD_CHUNK_SIZE;

        size_t toRead = 0;
        uint8_t *buf = mallocChunkAdaptive(desired, &toRead);
        if (!buf) {
            // Also not a failure if we already have something: stop here,
            // upload what fit, and continue from this point next sync.
            DebugLog.printf("[Uploader] Out of memory for further chunks (have %d so far); uploading that and continuing next sync. Free heap: %u, largest block: %u\n",
                chunkCount, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
            break;
        }
        if (toRead < desired) {
            DebugLog.printf("[Uploader] Wanted %u-byte chunk, only got %u; continuing with smaller chunks.\n",
                (unsigned)desired, (unsigned)toRead);
        }

        size_t got = fileToStream.read(buf, toRead);
        if (got != toRead) {
            DebugLog.println("[Uploader] Short read while chunking data file.");
            free(buf);
            ioFailure = true;
            break;
        }

        chunks[chunkCount].data = buf;
        chunks[chunkCount].length = got;
        totalBytes += got;
        chunkCount++;
    }
    bool reachedEOF = !ioFailure && (fileToStream.available() == 0);
    fileToStream.close();

    if (ioFailure) {
        for (int i = 0; i < chunkCount; ++i) free(chunks[i].data);
        return -1;
    }
    if (chunkCount == 0 && !reachedEOF) {
        // Couldn't make any progress at all this attempt (out of memory
        // before even the first chunk) — signal failure so the retry
        // wrapper gives it another shot rather than reporting a hollow
        // "success" with nothing to actually upload.
        return -1;
    }

    *outBytesRead = totalBytes;
    *outReachedEOF = reachedEOF;
    return chunkCount;
}

// Reads (a batch of, starting at startOffset) the data file into RAM chunks.
// The whole batch is read up front so the later upload step is pure network
// I/O. Returns the chunk count (>= 0) on success, or -1 on failure.
//
// Retries are mostly for the out-of-memory case (heap may have freed up a
// little after a short pause); internal flash reads don't glitch the way the
// old SD bus did, so no remount is needed between attempts.
static int readDataFileToChunks(UploadChunk *chunks, int maxChunks, size_t startOffset, size_t *outBytesRead, bool *outReachedEOF) {
    const int MAX_READ_ATTEMPTS = 3;
    for (int attempt = 1; attempt <= MAX_READ_ATTEMPTS; ++attempt) {
        if (attempt > 1) {
            DebugLog.printf("[Uploader] Retrying data file read (attempt %d/%d)...\n", attempt, MAX_READ_ATTEMPTS);
            delay(200);
        }

        int chunkCount = readDataFileToChunksOnce(chunks, maxChunks, startOffset, outBytesRead, outReachedEOF);
        if (chunkCount >= 0) {
            DebugLog.printf("[Uploader] Read %u bytes into %d chunk(s) from offset %u%s.\n",
                (unsigned)*outBytesRead, chunkCount, (unsigned)startOffset, *outReachedEOF ? " (reached end of file)" : "");
            return chunkCount;
        }
    }

    DebugLog.println("[Uploader] Giving up after repeated data file read failures.");
    return -1;
}

// POSTs one chunk; the backend appends it to the persistent Drive file
// (isFirstChunk tells it whether to strip a leading header line, since only
// the first chunk of a batch can contain one). No file access — call only once
// WiFi is connected.
static bool uploadOneChunk(uint8_t *buffer, size_t size, bool isFirstChunk) {
    DebugLog.printf("[Uploader] Uploading chunk (%d bytes, first=%s)...\n", (int)size, isFirstChunk ? "true" : "false");

    String serverPath = String(SECRET_UPLOAD_SCRIPT_PATH) + "?filename=data.csv&first=" + (isFirstChunk ? "true" : "false");
    String fullUrl = "https://script.google.com" + serverPath;

    WiFiClientSecure client;
    client.setInsecure(); // Bypass strict Google certificate chains

    HTTPClient http;
    http.setTimeout(25000); // 25 seconds for slow cellular links
    // Handled manually below: Google Apps Script's /exec endpoint 302-redirects to a
    // signed googleusercontent.com URL, and HTTPClient can't reliably resend a
    // streamed file body when auto-following a redirect.
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

    bool success = false;

    if (http.begin(client, fullUrl)) {
        http.addHeader("Content-Type", "text/csv");

        int httpCode = http.sendRequest("POST", buffer, size);

        if (httpCode == HTTP_CODE_FOUND || httpCode == HTTP_CODE_MOVED_PERMANENTLY || httpCode == HTTP_CODE_TEMPORARY_REDIRECT) {
            // Google has already executed doPost() and computed the result by this point;
            // the redirect target just serves that result back and only accepts GET (no body).
            String redirectUrl = http.getLocation();
            http.end();

            if (redirectUrl.length() > 0) {
                DebugLog.println("[Uploader] Following redirect to execution result...");
                if (http.begin(client, redirectUrl)) {
                    httpCode = http.GET();
                } else {
                    DebugLog.println("[Uploader] Failed to initialize redirect connection handle.");
                }
            } else {
                DebugLog.println("[Uploader] Redirect response missing Location header.");
            }
        }

        if (httpCode > 0) {
            String response = http.getString();
            DebugLog.printf("[Uploader] Server response code: %d\n", httpCode);
            DebugLog.println("[Uploader] Response: " + response);

            success = response.indexOf("UPLOAD_SUCCESS") != -1;
            if (success) {
                DebugLog.println("[Uploader] Chunk archived to Google Drive.");
            }
        } else {
            DebugLog.printf("[Uploader] Transport layer failed: %s\n", http.errorToString(httpCode).c_str());
        }
        http.end();
    } else {
        DebugLog.println("[Uploader] Failed to initialize connection handle.");
    }

    return success;
}

// Uploads a sequence of already-read chunks, stopping at the first failure
// rather than skipping ahead (so a partial failure never leaves a gap in the
// uploaded data — this batch just gets retried from its starting offset next
// sync, at the cost of possible duplicate rows if some chunks had already
// landed). batchStartsAtFileBeginning should be true only when this batch's
// offset is 0 — only then can its first chunk possibly contain a CSV header
// for uploadOneChunk() to flag. Frees every chunk buffer before returning, on
// every path. Returns true only if every chunk was uploaded successfully.
static bool uploadChunksToGoogleDrive(UploadChunk *chunks, int chunkCount, bool batchStartsAtFileBeginning) {
    bool allOk = (WiFi.status() == WL_CONNECTED);
    if (!allOk) {
        DebugLog.println("[Uploader] Error: Wi-Fi disconnected.");
    }

    for (int i = 0; i < chunkCount; ++i) {
        if (allOk) {
            allOk = uploadOneChunk(chunks[i].data, chunks[i].length, batchStartsAtFileBeginning && i == 0);
        }
        free(chunks[i].data);
        chunks[i].data = nullptr;
    }

    return allOk;
}


void loop() {
	static uint32_t lastPrint = 0;

	// 1. Continuous high-speed CAN packet processing
	twai_message_t message;
	if (twai_receive(&message, 0) == ESP_OK) {
		if (message.extd) {
			processBmsMessage(message.identifier, message.data, message.data_length_code);
		}
	}
	logScheduler();

	// Serve dashboard / OTA requests from access point clients
	server.handleClient();
	ElegantOTA.loop();
	otaSafetyLoop();
	bleLoop();

	// 2. THE IDLE PROXIMITY ENGINE (Monitors home location arrival states)
	if (isPackIdle()) {
		if (!trackingZeroCurrent) {
			zeroCurrentStartTime = millis();
			trackingZeroCurrent = true;
			hasScannedThisIdleSession = false;
			DebugLog.print("Vehicle Idle...");
		}

		// If current stays at exactly 0.0A for 15 seconds straight, scan for garage network
		// Not while a fresh OTA image is unconfirmed: the sync takes the AP down
		// and blocks the loop, which would stop the dashboard visit that
		// confirms it and could run into the rollback deadline mid-sync.
		if (trackingZeroCurrent && (millis() - zeroCurrentStartTime >= 15000) && !hasScannedThisIdleSession && !otaPendingVerify && !bleOtaBusy()) {
			hasScannedThisIdleSession = true;

			DebugLog.println("\n[Idle Sensor] Vehicle stationary for 15s.");

			if (!LittleFS.exists(DATA_FILE_PATH)) {
				DebugLog.println("[Idle Sensor] No data file this session; nothing to upload.");
			} else {
				bleAbortTransfer(); // the sync reads, and may delete, the data file
				DebugLog.println("[Idle Sensor] Booting up Wi-Fi Radio Hardware...");

				// 1. Reactivate station mode cleanly without dropping credential buffers
				WiFi.mode(WIFI_STA);
				delay(400);
				WiFi.disconnect(false); // Soft reset channels only, leaves parameters safe!
				delay(300);

				DebugLog.println("[Idle Sensor] Scanning for Home Wi-Fi...");

				int networkCount = WiFi.scanNetworks();
				bool foundHome = false;

				for (int i = 0; i < networkCount; ++i) {
					if (WiFi.SSID(i) == String(home_ssid)) {
						foundHome = true;
						break;
					}
				}
				WiFi.scanDelete();

				if (!foundHome) {
					DebugLog.println("[Idle Sensor] Home network not spotted. Going dark.");
				} else {
					DebugLog.println("[Idle Sensor] Home Wi-Fi within range! Syncing full backlog, one batch at a time...");

					// Keep looping — read a batch (radio off), connect, upload it,
					// and if there's still more backlog, go straight into the
					// next batch — until the whole file is drained or something
					// stops progress. Deliberately unhurried: as long as the
					// vehicle stays parked here, blocking CAN reception a while
					// longer to fully catch up is an acceptable trade for never
					// losing logged rows to a capped per-visit sync.
					bool keepGoing = true;
					int batchNum = 0;
					const int MAX_BATCHES_PER_SESSION = 500; // safety backstop, not an expected ceiling

					while (keepGoing && batchNum < MAX_BATCHES_PER_SESSION) {
						batchNum++;

						// Radio off for the file read — already off from the scan
						// above on the first batch; a prior batch's upload left
						// it on, so later batches need to power it down again.
						WiFi.disconnect(true);
						WiFi.mode(WIFI_OFF);
						delay(200);

						if (logFile) { logFile.close(); } // release the handle before the reinit below
						UploadChunk pendingChunks[MAX_UPLOAD_CHUNKS];
						size_t syncStartOffset = readSyncOffset();
						size_t pendingBytesRead = 0;
						bool pendingReachedEOF = false;
						int pendingChunkCount = readDataFileToChunks(pendingChunks, MAX_UPLOAD_CHUNKS, syncStartOffset, &pendingBytesRead, &pendingReachedEOF);

						if (pendingChunkCount < 0) {
							DebugLog.println("[Idle Sensor] Read failed; will resume this backlog next sync.");
							break;
						}
						if (pendingChunkCount == 0) {
							// Nothing left to read — already fully synced (e.g. a
							// prior session finished but cleanup didn't run).
							if (pendingReachedEOF) {
								removeDataFile();
								DebugLog.println("[Idle Sensor] Data file was already fully synced; cleared.");
							}
							break;
						}

						// --- FORCE AN ABSOLUTE HARDWARE & STACK REBOOT OF THE RADIO ---
						WiFi.disconnect(true, true); // True #2 completely clears stored system credentials
						WiFi.mode(WIFI_OFF);         // Shut down native stack drivers completely
						delay(200);                  // Let registers drain completely

						WiFi.mode(WIFI_STA);         // Spin up a brand new, empty network profile instance
						delay(200);
						// ---------------------------------------------------------------

						DebugLog.printf("[Idle Sensor] Connecting to Home Router for batch %d...\n", batchNum);
						WiFi.begin(home_ssid, home_password);
						int connectAttempts = 0;

						while (WiFi.status() != WL_CONNECTED && connectAttempts < 20) {
							delay(500);
							DebugLog.print(".");
							connectAttempts++;
						}

						if (WiFi.status() != WL_CONNECTED) {
							DebugLog.println("\n[Idle Sensor] Lost the home connection mid-sync; will resume this backlog next sync.");
							for (int i = 0; i < pendingChunkCount; ++i) {
								if (pendingChunks[i].data) free(pendingChunks[i].data);
							}
							break;
						}
						DebugLog.print("\n[Idle Sensor] Connected! IP: ");
						DebugLog.println(WiFi.localIP());

						// EXECUTE THE SECURE SYNCHRONIZATION PIPELINE — pure network
						// I/O from here, the batch was already read into RAM above.
						bool uploadSucceeded = uploadChunksToGoogleDrive(pendingChunks, pendingChunkCount, syncStartOffset == 0); // frees chunks internally

						if (!uploadSucceeded) {
							DebugLog.println("[Idle Sensor] Upload failed; will resume this backlog next sync.");
							break;
						}

						size_t newOffset = syncStartOffset + pendingBytesRead;
						if (pendingReachedEOF) {
							removeDataFile(); // fully synced — next row logged starts a fresh file
							DebugLog.println("[Idle Sensor] Data file fully synced and cleared.");
							keepGoing = false;
						} else {
							writeSyncOffset(newOffset);
							DebugLog.printf("[Idle Sensor] Synced %u bytes so far this visit; more remains, continuing...\n", (unsigned)newOffset);
							// keepGoing stays true — loop straight into the next batch.
						}
					}
				}

				startAccessPoint(); // sync is done with home WiFi; bring the AP back
			}
		}
	} else {
		// Vehicle is drawing power or regen-braking! Reset tracking states instantly
		if (trackingZeroCurrent && !hasScannedThisIdleSession) {
			DebugLog.println(); // close off the "Vehicle Idle..." dot line
		}
		trackingZeroCurrent = false;
		if (hasScannedThisIdleSession) {
			startAccessPoint(); // no-op unless a sync left the radio off the AP
			hasScannedThisIdleSession = false;
		}
	}

	// 3. Keep-Alive Diagnostics print block
	if (millis() - lastPrint >= 1000) {
		lastPrint = millis();
		if (isPackIdle()) {
			if (!hasScannedThisIdleSession) {
				Serial.print(".");
			}
		} else {
			Serial.println("Waiting for CAN data... [Bike Moving]");
		}
	}
}
