/*
 * Dimplex Control: Dimplex Opti-myst bridge (tested on the Engine 56/600): ESP32 + NimBLE + MQTT (Home Assistant) + web control page.
 *
 * WHAT IT DOES
 *   - Pairs with the fireplace over BLE (passkey) and controls it: flame effect on/off, flame level F1-F6,
 *     heater on/off, setpoint, heater power low/high. It reads the internal temperature (register 0x0055).
 *   - Web interface http://dimplex-control.local/ with three pages in a menu: Main (Bluetooth, flame effect, heater,
 *     setpoint), Settings (flame level, heater power, volume, fireplace selection, factory reset) and Debug (raw
 *     registers, temperature history, CSV status log download, system info). Values refresh by themselves every 3 s.
 *   - MQTT with Home Assistant auto-discovery: fireplace (flame effect) switch, flame intensity, heater switch,
 *     setpoint number, Bluetooth link switch (release the link so the original remote can connect), plus read-only sensors (heater power, internal temperature, raw registers).
 *   - Temperature control in the bridge (see thermostat.h): the bridge can regulate the heater itself, on a room temperature
 *     that arrives over MQTT (dimplex/room_temperature/set) or on the sensor inside the fireplace, with hysteresis, a
 *     fail-safe time-out for the room temperature and a setpoint that is saved in flash. The mode is chosen on the Settings page.
 *   - Status LED(s): see "LED STATUS" below.
 *   - Volume (register 0x0076) is only offered on the Settings page, for models with a sound effect; it is not
 *     part of MQTT or the status log. See register-map.md.
 *
 * TASK LAYOUT (see task-architecture.md)
 *   loop()    core 1: web server only; never calls BLE or MQTT, so the page stays responsive.
 *   bleTask   core 0: the only code that calls NimBLE; executes queued commands, reads the fireplace every 5 s.
 *   mqttTask  core 0: the only code that calls PubSubClient; reconnects with backoff, publishes from the snapshot.
 *   ledTask   core 1: only drives the LED pin(s) from a few volatile status flags.
 *   Web and MQTT commands go through a queue to bleTask; state goes back through one mutex-protected snapshot.
 *
 * LED STATUS (onboard LED on GPIO 2; many ESP32 boards have one, the red power LED cannot be controlled)
 *   fast blink          setup portal 'Dimplex-Setup' is open
 *   1 flash + pause     no Wi-Fi
 *   2 flashes + pause   Wi-Fi ok, no MQTT broker
 *   3 flashes + pause   Wi-Fi and MQTT ok, no BLE link to the fireplace (connecting)
 *   slow blink (1 s)    all ok, but Bluetooth is released so the original remote can be used
 *   steady on           everything connected
 *   Optional: give LED_PIN_WIFI / LED_PIN_MQTT / LED_PIN_BLE a GPIO number for one external LED per
 *   connection: on = connected, blinking = trying, off = down / released.
 *
 * BLE (NimBLE): passkey pairing (default 064259 for this unit). Raw handles: 0x0040 effect/heater, 0x0014 heater,
 * 0x0018 setpoint, 0x0048 heater power, 0x0042 flame level, 0x0012 clock, 0x0087 init, see register-map.md.
 *
 * Board: ESP32 Dev Module.  Libraries: NimBLE-Arduino 2.x, PubSubClient, WiFiManager, built-in WiFi.
 *
 * CONFIG PORTAL (WiFiManager): no need to re-flash for WiFi/MQTT changes.
 *   - First boot (or Wi-Fi fails): starts an AP "Dimplex-Setup" (password "dimplex123").
 *   - Settings are saved to flash (NVS) and survive reboots and power loss.
 */
// Workaround for Arduino-ESP32 core 4.0: the core releases the BLE memory at boot unless a BLE library has registered
// through this header (NimBLE-Arduino issue 1199; fixed in NimBLE-Arduino master but not yet in a release). The header
// does not exist in older cores, so it is only included when present (see docs/design.md, known incompatibility).
#if defined(__has_include)
#if __has_include(<esp32-hal-alloc-ble-mem.h>)
#include <esp32-hal-alloc-ble-mem.h>
#define BLE_MEM_HEADER_INCLUDED 1
#endif
#endif

#include <WiFi.h>
#include <time.h>
#include <esp_sntp.h>      // sntp_set_time_sync_notification_cb(): moment of the last NTP sync
#include <ESPmDNS.h>
#include <WiFiManager.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WebServer.h>
#include <atomic>
#include <NimBLEDevice.h>
#include "esp_gap_ble_api.h"
#include <stdarg.h>
#include <esp_system.h>      // esp_reset_reason()
#include <esp_timer.h>       // esp_timer_get_time()
#include "icons.h"           // app icons for "install on the phone" (second tab in the Arduino IDE)
#include "thermostat.h"      // temperature control types and decision logic (third tab; plain C++, tested on a PC)
#if __has_include(<esp_arduino_version.h>)
#include <esp_arduino_version.h>   // ESP_ARDUINO_VERSION_STR: version of the ESP32 board package (core), for the version log
#endif
#if __has_include(<NimBLECppVersion.h>)
#include <NimBLECppVersion.h>      // NIMBLE_CPP_VERSION_MAJOR/MINOR/PATCH: version of the NimBLE-Arduino library
#endif
#include "waterwatch.h"      // low water detection on register 0x003c (plain C++, tested on a PC)
#include "heatertrip.h"      // heater switched off by the fireplace itself, e.g. over-temperature (plain C++, tested on a PC)
#include "schedule.h"        // weekly program: rules, validation, due moments (plain C++, tested on a PC)

// =====================================================================================================
// 1. SETTINGS
// =====================================================================================================

// ---- LED pins (-1 = not used) ----
#define LED_PIN_STATUS       2      // combined status LED (onboard LED of most ESP32 Dev boards)
#define LED_PIN_WIFI        -1      // optional external LED: Wi-Fi
#define LED_PIN_MQTT        -1      // optional external LED: MQTT broker
#define LED_PIN_BLE         -1      // optional external LED: fireplace (Bluetooth)
#define LED_ACTIVE_HIGH     true    // false if the LEDs are wired to 3V3 (on = pin low)

// ---- Fireplace identity (auto-detected by default; override in the setup portal) ----
// The bridge finds the fireplace by scanning for a BLE device whose advertised name contains "Dimplex"
// (they show up as "FI####<Dimplex>"). To pin a specific unit, enter its BLE address in the portal.
#define FIREPLACE_NAME_MATCH   "Dimplex"
#define DEFAULT_PASSKEY_TEXT   "064259"
static char cfg_fireplaceAddress[20] = "00:a0:50:04:75:d9";   // "" = auto-detect; otherwise a pinned BLE MAC
static char cfg_passkeyText[12]      = DEFAULT_PASSKEY_TEXT;
static uint32_t g_passkeyNumber      = 64259;                  // cfg_passkeyText as a number

// ---- MQTT settings (defaults; the setup portal overrides them and stores them in flash) ----
// >>> USE YOUR OWN MQTT CREDENTIALS <<<  The values below are the author's local broker account.
static char cfg_mqttHost[40]     = "homeassistant.local";   // IP, hostname, or *.local (mDNS)
static char cfg_mqttPort[6]      = "1883";
static char cfg_mqttUser[32]     = "dimplex";
static char cfg_mqttPassword[40] = "dimplex";

// ---- Timing ----
#define FIREPLACE_POLL_INTERVAL_MS   5000     // how often bleTask reads the registers (temperature etc.)
#define THERMOSTAT_INTERVAL_MS       1000     // how often bleTask runs the thermostat of the bridge (decision only; it switches when needed)
#define BLE_RETRY_INTERVAL_MS        5000     // pause between BLE connect attempts
#define MESSAGE_SHOW_TIME_MS         8000     // how long a result message stays on the web page
#define SLOW_WEB_REQUEST_US     1000000UL     // a web request that takes this long is written to the log
#define PAGE_REFRESH_MS              3000     // live block refresh interval
#define PAGE_REFRESH_BUSY_MS         1000     // ... while commands are running or the link is connecting
// Wi-Fi watchdog (see checkWifiConnection): what to do when the Wi-Fi connection stays away
#ifndef WIFI_RECONNECT_AFTER_MS
#define WIFI_RECONNECT_AFTER_MS      30000    // Wi-Fi down this long: ask for a new connection, then again every 30 s
#define WIFI_FULL_RECONNECT_AFTER_MS 300000   // ... 5 minutes: drop the connection and start again with the saved network
#define WIFI_RESTART_AFTER_MS        600000   // ... 10 minutes: restart the bridge
#endif

Preferences g_prefs;
WiFiManager g_wifiManager;
WiFiManagerParameter param_mqttHost("host", "MQTT broker (IP or hostname, e.g. homeassistant.local)", cfg_mqttHost, 40);
WiFiManagerParameter param_mqttPort("port", "MQTT port", cfg_mqttPort, 6);
WiFiManagerParameter param_mqttUser("user", "MQTT username", cfg_mqttUser, 32);
WiFiManagerParameter param_mqttPassword("pass", "MQTT password", cfg_mqttPassword, 40);
// Fireplace picker: a <select> filled from a BLE scan when the portal opens (fills the address field below).
static char g_portalScanHtml[1400] = "";
WiFiManagerParameter param_scanList(g_portalScanHtml);
WiFiManagerParameter param_fireplaceAddress("fpaddr", "Fireplace BLE address (blank = auto-detect)", cfg_fireplaceAddress, 19);
WiFiManagerParameter param_passkey("pkey", "Pairing passkey", cfg_passkeyText, 11);

// ---- MQTT topics (unchanged names, so existing Home Assistant history stays) ----
static const char *TOPIC_AVAILABILITY       = "dimplex/status";
static const char *TOPIC_POWER_SET          = "dimplex/power/set";          // flame effect ON/OFF (OFF also switches the heater off)
static const char *TOPIC_POWER_STATE        = "dimplex/power/state";
static const char *TOPIC_FLAME_LEVEL_SET    = "dimplex/level/set";          // 1..6
static const char *TOPIC_FLAME_LEVEL_STATE  = "dimplex/level/state";
static const char *TOPIC_VOLUME_SET         = "dimplex/volume/set";         // 0..6 (0 = sound off)
static const char *TOPIC_VOLUME_STATE       = "dimplex/volume/state";
static const char *TOPIC_SOUND_SET          = "dimplex/sound/set";          // ON = last volume above 0 (or 3), OFF = volume 0
static const char *TOPIC_SOUND_STATE        = "dimplex/sound/state";
static const char *TOPIC_HEATER_SET         = "dimplex/heater/set";         // ON/OFF
static const char *TOPIC_HEATER_STATE       = "dimplex/heater/state";       // the Heater switch: heater on (0x0014 byte0, bit 0x04 clear); with bridge control: the user's wish for heating
static const char *TOPIC_HEATER_ELEMENT_STATE = "dimplex/heater_element/state"; // ON/OFF: the heating element of the fireplace is really on (0x0014), also with bridge control
static const char *TOPIC_SETPOINT_SET       = "dimplex/setpoint/set";       // degrees C (15..30), only while the heater is on
static const char *TOPIC_SETPOINT_STATE     = "dimplex/setpoint/state";     // 0x0018, non-zero only while the heater is on
static const char *TOPIC_BLE_SET            = "dimplex/ble/set";            // ON = bridge connects to the fireplace, OFF = release the link (remote can connect)
static const char *TOPIC_PROGRAM_SET         = "dimplex/program/set";        // ON/OFF: the weekly program as a whole
static const char *TOPIC_PROGRAM_STATE       = "dimplex/program/state";
static const char *TOPIC_BLE_STATE          = "dimplex/ble/state";          // ON/OFF: whether the bridge is allowed to hold the BLE link
static const char *TOPIC_HEATER_POWER_STATE = "dimplex/heater_power/state"; // low/high (0x0048: 01 = 0.9 kW, 03 = 1.8 kW); `None` for any other value
static const char *TOPIC_HEATER_POWER_SET   = "dimplex/heater_power/set";   // low / high (any case)
static const char *TOPIC_TEMPERATURE_STATE  = "dimplex/temperature/state";  // 0x0055: byte1 = degrees, byte2 = tenths
static const char *TOPIC_LOW_WATER_STATE    = "dimplex/low_water/state";    // ON = the mist maker is dry (empty tank), derived from 0x003c (waterwatch.h)
static const char *TOPIC_RAW_STATE          = "dimplex/raw/state";          // diagnostics: raw bytes of the interesting registers
static const char *TOPIC_DIAG_STATE         = "dimplex/diag/state";         // JSON with restart reason, uptime, memory, signal ... (every 60 s)
static const char *TOPIC_ROOM_TEMPERATURE_SET = "dimplex/room_temperature/set";   // room temperature in degrees C, e.g. 21.3 (plain number, publish WITHOUT retain)
static const char *TOPIC_CONTROL_MODE_STATE = "dimplex/control_mode/state"; // text: which temperature control is selected on the web page
static const char *TOPIC_THERMOSTAT_STATE   = "dimplex/thermostat/state";   // text: heating / target reached / no room temperature / off / not used

WiFiClient g_wifiClient;                  // owned by mqttTask
PubSubClient g_mqttClient(g_wifiClient);  // owned by mqttTask: no other task may call it
WebServer g_webServer(80);                // owned by loop(): http://dimplex-control.local/
static bool g_webStarted = false;

// =====================================================================================================
// 2. SHARED DATA BETWEEN THE TASKS (command queue + state snapshot)
// =====================================================================================================
// Commands go web/MQTT -> bleTask through one queue. State goes bleTask -> web/MQTT through one snapshot that is
// protected by a mutex. The mutex is only held while copying, never during a BLE or network call.

enum CommandType : uint8_t { CMD_FLAME_EFFECT, CMD_HEATER, CMD_HEATER_POWER, CMD_SETPOINT, CMD_SETPOINT_DELTA,
                             CMD_FLAME_LEVEL, CMD_VOLUME, CMD_BLE_RELEASE, CMD_BLE_RESUME,
                             CMD_SCAN, CMD_APPLY_SETTINGS, CMD_FACTORY_RESET, CMD_CONTROL_MODE, CMD_APPLY_THERMOSTAT, CMD_SET_HAS_SOUND, CMD_APPLY_AUTOPOWER };
enum CommandSource : uint8_t { SOURCE_WEB = 0, SOURCE_MQTT = 1, SOURCE_SCHEDULE = 2 };
struct Command { CommandType type; int16_t argument; CommandSource source; };
static QueueHandle_t g_commandQueue = nullptr;
static SemaphoreHandle_t g_snapshotMutex = nullptr;
static volatile bool g_commandRunning = false;             // bleTask is executing a command right now
static std::atomic<uint32_t> g_commandsQueued(0);          // commands accepted into the queue so far
static std::atomic<uint32_t> g_commandsCompleted(0);       // commands bleTask has finished (and put the result in the snapshot)

#define HISTORY_SIZE 120
struct StatusSample {                       // one row of the temperature table and the /csv log
  uint32_t uptimeSec, epoch;                // uptime in seconds, unix time (0 = no NTP time yet)
  char temperatureText[8], temperatureRaw[8];   // "21.5" and the raw bytes of 0x0055
  uint8_t control0, control1, heater0, heaterPower, flameLevel;   // 0x0040 (2 bytes), 0x0014 byte 0, 0x0048, 0x0042
  uint16_t setpoint, unknown3c;             // 0x0018, 0x003c
  uint8_t unknown63[2];                     // 0x0063
  uint8_t extra51[2], extra26, extra36[2], extra24;   // 0x0051, 0x0026, 0x0036, 0x0024: registers we only watch
};
struct ScanEntry { char name[28]; char address[20]; int rssi; };   // one fireplace found by a BLE scan
#define SCAN_MAX 8
// Everything the web page and MQTT need. Plain data only (memcpy-able), no String.
// What the fireplace says about itself (read-only registers, read once per connection): see docs/register-map.md section 7.
struct FireplaceIdent {
  bool known;
  char name[24], firmware[12], serial[12];     // model name (device name without "<Dimplex>"), firmware version, serial number
  uint8_t hardware, reg200b[2];                // 0x2009 (hardware revision?) and 0x200b (unknown), kept to compare units
  uint16_t volumeHandle, initHandle;           // where this unit has the volume and handshake registers (they differ between units)
};
struct SharedState {
  bool valid, connected, ready, bleEnabled, haveTarget;
  uint8_t regControl[2], regHeater[2], regHeaterPower, flameLevel, volume, regTemperature[3], regUnknown3c[3], regUnknown63[2];
  uint8_t regExtra51[2], regExtra26, regExtra36[2], regExtra24;   // registers we only watch (not understood yet)
  bool lowWater;                             // the mist maker is dry (waterwatch.h)
  bool heaterTrip; int heaterTripTempTenths, heaterTripSetpoint;   // the fireplace switched the heater off by itself (heatertrip.h)
  int connectFailures, connectError;         // failed connect attempts since the last success, and the error code of the last one
  FireplaceIdent ident;                      // model, firmware, serial (kept after a disconnect)
  bool hasSound;                             // setting: this fireplace has a sound effect (Volume and Sound are offered)
  int setpoint, setpointMin, setpointMax;
  // temperature control in the bridge (thermostat.h)
  uint8_t controlMode, thermostatState;      // ControlMode, ThermostatState
  bool thermostatWanted;                     // the user wants heating (in a bridge mode this is what the Heater switch shows)
  int bridgeSetpoint;                        // setpoint of the bridge's own control, saved in flash
  ThermostatSettings thermo;                 // margins and time-out
  AutoPowerSettings autoPower;               // Auto heater power: setting and limits
  bool autoPowerActive; int autoShortfallTenths; bool autoShortfallValid;   // Auto is on and the mode has a sensor; the last shortfall
  int controlTempTenths; bool controlTempValid;   // temperature used by the last decision (tenths of a degree)
  char targetAddress[20];                    // fireplace we are connected to / will connect to
  char configuredAddress[20], passkeyText[12];   // selected fireplace ("" = auto-detect) and passkey, as saved
  ScanEntry scan[SCAN_MAX]; int scanCount; bool scanning; uint32_t scanFinishedMs;   // result of the last scan
  char message[96]; uint32_t messageTimeMs;  // last result message of the BLE task and when it was set
  uint32_t lastReadMs;                       // millis() of the last successful register read
  StatusSample history[HISTORY_SIZE]; int historyCount, historyHead; float tempMin, tempMax; uint32_t lastTempChangeMs;
};
static SharedState g_shared;                       // written by bleTask under g_snapshotMutex
static volatile uint32_t g_sharedVersion = 0;      // incremented on every update of g_shared
static volatile uint32_t g_bleReadyCount = 0;      // incremented every time the BLE link becomes ready (MQTT republishes everything)
static SharedState g_webSnapshot;                  // private copy, used by loop() only
static SharedState g_mqttSnapshot;                 // private copy, used by mqttTask only

// Diagnostics shown on the web page (each is written by one task only).
static volatile uint32_t g_loopGapMaxUs = 0, g_webRequestMaxUs = 0, g_mqttFailCount = 0, g_commandsDropped = 0;
static volatile uint32_t g_bleStackFree = 0, g_mqttStackFree = 0;
static volatile bool g_mqttUp = false;
static volatile bool g_portalOpen = false;         // the 'Dimplex-Setup' portal is open (for the LED)
static volatile uint32_t g_wifiDrops = 0, g_wifiLastOutageSeconds = 0;   // Wi-Fi outages since the start, duration of the last one (loop() writes)

// NOTE for the Arduino IDE: it inserts automatic function prototypes before the FIRST function in this file. All types
// (struct / enum) must therefore be defined above the first function, otherwise the build fails with "does not name a type".
// Types used by the web feedback (see "feedback for pressed buttons" further down):
enum AwaitedControl { AW_BLE, AW_EFFECT, AW_HEATER, AW_HEATER_POWER, AW_SETPOINT, AW_FLAME_LEVEL, AW_VOLUME, AW_CONTROL_MODE, AW_COUNT };
struct AwaitedValue { bool active; int target; uint32_t sinceMs; };

// ---- crash diagnostics: a small log that survives a restart ----
// The last log lines and the last step of each task are kept in RTC memory. That memory keeps its content over a crash,
// watchdog reset or software restart (not over a power loss). After a restart the previous session's lines are shown on the
// Debug page, at /log and in Home Assistant, so a crash can be investigated without a USB cable.
#define LOG_RING_LINES        30
#define LOG_RING_LINE_LENGTH  96
#define STEP_TEXT_LENGTH      48
#define RTC_LOG_MAGIC         0xD1A7C0DEu
struct RtcLog {
  uint32_t magic;                                     // RTC_LOG_MAGIC while the content is valid
  uint32_t head, count;                               // next line to write, number of stored lines
  uint32_t plannedRestart;                            // RTC_LOG_MAGIC when this restart was requested by us (restartDevice)
  char plannedReason[STEP_TEXT_LENGTH];               // why we asked for it
  char bleStep[STEP_TEXT_LENGTH], mqttStep[STEP_TEXT_LENGTH], webStep[STEP_TEXT_LENGTH];   // what each task was doing last
  char lines[LOG_RING_LINES][LOG_RING_LINE_LENGTH];
  uint32_t magicEnd;
};
static RTC_NOINIT_ATTR RtcLog g_rtcLog;
static SemaphoreHandle_t g_logMutex = nullptr;        // protects the ring (logLine is called from several tasks)
// What the previous session left behind (filled once at boot by startDiagnosticsSession()).
static char g_previousLog[LOG_RING_LINES * (LOG_RING_LINE_LENGTH + 1) + 1] = "";
static char g_previousBleStep[STEP_TEXT_LENGTH] = "", g_previousMqttStep[STEP_TEXT_LENGTH] = "", g_previousWebStep[STEP_TEXT_LENGTH] = "";
static bool g_previousLogValid = false;
static char g_restartReason[96] = "unknown";          // why the bridge started (shown on the Debug page and in Home Assistant)
static uint32_t g_bootCount = 0;                      // number of starts since the last factory reset

// =====================================================================================================
// LOGGING
// =====================================================================================================
// Write one line to the serial terminal as "[<ms since boot> ms] [<tag>] <message>". Use this instead of
// Serial.print* so every line has a timestamp. The line is built first and written in one piece, so lines from
// different tasks do not get mixed up. `format` works like printf; no newline needed.
static void logLine(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void logLine(const char *tag, const char *format, ...) {
  char message[240];
  va_list arguments; va_start(arguments, format);
  vsnprintf(message, sizeof(message), format, arguments);
  va_end(arguments);
  char line[290];
  snprintf(line, sizeof(line), "[%lu ms] [%s] %s", (unsigned long) millis(), tag, message);
  Serial.println(line);
  if (g_logMutex && g_rtcLog.magic == RTC_LOG_MAGIC) {                       // keep the line in the restart-proof ring
    xSemaphoreTake(g_logMutex, portMAX_DELAY);
    strlcpy(g_rtcLog.lines[g_rtcLog.head], line, LOG_RING_LINE_LENGTH);
    g_rtcLog.head = (g_rtcLog.head + 1) % LOG_RING_LINES;
    if (g_rtcLog.count < LOG_RING_LINES) g_rtcLog.count = g_rtcLog.count + 1;
    xSemaphoreGive(g_logMutex);
  }
}

// ---- crash diagnostics: steps, restart reason, previous session ----
// Remember what a task is doing right now. If the bridge crashes, the last step of each task is shown after the restart.
static inline void setBleStep(const char *text)  { strlcpy(g_rtcLog.bleStep, text, sizeof(g_rtcLog.bleStep)); }
static inline void setMqttStep(const char *text) { strlcpy(g_rtcLog.mqttStep, text, sizeof(g_rtcLog.mqttStep)); }
static inline void setWebStep(const char *text)  { strlcpy(g_rtcLog.webStep, text, sizeof(g_rtcLog.webStep)); }

// Write the lines of a ring as text, oldest first, one per line. Returns the text length.
static size_t joinRingLines(const RtcLog &log, char *out, size_t outSize) {
  size_t length = 0;
  out[0] = 0;
  for (uint32_t i = 0; i < log.count; i++) {
    uint32_t index = (log.head + LOG_RING_LINES - log.count + i) % LOG_RING_LINES;
    size_t lineLength = strnlen(log.lines[index], LOG_RING_LINE_LENGTH);
    if (length + lineLength + 2 > outSize) break;
    memcpy(out + length, log.lines[index], lineLength); length += lineLength;
    out[length++] = '\n'; out[length] = 0;
  }
  return length;
}
// Human readable text for the reason of the last reset.
static const char *resetReasonText(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON:   return "Power on";
    case ESP_RST_EXT:       return "External reset pin";
    case ESP_RST_SW:        return "Software restart";
    case ESP_RST_PANIC:     return "Crash (panic / exception)";
    case ESP_RST_INT_WDT:   return "Interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "Task watchdog";
    case ESP_RST_WDT:       return "Other watchdog";
    case ESP_RST_DEEPSLEEP: return "Deep sleep wake-up";
    case ESP_RST_BROWNOUT:  return "Brownout (supply voltage too low)";
    default:                return "Unknown";
  }
}
// First thing at boot: save what the previous session left in RTC memory (last log lines, last steps), work out why the
// bridge restarted, count the start and begin a fresh ring for this session.
static void startDiagnosticsSession() {
  g_logMutex = xSemaphoreCreateMutex();
  esp_reset_reason_t reason = esp_reset_reason();
  bool valid = g_rtcLog.magic == RTC_LOG_MAGIC && g_rtcLog.magicEnd == RTC_LOG_MAGIC && g_rtcLog.head < LOG_RING_LINES && g_rtcLog.count <= LOG_RING_LINES;
  g_previousLogValid = valid && g_rtcLog.count > 0;
  bool planned = valid && g_rtcLog.plannedRestart == RTC_LOG_MAGIC;
  if (valid) {
    joinRingLines(g_rtcLog, g_previousLog, sizeof(g_previousLog));
    strlcpy(g_previousBleStep, g_rtcLog.bleStep, sizeof(g_previousBleStep));
    strlcpy(g_previousMqttStep, g_rtcLog.mqttStep, sizeof(g_previousMqttStep));
    strlcpy(g_previousWebStep, g_rtcLog.webStep, sizeof(g_previousWebStep));
  }
  if (reason == ESP_RST_SW && planned) snprintf(g_restartReason, sizeof(g_restartReason), "Software restart: %s", g_rtcLog.plannedReason);
  else if (reason == ESP_RST_SW)       snprintf(g_restartReason, sizeof(g_restartReason), "Software restart (not requested from the web page)");
  else                                 snprintf(g_restartReason, sizeof(g_restartReason), "%s", resetReasonText(reason));
  memset(&g_rtcLog, 0, sizeof(g_rtcLog));                // fresh ring for this session
  g_rtcLog.magic = g_rtcLog.magicEnd = RTC_LOG_MAGIC;
  g_prefs.begin("cfg", false); g_bootCount = g_prefs.getUInt("boots", 0) + 1; g_prefs.putUInt("boots", g_bootCount); g_prefs.end();
}
// Restart on purpose and remember why, so the next start can tell it was not a crash.
static void restartDevice(const char *why) {
  strlcpy(g_rtcLog.plannedReason, why, sizeof(g_rtcLog.plannedReason));
  g_rtcLog.plannedRestart = RTC_LOG_MAGIC;
  logLine("boot", "restarting: %s", why);
  ESP.restart();
}

// Copy the shared snapshot into a private copy (the only way readers look at it).
static void copySnapshot(SharedState &destination) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY); memcpy(&destination, &g_shared, sizeof(SharedState)); xSemaphoreGive(g_snapshotMutex);
}
static inline bool isFlameEffectOn(const SharedState &s) { return s.valid && s.regControl[0] != 0; }
static inline bool isHeaterOn(const SharedState &s)      { return s.valid && s.regControl[0] != 0 && (s.regHeater[0] & 0x04) == 0; }
// What the Heater switch (web page and Home Assistant) shows. Without bridge control that is the real state of the heater.
// With bridge control it is the user's wish: the bridge may switch the heater off for a while because the temperature was
// reached, and the switch should then still read "on" (the thermostat status says what is happening).
static inline bool isHeaterSwitchOn(const SharedState &s) {
  if (s.controlMode == CONTROL_FIREPLACE) return isHeaterOn(s);
  return s.valid && s.regControl[0] != 0 && s.thermostatWanted;
}
// The setpoint the user is working with: the bridge's own setpoint in a bridge mode, otherwise the fireplace's setpoint.
static inline int displayedSetpoint(const SharedState &s) { return s.controlMode == CONTROL_FIREPLACE ? s.setpoint : s.bridgeSetpoint; }

// New fireplace settings entered on the web page. loop() stages them here (under the mutex); bleTask validates
// and applies them (CMD_APPLY_SETTINGS), so the settings variables are only changed by one task.
static char g_pendingAddress[24] = "", g_pendingPasskey[16] = "";
static bool g_pendingHasAddress = false, g_pendingHasPasskey = false;
static void stagePendingSettings(const String &address, bool hasAddress, const String &passkey, bool hasPasskey) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  strlcpy(g_pendingAddress, address.c_str(), sizeof(g_pendingAddress)); g_pendingHasAddress = hasAddress;
  strlcpy(g_pendingPasskey, passkey.c_str(), sizeof(g_pendingPasskey)); g_pendingHasPasskey = hasPasskey;
  xSemaphoreGive(g_snapshotMutex);
}

// Put a command in the queue for bleTask. Never blocks. Returns false when the queue is full.
static bool queueCommand(CommandType type, int argument, CommandSource source) {
  Command c = { type, (int16_t) argument, source };
  if (!g_commandQueue || xQueueSend(g_commandQueue, &c, 0) != pdTRUE) { g_commandsDropped = g_commandsDropped + 1; return false; }
  g_commandsQueued++;
  return true;
}

// ---- room temperature from MQTT (for the control mode "room sensor") ----
// mqttTask stores every valid value here; bleTask (the thermostat) and loop() (the web page) read it. Both sides use the
// snapshot mutex for the few microseconds it takes to copy three numbers.
static int g_roomTempTenths = 0;                 // last valid value in tenths of a degree
static uint32_t g_roomTempReceivedMs = 0;        // millis() when it arrived
static bool g_roomTempKnown = false;             // a valid value has arrived since the start
static void storeRoomTemperature(int tenths) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  g_roomTempTenths = tenths; g_roomTempReceivedMs = millis(); g_roomTempKnown = true;
  xSemaphoreGive(g_snapshotMutex);
}
// Latest room temperature and its age. Returns false when no valid value has arrived yet.
static bool readRoomTemperature(int &tenths, uint32_t &ageMs) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  bool known = g_roomTempKnown; tenths = g_roomTempTenths; ageMs = millis() - g_roomTempReceivedMs;
  xSemaphoreGive(g_snapshotMutex);
  return known;
}

// New thermostat settings entered on the web page (margins in tenths of a degree, time-out in minutes). loop() stages them here;
// bleTask validates and applies them (CMD_APPLY_THERMOSTAT), so the settings are only changed by one task.
static int g_pendingThermostat[5] = {0, 0, 0, 0, 0};   // external off, external on, internal off, internal on, time-out
static bool g_pendingThermostatValid = false;
static int g_pendingAutoPower[3] = {0, 0, 0};            // on (0/1), high limit, low limit (tenths)
static bool g_pendingAutoPowerValid = false;
static void stageAutoPowerSettings(const int values[3]) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  for (int i = 0; i < 3; i++) g_pendingAutoPower[i] = values[i];
  g_pendingAutoPowerValid = true;
  xSemaphoreGive(g_snapshotMutex);
}
static void stageThermostatSettings(const int values[5]) {
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  for (int i = 0; i < 5; i++) g_pendingThermostat[i] = values[i];
  g_pendingThermostatValid = true;
  xSemaphoreGive(g_snapshotMutex);
}

// =====================================================================================================
// 3. BLE STATE (private to bleTask; the NimBLE callbacks only touch the volatile flags)
// =====================================================================================================
static NimBLEClient *g_bleClient = nullptr;
static NimBLERemoteCharacteristic *g_chControl = nullptr, *g_chFlameLevel = nullptr, *g_chClock = nullptr, *g_chInit = nullptr;
static NimBLERemoteCharacteristic *g_chHeater = nullptr, *g_chSetpoint = nullptr, *g_chHeaterPower = nullptr, *g_chTemperature = nullptr;
static NimBLERemoteCharacteristic *g_chUnknown3c = nullptr, *g_chUnknown63 = nullptr, *g_chExtra51 = nullptr, *g_chExtra26 = nullptr, *g_chExtra36 = nullptr, *g_chExtra24 = nullptr, *g_chSetpointLimits = nullptr, *g_chVolume = nullptr;
static volatile bool g_bleConnected = false, g_blePaired = false;
static volatile bool g_bleReady = false, g_initSent = false;
static volatile bool g_bleEnabled = true;       // false = link released so the original remote can connect
static volatile bool g_clockSet = false;        // fireplace clock written (with real time) on this connection
static volatile bool g_registersRead = false;   // readFireplaceState() has read the registers on this connection
static volatile bool g_limitsRead = false;
static uint32_t g_lastConnectAttemptMs = 0;
static bool g_haveTarget = false;               // g_targetAddress holds a resolved address
static NimBLEAddress g_targetAddress;           // the fireplace we connect to (pinned or auto-detected)
static char g_detectedAddress[20] = "";         // last auto-detected address, remembered in NVS
static bool g_ntpStarted = false;               // loop() only

// ---- live state of the fireplace (filled by readFireplaceState(), copied to g_shared by publishSnapshot()) ----
static uint8_t g_regControl[2] = {0, 0}, g_regHeater[2] = {0, 0}, g_regHeaterPower = 0;
static uint8_t g_regTemperature[3] = {0, 0, 0}, g_regUnknown3c[3] = {0, 0, 0}, g_regUnknown63[2] = {0, 0};
static uint8_t g_regExtra51[2] = {0, 0}, g_regExtra26 = 0, g_regExtra36[2] = {0, 0}, g_regExtra24 = 0;   // watched only: 0x0051, 0x0026, 0x0036, 0x0024
static uint8_t g_flameLevel = 0, g_volume = 0;
static FireplaceIdent g_ident = {};               // written by bleTask
static volatile int g_connectFailures = 0, g_connectError = 0;   // bleTask writes; shown on the Main page while connecting
static volatile bool g_hasSound = false;          // flash key "sound": Volume and Sound are only offered when this is set (default off)
static WaterWatch g_waterWatch = {};            // low water detection on 0x003c (bleTask only)
static HeaterTrip g_heaterTrip = {};                  // heater switched off by the fireplace itself (bleTask only)

// ---- weekly program (docs/design.md section 5.7). The rules are owned by loop(); mqttTask only reads g_programOn. ----
static ScheduleRule g_rules[SCHEDULE_MAX_RULES];
static int g_ruleCount = 0;
static volatile bool g_programOn = true;         // the program as a whole (flash "prog"/"on"); on by default so that new rules work
static volatile int8_t g_programSetRequest = -1; // 0/1 from MQTT, applied by loop()
static char g_timeZone[48] = "CET-1CEST,M3.5.0,M10.5.0/3";   // POSIX TZ string (flash "prog"/"tz")
static int g_setpoint = 0;                      // 0x0018 (0 while the heater is off)
static int g_setpointMin = 15, g_setpointMax = 30;   // replaced by the limits read from 0x001e
static String g_message = "";                   // result of the last action; shown on the web page for a few seconds
static uint32_t g_messageTimeMs = 0;
static volatile bool g_messageDirty = false;
static uint32_t g_lastReadMs = 0;
static ScanEntry g_scanEntries[SCAN_MAX]; static int g_scanCount = 0; static bool g_scanning = false; static uint32_t g_scanFinishedMs = 0;
static StatusSample g_history[HISTORY_SIZE]; static int g_historyCount = 0, g_historyHead = 0;
static float g_tempMin = 999, g_tempMax = -999;
static uint32_t g_lastTempChangeMs = 0, g_lastHistoryLogMs = 0;
static bool g_temperatureFresh = false;         // the last read of 0x0055 succeeded

// ---- temperature control in the bridge (see thermostat.h) ----
static ControlMode g_controlMode = CONTROL_FIREPLACE;   // saved in flash (key "ctlmode"); default: the fireplace regulates
static AutoPowerSettings g_autoPower = AUTOPOWER_DEFAULT_SETTINGS;   // Auto heater power, saved in flash
static int g_autoShortfallTenths = 0; static bool g_autoShortfallValid = false; static uint32_t g_autoPowerRetryAtMs = 0;
static ThermostatSettings g_thermo = THERMOSTAT_DEFAULT_SETTINGS;   // margins and time-out, saved in flash
static int g_bridgeSetpoint = 21;               // setpoint of the bridge's own control, saved in flash (key "bsetp")
static bool g_thermostatWanted = false;         // the user wants heating (Heater switch on) in a bridge mode
static bool g_thermostatStartRule = false;      // the next decision is a start: heat while below the setpoint
static ThermostatState g_thermostatState = THERMO_INACTIVE;
static int g_controlTempTenths = 0; static bool g_controlTempValid = false;   // temperature of the last decision
static uint32_t g_thermostatRetryAtMs = 0;      // after a switch that was not confirmed: do not try again before this time (0 = no wait)
static uint32_t g_setpointSyncRetryAtMs = 0;    // the same for writing the setpoint to the fireplace
static bool g_thermostatDirty = false;          // something the pages show has changed: publish a new snapshot

static void readFireplaceState();

// Change the thermostat state; the snapshot is published by bleTask's loop when the state has changed.
static void setThermostatState(ThermostatState state) {
  if (state != g_thermostatState) { g_thermostatState = state; g_thermostatDirty = true; }
}

// Remember a one-line result for the web page and the serial log.
static void setMessage(const String &text) { g_message = text; g_messageTimeMs = millis(); g_messageDirty = true; }

// Copy bleTask's private state into the shared snapshot. Called by bleTask whenever something changed.
static void publishSnapshot() {
  char target[20] = "";
  if (g_haveTarget) strlcpy(target, g_targetAddress.toString().c_str(), sizeof(target));   // before taking the lock
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  SharedState &s = g_shared;
  s.valid = g_registersRead; s.connected = g_bleConnected; s.ready = g_bleReady; s.bleEnabled = g_bleEnabled;
  s.haveTarget = g_haveTarget; strlcpy(s.targetAddress, target, sizeof(s.targetAddress));
  memcpy(s.regControl, g_regControl, 2); memcpy(s.regHeater, g_regHeater, 2); memcpy(s.regTemperature, g_regTemperature, 3);
  memcpy(s.regUnknown3c, g_regUnknown3c, 3); memcpy(s.regUnknown63, g_regUnknown63, 2);
  memcpy(s.regExtra51, g_regExtra51, 2); s.regExtra26 = g_regExtra26; memcpy(s.regExtra36, g_regExtra36, 2); s.regExtra24 = g_regExtra24; s.lowWater = g_waterWatch.lowWater;
  s.heaterTrip = g_heaterTrip.tripped; s.heaterTripTempTenths = g_heaterTrip.tripTempTenths; s.heaterTripSetpoint = g_heaterTrip.tripSetpoint;
  s.regHeaterPower = g_regHeaterPower; s.flameLevel = g_flameLevel; s.volume = g_volume; s.ident = g_ident; s.hasSound = g_hasSound; s.connectFailures = g_connectFailures; s.connectError = g_connectError; s.setpoint = g_setpoint;
  strlcpy(s.configuredAddress, cfg_fireplaceAddress, sizeof(s.configuredAddress)); strlcpy(s.passkeyText, cfg_passkeyText, sizeof(s.passkeyText));
  memcpy(s.scan, g_scanEntries, sizeof(g_scanEntries)); s.scanCount = g_scanCount; s.scanning = g_scanning; s.scanFinishedMs = g_scanFinishedMs;
  s.setpointMin = g_setpointMin; s.setpointMax = g_setpointMax; s.lastReadMs = g_lastReadMs;
  if (g_messageDirty) { strlcpy(s.message, g_message.c_str(), sizeof(s.message)); s.messageTimeMs = g_messageTimeMs; g_messageDirty = false; }
  memcpy(s.history, g_history, sizeof(g_history)); s.historyCount = g_historyCount; s.historyHead = g_historyHead;
  s.tempMin = g_tempMin; s.tempMax = g_tempMax; s.lastTempChangeMs = g_lastTempChangeMs;
  s.controlMode = g_controlMode; s.thermostatState = g_thermostatState; s.thermostatWanted = g_thermostatWanted;
  s.bridgeSetpoint = g_bridgeSetpoint; s.thermo = g_thermo; s.autoPower = g_autoPower; s.autoPowerActive = g_autoPower.enabled && g_controlMode != CONTROL_FIREPLACE; s.autoShortfallTenths = g_autoShortfallTenths; s.autoShortfallValid = g_autoShortfallValid; s.controlTempTenths = g_controlTempTenths; s.controlTempValid = g_controlTempValid;
  g_thermostatDirty = false;
  g_sharedVersion = g_sharedVersion + 1;
  xSemaphoreGive(g_snapshotMutex);
}

// =====================================================================================================
// 4. SETTINGS IN FLASH
// =====================================================================================================

// Turn the passkey text into a number (6-digit legacy passkey); falls back to the default for bad input.
static void parsePasskey() {
  unsigned long k = strtoul(cfg_passkeyText, nullptr, 10);
  g_passkeyNumber = (k > 0 && k <= 999999) ? (uint32_t) k : 64259;
}
// Weekly program and time zone: own namespace "prog" and own Preferences object, because loop() writes them while bleTask uses g_prefs.
static void loadProgram() {
  Preferences p; p.begin("prog", true);
  String tz = p.getString("tz", g_timeZone);
  if (tz.length() > 2 && tz.length() < sizeof(g_timeZone)) strlcpy(g_timeZone, tz.c_str(), sizeof(g_timeZone));
  g_programOn = p.getBool("on", true);
  uint8_t blob[SCHEDULE_BLOB_SIZE]; size_t got = p.getBytes("rules", blob, sizeof(blob));
  g_ruleCount = got ? scheduleDecode(blob, got, g_rules) : 0;
  p.end();
}
static void saveProgramRules() {
  uint8_t blob[SCHEDULE_BLOB_SIZE]; scheduleEncode(g_rules, g_ruleCount, blob);
  Preferences p; p.begin("prog", false); p.putBytes("rules", blob, sizeof(blob)); p.end();
}
static void saveProgramOn() { Preferences p; p.begin("prog", false); p.putBool("on", g_programOn); p.end(); }
static void saveTimeZone() { Preferences p; p.begin("prog", false); p.putString("tz", g_timeZone); p.end(); }
// Read all settings from flash. A value that was never saved keeps its default from section 1.
static void loadSettings() {
  g_prefs.begin("cfg", true);
  strlcpy(cfg_mqttHost, g_prefs.getString("host", cfg_mqttHost).c_str(), sizeof(cfg_mqttHost));
  strlcpy(cfg_mqttPort, g_prefs.getString("port", cfg_mqttPort).c_str(), sizeof(cfg_mqttPort));
  strlcpy(cfg_mqttUser, g_prefs.getString("user", cfg_mqttUser).c_str(), sizeof(cfg_mqttUser));
  strlcpy(cfg_mqttPassword, g_prefs.getString("pass", cfg_mqttPassword).c_str(), sizeof(cfg_mqttPassword));
  strlcpy(cfg_fireplaceAddress, g_prefs.getString("addr", cfg_fireplaceAddress).c_str(), sizeof(cfg_fireplaceAddress));
  strlcpy(cfg_passkeyText, g_prefs.getString("pkey", cfg_passkeyText).c_str(), sizeof(cfg_passkeyText));
  strlcpy(g_detectedAddress, g_prefs.getString("detaddr", "").c_str(), sizeof(g_detectedAddress));
  // temperature control: mode, bridge setpoint, margins and time-out (values that are missing or out of range keep the defaults)
  g_hasSound = g_prefs.getBool("sound", false);
  uint8_t mode = g_prefs.getUChar("ctlmode", CONTROL_FIREPLACE);
  g_controlMode = mode <= CONTROL_INTERNAL ? (ControlMode) mode : CONTROL_FIREPLACE;
  int setpoint = g_prefs.getUChar("bsetp", 21);
  g_bridgeSetpoint = setpoint < 15 ? 15 : (setpoint > 30 ? 30 : setpoint);
  ThermostatSettings loaded = { g_prefs.getUChar("xoff", g_thermo.externalOffAbove), g_prefs.getUChar("xon", g_thermo.externalOnBelow),
                                g_prefs.getUChar("ioff", g_thermo.internalOffAbove), g_prefs.getUChar("ion", g_thermo.internalOnBelow),
                                g_prefs.getUShort("tmo", g_thermo.timeoutMinutes) };
  if (thermostatSettingsValid(loaded.externalOffAbove, loaded.externalOnBelow, loaded.internalOffAbove, loaded.internalOnBelow, loaded.timeoutMinutes)) g_thermo = loaded;
  { int hi = g_prefs.getUChar("aphi", g_autoPower.highLimit), lo = g_prefs.getUChar("aplo", g_autoPower.lowLimit);
    g_autoPower.enabled = g_prefs.getBool("apon", false);
    if (autoPowerLimitsValid(hi, lo)) { g_autoPower.highLimit = (uint8_t) hi; g_autoPower.lowLimit = (uint8_t) lo; } }
  g_prefs.end();
  parsePasskey();
  loadProgram();
}
// Save the control mode (flash is only written when the value changes).
static void saveControlMode() { g_prefs.begin("cfg", false); g_prefs.putUChar("ctlmode", (uint8_t) g_controlMode); g_prefs.end(); }
// Save the bridge setpoint, so it survives a restart or power loss.
static void saveBridgeSetpoint() { g_prefs.begin("cfg", false); g_prefs.putUChar("bsetp", (uint8_t) g_bridgeSetpoint); g_prefs.end(); }
// Save the margins and the time-out.
static void saveThermostatSettings() {
  g_prefs.begin("cfg", false);
  g_prefs.putUChar("xoff", g_thermo.externalOffAbove); g_prefs.putUChar("xon", g_thermo.externalOnBelow);
  g_prefs.putUChar("ioff", g_thermo.internalOffAbove); g_prefs.putUChar("ion", g_thermo.internalOnBelow);
  g_prefs.putUShort("tmo", g_thermo.timeoutMinutes);
  g_prefs.end();
}
static void saveAutoPower() {
  g_prefs.begin("cfg", false);
  g_prefs.putBool("apon", g_autoPower.enabled); g_prefs.putUChar("aphi", g_autoPower.highLimit); g_prefs.putUChar("aplo", g_autoPower.lowLimit);
  g_prefs.end();
}
// Remember (or clear, with nullptr) the auto-detected fireplace address so later boots can skip the scan.
static void rememberDetectedAddress(const char *mac) {
  strlcpy(g_detectedAddress, mac ? mac : "", sizeof(g_detectedAddress));
  g_prefs.begin("cfg", false); g_prefs.putString("detaddr", g_detectedAddress); g_prefs.end();
}
// WiFiManager calls this when 'Save' is pressed in the portal: copy the fields, store them and
// make the bridge look up the fireplace and broker again.
static void onPortalSettingsSaved() {
  strncpy(cfg_mqttHost, param_mqttHost.getValue(), sizeof(cfg_mqttHost));
  strncpy(cfg_mqttPort, param_mqttPort.getValue(), sizeof(cfg_mqttPort));
  strncpy(cfg_mqttUser, param_mqttUser.getValue(), sizeof(cfg_mqttUser));
  strncpy(cfg_mqttPassword, param_mqttPassword.getValue(), sizeof(cfg_mqttPassword));
  strncpy(cfg_fireplaceAddress, param_fireplaceAddress.getValue(), sizeof(cfg_fireplaceAddress));
  strncpy(cfg_passkeyText, param_passkey.getValue(), sizeof(cfg_passkeyText));
  g_prefs.begin("cfg", false);
  g_prefs.putString("host", cfg_mqttHost); g_prefs.putString("port", cfg_mqttPort);
  g_prefs.putString("user", cfg_mqttUser); g_prefs.putString("pass", cfg_mqttPassword);
  g_prefs.putString("addr", cfg_fireplaceAddress); g_prefs.putString("pkey", cfg_passkeyText);
  g_prefs.putString("detaddr", "");   // forget any remembered auto-detect; resolve fresh
  g_prefs.end();
  g_detectedAddress[0] = 0;
  parsePasskey();
  g_haveTarget = false;
  logLine("cfg", "saved: host=%s port=%s user=%s addr=%s",
          cfg_mqttHost, cfg_mqttPort, cfg_mqttUser, strlen(cfg_fireplaceAddress) ? cfg_fireplaceAddress : "(auto)");
}

// =====================================================================================================
// 5. BLE (everything below calls NimBLE and runs in bleTask)
// =====================================================================================================

// NimBLE callbacks. They run in the NimBLE host task, so they only set flags and answer the pairing prompts.
class FireplaceClientCallbacks : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient *) override {
    g_bleConnected = true;
    logLine("ble", "connected");
  }
  void onDisconnect(NimBLEClient *, int reason) override {
    logLine("ble", "disconnected (%d)", reason);
    // Only flags here. The characteristic pointers are NOT cleared: bleTask may be in the middle of a read or write, and a
    // pointer that turns null under its hands crashes it (LoadProhibited). bleTask replaces them at the next connection,
    // and every access goes through readRegister()/writeRegister(), which refuse to work while the link is down.
    g_bleConnected = g_blePaired = g_bleReady = g_initSent = false;
    g_clockSet = false; g_registersRead = false; g_limitsRead = false; waterWatchReset(g_waterWatch); heaterTripReset(g_heaterTrip);
  }
  void onPassKeyEntry(NimBLEConnInfo &info) override { NimBLEDevice::injectPassKey(info, g_passkeyNumber); }
  void onConfirmPasskey(NimBLEConnInfo &info, uint32_t) override { NimBLEDevice::injectConfirmPasskey(info, true); }
  void onAuthenticationComplete(NimBLEConnInfo &info) override {
    logLine("sec", "auth complete enc=%d", info.isEncrypted()); g_blePaired = info.isEncrypted();
  }
};

// Find the characteristics we use by their raw handle (the fireplace has no useful UUID names).
// Returns true when at least the control register 0x0040 exists.
// Copy printable text out of a register value (stops at a zero byte).
static void textFromBytes(char *dst, size_t size, const uint8_t *src, size_t length) {
  size_t j = 0;
  for (size_t i = 0; i < length && j + 1 < size && src[i]; i++) dst[j++] = (src[i] >= 32 && src[i] < 127) ? (char) src[i] : '?';
  dst[j] = 0;
}
static size_t readRegister(NimBLERemoteCharacteristic *characteristic, uint8_t *out, size_t maxLength);   // defined below
// Identification registers, found by UUID (read-only and constant). Called for every characteristic while they are listed.
static void readIdentity(NimBLERemoteCharacteristic *c) {
  uint8_t b[24]; size_t n;
  if (c->getUUID() == NimBLEUUID((uint16_t) 0x2a00)) {                      // device name, e.g. "FI7539<Dimplex>": keep the part before "<"
    n = readRegister(c, b, sizeof(b)); textFromBytes(g_ident.name, sizeof(g_ident.name), b, n);
    char *bracket = strchr(g_ident.name, '<'); if (bracket) *bracket = 0;
  } else if (c->getUUID() == NimBLEUUID((uint16_t) 0x200a)) { n = readRegister(c, b, sizeof(b)); textFromBytes(g_ident.firmware, sizeof(g_ident.firmware), b, n); }
  else if (c->getUUID() == NimBLEUUID((uint16_t) 0x200d))   { n = readRegister(c, b, sizeof(b)); textFromBytes(g_ident.serial, sizeof(g_ident.serial), b, n); }
  else if (c->getUUID() == NimBLEUUID((uint16_t) 0x2009))   { n = readRegister(c, b, 1); g_ident.hardware = n >= 1 ? b[0] : 0; }
  else if (c->getUUID() == NimBLEUUID((uint16_t) 0x200b))   { memset(g_ident.reg200b, 0, 2); readRegister(c, g_ident.reg200b, 2); }
}
static bool findFireplaceCharacteristics() {
  memset(&g_ident, 0, sizeof(g_ident));
  g_chControl = g_chFlameLevel = g_chClock = g_chInit = nullptr;
  g_chHeater = g_chSetpoint = g_chHeaterPower = g_chTemperature = g_chUnknown3c = g_chUnknown63 = g_chExtra51 = g_chExtra26 = g_chExtra36 = g_chExtra24 = g_chSetpointLimits = g_chVolume = nullptr;
  for (auto *service : g_bleClient->getServices(true))
    for (auto *c : service->getCharacteristics(true)) {
      switch (c->getHandle()) {
        case 0x0040: g_chControl = c; break;          // effect / heater state
        case 0x0042: g_chFlameLevel = c; break;       // flame intensity 1..6
        case 0x0012: g_chClock = c; break;
        case 0x0014: g_chHeater = c; break;           // heater state byte
        case 0x0018: g_chSetpoint = c; break;
        case 0x0048: g_chHeaterPower = c; break;
        case 0x0055: g_chTemperature = c; break;
        case 0x003c: g_chUnknown3c = c; break;
        case 0x0063: g_chUnknown63 = c; break;
        case 0x0051: g_chExtra51 = c; break;          // watched only (flips on its own)
        case 0x0026: g_chExtra26 = c; break;          // watched only (counter or measurement?)
        case 0x0036: g_chExtra36 = c; break;          // watched only (polled by the remote, always 0 so far)
        case 0x0024: g_chExtra24 = c; break;          // watched only (polled by the remote, always 0 so far)
        case 0x001e: g_chSetpointLimits = c; break;
        default: break;
      }
      // From handle 0x0074 on the handles differ between units (some have one characteristic less, which shifts the rest
      // by 2: volume is 0x0074 instead of 0x0076, the handshake 0x0085 instead of 0x0087). These two are unique by UUID.
      if (c->getUUID() == NimBLEUUID((uint16_t) 0x4010)) g_chVolume = c;      // volume (models with a sound effect only)
      if (c->getUUID() == NimBLEUUID((uint16_t) 0x2001)) g_chInit = c;        // handshake register
      readIdentity(c);
    }
  g_ident.volumeHandle = g_chVolume ? g_chVolume->getHandle() : 0; g_ident.initHandle = g_chInit ? g_chInit->getHandle() : 0;
  g_ident.known = g_chControl != nullptr;
  if (!g_chControl) logLine("ble", "register 0x0040 (control) not found: wrong device or unknown layout");
  logLine("ble", "volume register at 0x%04x, handshake register at 0x%04x", g_ident.volumeHandle, g_ident.initHandle);
  logLine("ble", "fireplace %s, firmware %s, serial %s, 0x2009=%02x, 0x200b=%02x%02x", g_ident.name, g_ident.firmware, g_ident.serial, g_ident.hardware, g_ident.reg200b[0], g_ident.reg200b[1]);
  return g_chControl != nullptr;
}

// Write `length` bytes to a register (with response). Returns false when the register is unknown, the link is down
// (also when it dropped a moment ago) or the write failed. Never dereferences a null pointer.
static bool writeRegister(NimBLERemoteCharacteristic *characteristic, const uint8_t *data, size_t length) {
  if (!characteristic) { logLine("ble", "write skipped: register not found"); return false; }
  if (!g_bleConnected) { logLine("ble", "write 0x%04x skipped: link is down", characteristic->getHandle()); return false; }
  bool ok = characteristic->writeValue(data, length, true);
  if (!ok) logLine("ble", "write 0x%04x failed, error %d", characteristic->getHandle(), g_bleClient ? g_bleClient->getLastError() : -1);
  return ok;
}

// Write the real local time to the fireplace clock (0x0012), in the format the remote uses:
// century, year, month, day, hour, minute, flag, seconds (plain binary, not BCD).
// Example: 2026-10-14 19:45:04 -> 14 1a 0a 0e 13 2d 01 04. The flag byte is always 01 as written by the remote.
// Returns false when NTP has no valid time yet; nothing is written then, so the fireplace keeps its own time.
static bool writeFireplaceClock() {
  if (!g_chClock) return false;
  struct tm t;
  if (!getLocalTime(&t, 0)) return false;               // not NTP-synced yet
  int year = t.tm_year + 1900;
  uint8_t clock[8] = { (uint8_t)(year / 100), (uint8_t)(year % 100), (uint8_t)(t.tm_mon + 1), (uint8_t) t.tm_mday,
                       (uint8_t) t.tm_hour, (uint8_t) t.tm_min, 0x01, (uint8_t) t.tm_sec };
  if (!writeRegister(g_chClock, clock, sizeof(clock))) return false;
  g_clockSet = true;
  logLine("ble", "fireplace clock set to %04d-%02d-%02d %02d:%02d:%02d",
          year, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
  return true;
}
// Handshake the remote does after connecting: set the clock and write 0x0087 = 010100, then 000000.
static void sendInitSequence() {
  uint8_t first[] = {0x01, 0x01, 0x00}, second[] = {0x00, 0x00, 0x00};
  if (!writeFireplaceClock()) logLine("ble", "no valid time yet; clock write postponed");
  writeRegister(g_chInit, first, sizeof(first)); delay(120); writeRegister(g_chInit, second, sizeof(second));
  g_initSent = true;
}

// Hang up and stay disconnected, so the original remote can use the fireplace's single BLE link.
static void bleReleaseLink() {
  g_bleEnabled = false;
  if (g_bleClient && g_bleClient->isConnected()) {
    g_bleClient->disconnect();                      // onDisconnect() clears the state flags
    uint32_t start = millis();
    while (g_bleConnected && millis() - start < 2000) delay(20);
  }
  logLine("ble", "released (original remote can connect)");
}
// Allow connecting again; bleTask makes the next connect attempt immediately.
static void bleResumeLink() {
  g_bleEnabled = true;
  g_lastConnectAttemptMs = millis() - (BLE_RETRY_INTERVAL_MS + 1000);
  logLine("ble", "resume requested");
}

// Scan for a fireplace by advertised name. Returns true and fills `found` on the first match.
static bool scanForFireplace(NimBLEAddress &found) {
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);                        // active scan -> we get scan-response names
  NimBLEScanResults results = scan->getResults(4000, false);
  bool ok = false;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice *device = results.getDevice(i);
    if (String(device->getName().c_str()).indexOf(FIREPLACE_NAME_MATCH) < 0) continue;
    found = device->getAddress(); ok = true; break;
  }
  scan->clearResults();
  return ok;
}
// Scan and build the portal's <select> of found fireplaces (choosing one fills the address field).
static void buildPortalScanList() {
  logLine("ble", "scanning for fireplaces (setup portal)...");
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->getResults(4000, false);
  String html = "<label for='fpaddr'>Fireplace (from scan)</label>"
                "<select onchange=\"var e=document.getElementById('fpaddr');if(e)e.value=this.value;\" "
                "style='width:100%;padding:5px;margin:2px 0'>"
                "<option value=''>Auto-detect (recommended)</option>";
  int count = 0;
  for (int i = 0; i < results.getCount(); i++) {
    const NimBLEAdvertisedDevice *device = results.getDevice(i);
    String name = device->getName().c_str();
    if (name.indexOf(FIREPLACE_NAME_MATCH) < 0) continue;
    String mac = device->getAddress().toString().c_str();
    name.replace("<", "&lt;"); name.replace(">", "&gt;");     // "<Dimplex>" would break the HTML
    html += "<option value='" + mac + "'>" + name + " &mdash; " + mac + "</option>";
    count++;
  }
  html += "</select>";
  scan->clearResults();
  strlcpy(g_portalScanHtml, html.c_str(), sizeof(g_portalScanHtml));
  logLine("ble", "scan found %d fireplace(s)", count);
}

// Versions this sketch was built with and runs on, for the Debug page and the boot log. Libraries that have no version macro
// (PubSubClient, WiFiManager) cannot be read at run time: look them up in the Library Manager.
static String versionText() {
  String t = "Arduino-ESP32 core ";
#ifdef ESP_ARDUINO_VERSION_STR
  t += ESP_ARDUINO_VERSION_STR;
#else
  t += "unknown";
#endif
  t += String(" &middot; ESP-IDF ") + esp_get_idf_version() + " &middot; NimBLE-Arduino ";
#ifdef NIMBLE_CPP_VERSION_MAJOR
  t += String(NIMBLE_CPP_VERSION_MAJOR) + "." + String(NIMBLE_CPP_VERSION_MINOR) + "." + String(NIMBLE_CPP_VERSION_PATCH);
#else
  t += "unknown (no version header: before 2.5, or not this library)";
#endif
  return t;
}
static String chipText() { return String(ESP.getChipModel()) + " rev " + String(ESP.getChipRevision()) + ", " + String(ESP.getCpuFreqMHz()) + " MHz &middot; built " + __DATE__ + " " + __TIME__; }

// Text for the error codes of the NimBLE host that connect() can leave in getLastError(). 0x200 + x is the HCI error x of the controller.
static const char *bleErrorText(int code) {
  switch (code) {
    case 0:  return "no error recorded";
    case 2:  return "already connecting or connected";
    case 3:  return "invalid parameter or address";
    case 6:  return "out of memory";
    case 7:  return "not connected";
    case 13: return "timeout";
    case 15: return "radio busy (scan or connect running)";
    case 18: return "wrong role";
    case 21: return "no usable own address";
    case 22: return "Bluetooth stack not synced";
    case 0x23e: return "not reachable, or busy with another central";
    case 0x208: return "connection timeout";
    case 0x216: return "terminated by the remote side";
    case 0x213: return "remote user terminated";
    default: return code >= 0x200 && code < 0x300 ? "controller (HCI) error" : "see NimBLE ble_hs.h";
  }
}
static bool g_bleInitOk = true;                // result of NimBLEDevice::init() in setup(), for the log
static const char *g_targetSource = "";        // where the target address came from, for the log: pinned, remembered, auto-detected

// One connect attempt: decide which fireplace (pinned address, remembered address or a scan), connect and pair.
// May block for seconds (scan 4 s, connect timeout 5 s); that is fine because only bleTask waits.
static void bleConnectToFireplace() {
  logLine("ble", "Connecting");
  if (g_bleConnected) return;
  if (!g_bleInitOk) logLine("ble", "  note: BLE init failed at boot, stack is not running");
  if (!g_bleClient) {
    g_bleClient = NimBLEDevice::createClient();
    if (!g_bleClient) { logLine("ble", "createClient failed (no memory or BLE stack not running)"); return; }
    g_bleClient->setClientCallbacks(new FireplaceClientCallbacks(), false);
    g_bleClient->setConnectTimeout(5000);           // while the original remote holds the only link, connect() cannot succeed
  }
  if (!g_haveTarget) {
    if (strlen(cfg_fireplaceAddress) >= 17) {       // pinned address from the portal
      g_targetAddress = NimBLEAddress(cfg_fireplaceAddress, BLE_ADDR_PUBLIC); g_haveTarget = true; g_targetSource = "pinned in Settings";
    } else if (strlen(g_detectedAddress) >= 17) {   // remembered from a previous auto-detect
      g_targetAddress = NimBLEAddress(g_detectedAddress, BLE_ADDR_PUBLIC); g_haveTarget = true; g_targetSource = "remembered";
      logLine("ble", "using remembered fireplace %s", g_detectedAddress);
    } else if (scanForFireplace(g_targetAddress)) { // fresh auto-detect by name
      g_haveTarget = true; g_targetSource = "auto-detected";
      rememberDetectedAddress(g_targetAddress.toString().c_str());
      logLine("ble", "auto-detected fireplace %s (remembered)", g_detectedAddress);
    } else {
      logLine("ble", "no fireplace found in scan (will retry)"); return;
    }
  }
  uint32_t connectStartMs = millis();
  if (!g_bleClient->connect(g_targetAddress)) {
    int err = g_bleClient->getLastError();
    g_connectError = err; g_connectFailures = g_connectFailures + 1;
    // Three short lines: a line in the restart-proof log (and so on the Debug page) is only LOG_RING_LINE_LENGTH characters long.
    logLine("ble", "connect failed after %lu ms, error %d (0x%x)", (unsigned long)(millis() - connectStartMs), err, err);
    logLine("ble", "  %s", bleErrorText(err));
    logLine("ble", "  target %s (%s), scanning=%d", g_targetAddress.toString().c_str(), g_targetSource, (int) NimBLEDevice::getScan()->isScanning());
    if (!strlen(cfg_fireplaceAddress)) {            // auto mode: forget the target (and a remembered address) and re-scan
      g_haveTarget = false;
      if (strlen(g_detectedAddress)) { logLine("ble", "forgetting remembered address; will re-scan"); rememberDetectedAddress(nullptr); }
    }
    return;
  }
  if (!g_bleClient->secureConnection()) {
    int err = g_bleClient->getLastError();
    logLine("ble", "secure failed, error %d (0x%x)", err, err);
    logLine("ble", "  %s", bleErrorText(err));
    return;
  }
}

// Read up to maxLength bytes of a register into out[]. Returns the number of bytes read (0 = failed).
static size_t readRegister(NimBLERemoteCharacteristic *characteristic, uint8_t *out, size_t maxLength) {
  if (!characteristic || !g_bleConnected) return 0;
  NimBLEAttValue value = characteristic->readValue();
  if (value.length() == 0) {                         // polled often: log at most once every 30 s
    static uint32_t lastLogMs = 0;
    if (millis() - lastLogMs > 30000 || lastLogMs == 0) { lastLogMs = millis(); logLine("ble", "read 0x%04x failed or empty, error %d", characteristic->getHandle(), g_bleClient ? g_bleClient->getLastError() : -1); }
  }
  size_t length = value.length() < maxLength ? value.length() : maxLength;
  for (size_t i = 0; i < length; i++) out[i] = value[i];
  return length;
}
// Write `count` bytes as lowercase hex into dst (2 chars per byte plus a terminator; dst must be big enough).
static void bytesToHex(char *dst, const uint8_t *bytes, size_t count) { for (size_t i = 0; i < count; i++) sprintf(dst + 2 * i, "%02x", bytes[i]); }

// Add a row to the status history when something changed (or at least once a minute), and track min/max temperature.
static void logStatusSample() {
  char text[8]; snprintf(text, sizeof(text), "%u.%u", g_regTemperature[1], g_regTemperature[2] % 10);
  float degrees = g_regTemperature[1] + (g_regTemperature[2] % 10) / 10.0f;
  if (degrees < g_tempMin) g_tempMin = degrees;
  if (degrees > g_tempMax) g_tempMax = degrees;
  StatusSample n = {};
  n.uptimeSec = millis() / 1000; time_t now = time(nullptr); n.epoch = (now > 1700000000) ? (uint32_t) now : 0;
  strlcpy(n.temperatureText, text, sizeof(n.temperatureText)); bytesToHex(n.temperatureRaw, g_regTemperature, 3);
  n.control0 = g_regControl[0]; n.control1 = g_regControl[1]; n.heater0 = g_regHeater[0]; n.heaterPower = g_regHeaterPower;
  n.flameLevel = g_flameLevel; n.setpoint = (uint16_t) g_setpoint; n.unknown3c = (uint16_t)(g_regUnknown3c[1] | (g_regUnknown3c[2] << 8)); memcpy(n.unknown63, g_regUnknown63, 2);
  memcpy(n.extra51, g_regExtra51, 2); n.extra26 = g_regExtra26; memcpy(n.extra36, g_regExtra36, 2); n.extra24 = g_regExtra24;
  const StatusSample &last = g_history[(g_historyHead + HISTORY_SIZE - 1) % HISTORY_SIZE];
  bool changed = (g_historyCount == 0) || strcmp(last.temperatureText, n.temperatureText) != 0 || last.control0 != n.control0 ||
                 last.control1 != n.control1 || last.heater0 != n.heater0 || last.heaterPower != n.heaterPower ||
                 last.flameLevel != n.flameLevel || last.setpoint != n.setpoint ||
                 memcmp(last.unknown63, n.unknown63, 2) != 0 || (last.unknown3c < WATER_DRY_BELOW) != (n.unknown3c < WATER_DRY_BELOW) ||
                 memcmp(last.extra51, n.extra51, 2) != 0 || last.extra26 != n.extra26 || memcmp(last.extra36, n.extra36, 2) != 0 || last.extra24 != n.extra24;   // 0x0063, wet/dry (0x003c) and the watched registers are logged when they change
  if (changed || millis() - g_lastHistoryLogMs > 60000) {
    g_history[g_historyHead] = n;
    g_historyHead = (g_historyHead + 1) % HISTORY_SIZE; if (g_historyCount < HISTORY_SIZE) g_historyCount++;
    g_lastHistoryLogMs = millis(); if (changed) g_lastTempChangeMs = millis();
  }
}
// Did the fireplace switch the heater off by itself (over-temperature protection, docs/design.md section 5.9)? Called at the end of
// every read. A trip also clears the user's wish for heating, so the bridge thermostat does not start the heater again at once
// (it would trip again if the air flow is still blocked); the user starts the heating again after removing the cause.
static void checkHeaterTrip() {
  bool effectOn = g_regControl[0] != 0, heaterOn = effectOn && (g_regHeater[0] & 0x04) == 0;
  if (!heaterTripUpdate(g_heaterTrip, effectOn, heaterOn, g_setpoint, heaterTripTempTenths(g_regTemperature), millis())) return;
  logLine("trip", "heater switched off by the fireplace itself (internal %d.%d C, fireplace setpoint %d C): probably over-temperature",
          g_heaterTrip.tripTempTenths / 10, abs(g_heaterTrip.tripTempTenths % 10), g_heaterTrip.tripSetpoint);
  g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE);
  setMessage("The fireplace switched the heater off by itself (over-temperature?)");
}
// Read the registers we use into the g_* state variables. Called every 5 s and after every command.
// Does not publish anything; publishSnapshot() does that.
static void readFireplaceState() {
  if (!g_bleReady || !g_chControl) return;
  uint8_t control[2] = {0, 0}, heater[2] = {0, 0}, setpoint[2] = {0, 0}, power[1] = {0}, temperature[3] = {0, 0, 0};
  size_t nControl = readRegister(g_chControl, control, 2), nHeater = readRegister(g_chHeater, heater, 2);
  size_t nSetpoint = readRegister(g_chSetpoint, setpoint, 2), nPower = readRegister(g_chHeaterPower, power, 1);
  size_t nTemperature = readRegister(g_chTemperature, temperature, 3);
  if (nControl >= 1) { g_regControl[0] = control[0]; g_regControl[1] = nControl > 1 ? control[1] : 0; }
  if (nHeater >= 1)  { g_regHeater[0] = heater[0]; g_regHeater[1] = nHeater > 1 ? heater[1] : 0; }
  if (nSetpoint >= 2) g_setpoint = setpoint[0] | (setpoint[1] << 8);
  if (nPower >= 1) g_regHeaterPower = power[0];
  if (readRegister(g_chUnknown3c, g_regUnknown3c, 3) >= 3) waterWatchUpdate(g_waterWatch, g_regControl[0] != 0, g_regUnknown3c, millis());
  readRegister(g_chUnknown63, g_regUnknown63, 2);
  { uint8_t v[2]; size_t n;                                   // registers we only watch; a failed read keeps the old value
    if ((n = readRegister(g_chExtra51, v, 2)) >= 2) memcpy(g_regExtra51, v, 2);
    if (readRegister(g_chExtra26, v, 1) >= 1) g_regExtra26 = v[0];
    if ((n = readRegister(g_chExtra36, v, 2)) >= 2) memcpy(g_regExtra36, v, 2);
    if (readRegister(g_chExtra24, v, 1) >= 1) g_regExtra24 = v[0]; }
  { uint8_t level[1]; if (readRegister(g_chFlameLevel, level, 1) >= 1) g_flameLevel = level[0]; }
  { uint8_t volume[1]; if (readRegister(g_chVolume, volume, 1) >= 1) g_volume = volume[0]; }
  if (!g_limitsRead && g_chSetpointLimits) {         // 0x001e = min, max setpoint (LE16 each), e.g. 0f00 1e00 = 15..30
    uint8_t limits[4];
    if (readRegister(g_chSetpointLimits, limits, 4) == 4) {
      int lo = limits[0] | (limits[1] << 8), hi = limits[2] | (limits[3] << 8);
      if (lo >= 5 && hi <= 35 && lo < hi) { g_setpointMin = lo; g_setpointMax = hi; }
      g_limitsRead = true;
    }
  }
  g_temperatureFresh = nTemperature >= 3;                 // the thermostat only trusts a reading from this round
  if (nTemperature >= 3) { memcpy(g_regTemperature, temperature, 3); logStatusSample(); }
  g_registersRead = true;
  g_lastReadMs = millis();
  checkHeaterTrip();
}
// True when the last read showed the flame effect on (0x0040 not 00).
static bool flameEffectIsOn() { return g_registersRead && g_regControl[0] != 0; }
// True when the last read showed the heater on (flame effect on and bit 0x04 of 0x0014 byte 0 clear).
static bool heaterIsOn()      { return g_registersRead && g_regControl[0] != 0 && (g_regHeater[0] & 0x04) == 0; }

// After a write: read the registers back until `condition` is true (the fireplace can need a second or more to report
// its new state) or `timeoutMs` has passed. Without this, the first read-back could still show the old state and
// MQTT would publish it, so a Home Assistant switch flipped back for a moment. The log line shows the real delay.
static void readUntil(bool (*condition)(), uint32_t timeoutMs, const char *what) {
  uint32_t start = millis();
  delay(250);
  readFireplaceState();
  while (!condition() && g_bleConnected && millis() - start < timeoutMs) { delay(300); readFireplaceState(); }
  logLine("ble", "%s: %s after %lu ms", what, condition() ? "state confirmed" : "state NOT confirmed", (unsigned long)(millis() - start));
}
static int g_awaitedSetpoint = 0;                // target of the setpoint command being confirmed (bleTask only)
static int g_awaitedHeaterPower = 0;             // target value of 0x0048 being confirmed (bleTask only)

// ---- control commands (verified in the sniff of the remote, except heater power: see bleSetHeaterPower) ----
// Each one returns true when something was sent (or nothing needed sending) and leaves a message for the web page.

// Check the link is up and the registers are known; otherwise leave a message and return false.
static bool requireBleReady() { if (g_bleReady && g_chControl) return true; setMessage("Not connected to the fireplace"); return false; }

// Flame effect: 0x0040 = 06 (effect on, heater off) or 00 (everything off, which also switches the heater off).
static bool bleSetFlameEffect(bool on) {
  if (!requireBleReady()) return false;
  readFireplaceState();
  if (on && flameEffectIsOn()) { setMessage("Flame effect is already on"); return true; }
  if (!g_initSent) sendInitSequence();
  if (!on) { g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE); }     // everything off: nothing left to regulate
  if (!on) heaterTripExpectOff(g_heaterTrip);
  uint8_t value = on ? 0x06 : 0x00; writeRegister(g_chControl, &value, 1);
  logLine("ble", "flame effect -> %s (0x0040=%02x)", on ? "ON" : "OFF", value);
  setMessage(on ? "Flame effect switched on" : "Fireplace switched off (effect and heater)");
  if (on) readUntil([] { return flameEffectIsOn(); }, 4000, "flame effect on");
  else    readUntil([] { return !flameEffectIsOn(); }, 4000, "fireplace off");
  return true;
}
// Flame intensity: 0x0042 = 1..6 (independent of power).
static bool bleSetFlameLevel(uint8_t level) {
  if (!g_bleReady || !g_chFlameLevel) { setMessage("Not connected to the fireplace"); return false; }
  if (!g_initSent) sendInitSequence();
  if (level < 1) level = 1;
  if (level > 6) level = 6;
  writeRegister(g_chFlameLevel, &level, 1);
  logLine("ble", "flame level -> %u", level);
  return true;
}
// Switch the heater of the fireplace itself (the "element mode"). This is the one place that does it, for the user's button
// (without bridge control) and for the thermostat (with bridge control).
// Heater on: the remote writes 0x0040 = 01 and then 0x0014 = 02 00 (about 0.7 s later). Only while the flame effect is on.
// Heater off: 0x0040 = 06 (back to "effect on, heater off").
// Returns true when the heater is in the requested state afterwards (confirmed by reading back).
static bool bleSwitchHeaterPhysical(bool on) {
  if (!requireBleReady() || !g_chHeater) return false;
  readFireplaceState();
  if (on) {
    if (!flameEffectIsOn()) { setMessage("Heater not started: switch the flame effect on first"); return false; }
    if (heaterIsOn())       { setMessage("Heater is already on"); return true; }
    uint8_t first = 0x01, second[2] = {0x02, 0x00};
    writeRegister(g_chControl, &first, 1);
    delay(650);
    writeRegister(g_chHeater, second, 2);
    logLine("ble", "heater -> ON (0x0040=01, 0x0014=0200)");
    setMessage("Heater switched on");
    readUntil([] { return heaterIsOn(); }, 4000, "heater on"); return heaterIsOn();
  }
  if (!flameEffectIsOn() || !heaterIsOn()) { setMessage("Heater is already off"); return true; }
  heaterTripExpectOff(g_heaterTrip);
  uint8_t value = 0x06; writeRegister(g_chControl, &value, 1);
  logLine("ble", "heater -> OFF (0x0040=06)");
  setMessage("Heater switched off");
  readUntil([] { return !heaterIsOn(); }, 4000, "heater off"); return !heaterIsOn();
}

// With bridge control the fireplace's own thermostat keeps running as a back-up (if the bridge fails, the fireplace still
// regulates). The fireplace starts at 21 degrees every time the heater is switched on, so after a start the bridge setpoint is
// written to it, plus FIREPLACE_BACKUP_OFFSET_DEGREES (thermostat.h): with the same value the fireplace's thermostat
// cuts out long before the room is warm. Quiet (no message on the page); tries again at most every 15 s when the write is not confirmed.
static void syncFireplaceSetpoint() {
  if (!heaterIsOn() || !g_chSetpoint) return;
  int target = fireplaceBackupSetpoint(g_bridgeSetpoint, g_setpointMin, g_setpointMax);
  if (g_setpoint == target) return;
  if (g_setpointSyncRetryAtMs != 0 && (int32_t)(g_setpointSyncRetryAtMs - millis()) > 0) return;
  g_setpointSyncRetryAtMs = millis() + 15000;
  uint8_t bytes[2] = {(uint8_t)(target & 0xff), (uint8_t)(target >> 8)};
  writeRegister(g_chSetpoint, bytes, 2);
  logLine("thermo", "fireplace setpoint %d -> %d C (back-up thermostat, bridge %d)", g_setpoint, target, g_bridgeSetpoint);
  g_awaitedSetpoint = target;
  readUntil([] { return g_setpoint == g_awaitedSetpoint; }, 3000, "setpoint sync");
  if (g_setpoint == target) g_setpointSyncRetryAtMs = 0;
}

// The thermostat of the bridge (modes "room sensor" and "internal sensor"). Called about once a second by bleTask while the
// link is ready. It decides with decideThermostat() (thermostat.h) and switches the heater of the fireplace.
//   - The user's wish (g_thermostatWanted) is the Heater switch. Switching it off stops the control; the heater stays off.
//   - Fail-safe (room sensor): without a room temperature for the time-out (or none since the start) the heater is switched
//     off. The wish stays, so when a new temperature arrives the control continues by itself.
//   - A heater that is running while the bridge did not ask for it (started on the fireplace itself, or after a restart of
//     the bridge) is taken over, so it never runs unregulated.
static bool bleSetHeaterPower(bool high);       // defined below
static bool autoPowerActive() { return g_autoPower.enabled && g_controlMode != CONTROL_FIREPLACE; }
// Auto heater power (docs/design.md section 5.8): called by runThermostat() with the temperature it used. Only while the heating
// wish is on and the element runs (the fireplace refuses and keeps the last power otherwise).
static void runAutoPower(int tenths, bool fresh) {
  g_autoShortfallValid = false;
  if (!autoPowerActive() || !g_thermostatWanted || !heaterIsOn()) return;
  AutoPowerInput in = { fresh, tenths, g_bridgeSetpoint, g_autoPower };
  AutoPowerDecision d = decideAutoPower(in);
  g_autoShortfallTenths = d.shortfallTenths; g_autoShortfallValid = fresh;
  if (d.choice == AUTOPOWER_KEEP) return;
  bool wantHigh = d.choice == AUTOPOWER_HIGH;
  if (g_regHeaterPower == (wantHigh ? 0x03 : 0x01)) { g_autoPowerRetryAtMs = 0; return; }       // already right
  if (g_autoPowerRetryAtMs != 0 && (int32_t)(g_autoPowerRetryAtMs - millis()) > 0) return;      // a failed write: wait
  if (!fresh) logLine("power", "auto: low, no temperature");
  else logLine("power", "auto: %s, shortfall %d.%d (%d.%d / %d)", wantHigh ? "high" : "low", d.shortfallTenths / 10, abs(d.shortfallTenths % 10),
                tenths / 10, abs(tenths % 10), g_bridgeSetpoint);
  bleSetHeaterPower(wantHigh);
  if (g_regHeaterPower == (wantHigh ? 0x03 : 0x01)) g_autoPowerRetryAtMs = 0;
  else { g_autoPowerRetryAtMs = millis() + 30000; logLine("power", "auto: write failed, retry in 30 s"); }
}
static void runThermostat() {
  g_autoShortfallValid = false;                         // set again by runAutoPower()
  if (!g_bleReady || !g_registersRead) return;
  if (g_controlMode == CONTROL_FIREPLACE || !flameEffectIsOn()) {     // no bridge control, or the fireplace is off
    g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE); return;
  }
  bool heating = heaterIsOn();
  if (!g_thermostatWanted) {
    if (!heating) { setThermostatState(THERMO_INACTIVE); return; }
    g_thermostatWanted = true; g_thermostatDirty = true;
    logLine("thermo", "heater is running: the bridge takes over the control");
  }
  bool external = g_controlMode == CONTROL_EXTERNAL;
  int tenths = 0; bool fresh;
  if (external) {
    uint32_t ageMs;
    fresh = readRoomTemperature(tenths, ageMs) && ageMs <= (uint32_t) g_thermo.timeoutMinutes * 60000UL;
  } else {
    tenths = g_regTemperature[1] * 10 + g_regTemperature[2] % 10;
    fresh = g_temperatureFresh;
  }
  g_controlTempTenths = tenths; g_controlTempValid = fresh;
  if (!fresh && !external) return;                    // internal sensor not readable this round: leave everything as it is
  ThermostatInput input = { g_controlMode, g_thermostatState, g_thermostatStartRule, fresh, tenths, g_bridgeSetpoint, g_thermo };
  ThermostatDecision decision = decideThermostat(input);
  g_thermostatStartRule = false;
  if (decision.state != g_thermostatState) {
    logLine("thermo", "%s -> %s (temperature %d.%d, setpoint %d, off at %d.%d, on at %d.%d)",
            thermostatStateText(g_controlMode, g_thermostatState), thermostatStateText(g_controlMode, decision.state), tenths / 10, abs(tenths % 10),
            g_bridgeSetpoint, decision.offAboveTenths / 10, abs(decision.offAboveTenths % 10), decision.onBelowTenths / 10, abs(decision.onBelowTenths % 10));
    if (decision.state == THERMO_NO_SENSOR) setMessage(String("No room temperature for ") + String(g_thermo.timeoutMinutes) + " min: heater switched off");
  }
  setThermostatState(decision.state);
  bool retryHold = g_thermostatRetryAtMs != 0 && (int32_t)(g_thermostatRetryAtMs - millis()) > 0;
  if (decision.heaterOn != heating && !retryHold) {
    bool confirmed = bleSwitchHeaterPhysical(decision.heaterOn);
    g_thermostatRetryAtMs = confirmed ? 0 : millis() + 30000;      // a switch that fails is tried again after 30 s
  }
  if (decision.heaterOn) syncFireplaceSetpoint();
  runAutoPower(tenths, fresh);
}

// Heater button / switch. Without bridge control it switches the heater of the fireplace. With bridge control it sets or clears
// the user's wish for heating and lets the thermostat do the switching.
// startFlameFirst (web Heating button): when the flame effect is off, switch it on first and wait for the fireplace to confirm,
// so one press starts the heating. MQTT does not do this: the heater then still needs the flame effect to be on.
static bool bleSetHeater(bool on, bool startFlameFirst = false) {
  if (on && startFlameFirst && requireBleReady()) {
    readFireplaceState();
    if (!flameEffectIsOn()) {
      logLine("ble", "heating requested with the flame effect off: switching the flame effect on first");
      bleSetFlameEffect(true);                              // waits (up to 4 s) until the fireplace reports the effect on
      readFireplaceState();
      if (!flameEffectIsOn()) { setMessage("Heater not started: the flame effect did not switch on"); return false; }
      delay(300);                                           // let the fireplace settle before the heater sequence
    }
  }
  if (g_controlMode == CONTROL_FIREPLACE) return bleSwitchHeaterPhysical(on);
  if (!requireBleReady() || !g_chHeater) return false;
  readFireplaceState();
  if (on) {
    if (!flameEffectIsOn()) { setMessage("Heater not started: switch the flame effect on first"); return false; }
    g_thermostatWanted = true; g_thermostatStartRule = true; g_thermostatRetryAtMs = 0; g_thermostatDirty = true;
    logLine("thermo", "heating switched on by the user (%s, setpoint %d)", controlModeText(g_controlMode), g_bridgeSetpoint);
    runThermostat();
    switch (g_thermostatState) {
      case THERMO_HEATING:   setMessage("Heating: the heater is on"); break;
      case THERMO_SATISFIED: setMessage("Heating switched on: the temperature is already at the setpoint, the heater stays off"); break;
      case THERMO_NO_SENSOR: setMessage("Heating switched on: waiting for a room temperature before the heater starts"); break;
      default: break;
    }
    return true;
  }
  g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE);
  logLine("thermo", "heating switched off by the user");
  if (heaterIsOn()) return bleSwitchHeaterPhysical(false);
  setMessage("Heater is off");
  return true;
}
// Setpoint of the fireplace itself: 0x0018 = LE16 degrees C (remote: 20 -> 14 00). Only while the heater is on, clamped to the limits.
static bool bleSetFireplaceSetpoint(int degrees) {
  if (!requireBleReady() || !g_chSetpoint) return false;
  readFireplaceState();
  if (!heaterIsOn()) { setMessage("Setpoint not changed: the heater is off"); return false; }
  if (degrees < g_setpointMin) degrees = g_setpointMin;
  if (degrees > g_setpointMax) degrees = g_setpointMax;
  uint8_t bytes[2] = {(uint8_t)(degrees & 0xff), (uint8_t)(degrees >> 8)};
  writeRegister(g_chSetpoint, bytes, 2);
  logLine("ble", "setpoint -> %d C", degrees);
  g_awaitedSetpoint = degrees;
  readUntil([] { return g_setpoint == g_awaitedSetpoint; }, 3000, "setpoint");
  setMessage((g_setpoint == degrees) ? "Setpoint set to " + String(degrees) + " C"
                                     : "Setpoint sent (" + String(degrees) + " C) but the fireplace reports " + String(g_setpoint));
  return true;
}
// Setpoint of the bridge's own control: saved in flash, works with the heater off and without a Bluetooth link. The thermostat
// applies it at once and the fireplace gets this value + 2 as back-up setpoint (syncFireplaceSetpoint).
static bool bleSetBridgeSetpoint(int degrees) {
  if (degrees < g_setpointMin) degrees = g_setpointMin;
  if (degrees > g_setpointMax) degrees = g_setpointMax;
  if (degrees != g_bridgeSetpoint) { g_bridgeSetpoint = degrees; saveBridgeSetpoint(); g_thermostatDirty = true; }
  g_setpointSyncRetryAtMs = 0;
  logLine("thermo", "bridge setpoint -> %d C", degrees);
  setMessage("Setpoint set to " + String(degrees) + " C");
  runThermostat();
  return true;
}
// Setpoint from the web page or MQTT: the bridge's own setpoint in a bridge mode, otherwise the fireplace's setpoint.
static bool bleSetSetpoint(int degrees) {
  return g_controlMode == CONTROL_FIREPLACE ? bleSetFireplaceSetpoint(degrees) : bleSetBridgeSetpoint(degrees);
}
// Heater power: 0x0048 = 01 (low, 0.9 kW) / 03 (high, 1.8 kW). Confirmed with a power meter; the fireplace remembers it.
static bool bleSetHeaterPower(bool high) {
  if (!requireBleReady() || !g_chHeaterPower) return false;
  readFireplaceState();
  if (!heaterIsOn()) { setMessage("Heater power not changed: the heater is off"); return false; }
  uint8_t value = high ? 0x03 : 0x01;
  bool ok = writeRegister(g_chHeaterPower, &value, 1);
  logLine("ble", "heater power -> %s (0x0048=%02x) write=%d", high ? "HIGH" : "LOW", value, ok);
  g_awaitedHeaterPower = value;
  readUntil([] { return g_regHeaterPower == g_awaitedHeaterPower; }, 3000, "heater power");
  if (g_regHeaterPower == value) setMessage(String("Heater power set to ") + (high ? "high" : "low") + " (read back OK)");
  else setMessage(String("Heater power write sent but 0x0048 reads ") + String(g_regHeaterPower, HEX) + (ok ? " (ignored by the fireplace?)" : " (write rejected)"));
  return true;
}

static int g_awaitedVolume = 0;                  // target of the volume command being confirmed (bleTask only)
// Volume: UUID 0x4010 (handle 0x0076, or 0x0074 on units with one characteristic less) = 0..6. Only models with a sound effect react to it.
static bool bleSetVolume(uint8_t volume) {
  if (!g_bleReady || !g_chVolume) { setMessage("Not connected to the fireplace"); return false; }
  if (volume > 6) volume = 6;
  writeRegister(g_chVolume, &volume, 1);
  logLine("ble", "volume -> %u", volume);
  g_awaitedVolume = volume;
  readUntil([] { return g_volume == g_awaitedVolume; }, 2000, "volume");
  setMessage("Volume " + String(volume));
  return true;
}

// Choose the temperature control (web page). The mode is saved in flash. Switching to "fireplace thermostat" ends the bridge's
// control: the heater keeps its present state. Switching to a bridge mode starts with the start rule; a heater that is running
// is taken over by runThermostat(). With the room sensor and no recent temperature that switches the heater off (fail-safe).
static void bleSetControlMode(ControlMode mode) {
  if (mode == g_controlMode) { setMessage(String("Temperature control is already: ") + controlModeText(mode)); return; }
  g_controlMode = mode;
  saveControlMode();
  g_thermostatStartRule = true; g_thermostatRetryAtMs = 0; g_setpointSyncRetryAtMs = 0; g_thermostatDirty = true;
  if (mode == CONTROL_FIREPLACE) { g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE); }
  logLine("thermo", "temperature control -> %s", controlModeText(mode));
  setMessage(String("Temperature control: ") + controlModeText(mode));
  runThermostat();
}
// Apply the margins and time-out staged by the web page: check them, save them in flash and use them from now on.
static void bleApplyThermostatSettings() {
  int values[5]; bool pending;
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  for (int i = 0; i < 5; i++) values[i] = g_pendingThermostat[i];
  pending = g_pendingThermostatValid; g_pendingThermostatValid = false;
  xSemaphoreGive(g_snapshotMutex);
  if (!pending) return;
  if (!thermostatSettingsValid(values[0], values[1], values[2], values[3], values[4])) {
    setMessage("Not saved: margins must be 0 to 5.0 degrees (at least 0.2 in total per sensor) and the time-out 1 to 240 minutes");
    return;
  }
  g_thermo.externalOffAbove = values[0]; g_thermo.externalOnBelow = values[1];
  g_thermo.internalOffAbove = values[2]; g_thermo.internalOnBelow = values[3];
  g_thermo.timeoutMinutes = (uint16_t) values[4];
  saveThermostatSettings();
  g_thermostatDirty = true;
  logLine("thermo", "settings: room sensor +%d/-%d, internal sensor +%d/-%d (tenths), time-out %d min", values[0], values[1], values[2], values[3], values[4]);
  setMessage("Temperature control settings saved");
  runThermostat();
}
// New Auto heater power settings staged by the web page: validate, save, log (bleTask only).
static void bleApplyAutoPowerSettings() {
  int values[3]; bool pending;
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  for (int i = 0; i < 3; i++) values[i] = g_pendingAutoPower[i];
  pending = g_pendingAutoPowerValid; g_pendingAutoPowerValid = false;
  xSemaphoreGive(g_snapshotMutex);
  if (!pending) return;
  if (!autoPowerLimitsValid(values[1], values[2])) {
    setMessage("Not saved: limits 0.1-5.0 degrees, high at least 0.1 above low");
    logLine("power", "auto settings refused: high %d, low %d (tenths)", values[1], values[2]);
    return;
  }
  g_autoPower.enabled = values[0] != 0; g_autoPower.highLimit = (uint8_t) values[1]; g_autoPower.lowLimit = (uint8_t) values[2];
  g_autoPowerRetryAtMs = 0;
  saveAutoPower();
  logLine("power", "auto settings: %s, high %d.%d, low %d.%d", g_autoPower.enabled ? "on" : "off", values[1] / 10, values[1] % 10, values[2] / 10, values[2] % 10);
  if (g_autoPower.enabled && g_controlMode == CONTROL_FIREPLACE) logLine("power", "auto: not active (fireplace thermostat mode)");
  setMessage("Auto heater power settings saved");
  runThermostat();
}

// Scan for fireplaces (4 s) and keep the result for the Settings page. A fireplace that already has a connection
// (to this bridge or to a remote) does not advertise and is therefore not in the list.
static void bleScanForFireplaces() {
  g_scanning = true; g_scanCount = 0; publishSnapshot();           // the page shows "Scanning..."
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  NimBLEScanResults results = scan->getResults(4000, false);
  for (int i = 0; i < results.getCount() && g_scanCount < SCAN_MAX; i++) {
    const NimBLEAdvertisedDevice *device = results.getDevice(i);
    if (String(device->getName().c_str()).indexOf(FIREPLACE_NAME_MATCH) < 0) continue;
    ScanEntry &entry = g_scanEntries[g_scanCount++];
    strlcpy(entry.name, device->getName().c_str(), sizeof(entry.name));
    strlcpy(entry.address, device->getAddress().toString().c_str(), sizeof(entry.address));
    entry.rssi = device->getRSSI();
  }
  scan->clearResults();
  g_scanning = false; g_scanFinishedMs = millis();
  setMessage(g_scanCount ? "Scan finished: " + String(g_scanCount) + " fireplace(s) found" : "Scan finished: no fireplace found");
}
// True for a BLE address like "00:a0:50:04:75:d9".
static bool isValidBleAddress(const char *text) {
  if (strlen(text) != 17) return false;
  for (int i = 0; i < 17; i++) {
    if (i % 3 == 2) { if (text[i] != ':') return false; }
    else if (!isxdigit((unsigned char) text[i])) return false;
  }
  return true;
}
// Apply the settings staged by the web page: check them, save them in flash, forget the remembered
// fireplace and reconnect with the new address and passkey.
static void bleApplyPendingSettings() {
  char address[24], passkey[16]; bool hasAddress, hasPasskey;
  xSemaphoreTake(g_snapshotMutex, portMAX_DELAY);
  strlcpy(address, g_pendingAddress, sizeof(address)); strlcpy(passkey, g_pendingPasskey, sizeof(passkey));
  hasAddress = g_pendingHasAddress; hasPasskey = g_pendingHasPasskey; g_pendingHasAddress = g_pendingHasPasskey = false;
  xSemaphoreGive(g_snapshotMutex);
  for (char *c = address; *c; c++) *c = tolower((unsigned char) *c);
  if (hasAddress && address[0] && !isValidBleAddress(address)) { setMessage("Not saved: the address must look like 00:a0:50:04:75:d9 (or be empty for auto-detect)"); return; }
  if (hasPasskey) {
    bool ok = strlen(passkey) >= 1 && strlen(passkey) <= 6;
    for (char *c = passkey; *c; c++) if (!isdigit((unsigned char) *c)) ok = false;
    if (!ok) { setMessage("Not saved: the passkey must be 1 to 6 digits"); return; }
  }
  if (!hasAddress && !hasPasskey) return;
  if (hasAddress) strlcpy(cfg_fireplaceAddress, address, sizeof(cfg_fireplaceAddress));
  if (hasPasskey) strlcpy(cfg_passkeyText, passkey, sizeof(cfg_passkeyText));
  g_prefs.begin("cfg", false); g_prefs.putString("addr", cfg_fireplaceAddress); g_prefs.putString("pkey", cfg_passkeyText); g_prefs.end();
  parsePasskey();
  rememberDetectedAddress(nullptr);                 // forget the previously detected fireplace
  g_haveTarget = false;                             // choose the fireplace again at the next connect attempt
  bool wasEnabled = g_bleEnabled;
  bleReleaseLink();                                 // drop the current link ...
  if (wasEnabled) bleResumeLink();                  // ... and reconnect with the new settings (unless the link was released on purpose)
  setMessage(String("Fireplace settings saved: ") + (cfg_fireplaceAddress[0] ? cfg_fireplaceAddress : "auto-detect"));
  logLine("cfg", "fireplace=%s passkey=%s", cfg_fireplaceAddress[0] ? cfg_fireplaceAddress : "(auto)", cfg_passkeyText);
}
// Factory reset: drop the BLE link, erase all saved settings (including the Wi-Fi credentials) and restart.
// After the restart there is no Wi-Fi to join, so the 'Dimplex-Setup' portal opens, like after a physical reset.
static void bleFactoryReset() {
  setMessage("Factory reset: erasing settings and restarting...");
  publishSnapshot();
  bleReleaseLink();
  g_prefs.begin("cfg", false); g_prefs.clear(); g_prefs.end();
  { Preferences p; p.begin("prog", false); p.clear(); p.end(); }
  g_wifiManager.resetSettings();
  logLine("cfg", "factory reset done, restarting");
  delay(1500);                                      // let the web page show its message
  restartDevice("factory reset");
}

// Short name of a command for the "last step" breadcrumb.
static const char *commandName(CommandType type) {
  switch (type) {
    case CMD_FLAME_EFFECT: return "flame effect";   case CMD_HEATER: return "heater";
    case CMD_HEATER_POWER: return "heater power";   case CMD_SETPOINT: return "setpoint";
    case CMD_SETPOINT_DELTA: return "setpoint +/-"; case CMD_FLAME_LEVEL: return "flame level";
    case CMD_VOLUME: return "volume";               case CMD_BLE_RELEASE: return "bluetooth release";
    case CMD_BLE_RESUME: return "bluetooth resume"; case CMD_SCAN: return "scan";
    case CMD_APPLY_SETTINGS: return "apply settings"; case CMD_FACTORY_RESET: return "factory reset";
    case CMD_CONTROL_MODE: return "control mode";   case CMD_APPLY_THERMOSTAT: return "thermostat settings"; case CMD_APPLY_AUTOPOWER: return "auto power settings";
    case CMD_SET_HAS_SOUND: return "sound setting";
  }
  return "?";
}
// Execute one queued command (web or MQTT) and log its result message.
static void executeCommand(const Command &c) {
  char step[STEP_TEXT_LENGTH]; snprintf(step, sizeof(step), "command: %s (%d)", commandName(c.type), c.argument); setBleStep(step);
  switch (c.type) {
    case CMD_FLAME_EFFECT: bleSetFlameEffect(c.argument != 0); break;
    case CMD_HEATER:       bleSetHeater(c.argument != 0, c.argument == 2); break;       // 2 = on, and the flame effect first if it is off (web)
    case CMD_HEATER_POWER:
      if (autoPowerActive()) { setMessage("Heater power is automatic (Auto is on)"); logLine("power", "manual power ignored: Auto is on"); break; }
      bleSetHeaterPower(c.argument != 0); break;
    case CMD_SETPOINT:     bleSetSetpoint(c.argument); break;
    case CMD_SETPOINT_DELTA:                                   // +/- buttons: relative to the value read now, so quick clicks add up
      if (g_controlMode != CONTROL_FIREPLACE) { bleSetBridgeSetpoint(g_bridgeSetpoint + c.argument); break; }
      readFireplaceState();
      if (heaterIsOn()) bleSetFireplaceSetpoint(g_setpoint + c.argument); else setMessage("Setpoint not changed: the heater is off");
      break;
    case CMD_FLAME_LEVEL:  if (bleSetFlameLevel((uint8_t) c.argument)) { setMessage("Flame level F" + String(c.argument)); delay(200); readFireplaceState(); } break;
    case CMD_VOLUME:       bleSetVolume((uint8_t) c.argument); break;
    case CMD_SCAN:         bleScanForFireplaces(); break;
    case CMD_APPLY_SETTINGS: bleApplyPendingSettings(); break;
    case CMD_FACTORY_RESET:  bleFactoryReset(); break;
    case CMD_CONTROL_MODE:   bleSetControlMode((ControlMode) c.argument); break;
    case CMD_APPLY_THERMOSTAT: bleApplyThermostatSettings(); break;
    case CMD_APPLY_AUTOPOWER:  bleApplyAutoPowerSettings(); break;
    case CMD_SET_HAS_SOUND:                                    // "My fireplace has sound": offers or hides Volume and Sound (web and Home Assistant)
      g_hasSound = c.argument != 0;
      g_prefs.begin("cfg", false); g_prefs.putBool("sound", g_hasSound); g_prefs.end();
      setMessage(g_hasSound ? "Sound: Volume and Sound are offered" : "Sound: Volume and Sound are hidden");
      break;
    case CMD_BLE_RELEASE:                                      // the original remote takes over: the bridge stops regulating
      g_thermostatWanted = false; setThermostatState(THERMO_INACTIVE);
      bleReleaseLink(); setMessage("Bluetooth released"); break;
    case CMD_BLE_RESUME:   bleResumeLink(); setMessage("Connecting..."); break;
  }
  if (g_messageDirty) logLine(c.source == SOURCE_MQTT ? "mqtt" : (c.source == SOURCE_SCHEDULE ? "program" : "web"), "%s", g_message.c_str());
}

// BLE task: connects (and reconnects) to the fireplace, runs the queued commands in order and
// reads the registers every FIREPLACE_POLL_INTERVAL_MS. Updates the shared snapshot after every change.
static void bleTask(void *) {
  uint32_t lastPollMs = 0, lastClockTryMs = 0, lastThermostatMs = 0;
  bool lastReady = false, lastConnected = false, lastEnabled = true;
  for (;;) {
    setBleStep("idle");
    if (g_bleEnabled && !g_bleConnected && millis() - g_lastConnectAttemptMs > BLE_RETRY_INTERVAL_MS) {
      g_lastConnectAttemptMs = millis();
      setBleStep("connecting to the fireplace");
      bleConnectToFireplace();
    }
    if (g_bleConnected && g_blePaired && !g_bleReady) {
      setBleStep("finding the registers");
      bool found = findFireplaceCharacteristics();         // takes seconds; the link can drop meanwhile
      if (found && g_bleConnected && g_blePaired) {
        g_bleReady = true; g_connectFailures = 0;
        setBleStep("handshake and first read");
        sendInitSequence();
        readFireplaceState();
        lastPollMs = millis();
        g_bleReadyCount = g_bleReadyCount + 1;             // tells the MQTT task to republish everything
        publishSnapshot();
        logLine("ble", "ready");
      }
    }
    if (g_bleReady && !g_clockSet && millis() - lastClockTryMs > 2000) { lastClockTryMs = millis(); writeFireplaceClock(); }  // retry until NTP has a valid time

    Command c;
    if (xQueueReceive(g_commandQueue, &c, pdMS_TO_TICKS(100)) == pdTRUE) {      // also the 100 ms yield of this loop
      g_commandRunning = true;
      executeCommand(c);
      publishSnapshot();
      g_commandsCompleted++;                                  // after the snapshot, so MQTT never sees "done" before the new state
      g_commandRunning = false;
      lastPollMs = millis();
    }
    if (g_bleReady && millis() - lastPollMs > FIREPLACE_POLL_INTERVAL_MS) { lastPollMs = millis(); setBleStep("polling the registers"); readFireplaceState(); publishSnapshot(); }
    if (g_bleReady && millis() - lastThermostatMs >= THERMOSTAT_INTERVAL_MS) {          // temperature control in the bridge (a no-op in the mode "fireplace thermostat")
      lastThermostatMs = millis(); setBleStep("thermostat"); runThermostat();
      if (g_thermostatDirty) publishSnapshot();
    }
    if (lastReady != g_bleReady || lastConnected != g_bleConnected || lastEnabled != g_bleEnabled) {   // link state changed (callbacks run in the NimBLE host task)
      lastReady = g_bleReady; lastConnected = g_bleConnected; lastEnabled = g_bleEnabled;
      publishSnapshot();
    }
    g_bleStackFree = uxTaskGetStackHighWaterMark(nullptr);
  }
}

// =====================================================================================================
// 6. MQTT (everything in this section runs in mqttTask)
// =====================================================================================================
// What was last published, so only changes are sent. -1 / empty = unknown (publish at the next chance).
static int g_publishedProgram = -1;           // 0/1
static int g_publishedBleEnabled = -1;       // 0/1
static int g_publishedPower = -1, g_publishedFlameLevel = -1, g_publishedHeater = -1, g_publishedHeaterElement = -1, g_publishedLowWater = -1;
static int g_publishedHeaterPower = -1;        // 0 = low, 1 = high, 2 = unknown value
static int g_publishedVolume = -1;             // 0..6
static uint8_t g_lastSoundVolume = 3;          // volume the Sound switch goes back to when it is switched on
static int g_publishedSetpoint = -1;           // degrees; SETPOINT_NONE = "unknown" was published (heater off)
static int g_publishedTemperatureTenths = -1;  // tenths of a degree (243 = 24.3); SETPOINT_NONE = "unknown" was published
static int g_publishedControlMode = -1;        // ControlMode
static int g_publishedThermostat = -1;         // mode * 10 + ThermostatState
static const int SETPOINT_NONE = -2;           // marker for "published as unknown"
static const int TEMPERATURE_DEADBAND_TENTHS = 2;   // the temperature is only published when it moved by at least 0.2 degrees
static char g_publishedRaw[120] = "";
static bool g_brokerKnown = false;             // the broker address has been resolved
static bool g_diagnosticsDue = true;           // publish the diagnostics at the next chance (after connecting, then every 60 s)
static uint32_t g_lastDiagnosticsMs = 0;

// ---- immediate echo of MQTT commands ----
// A command takes about a second to execute on the fireplace. Home Assistant switches wait for the state topic and
// flip back to the old position when it does not change quickly ("on, off, on" flicker). So when a command arrives we
// publish the expected new state at once, and hold back older values for the controlled entities until bleTask has
// finished that command (or 8 s have passed). If the command failed, the real state is published after the hold.
static uint32_t g_holdUntilCompleted = 0;      // 0 = no hold; otherwise wait until g_commandsCompleted reaches this
static uint32_t g_holdDeadlineMs = 0;
// True while the controlled entities (power, heater, setpoint, Bluetooth link) must not be overwritten by older values.
static bool holdingForCommand() {
  return g_holdUntilCompleted != 0 && g_commandsCompleted.load() < g_holdUntilCompleted && (int32_t)(g_holdDeadlineMs - millis()) > 0;
}
// Tell Home Assistant the setpoint is unknown (shown as "unknown" instead of an old value). Used while the heater is off,
// because the fireplace only has a setpoint while the heater runs.
static void publishSetpointUnknown() {
  if (g_publishedSetpoint == SETPOINT_NONE) return;
  g_mqttClient.publish(TOPIC_SETPOINT_STATE, "None", true); g_publishedSetpoint = SETPOINT_NONE;
}
// Publish the state we expect after a command, and start holding back older values.
static void echoExpectedState(CommandType type, int argument) {
  bool echoed = false;
  const SharedState &s = g_mqttSnapshot;                 // last known real state
  bool bridgeControl = s.controlMode != CONTROL_FIREPLACE;
  auto publishOnOff = [&](const char *topic, int &published, bool on) { g_mqttClient.publish(topic, on ? "ON" : "OFF", true); published = on; echoed = true; };
  switch (type) {
    case CMD_FLAME_EFFECT:
      publishOnOff(TOPIC_POWER_STATE, g_publishedPower, argument != 0);
      if (!argument) {                                                                       // everything off includes the heater
        publishOnOff(TOPIC_HEATER_STATE, g_publishedHeater, false);
        if (!bridgeControl) publishSetpointUnknown();                                        // (the bridge setpoint stays known)
      }
      break;
    case CMD_HEATER:
      if (!argument) { publishOnOff(TOPIC_HEATER_STATE, g_publishedHeater, false); if (!bridgeControl) publishSetpointUnknown(); }
      else if (isFlameEffectOn(s)) publishOnOff(TOPIC_HEATER_STATE, g_publishedHeater, true);   // only works while the effect is on
      break;
    case CMD_SETPOINT:
      if (bridgeControl || isHeaterOn(s)) {                          // the bridge setpoint can be set at any time
        int deg = argument < s.setpointMin ? s.setpointMin : (argument > s.setpointMax ? s.setpointMax : argument);
        char text[12]; snprintf(text, sizeof(text), "%d", deg); g_mqttClient.publish(TOPIC_SETPOINT_STATE, text, true); g_publishedSetpoint = deg; echoed = true;
      }
      break;
    case CMD_BLE_RESUME:  publishOnOff(TOPIC_BLE_STATE, g_publishedBleEnabled, true); break;
    case CMD_BLE_RELEASE: publishOnOff(TOPIC_BLE_STATE, g_publishedBleEnabled, false); break;
    default: break;                                      // flame level, heater power: not an on/off switch
  }
  if (echoed) { g_holdUntilCompleted = g_commandsQueued.load(); g_holdDeadlineMs = millis() + 8000; }
}
// Queue a command that came from MQTT and, when it was accepted, echo the expected state.
static void queueMqttCommand(CommandType type, int argument) {
  if (queueCommand(type, argument, SOURCE_MQTT)) echoExpectedState(type, argument);
}

// Forget what was published, so the next publishChanges() sends everything again.
static void forgetPublishedValues() {
  g_publishedBleEnabled = g_publishedProgram = -1;
  g_publishedPower = g_publishedFlameLevel = g_publishedHeater = g_publishedHeaterElement = g_publishedLowWater = g_publishedHeaterPower = g_publishedSetpoint = g_publishedVolume = -1;
  g_publishedTemperatureTenths = -1; g_publishedRaw[0] = 0;
  g_publishedControlMode = g_publishedThermostat = -1;
  g_diagnosticsDue = true;
}

// Publish one Home Assistant discovery config: homeassistant/<component>/dimplex/<objectId>/config.
// `body` is the JSON fields of the entity without braces; the shared device block is added here.
static String g_deviceBlock = "\"dev\":{\"ids\":[\"dimplex_control\"],\"name\":\"Dimplex Control\",\"mf\":\"Dimplex\",\"mdl\":\"Opti-myst\"}";   // mqttTask only
static String g_publishedIdentKey = "";          // what the last discovery was built from (identification and the sound setting)
// Device block with the model and firmware read from the fireplace, once they are known (shown on the device page in Home Assistant).
static String identKeyOf(const SharedState &s) { return String(s.ident.known ? "1" : "0") + s.ident.name + "|" + s.ident.firmware + "|" + (g_hasSound ? "sound" : "nosound"); }
static void buildDeviceBlock(const FireplaceIdent &id) {
  String model = "Opti-myst"; if (id.known && id.name[0]) model += String(" (") + id.name + ")";
  g_deviceBlock = String("\"dev\":{\"ids\":[\"dimplex_control\"],\"name\":\"Dimplex Control\",\"mf\":\"Dimplex\",\"mdl\":\"") + model + "\"" +
                  (id.known && id.firmware[0] ? String(",\"sw\":\"") + id.firmware + "\"" : String("")) + "}";
}
static void publishEntity(const char *component, const char *objectId, const String &body) {
  String topic = String("homeassistant/") + component + "/dimplex/" + objectId + "/config";
  String payload = "{" + body + "," + g_deviceBlock + "}";
  g_mqttClient.publish(topic.c_str(), payload.c_str(), true);
}
// Remove an old discovery entity (retained empty payload).
static void removeEntity(const char *component, const char *objectId) {
  String topic = String("homeassistant/") + component + "/dimplex/" + objectId + "/config";
  g_mqttClient.publish(topic.c_str(), "", true);
}
// One diagnostic sensor that reads a key of the JSON on dimplex/diag/state. `extra` = more discovery fields (unit, class, icon).
static void publishDiagnosticSensor(const char *objectId, const char *name, const char *jsonKey, const char *extra) {
  publishEntity("sensor", objectId, String("\"name\":\"") + name + "\",\"uniq_id\":\"dimplex_" + objectId + "\",\"stat_t\":\"" + TOPIC_DIAG_STATE +
                "\",\"val_tpl\":\"{{ value_json." + jsonKey + " }}\",\"ent_cat\":\"diagnostic\"," + extra +
                ",\"avty_t\":\"" + TOPIC_AVAILABILITY + "\"");
}
// The diagnostic sensors: why the bridge restarted, how long it has been running, memory, signal strength and counters.
static void publishDiagnosticDiscovery() {
  publishDiagnosticSensor("diag_restart_reason", "Last restart reason", "restart_reason", "\"ic\":\"mdi:restart-alert\"");
  publishDiagnosticSensor("diag_restart_count", "Restart count", "restart_count", "\"stat_cla\":\"total_increasing\",\"ic\":\"mdi:counter\"");
  publishDiagnosticSensor("diag_uptime", "Uptime", "uptime", "\"unit_of_meas\":\"s\",\"dev_cla\":\"duration\",\"stat_cla\":\"measurement\"");
  publishDiagnosticSensor("diag_free_heap", "Free memory", "free_heap", "\"unit_of_meas\":\"B\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:memory\"");
  publishDiagnosticSensor("diag_min_heap", "Lowest free memory", "min_heap", "\"unit_of_meas\":\"B\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:memory\"");
  publishDiagnosticSensor("diag_wifi", "Wi-Fi signal", "wifi_rssi", "\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\",\"stat_cla\":\"measurement\"");
  publishDiagnosticSensor("diag_wifi_drops", "Wi-Fi drops", "wifi_drops", "\"stat_cla\":\"total_increasing\",\"ic\":\"mdi:wifi-off\"");
  publishDiagnosticSensor("diag_wifi_outage", "Last Wi-Fi outage", "wifi_last_outage", "\"unit_of_meas\":\"s\",\"dev_cla\":\"duration\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:wifi-off\"");
  publishDiagnosticSensor("diag_ble_connects", "Bluetooth connections", "ble_connects", "\"stat_cla\":\"total_increasing\",\"ic\":\"mdi:bluetooth-connect\"");
  publishDiagnosticSensor("diag_mqtt_failures", "MQTT connect failures", "mqtt_failures", "\"stat_cla\":\"total_increasing\",\"ic\":\"mdi:lan-disconnect\"");
  publishDiagnosticSensor("diag_stack_ble", "Free stack BLE task", "stack_ble", "\"unit_of_meas\":\"B\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:memory\"");
  publishDiagnosticSensor("diag_stack_mqtt", "Free stack MQTT task", "stack_mqtt", "\"unit_of_meas\":\"B\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:memory\"");
}
// Publish all Home Assistant entities and remove the ones that no longer exist (water sensor, volume,
// and the old read-only heater and setpoint sensors that are now switch / number).
static void publishHomeAssistantDiscovery() {
  setMqttStep("publishing discovery");
  String avail = String(",\"avty_t\":\"") + TOPIC_AVAILABILITY + "\"";
  removeEntity("binary_sensor", "water");
  removeEntity("binary_sensor", "heater");     // replaced by the heater switch
  removeEntity("sensor", "setpoint");          // replaced by the setpoint number
  removeEntity("sensor", "heater_power");      // replaced by the heater power select
  // ---- controls ----
  publishEntity("switch", "power", String("\"name\":\"Fireplace\",\"uniq_id\":\"dimplex_power\",\"cmd_t\":\"") + TOPIC_POWER_SET +
                "\",\"stat_t\":\"" + TOPIC_POWER_STATE + "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:fireplace\"" + avail);
  publishEntity("number", "level", String("\"name\":\"Flame intensity\",\"uniq_id\":\"dimplex_level\",\"cmd_t\":\"") + TOPIC_FLAME_LEVEL_SET +
                "\",\"stat_t\":\"" + TOPIC_FLAME_LEVEL_STATE + "\",\"min\":1,\"max\":6,\"step\":1,\"mode\":\"slider\",\"ic\":\"mdi:fire\"" + avail);
  if (g_hasSound) {
  publishEntity("number", "volume", String("\"name\":\"Volume\",\"uniq_id\":\"dimplex_volume\",\"cmd_t\":\"") + TOPIC_VOLUME_SET +
                "\",\"stat_t\":\"" + TOPIC_VOLUME_STATE + "\",\"min\":0,\"max\":6,\"step\":1,\"mode\":\"slider\",\"ic\":\"mdi:volume-high\"" + avail);
  publishEntity("switch", "sound", String("\"name\":\"Sound\",\"uniq_id\":\"dimplex_sound\",\"cmd_t\":\"") + TOPIC_SOUND_SET +
                "\",\"stat_t\":\"" + TOPIC_SOUND_STATE + "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:volume-high\"" + avail);
  } else { removeEntity("number", "volume"); removeEntity("switch", "sound"); }                // no sound effect: not offered
  publishEntity("switch", "heater_switch", String("\"name\":\"Heating control\",\"uniq_id\":\"dimplex_heater_switch\",\"cmd_t\":\"") + TOPIC_HEATER_SET +
                "\",\"stat_t\":\"" + TOPIC_HEATER_STATE + "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:radiator\"" + avail);
  publishEntity("number", "setpoint_number", String("\"name\":\"Setpoint\",\"uniq_id\":\"dimplex_setpoint_number\",\"cmd_t\":\"") + TOPIC_SETPOINT_SET +
                "\",\"stat_t\":\"" + TOPIC_SETPOINT_STATE + "\",\"min\":15,\"max\":30,\"step\":1,\"mode\":\"box\",\"unit_of_meas\":\"°C\","
                "\"dev_cla\":\"temperature\",\"ic\":\"mdi:thermometer-check\"" + avail);
  publishEntity("select", "heater_power", String("\"name\":\"Heater power\",\"uniq_id\":\"dimplex_heater_power_select\",\"cmd_t\":\"") + TOPIC_HEATER_POWER_SET +
                "\",\"stat_t\":\"" + TOPIC_HEATER_POWER_STATE + "\",\"options\":[\"low\",\"high\"],\"ic\":\"mdi:flash\"" + avail);
  publishEntity("switch", "ble", String("\"name\":\"Bluetooth link\",\"uniq_id\":\"dimplex_ble_link\",\"cmd_t\":\"") + TOPIC_BLE_SET +
                "\",\"stat_t\":\"" + TOPIC_BLE_STATE + "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ent_cat\":\"config\",\"ic\":\"mdi:bluetooth\"" + avail);
  publishEntity("switch", "program", String("\"name\":\"Program\",\"uniq_id\":\"dimplex_program\",\"cmd_t\":\"") + TOPIC_PROGRAM_SET +
                "\",\"stat_t\":\"" + TOPIC_PROGRAM_STATE + "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ent_cat\":\"config\",\"ic\":\"mdi:calendar-clock\"" + avail);
  // ---- read-only ----
  publishEntity("sensor", "level", String("\"name\":\"Flame intensity state\",\"uniq_id\":\"dimplex_levelstate\",\"stat_t\":\"") + TOPIC_FLAME_LEVEL_STATE +
                "\",\"ic\":\"mdi:fire\"" + avail);
  publishEntity("binary_sensor", "heater_element", String("\"name\":\"Heater element\",\"uniq_id\":\"dimplex_heater_element\",\"stat_t\":\"") + TOPIC_HEATER_ELEMENT_STATE +
                "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"dev_cla\":\"heat\",\"ic\":\"mdi:radiator\"" + avail);
  publishEntity("binary_sensor", "low_water", String("\"name\":\"Low water\",\"uniq_id\":\"dimplex_low_water\",\"stat_t\":\"") + TOPIC_LOW_WATER_STATE +
                "\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"dev_cla\":\"problem\",\"ic\":\"mdi:water-alert\"" + avail);
  publishEntity("sensor", "temperature", String("\"name\":\"Internal temperature\",\"uniq_id\":\"dimplex_temperature\",\"stat_t\":\"") + TOPIC_TEMPERATURE_STATE +
                "\",\"unit_of_meas\":\"°C\",\"dev_cla\":\"temperature\",\"stat_cla\":\"measurement\"" + avail);
  publishEntity("sensor", "control_mode", String("\"name\":\"Temperature control\",\"uniq_id\":\"dimplex_control_mode\",\"stat_t\":\"") + TOPIC_CONTROL_MODE_STATE +
                "\",\"ic\":\"mdi:thermostat\"" + avail);
  publishEntity("sensor", "thermostat", String("\"name\":\"Thermostat status\",\"uniq_id\":\"dimplex_thermostat\",\"stat_t\":\"") + TOPIC_THERMOSTAT_STATE +
                "\",\"ic\":\"mdi:thermostat-auto\"" + avail);
  publishEntity("sensor", "raw", String("\"name\":\"Raw registers\",\"uniq_id\":\"dimplex_raw\",\"stat_t\":\"") + TOPIC_RAW_STATE +
                "\",\"ent_cat\":\"diagnostic\",\"ic\":\"mdi:code-braces\"" + avail);
  publishDiagnosticDiscovery();
  logLine("mqtt", "discovery published");
}

// Incoming MQTT message: turn it into a queued command and echo the expected state (see echoExpectedState). No BLE in here.
static void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  char text[16]; unsigned n = length < sizeof(text) - 1 ? length : sizeof(text) - 1; memcpy(text, payload, n); text[n] = 0;
  bool isOn = strcmp(text, "ON") == 0;
  if (!strcmp(topic, TOPIC_POWER_SET))           queueMqttCommand(CMD_FLAME_EFFECT, isOn ? 1 : 0);                  // flame effect on/off
  else if (!strcmp(topic, TOPIC_BLE_SET))        queueMqttCommand(isOn ? CMD_BLE_RESUME : CMD_BLE_RELEASE, 0);         // Bluetooth link on/off
  else if (!strcmp(topic, TOPIC_PROGRAM_SET))    { if (isOn || !strcmp(text, "OFF")) g_programSetRequest = isOn ? 1 : 0; }   // applied by loop()
  else if (!strcmp(topic, TOPIC_HEATER_SET))     queueMqttCommand(CMD_HEATER, isOn ? 1 : 0);                        // heater on/off
  else if (!strcmp(topic, TOPIC_HEATER_POWER_SET)) {                                                                // heater power low/high (not echoed: the state follows the read-back)
    if (!strcasecmp(text, "low") || !strcasecmp(text, "high")) queueMqttCommand(CMD_HEATER_POWER, strcasecmp(text, "high") == 0 ? 1 : 0);
    else logLine("mqtt", "ignored heater power '%s' (use low or high)", text);
  }
  else if (!strcmp(topic, TOPIC_SETPOINT_SET))   queueMqttCommand(CMD_SETPOINT, (int)(atof(text) + 0.5));          // the BLE side clamps to the limits
  else if (!strcmp(topic, TOPIC_ROOM_TEMPERATURE_SET)) {                                                           // room temperature for the control mode "room sensor"
    int tenths;
    if (parseTemperatureTenths(text, tenths)) storeRoomTemperature(tenths);                                        // an invalid value does not count as a fresh reading
    else logLine("mqtt", "ignored room temperature '%s'", text);
  }
  else if (!strcmp(topic, TOPIC_FLAME_LEVEL_SET)) {                                                                // flame intensity 1..6
    int level = atoi(text); if (level < 1) level = 1; if (level > 6) level = 6;
    queueMqttCommand(CMD_FLAME_LEVEL, level);
  }
  else if (!strcmp(topic, TOPIC_VOLUME_SET) && g_hasSound) {                                                                     // volume 0..6
    int volume = atoi(text); if (volume < 0) volume = 0; if (volume > 6) volume = 6;
    queueMqttCommand(CMD_VOLUME, volume);
  }
  else if (!strcmp(topic, TOPIC_SOUND_SET) && g_hasSound) queueMqttCommand(CMD_VOLUME, isOn ? g_lastSoundVolume : 0);         // sound on/off
}

// Resolve the configured broker and point PubSubClient at it: numeric IP, *.local (mDNS) or plain DNS name.
// The mDNS lookup can block for 2 s; only mqttTask waits.
static void resolveMqttBroker() {
  IPAddress ip;
  String host = cfg_mqttHost;
  if (ip.fromString(host)) { g_mqttClient.setServer(ip, (uint16_t) atoi(cfg_mqttPort)); g_brokerKnown = true; return; }
  if (host.endsWith(".local")) {
    IPAddress resolved = MDNS.queryHost(host.substring(0, host.length() - 6), 2000);
    if ((uint32_t) resolved != 0) {
      logLine("mdns", "%s -> %s", cfg_mqttHost, resolved.toString().c_str());
      g_mqttClient.setServer(resolved, (uint16_t) atoi(cfg_mqttPort)); g_brokerKnown = true;
    } else {
      logLine("mdns", "could not resolve %s (retrying)", cfg_mqttHost);
      g_brokerKnown = false;
    }
    return;
  }
  g_mqttClient.setServer(cfg_mqttHost, (uint16_t) atoi(cfg_mqttPort)); g_brokerKnown = true;
}
// One connect attempt, at most every `wait` ms; `wait` doubles after each failure (3 s ... 30 s).
// On success: announce online, subscribe to the command topics and publish discovery. After 3 failures
// the broker address is resolved again. Returns true when connected.
static bool tryMqttConnect() {
  static uint32_t lastAttemptMs = 0, waitMs = 3000;
  static uint8_t failures = 0;
  if (millis() - lastAttemptMs < waitMs) return false;
  lastAttemptMs = millis();
  if (g_mqttClient.connect("dimplex-control", cfg_mqttUser, cfg_mqttPassword, TOPIC_AVAILABILITY, 0, true, "offline")) {
    logLine("mqtt", "connected");
    g_mqttClient.publish(TOPIC_AVAILABILITY, "online", true);
    g_mqttClient.subscribe(TOPIC_POWER_SET); g_mqttClient.subscribe(TOPIC_FLAME_LEVEL_SET);
    g_mqttClient.subscribe(TOPIC_HEATER_SET); g_mqttClient.subscribe(TOPIC_SETPOINT_SET); g_mqttClient.subscribe(TOPIC_BLE_SET);
    g_mqttClient.subscribe(TOPIC_ROOM_TEMPERATURE_SET); g_mqttClient.subscribe(TOPIC_HEATER_POWER_SET); g_mqttClient.subscribe(TOPIC_PROGRAM_SET);
    g_mqttClient.subscribe(TOPIC_VOLUME_SET); g_mqttClient.subscribe(TOPIC_SOUND_SET);
    buildDeviceBlock(g_mqttSnapshot.ident); g_publishedIdentKey = identKeyOf(g_mqttSnapshot);
    publishHomeAssistantDiscovery();
    forgetPublishedValues();                       // republish everything after (re)connecting
    waitMs = 3000; failures = 0;
    return true;
  }
  g_mqttFailCount = g_mqttFailCount + 1;
  logLine("mqtt", "connect failed rc=%d (next try in %lu s)", g_mqttClient.state(), (unsigned long)(waitMs * 2 > 30000 ? 30 : waitMs * 2 / 1000));
  waitMs = waitMs * 2 > 30000 ? 30000 : waitMs * 2;
  if (++failures >= 3) { failures = 0; g_brokerKnown = false; }   // the broker IP may have changed
  return false;
}
// Publish every value that differs from what was published last.
static void publishChanges(const SharedState &s) {
  // New identification or a changed sound setting: build the device block again and publish the entities again.
  String identKey = identKeyOf(s);
  if (identKey != g_publishedIdentKey) { g_publishedIdentKey = identKey; buildDeviceBlock(s.ident); publishHomeAssistantDiscovery(); forgetPublishedValues(); }
  bool hold = holdingForCommand();                          // older values of the controlled entities are skipped while true
  if (!hold && (int) s.bleEnabled != g_publishedBleEnabled) {       // known even while the link is released
    g_mqttClient.publish(TOPIC_BLE_STATE, s.bleEnabled ? "ON" : "OFF", true); g_publishedBleEnabled = s.bleEnabled;
    logLine("pub", "ble link enabled=%d", s.bleEnabled);
  }
  if ((int) g_programOn != g_publishedProgram) { g_mqttClient.publish(TOPIC_PROGRAM_STATE, g_programOn ? "ON" : "OFF", true); g_publishedProgram = g_programOn; logLine("pub", "program=%d", (int) g_programOn); }
  // The temperature control mode and the thermostat status do not depend on the Bluetooth link: publish them at once.
  if ((int) s.controlMode != g_publishedControlMode) {
    g_mqttClient.publish(TOPIC_CONTROL_MODE_STATE, controlModeText(s.controlMode), true); g_publishedControlMode = s.controlMode;
    logLine("pub", "temperature control=%s", controlModeText(s.controlMode));
  }
  int thermostatCode = s.controlMode * 10 + s.thermostatState;
  if (thermostatCode != g_publishedThermostat) {
    g_mqttClient.publish(TOPIC_THERMOSTAT_STATE, thermostatStateText(s.controlMode, s.thermostatState), true); g_publishedThermostat = thermostatCode;
    logLine("pub", "thermostat=%s", thermostatStateText(s.controlMode, s.thermostatState));
  }
  bool bridgeControl = s.controlMode != CONTROL_FIREPLACE;
  if (bridgeControl && !hold && s.bridgeSetpoint != g_publishedSetpoint) {    // the bridge's own setpoint is known without a link, also with the heater off
    char text[12]; snprintf(text, sizeof(text), "%d", s.bridgeSetpoint); g_mqttClient.publish(TOPIC_SETPOINT_STATE, text, true); g_publishedSetpoint = s.bridgeSetpoint;
  }
  if (!s.valid) {                                           // no reading yet (e.g. after a restart): do not show old retained values
    if (!bridgeControl) publishSetpointUnknown();
    if (g_publishedTemperatureTenths != SETPOINT_NONE) { g_mqttClient.publish(TOPIC_TEMPERATURE_STATE, "None", true); g_publishedTemperatureTenths = SETPOINT_NONE; }
    return;
  }
  bool effectOn = (s.regControl[0] != 0);
  if (!hold && (int) effectOn != g_publishedPower) { g_mqttClient.publish(TOPIC_POWER_STATE, effectOn ? "ON" : "OFF", true); g_publishedPower = effectOn; logLine("pub", "power=%d", effectOn); }
  if (s.flameLevel >= 1 && s.flameLevel != g_publishedFlameLevel) {          // 0x0042 = flame intensity (independent of power)
    char text[4]; snprintf(text, sizeof(text), "%u", s.flameLevel); g_mqttClient.publish(TOPIC_FLAME_LEVEL_STATE, text, true); g_publishedFlameLevel = s.flameLevel;
    logLine("pub", "level=%u", s.flameLevel);
  }
  if (g_hasSound && (int) s.volume != g_publishedVolume) {                                 // volume 0..6 and the Sound switch (on = above 0)
    char text[4]; snprintf(text, sizeof(text), "%u", s.volume); g_mqttClient.publish(TOPIC_VOLUME_STATE, text, true);
    g_mqttClient.publish(TOPIC_SOUND_STATE, s.volume > 0 ? "ON" : "OFF", true);
    if (s.volume > 0 && s.volume <= 6) g_lastSoundVolume = s.volume;
    g_publishedVolume = s.volume; logLine("pub", "volume=%u", s.volume);
  }
  bool heaterOn = isHeaterSwitchOn(s);                      // with bridge control: the user's wish, not the momentary state of the element
  if (!hold && (int) heaterOn != g_publishedHeater) { g_mqttClient.publish(TOPIC_HEATER_STATE, heaterOn ? "ON" : "OFF", true); g_publishedHeater = heaterOn; logLine("pub", "heater=%d", heaterOn); }
  bool elementOn = isHeaterOn(s);                           // the element itself: no echo hold, it is a read-only state
  if ((int) elementOn != g_publishedHeaterElement) { g_mqttClient.publish(TOPIC_HEATER_ELEMENT_STATE, elementOn ? "ON" : "OFF", true); g_publishedHeaterElement = elementOn; logLine("pub", "heater element=%d", elementOn); }
  if ((int) s.lowWater != g_publishedLowWater) { g_mqttClient.publish(TOPIC_LOW_WATER_STATE, s.lowWater ? "ON" : "OFF", true); g_publishedLowWater = s.lowWater; logLine("pub", "low water=%d", s.lowWater); }
  int powerCode = (s.regHeaterPower == 0x01) ? 0 : (s.regHeaterPower == 0x03 ? 1 : 2);
  if (powerCode != g_publishedHeaterPower) {
    const char *text = powerCode == 2 ? "None" : (powerCode ? "high" : "low");       // `None` = unknown to Home Assistant (the Debug page shows the raw value)
    g_mqttClient.publish(TOPIC_HEATER_POWER_STATE, text, true); g_publishedHeaterPower = powerCode;
  }
  if (!hold && !bridgeControl) {                             // (with bridge control the setpoint was published above)
    if (heaterOn && s.setpoint > 0) {
      if (s.setpoint != g_publishedSetpoint) { char text[12]; snprintf(text, sizeof(text), "%d", s.setpoint); g_mqttClient.publish(TOPIC_SETPOINT_STATE, text, true); g_publishedSetpoint = s.setpoint; }
    } else if (!heaterOn) {
      publishSetpointUnknown();                              // heater off: no setpoint
    }
  }
  int temperatureTenths = s.regTemperature[1] * 10 + s.regTemperature[2] % 10;
  int temperatureChange = temperatureTenths - g_publishedTemperatureTenths;
  if (g_publishedTemperatureTenths < 0 || temperatureChange >= TEMPERATURE_DEADBAND_TENTHS || -temperatureChange >= TEMPERATURE_DEADBAND_TENTHS) {
    char temperature[10]; snprintf(temperature, sizeof(temperature), "%d.%d", temperatureTenths / 10, temperatureTenths % 10);
    g_mqttClient.publish(TOPIC_TEMPERATURE_STATE, temperature, true); g_publishedTemperatureTenths = temperatureTenths;
  }
  char hex3c[8], hex63[6], raw[80];                         // only registers that are not understood yet (the others have their own entities)
  bytesToHex(hex3c, s.regUnknown3c, 3); bytesToHex(hex63, s.regUnknown63, 2);
  char hex51[6], hex36[6]; bytesToHex(hex51, s.regExtra51, 2); bytesToHex(hex36, s.regExtra36, 2);
  snprintf(raw, sizeof(raw), "3c=%s 63=%s 51=%s 26=%02x 36=%s 24=%02x", hex3c, hex63, hex51, s.regExtra26, hex36, s.regExtra24);
  if (strcmp(raw, g_publishedRaw) != 0) { g_mqttClient.publish(TOPIC_RAW_STATE, raw, true); strlcpy(g_publishedRaw, raw, sizeof(g_publishedRaw)); }
}

// Publish the health values as one JSON message (retained). Called after connecting and then every 60 s.
static void publishDiagnostics() {
  char json[480];
  snprintf(json, sizeof(json),
           "{\"restart_reason\":\"%s\",\"restart_count\":%lu,\"uptime\":%lu,\"free_heap\":%lu,\"min_heap\":%lu,\"wifi_rssi\":%d,"
           "\"ble_connects\":%lu,\"mqtt_failures\":%lu,\"stack_ble\":%lu,\"stack_mqtt\":%lu,\"wifi_drops\":%lu,\"wifi_last_outage\":%lu}",
           g_restartReason, (unsigned long) g_bootCount, (unsigned long) (esp_timer_get_time() / 1000000ULL), (unsigned long) ESP.getFreeHeap(),
           (unsigned long) ESP.getMinFreeHeap(), (int) WiFi.RSSI(), (unsigned long) g_bleReadyCount, (unsigned long) g_mqttFailCount,
           (unsigned long) g_bleStackFree, (unsigned long) g_mqttStackFree, (unsigned long) g_wifiDrops, (unsigned long) g_wifiLastOutageSeconds);
  g_mqttClient.publish(TOPIC_DIAG_STATE, json, true);
  g_diagnosticsDue = false; g_lastDiagnosticsMs = millis();
}

// MQTT task: keeps the broker connection (with backoff), handles incoming commands and publishes
// state changes from the snapshot. Waits only in its own calls, never blocks the web page or BLE.
static void mqttTask(void *) {
  uint32_t lastVersion = 0xFFFFFFFF, lastBleReadyCount = 0, lastResolveMs = 0;
  g_mqttClient.setCallback(onMqttMessage);
  g_mqttClient.setBufferSize(768);
  g_mqttClient.setSocketTimeout(3);                // seconds; a silent broker must not hold this task for 15 s
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) { g_mqttUp = false; vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    if (!g_brokerKnown) {
      if (lastResolveMs == 0 || millis() - lastResolveMs > 4000) { lastResolveMs = millis(); setMqttStep("resolving the broker"); resolveMqttBroker(); }
    } else if (!g_mqttClient.connected()) {
      g_mqttUp = false;
      setMqttStep("connecting to the broker");
      if (tryMqttConnect()) { lastVersion = 0xFFFFFFFF; lastBleReadyCount = g_bleReadyCount; }   // force a full publish
    } else {
      g_mqttUp = true;
      setMqttStep("client loop");
      g_mqttClient.loop();
      if (g_holdUntilCompleted != 0 && !holdingForCommand()) { g_holdUntilCompleted = 0; lastVersion = 0xFFFFFFFF; }   // hold over: publish the real state
      if (lastBleReadyCount != g_bleReadyCount) { lastBleReadyCount = g_bleReadyCount; forgetPublishedValues(); lastVersion = 0xFFFFFFFF; }   // BLE link (re)established
      if (lastVersion != g_sharedVersion) { lastVersion = g_sharedVersion; copySnapshot(g_mqttSnapshot); setMqttStep("publishing changes"); publishChanges(g_mqttSnapshot); }
      if (g_diagnosticsDue || millis() - g_lastDiagnosticsMs > 60000) { setMqttStep("publishing diagnostics"); publishDiagnostics(); }
    }
    g_mqttStackFree = uxTaskGetStackHighWaterMark(nullptr);
    vTaskDelay(pdMS_TO_TICKS(10));                 // feeds the watchdog and leaves Wi-Fi/BLE CPU time on core 0
  }
}

// =====================================================================================================
// 7. WEB PAGES (run in loop(), core 1; never call BLE or MQTT)
// =====================================================================================================
// Three pages, reachable through the menu at the top:
//   /          Main      Bluetooth link, flame effect, heater, setpoint (+ the internal temperature)
//   /settings  Settings  flame level, heater power, volume, fireplace selection, factory reset
//   /debug     Debug     raw registers, temperature table, status log download, system information
// ---- weekly program: planner, rule editing, page (docs/design.md section 5.7). All of it runs in loop(). ----
#define PROGRAM_RETRY_MS     30000UL     // check the result and send the command again after this long
#define PROGRAM_GIVE_UP_MS   300000UL    // give up after 5 minutes (requirement P6)
static ScheduleState g_scheduleState = { false, 0 };
static struct { ScheduleAction action; uint32_t startMs; uint32_t lastTryMs; bool tried; } g_programPending = { SCHED_NONE, 0, 0, false };
static bool g_timeKnown = false;                 // local time is valid (NTP has synced)

static void setProgramOn(bool on) {
  if (g_programOn == on) return;
  g_programOn = on; saveProgramOn();
  logLine("program", "program %s", on ? "on" : "off");
}
// Moment of the last NTP sync (epoch seconds, 0 = none yet), set by the SNTP callback for the clock line on the Program page.
static volatile time_t g_lastNtpSync = 0;
static void ntpSynced(struct timeval *tv) { g_lastNtpSync = tv->tv_sec; }
// Local time as minute key and weekday (0 = Monday); false while NTP has not synced.
static bool localMinuteKey(uint32_t &key, int &weekday) {
  struct tm t; if (!getLocalTime(&t, 0)) return false;
  key = scheduleDayNumber(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday) * 1440u + (uint32_t)(t.tm_hour * 60 + t.tm_min);
  weekday = (t.tm_wday + 6) % 7;
  return true;
}
// Is the fireplace in the state the action wants? (snapshot of bleTask's state)
static bool programActionDone(ScheduleAction a) {
  copySnapshot(g_webSnapshot);
  const SharedState &s = g_webSnapshot;
  if (!s.valid) return false;
  return a == SCHED_ON ? (isFlameEffectOn(s) && isHeaterSwitchOn(s)) : !isFlameEffectOn(s);   // off and off-if-on: the flame effect is off
}
// An off-only moment does nothing when the fireplace is already off (flame effect and heater switch both off).
static bool fireplaceAlreadyOff() {
  copySnapshot(g_webSnapshot);
  const SharedState &s = g_webSnapshot;
  return s.valid && !isFlameEffectOn(s) && !isHeaterSwitchOn(s);
}
static void sendProgramCommand(ScheduleAction a) {
  bool ok = a == SCHED_ON ? queueCommand(CMD_HEATER, 2, SOURCE_SCHEDULE)          // flame effect first, then the heater, as the web button does
                          : queueCommand(CMD_FLAME_EFFECT, 0, SOURCE_SCHEDULE);   // everything off
  if (!ok) logLine("program", "command queue full, will retry");
}
// Called every pass of loop(); acts once a second.
static void programTick() {
  static uint32_t lastMs = 0;
  if (millis() - lastMs < 1000) return;
  lastMs = millis();
  if (g_programSetRequest >= 0) { bool on = g_programSetRequest != 0; g_programSetRequest = -1; setProgramOn(on); }
  uint32_t key; int weekday;
  g_timeKnown = localMinuteKey(key, weekday);
  if (!g_timeKnown || !g_programOn) { scheduleReset(g_scheduleState); g_programPending.action = SCHED_NONE; return; }   // no catch-up later (P7)
  ScheduleAction due = scheduleDue(g_rules, g_ruleCount, g_scheduleState, key, weekday);
  if (due != SCHED_NONE) {
    g_programPending.action = due; g_programPending.startMs = millis(); g_programPending.tried = false;
    logLine("program", "moment due: %s", due == SCHED_ON ? "on" : due == SCHED_OFF ? "off" : "off (only if on)");
  }
  if (g_programPending.action == SCHED_NONE) return;
  uint32_t now = millis();
  if (g_programPending.action == SCHED_OFF_IF_ON && !g_programPending.tried && fireplaceAlreadyOff()) {
    logLine("program", "already off, nothing to do"); g_programPending.action = SCHED_NONE; return;
  }
  if (g_programPending.tried && now - g_programPending.lastTryMs < PROGRAM_RETRY_MS) return;
  if (g_programPending.tried && programActionDone(g_programPending.action)) { logLine("program", "done"); g_programPending.action = SCHED_NONE; return; }
  if (now - g_programPending.startMs >= PROGRAM_GIVE_UP_MS) { logLine("program", "gave up: the fireplace did not follow within 5 minutes"); g_programPending.action = SCHED_NONE; return; }
  g_programPending.tried = true; g_programPending.lastTryMs = now;
  sendProgramCommand(g_programPending.action);
}

// "HH:MM" -> minutes since midnight, or -1.
static int parseClockMinutes(const String &text) {
  const char *c = text.c_str();
  if (text.length() != 5 || c[2] != ':') return -1;
  if (!isdigit(c[0]) || !isdigit(c[1]) || !isdigit(c[3]) || !isdigit(c[4])) return -1;
  int h = (c[0] - '0') * 10 + (c[1] - '0'), m = (c[3] - '0') * 10 + (c[4] - '0');
  return (h > 23 || m > 59) ? -1 : h * 60 + m;
}
static String clockText(int minutes) { char b[8]; snprintf(b, sizeof(b), "%02d:%02d", minutes / 60, minutes % 60); return String(b); }
static String daysText(uint8_t days) {
  static const char *names[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
  if ((days & 0x7f) == 0x7f) return "Every day";
  String t; for (int d = 0; d < 7; d++) if (days & (1 << d)) { if (t.length()) t += " "; t += names[d]; }
  return t;
}
// Each page is a fixed frame around one "live" block. The page script fetches /live?p=<page> every few seconds and
// replaces that block, so values follow the fireplace without pressing a button. Forms are placed outside the
// live block, so a refresh never clears what you are typing.
static const char *PAGE_MAIN = "main", *PAGE_SETTINGS = "settings", *PAGE_DEBUG = "debug", *PAGE_PROGRAM = "program";
static const char *g_renderPage = PAGE_MAIN;   // page being rendered: buttons return to the same page after a press
static String g_webMessage = "";               // message generated by the web layer itself
static uint32_t g_webMessageTimeMs = 0;

// Address of a /set action; adds "&r=<page>" so the redirect after the action returns to the page you were on.
static String setHref(const String &query) {
  String href = "/set?" + query;
  if (strcmp(g_renderPage, PAGE_MAIN) != 0) href += String("&r=") + g_renderPage;
  return href;
}
// ---- feedback for pressed buttons ----
// After a button press the requested choice is shown in red ("wait") until the fireplace really reports it; only then it turns
// orange ("on", the current state). Only the web layer (loop(), core 1) touches this table.
static AwaitedValue g_awaited[AW_COUNT];
static const uint32_t AWAIT_SETTLE_MS = 2000;     // after all commands finished, wait this long for the state to show up
static const uint32_t AWAIT_GIVE_UP_MS = 15000;   // never show "waiting" longer than this

// Remember that the user asked for `target` on `control` (choices: on = 1 / off = 0, level number, degrees...).
static void awaitControl(AwaitedControl control, int target) { g_awaited[control] = { true, target, millis() }; }
// True when the fireplace state in `s` already equals the requested `target` of `control`.
static bool awaitedTargetReached(AwaitedControl control, int target, const SharedState &s) {
  switch (control) {
    case AW_BLE:          return target ? (s.bleEnabled && s.ready) : !s.bleEnabled;
    case AW_EFFECT:       return (isFlameEffectOn(s) ? 1 : 0) == target;
    case AW_HEATER:       return (isHeaterSwitchOn(s) ? 1 : 0) == target;
    case AW_HEATER_POWER: return s.regHeaterPower == (target ? 0x03 : 0x01);
    case AW_SETPOINT:     return displayedSetpoint(s) == target;
    case AW_FLAME_LEVEL:  return s.flameLevel == target;
    case AW_VOLUME:       return s.volume == target;
    case AW_CONTROL_MODE: return s.controlMode == target;
    default:              return true;
  }
}
// Clear the entries that are confirmed, failed (nothing pending any more) or too old. Called before each live block is built.
static void updateAwaited(const SharedState &s, uint32_t pending) {
  for (int i = 0; i < AW_COUNT; i++) {
    AwaitedValue &a = g_awaited[i];
    if (!a.active) continue;
    uint32_t age = millis() - a.sinceMs;
    if (awaitedTargetReached((AwaitedControl) i, a.target, s) || age > AWAIT_GIVE_UP_MS || (pending == 0 && age > AWAIT_SETTLE_MS)) a.active = false;
  }
}
static bool anyAwaited() { for (int i = 0; i < AW_COUNT; i++) if (g_awaited[i].active) return true; return false; }

// A choice button. Colours: green = current state "on" (or any selected value), red = current state "off",
// orange = this choice was requested but the fireplace has not confirmed it yet, grey = not selected.
// While a request for this control is open, the old state is not coloured, so only one button has a colour.
static String choiceButton(const String &label, const String &href, bool isCurrent, AwaitedControl control, int choice) {
  const AwaitedValue &a = g_awaited[control];
  bool isOffChoice = (choice == 0) && (control == AW_BLE || control == AW_EFFECT || control == AW_HEATER);
  const char *style = a.active ? (a.target == choice ? " wait" : "") : (isCurrent ? (isOffChoice ? " off" : " on") : "");
  return "<a class='b" + String(style) + "' href='" + href + "'>" + label + "</a> ";
}
// An <a> styled as a button; `highlighted` = the current choice.
static String linkButton(const String &label, const String &href, bool highlighted) {
  return "<a class='b" + String(highlighted ? " on" : "") + "' href='" + href + "'>" + label + "</a> ";
}
// A row of numbered buttons from `first` to `last` that all send /set?<parameter>=<number>.
static String linkButtonRow(const char *parameter, AwaitedControl control, int current, int first, int last, const char *labelPrefix = "") {
  String html;
  for (int i = first; i <= last; i++) html += choiceButton(String(labelPrefix) + String(i), setHref(String(parameter) + "=" + i), i == current, control, i);
  return html;
}
// Escape text for use inside HTML ("<Dimplex>" in a device name would otherwise vanish).
static String htmlEscape(const char *text) {
  String out;
  for (const char *p = text; *p; p++) {
    if (*p == '<') out += "&lt;"; else if (*p == '>') out += "&gt;"; else if (*p == '&') out += "&amp;"; else if (*p == '\'') out += "&#39;"; else out += *p;
  }
  return out;
}
// Seconds -> "h:mm:ss".
static String formatUptime(uint32_t seconds) {
  char text[16]; snprintf(text, sizeof(text), "%lu:%02lu:%02lu", (unsigned long)(seconds / 3600), (unsigned long)((seconds / 60) % 60), (unsigned long)(seconds % 60));
  return text;
}
// Short description of a history row for the page table, e.g. "heater high 21&deg;C F3".
static String describeSample(const StatusSample &x) {
  if (x.control0 == 0) return "off";
  bool heating = (x.heater0 & 0x04) == 0;
  if (!heating) return "effect F" + String(x.flameLevel);
  return String("heater ") + (x.heaterPower == 0x03 ? "high" : (x.heaterPower == 0x01 ? "low" : "?")) + " " + String(x.setpoint) + "&deg;C F" + String(x.flameLevel);
}
// Tenths of a degree as text: 213 -> "21.3".
static String tenthsText(int tenths) {
  char text[12]; snprintf(text, sizeof(text), "%s%d.%d", tenths < 0 ? "-" : "", abs(tenths) / 10, abs(tenths) % 10);
  return text;
}
// A time span for the page: "42 s" or "5 min".
static String formatAge(uint32_t ms) { return ms < 120000UL ? String(ms / 1000) + " s" : String(ms / 60000UL) + " min"; }
// One or two lines under the Heater buttons that say what the bridge's thermostat is doing (empty without bridge control).
static String buildThermostatStatus(const SharedState &s) {
  if (s.controlMode == CONTROL_FIREPLACE) return "";
  bool external = s.controlMode == CONTROL_EXTERNAL;
  int setpointTenths = s.bridgeSetpoint * 10;
  int offAbove = setpointTenths + (external ? s.thermo.externalOffAbove : s.thermo.internalOffAbove);
  int onBelow  = setpointTenths - (external ? s.thermo.externalOnBelow  : s.thermo.internalOnBelow);
  String now = s.controlTempValid ? " (now " + tenthsText(s.controlTempTenths) + "&deg;C)" : String("");
  String h = "<p class=dim>Control: <b>" + String(controlModeText(s.controlMode)) + "</b>. ";
  switch (s.thermostatState) {
    case THERMO_HEATING:   h += "Heating: the heater switches off at " + tenthsText(offAbove) + "&deg;C" + now + "."; break;
    case THERMO_SATISFIED: h += "Target reached: the heater is off and switches on again at " + tenthsText(onBelow) + "&deg;C or lower" + now + "."; break;
    case THERMO_NO_SENSOR: {
      int tenths; uint32_t ageMs;
      h += readRoomTemperature(tenths, ageMs) ? "<b>No recent room temperature</b> (last one " + formatAge(ageMs) + " ago, limit " + String(s.thermo.timeoutMinutes) + " min)"
                                              : String("<b>No room temperature received yet</b>");
      h += ": the heater is off. It starts again by itself when a new value arrives on <i>" + String(TOPIC_ROOM_TEMPERATURE_SET) + "</i>.";
      break;
    }
    default: h += "Heating is off. Press On to heat towards the setpoint."; break;
  }
  return h + "</p>";
}

// Number of commands that are queued or running.
static uint32_t pendingCommands() { return uxQueueMessagesWaiting(g_commandQueue) + (g_commandRunning ? 1 : 0); }
static String formatMs(uint32_t us) { return String(us / 1000.0, 1) + " ms"; }
// Show a message from the web layer on the next page refresh(es).
static void setWebMessage(const String &text) { g_webMessage = text; g_webMessageTimeMs = millis(); }

// Top of every live block: a hidden marker that makes the script refresh faster while something is going on,
// the result messages of the last actions, and the "working" line.
static String buildLiveHeader(const SharedState &s, uint32_t pending) {
  String h;
  if (pending || anyAwaited() || s.scanning || (s.bleEnabled && !s.ready)) h += "<span data-busy hidden></span>";
  if (g_webMessage.length() && millis() - g_webMessageTimeMs < MESSAGE_SHOW_TIME_MS) h += "<p class=msg>" + g_webMessage + "</p>";
  if (s.message[0] && millis() - s.messageTimeMs < MESSAGE_SHOW_TIME_MS) h += "<p class=msg>" + htmlEscape(s.message) + "</p>";
  if (pending) h += "<p class=dim>Working&hellip; (" + String(pending) + " command" + (pending > 1 ? "s" : "") + " in progress)</p>";
  return h;
}

// Live block of the Main page: Bluetooth link, flame effect, heater, setpoint and the internal temperature.
static String buildMainLive(const SharedState &s) {
  bool ready = s.ready && s.valid;
  bool bridgeControl = s.controlMode != CONTROL_FIREPLACE;
  // heaterOn = what the Heater buttons show (with bridge control: the user's wish); heaterRunning = the heater of the fireplace is really on
  bool effectOn = ready && isFlameEffectOn(s), heaterOn = ready && isHeaterSwitchOn(s), heaterRunning = ready && isHeaterOn(s);
  String h;
  // "Connected" is green only when the link is really up; while the bridge is still connecting it is orange, like any other
  // switch that is on its way (the fireplace can be slow or far away).
  bool connecting = s.bleEnabled && !s.ready;
  String connectedButton = connecting && !g_awaited[AW_BLE].active
                         ? "<a class='b wait' href='" + setHref("ble=on") + "'>Connected</a> "
                         : choiceButton("Connected", setHref("ble=on"), s.bleEnabled, AW_BLE, 1);
  if (ready && s.lowWater) h += "<p class=msg style='background:#f8d7da'><b>Low water.</b> The mist maker is dry: fill the water tank or check that the mist maker sits in its opening. The fireplace switches the flame effect off by itself.</p>";
  if (ready && s.heaterTrip) {
    h += "<p class=msg style='background:#f8d7da'><b>Heater switched off by the fireplace.</b> Probably over-temperature: the internal temperature was ";
    h += String(s.heaterTripTempTenths / 10) + "." + String(abs(s.heaterTripTempTenths % 10)) + " &deg;C (fireplace setpoint " + String(s.heaterTripSetpoint) + " &deg;C). ";
    h += "Check that nothing (a chair, a curtain) blocks the air in front of or above the fireplace, then switch the heating on again.</p>";
  }
  h += "<h3>Bluetooth</h3>" + connectedButton + choiceButton("Released (use remote)", setHref("ble=off"), !s.bleEnabled, AW_BLE, 0);
  h += "<p class=dim>";
  if (!s.bleEnabled)  h += "Released: the original remote can connect. Values below are the last known.";
  else if (s.ready)   h += "Connected and paired to the fireplace.";
  else {
    h += "Connecting to the fireplace&hellip;";
    if (s.connectFailures > 0)                           // why the last attempt failed (the Debug page log has the details)
      h += String("<br>Last attempt failed (") + String(s.connectFailures) + "x since the last success): error " + String(s.connectError) + " (0x" + String(s.connectError, HEX) + "), " + bleErrorText(s.connectError);
  }
  h += "</p>";

  h += "<h3>Flame effect</h3>" + choiceButton("On", setHref("fx=on"), effectOn, AW_EFFECT, 1) + choiceButton("Off (all off)", setHref("fx=off"), ready && !effectOn, AW_EFFECT, 0);

  if (s.hasSound) h += "<h3>Volume</h3>" + linkButtonRow("vol", AW_VOLUME, ready ? s.volume : -1, 0, 6);     // only for fireplaces with a sound effect (Settings page)

  h += "<h3>Heating</h3>" + choiceButton("On", setHref("heater=on"), heaterOn, AW_HEATER, 1) + choiceButton("Off", setHref("heater=off"), ready && !heaterOn, AW_HEATER, 0);
  h += bridgeControl ? buildThermostatStatus(s) : String("<p class=dim>Heating On switches the flame effect on first when it is off. Without the flame effect the fireplace cannot heat.</p>");

  h += "<h3>Setpoint</h3>";
  if (bridgeControl || heaterRunning) {            // the bridge's own setpoint can be set at any time; the fireplace's only while its heater runs
    int shown = displayedSetpoint(s);
    h += linkButton("&minus;1", setHref("spd=-1"), false) + "<b class='big" + String(g_awaited[AW_SETPOINT].active ? " pending" : "") + "'>" + String(g_awaited[AW_SETPOINT].active ? g_awaited[AW_SETPOINT].target : shown) + "&deg;C</b> " + linkButton("+1", setHref("spd=1"), false);
    h += "<form action='/set' style='margin-top:6px'>Set: <input type=number name=sp min=" + String(s.setpointMin) + " max=" + String(s.setpointMax) +
         " value=" + String(shown) + "> <button class=b>Apply</button> <span class=dim>(" + String(s.setpointMin) + "&ndash;" + String(s.setpointMax) + ")</span></form>";
    if (bridgeControl) h += "<p class=dim>Setpoint of the bridge's control. It is saved in the bridge and the fireplace gets this value + " + String(FIREPLACE_BACKUP_OFFSET_DEGREES) + " &deg;C as back-up thermostat.</p>";
  } else h += "<p class=dim>Only available while the heater is on (the fireplace starts at 21&deg;C).</p>";

  if (s.controlMode == CONTROL_EXTERNAL) {
    h += "<h3>Room temperature <span class=dim>(received over MQTT)</span></h3>";
    int tenths; uint32_t ageMs;
    if (readRoomTemperature(tenths, ageMs)) h += "<span class=big>" + tenthsText(tenths) + "&deg;C</span> <span class=dim>received " + formatAge(ageMs) + " ago</span>";
    else h += "<p class=dim>Nothing received yet on <i>" + String(TOPIC_ROOM_TEMPERATURE_SET) + "</i>.</p>";
  }

  h += "<h3>Temperature <span class=dim>(sensor inside the fireplace, not the room)</span></h3>";
  if (ready) h += "<span class=big>" + String(s.regTemperature[1]) + "." + String(s.regTemperature[2] % 10) + "&deg;C</span> <span class=dim>read " + String((millis() - s.lastReadMs) / 1000) + " s ago</span>";
  else h += "<p class=dim>No data yet.</p>";
  return h;
}

// Live block of the Settings page: flame level, heater power, temperature control mode, volume and the fireplace selection (with the scan result).
static String buildSettingsLive(const SharedState &s) {
  bool ready = s.ready && s.valid;
  int level = s.flameLevel < 1 ? 1 : s.flameLevel;
  String h;
  h += "<h3>Flame level</h3>" + linkButtonRow("flame", AW_FLAME_LEVEL, ready ? level : -1, 1, 6, "F");

  h += "<h3>Heater power</h3>";
  if (s.autoPowerActive) {
    h += String("<p><b>Automatic</b>: ") + (ready && s.regHeaterPower == 0x03 ? "high (1.8 kW)" : (ready && s.regHeaterPower == 0x01 ? "low (0.9 kW)" : "unknown")) +
         (s.autoShortfallValid ? " &middot; shortfall " + tenthsText(s.autoShortfallTenths) + " &deg;C" : "") + "</p>"
         "<p class=dim>The bridge chooses the power (Auto heater power, below). The manual choice is switched off while Auto is on.</p>";
  } else {
    h += choiceButton("Low (0.9 kW)", setHref("hpwr=low"), ready && s.regHeaterPower == 0x01, AW_HEATER_POWER, 0) + choiceButton("High (1.8 kW)", setHref("hpwr=high"), ready && s.regHeaterPower == 0x03, AW_HEATER_POWER, 1);
    h += "<p class=dim>Can only be changed while the heater is on. The fireplace remembers the setting.</p>";
  }
  if (ready && s.regHeaterPower != 0x01 && s.regHeaterPower != 0x03) h += "<p class=dim>Register 0x0048 = " + String(s.regHeaterPower, HEX) + "</p>";

  // Which temperature control is used (a button press); the margins and time-out are in the form below on this page.
  h += "<h3>Temperature control</h3>";
  h += choiceButton("Fireplace thermostat", setHref("ctl=fireplace"), s.controlMode == CONTROL_FIREPLACE, AW_CONTROL_MODE, CONTROL_FIREPLACE) +
       choiceButton("Room sensor (MQTT)", setHref("ctl=room"), s.controlMode == CONTROL_EXTERNAL, AW_CONTROL_MODE, CONTROL_EXTERNAL) +
       choiceButton("Internal sensor", setHref("ctl=internal"), s.controlMode == CONTROL_INTERNAL, AW_CONTROL_MODE, CONTROL_INTERNAL);
  h += "<p class=dim>Fireplace thermostat: the bridge only switches the heater on and off and the fireplace regulates (it does not do this reliably). "
       "Room sensor: the bridge regulates on the room temperature it receives over MQTT. Internal sensor: the bridge regulates on the sensor inside the fireplace. Margins and time-out: below.</p>";


  h += "<h3>Sound</h3><p class=dim>My fireplace has a sound effect: " + linkButton("Yes", setHref("sound=on"), s.hasSound) + linkButton("No", setHref("sound=off"), !s.hasSound) +
       "<br>The register for the volume exists on every model, also on those without sound, so the bridge cannot see this by itself. Only when this is Yes the volume is shown on the Main page and Volume and Sound are offered to Home Assistant.</p>";


  h += "<h3>Fireplace</h3><p class=dim>Selected: <b>" + String(s.configuredAddress[0] ? s.configuredAddress : "auto-detect") + "</b> &middot; passkey " + htmlEscape(s.passkeyText);
  h += "<br>Connected to: " + String(s.ready ? s.targetAddress : "(not connected)") + "</p>";
  h += linkButton("&#128269; Scan for fireplaces", setHref("scan=1"), false);
  if (s.scanning) h += "<p class=dim>Scanning&hellip; (4 s)</p>";
  else if (s.scanFinishedMs) {
    h += "<p class=dim>Scan result (" + String((millis() - s.scanFinishedMs) / 1000) + " s ago). A fireplace that is connected to this bridge or to a remote does not advertise and is not listed.</p>";
    if (s.scanCount == 0) h += "<p class=dim>No fireplace found.</p>";
    for (int i = 0; i < s.scanCount; i++) {
      h += "<p>" + htmlEscape(s.scan[i].name) + " &mdash; " + s.scan[i].address + " <span class=dim>(" + String(s.scan[i].rssi) + " dBm)</span> " +
           linkButton("Use", setHref(String("fpaddr=") + s.scan[i].address), strcmp(s.scan[i].address, s.configuredAddress) == 0) + "</p>";
    }
  }
  h += "<h3>More settings</h3><p class=dim>Weekly program and temperature limits are not available yet.</p>";
  return h;
}

// Live block of the Debug page: raw registers, connection and system information, temperature table, log download.
static String buildDebugLive(const SharedState &s, uint32_t pending) {
  bool ready = s.ready && s.valid;
  String h;
  h += "<h3>Status log</h3><p><a class=b href='/csv?download=1'>&#11015; Download CSV</a> <a class=b href='/csv'>View in browser</a></p>";
  h += "<p class=dim>One row per change, or at least once a minute; the last " + String(HISTORY_SIZE) + " rows are kept in memory (lost at restart).</p>";

  h += "<h3>Raw registers</h3>";
  if (ready) {
    char unknown3c[8], unknown63[6];                    // only the registers that are not understood yet (like the raw MQTT sensor and the CSV)
    bytesToHex(unknown3c, s.regUnknown3c, 3); bytesToHex(unknown63, s.regUnknown63, 2);
    h += "<table><tr><th>handle</th><th>value</th><th>meaning</th></tr>";
    h += String("<tr><td>0x003c</td><td>") + unknown3c + "</td><td>mist maker load: ~1000-1100 in water, 3 dry (low water now: " + (s.lowWater ? "yes" : "no") + ")</td></tr>";
    h += String("<tr><td>0x0063</td><td>") + unknown63 + "</td><td>effect intensity (0 when the fireplace switches the effect off by itself)</td></tr>";
    char e51[6], e36[6], e26[4], e24[4]; bytesToHex(e51, s.regExtra51, 2); bytesToHex(e36, s.regExtra36, 2); bytesToHex(e26, &s.regExtra26, 1); bytesToHex(e24, &s.regExtra24, 1);
    h += String("<tr><td>0x0051</td><td>") + e51 + "</td><td>flips on its own (heating element?)</td></tr>";
    h += String("<tr><td>0x0026</td><td>") + e26 + "</td><td>counter or measurement?</td></tr>";
    h += String("<tr><td>0x0036</td><td>") + e36 + "</td><td>polled by the remote, 0 so far (fault flags?)</td></tr>";
    h += String("<tr><td>0x0024</td><td>") + e24 + "</td><td>polled by the remote, 0 so far (fault flags?)</td></tr></table>";
    h += "<p class=dim>Read " + String((millis() - s.lastReadMs) / 1000) + " s ago &middot; limits " + String(s.setpointMin) + "&ndash;" + String(s.setpointMax) + " &deg;C</p>";
  } else h += "<p class=dim>No data (not connected).</p>";

  h += "<h3>Fireplace</h3>";
  if (s.ident.known) {
    char reg200b[6]; bytesToHex(reg200b, s.ident.reg200b, 2);
    h += "<table><tr><td>Model (device name)</td><td>" + htmlEscape(s.ident.name) + "</td></tr><tr><td>Firmware</td><td>" + htmlEscape(s.ident.firmware) + "</td></tr>"
         "<tr><td>Serial number</td><td>" + htmlEscape(s.ident.serial) + "</td></tr>"
         "<tr><td>0x2009 / 0x200b</td><td>" + String(s.ident.hardware, HEX) + " / " + reg200b + "</td></tr>"
         "<tr><td>Volume / handshake register</td><td>0x" + String(s.ident.volumeHandle, HEX) + " / 0x" + String(s.ident.initHandle, HEX) + "</td></tr></table>"
         "<p class=dim>Read once per connection. Compare these values between units to find out which models differ (for example which have a sound effect); the sound setting is on the Settings page.</p>";
  } else h += "<p class=dim>Not read yet (not connected since the start).</p>";

  h += "<h3>Temperature history <span class=dim>(internal sensor, newest first)</span></h3>";
  if (ready && s.historyCount > 0) {
    h += "<p class=dim>min " + String(s.tempMin, 1) + " / max " + String(s.tempMax, 1) + " since boot &middot; last change " + String((millis() - s.lastTempChangeMs) / 1000) + " s ago</p>";
    h += "<table><tr><th>uptime</th><th>&deg;C</th><th>state</th></tr>";
    for (int i = 0; i < s.historyCount && i < 20; i++) {
      const StatusSample &x = s.history[(s.historyHead - 1 - i + 2 * HISTORY_SIZE) % HISTORY_SIZE];
      h += "<tr><td>" + formatUptime(x.uptimeSec) + "</td><td>" + x.temperatureText + "</td><td>" + describeSample(x) + "</td></tr>";
    }
    h += "</table>";
  } else h += "<p class=dim>No data yet.</p>";

  h += "<h3>Thermostat</h3><p class=dim>Control: <b>" + String(controlModeText(s.controlMode)) + "</b> &middot; status: " + thermostatStateText(s.controlMode, s.thermostatState);
  if (s.controlMode != CONTROL_FIREPLACE) {
    h += " &middot; heating wanted: " + String(s.thermostatWanted ? "yes" : "no") + " &middot; bridge setpoint " + String(s.bridgeSetpoint) + "&deg;C";
    h += "<br>Temperature of the last decision: " + (s.controlTempValid ? tenthsText(s.controlTempTenths) + "&deg;C" : String("none")) +
         " &middot; margins (tenths) room +" + String(s.thermo.externalOffAbove) + "/-" + String(s.thermo.externalOnBelow) +
         ", internal +" + String(s.thermo.internalOffAbove) + "/-" + String(s.thermo.internalOnBelow) + " &middot; time-out " + String(s.thermo.timeoutMinutes) + " min";
    int roomTenths; uint32_t roomAgeMs;
    h += "<br>Room temperature (MQTT): " + (readRoomTemperature(roomTenths, roomAgeMs) ? tenthsText(roomTenths) + "&deg;C, " + formatAge(roomAgeMs) + " ago" : String("nothing received"));
  }
  h += "</p>";

  h += "<h3>Connections</h3><p class=dim>Wi-Fi: " + String(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected") +
       " &middot; MQTT: " + (g_mqttUp ? "connected" : "<b>not connected</b>") + " (" + String((uint32_t) g_mqttFailCount) + " failed attempts)" +
       " &middot; Bluetooth: " + (s.ready ? "ready" : (s.connected ? "connected, pairing" : (s.bleEnabled ? "connecting" : "released"))) + "</p>";
  h += "<h3>Versions</h3><p class=dim>" + versionText() + "<br>" + chipText() + "<br>PubSubClient and WiFiManager have no version at run time: see the Library Manager.</p>";
  h += "<h3>System</h3><p class=dim>Commands waiting: " + String(pending);
  if (g_commandsDropped) h += " &middot; dropped (queue full): " + String((uint32_t) g_commandsDropped);
  h += "<br>Longest gap between two loop() passes: " + formatMs(g_loopGapMaxUs) + " &middot; longest web request: " + formatMs(g_webRequestMaxUs) +
       " <a href='/set?diag=reset&r=debug'>reset</a>";
  h += "<br>Free stack (bytes) ble/mqtt: " + String((uint32_t) g_bleStackFree) + " / " + String((uint32_t) g_mqttStackFree) +
       " &middot; free heap: " + String((uint32_t) ESP.getFreeHeap()) + " (lowest " + String((uint32_t) ESP.getMinFreeHeap()) + ")";
  h += "<br>Uptime: " + formatUptime(millis() / 1000) + " &middot; <a href='/set?restart=1'>restart device</a></p>";
  h += "<h3>LED</h3><p class=dim>Fast blink = setup portal open &middot; 1 flash = no Wi-Fi &middot; 2 flashes = no MQTT &middot; 3 flashes = no fireplace &middot; slow blink = Bluetooth released &middot; steady = all connected</p>";
  return h;
}

// Live block of the Program page: only what changes by itself (time known, what the program is doing now).
// The clock the bridge works with (the weekly program runs on it), with the NTP status.
static String bridgeClockLine() {
  static const char *dayNames[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
  struct tm t; char text[48];
  if (!getLocalTime(&t, 0)) return "<p><b>Bridge time:</b> not known yet &middot; NTP: not synchronized yet</p>";
  snprintf(text, sizeof(text), "%s %04d-%02d-%02d %02d:%02d:%02d", dayNames[t.tm_wday], t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
  String h = String("<p><b>Bridge time:</b> ") + text + " &middot; NTP: synchronized";
  time_t last = g_lastNtpSync;
  if (last) { struct tm l; localtime_r(&last, &l); snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d", l.tm_year + 1900, l.tm_mon + 1, l.tm_mday, l.tm_hour, l.tm_min, l.tm_sec); h += String(", last sync ") + text; }
  return h + "</p>";
}
static String buildProgramLive() {
  String h = bridgeClockLine();
  if (!g_timeKnown) h += "<p class=msg>The time is not known yet (no NTP). The program does not run until it is; you can already edit the list.</p>";
  if (g_programOn && g_programPending.action != SCHED_NONE)
    h += String("<p class=dim>Busy: switching ") + (g_programPending.action == SCHED_ON ? "on" : "off") + ", trying until the fireplace follows (max 5 minutes).</p>";
  return h;
}
// Build the live block of one page (also used inside the full page). Takes a fresh snapshot first.
static String buildLiveHtml(const char *page) {
  g_renderPage = page;
  copySnapshot(g_webSnapshot);
  const SharedState &s = g_webSnapshot;
  uint32_t pending = pendingCommands();
  updateAwaited(s, pending);
  String h = buildLiveHeader(s, pending);
  if (page == PAGE_PROGRAM)    h += buildProgramLive();
  else if (page == PAGE_SETTINGS) h += buildSettingsLive(s);
  else if (page == PAGE_DEBUG) h += buildDebugLive(s, pending);
  else                         h += buildMainLive(s);
  return h;
}
// Page name from the "p" argument of /live.
static const char *pageFromName(const String &name) {
  if (name == "settings") return PAGE_SETTINGS;
  if (name == "debug") return PAGE_DEBUG;
  if (name == "program") return PAGE_PROGRAM;
  return PAGE_MAIN;
}

// Send a complete page: menu, live block, `afterLive` (static content such as forms) and the refresh script.
static void sendPage(const char *page, const String &afterLive) {
  char step[STEP_TEXT_LENGTH]; snprintf(step, sizeof(step), "page: %s", page); setWebStep(step);
  String live = buildLiveHtml(page);
  auto navLink = [&](const char *target, const char *href, const char *label) { return String("<a class='nav") + (page == target ? " on" : "") + "' href='" + href + "'>" + label + "</a>"; };
  String h = "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
             "<noscript><meta http-equiv=refresh content=5></noscript>"
             // "Install as an app": web app manifest (Android/Chrome) and the Apple tags (iPhone: Safari and Chrome, Add to Home Screen)
             "<link rel=manifest href=/manifest.webmanifest><meta name=theme-color content='#e25822'>"
             "<meta name=mobile-web-app-capable content=yes><meta name=apple-mobile-web-app-capable content=yes>"
             "<meta name=apple-mobile-web-app-title content=Dimplex><meta name=apple-mobile-web-app-status-bar-style content=default>"
             "<link rel=apple-touch-icon href=/icon-192.png><link rel=icon type=image/png href=/icon-192.png>"
             "<title>Dimplex Control</title><style>body{font-family:sans-serif;max-width:520px;margin:18px auto;"
             "padding:0 12px;color:#222}h2{color:#e25822;margin:0 0 8px}h3{margin:16px 0 4px}.b{display:inline-block;min-width:34px;text-align:center;"
             "padding:10px 12px;margin:3px;background:#eee;border-radius:8px;text-decoration:none;color:#222;border:0;font-size:100%}"
             ".b.on{background:#2e9e4f;color:#fff}.b.off,.b.warn{background:#c0392b;color:#fff}.b.wait{background:#e68a00;color:#fff}.pending{color:#e68a00}.msg{background:#fff3cd;padding:8px;border-radius:6px}"
             ".nav{display:inline-block;padding:8px 14px;margin-right:4px;border-radius:8px 8px 0 0;background:#eee;text-decoration:none;color:#222}"
             ".nav.on{background:#e25822;color:#fff}nav{border-bottom:3px solid #e25822;margin-bottom:8px}"
             ".big{font-size:230%;font-weight:bold}table{border-collapse:collapse}td,th{padding:2px 8px;text-align:left}"
             ".dim{color:#888;font-size:90%}input[type=number]{width:70px;padding:9px;font-size:100%}input[type=text]{padding:9px;font-size:100%;width:12em}</style></head><body>"
             "<h2>&#128293; Dimplex Control</h2><nav>" + navLink(PAGE_MAIN, "/", "Main") + navLink(PAGE_PROGRAM, "/program", "Program") + navLink(PAGE_SETTINGS, "/settings", "Settings") + navLink(PAGE_DEBUG, "/debug", "Debug") +
             "</nav><div id=live>" + live + "</div>" + afterLive;
  h += String("<script>var box=document.getElementById('live');"
              "function tick(){fetch('/live?p=") + page + "',{cache:'no-store'}).then(function(r){return r.text()}).then(function(t){"
       "var a=document.activeElement;if(!(a&&a.tagName=='INPUT'))box.innerHTML=t;"
       "setTimeout(tick,t.indexOf('data-busy')>=0?" + String(PAGE_REFRESH_BUSY_MS) + ":" + String(PAGE_REFRESH_MS) + ");"
       "}).catch(function(){setTimeout(tick,5000)});}"
       "setTimeout(tick," + String(PAGE_REFRESH_MS) + ");"
       "if('serviceWorker' in navigator)navigator.serviceWorker.register('/sw.js').catch(function(){});</script></body></html>";
  g_webServer.send(200, "text/html", h);
}

// Program page: the switch for the program as a whole, the list of rules and the form to add one (static, outside the live block).
static void handleProgramPage() {
  buildLiveHtml(PAGE_PROGRAM);
  String form = String("<h3>Program</h3><p>") + (g_programOn ? "<a class='b on' href='/program/set?prog=0'>Program on</a>" : "<a class='b off' href='/program/set?prog=1'>Program off</a>") +
                "<br><span class=dim>At the on time the flame effect and heating are switched on (with the current settings), at the off time everything is switched off. "
                "Every moment is carried out, also after you operated the fireplace by hand in between. Time zone: " + htmlEscape(g_timeZone) + " (change it on the Settings page).</span></p>";
  if (g_ruleCount == 0) form += "<p class=dim>No rules yet.</p>";
  else {
    form += "<table><tr><th>Days</th><th>On</th><th>Off</th><th>Active</th><th></th></tr>";
    for (int i = 0; i < g_ruleCount; i++) {
      const ScheduleRule &r = g_rules[i];
      form += "<tr><td>" + daysText(r.days) + "</td><td>" + (scheduleOffOnly(r) ? String("&ndash;") : clockText(r.onMinute)) + "</td><td>" + clockText(r.offMinute) + (!scheduleOffOnly(r) && r.offMinute <= r.onMinute ? " (next day)" : "") + "</td>"
              "<td><a class='b " + (r.enabled ? "on" : "") + "' href='/program/set?toggle=" + String(i) + "'>" + (r.enabled ? "Yes" : "No") + "</a></td>"
              "<td><a class='b warn' href='/program/set?del=" + String(i) + "'>Delete</a></td></tr>";
    }
    form += "</table>";
  }
  form += "<h3>Add a rule</h3><form action='/program/set'>";
  static const char *names[7] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
  for (int d = 0; d < 7; d++) form += String("<label><input type=checkbox name=d") + String(d) + " value=1> " + names[d] + "</label> ";
  form += "<br>On: <input type=time name=on> Off: <input type=time name=off required> <button class=b>Add</button>"
          "<br><span class=dim>Leave <b>On</b> empty for an off-only rule: at that time everything is switched off, but only when the fireplace is on (for example every evening at bedtime). When the off time is earlier than the on time, the rule ends the next day. Up to " + String(SCHEDULE_MAX_RULES) + " rules; they may not overlap or touch.</span></form>";
  sendPage(PAGE_PROGRAM, form);
}
// /program/set: add, delete or toggle a rule, or switch the whole program. Then back to the Program page.
static void handleProgramSet() {
  setWebStep("program edit");
  if (g_webServer.hasArg("prog")) setProgramOn(g_webServer.arg("prog") == "1");   // the whole program (the add form uses "on" for the time)
  if (g_webServer.hasArg("del") || g_webServer.hasArg("toggle")) {
    int i = (g_webServer.hasArg("del") ? g_webServer.arg("del") : g_webServer.arg("toggle")).toInt();
    if (i >= 0 && i < g_ruleCount) {
      if (g_webServer.hasArg("del")) { for (int k = i; k < g_ruleCount - 1; k++) g_rules[k] = g_rules[k + 1]; g_ruleCount--; setWebMessage("Rule deleted"); }
      else { g_rules[i].enabled = !g_rules[i].enabled; setWebMessage(g_rules[i].enabled ? "Rule switched on" : "Rule switched off"); }
      saveProgramRules();
    }
  }
  if (g_webServer.hasArg("off")) {                                                    // the add form
    ScheduleRule r = { 0, 0, 0, true };
    for (int d = 0; d < 7; d++) if (g_webServer.hasArg((String("d") + String(d)).c_str())) r.days |= (uint8_t)(1 << d);
    bool offOnly = g_webServer.arg("on").length() == 0;                              // no on time: an off-only rule
    int on = offOnly ? (int) SCHEDULE_NO_TIME : parseClockMinutes(g_webServer.arg("on")), off = parseClockMinutes(g_webServer.arg("off"));
    if (on < 0 || off < 0) setWebMessage("Rule not added: " + String(ruleCheckText(RULE_BAD_TIME)));
    else {
      r.onMinute = (uint16_t) on; r.offMinute = (uint16_t) off;
      RuleCheck check = scheduleCheckRule(g_rules, g_ruleCount, r, -1);
      if (check == RULE_OK) { g_rules[g_ruleCount++] = r; saveProgramRules(); setWebMessage("Rule added"); if (offOnly) logLine("program", "rule added: %s off at %s", daysText(r.days).c_str(), clockText(off).c_str()); else logLine("program", "rule added: %s %s-%s", daysText(r.days).c_str(), clockText(on).c_str(), clockText(off).c_str()); }
      else setWebMessage("Rule not added: " + String(ruleCheckText(check)));
    }
  }
  g_webServer.sendHeader("Location", "/program"); g_webServer.send(303);
}

// Main page.
static void handleMainPage() { sendPage(PAGE_MAIN, ""); }
// Settings page: the live block plus the (static) fireplace form and the factory reset link.
static void handleSettingsPage() {
  buildLiveHtml(PAGE_SETTINGS);                                  // sets g_renderPage and the snapshot used below
  const SharedState &s = g_webSnapshot;
  String form = "<form action='/set' style='margin-top:8px'>Address: <input type=text name=fpaddr value='" + htmlEscape(s.configuredAddress) +
                "' placeholder='auto-detect' maxlength=17> Passkey: <input type=text name=pkey value='" + htmlEscape(s.passkeyText) +
                "' maxlength=6 size=6 style='width:6em'><input type=hidden name=r value=settings> <button class=b>Save</button>"
                "<br><span class=dim>Leave the address empty to find the fireplace automatically (by its name). The bridge reconnects after saving.</span></form>";
  // Margins and time-out of the bridge's temperature control (the mode itself is chosen with the buttons above). Shown in degrees, stored in tenths.
  auto marginField = [&](const char *name, int tenths) {
    return String("<input type=number name=") + name + " step=0.1 min=0 max=5 value=" + tenthsText(tenths) + "> ";
  };
  form += "<h3>Temperature control</h3><p class=dim>Active mode: <b>" + String(controlModeText(s.controlMode)) + "</b> (choose it above). "
          "With bridge control the heater switches off when the temperature reaches the setpoint plus the first margin and on again when it has dropped to the setpoint minus the second margin.</p>"
          "<form action='/set'>Room sensor (MQTT): off at setpoint + " + marginField("xoff", s.thermo.externalOffAbove) + "&deg;C, on at setpoint &minus; " + marginField("xon", s.thermo.externalOnBelow) + "&deg;C<br>"
          "Internal sensor: off at setpoint + " + marginField("ioff", s.thermo.internalOffAbove) + "&deg;C, on at setpoint &minus; " + marginField("ion", s.thermo.internalOnBelow) + "&deg;C<br>"
          "Room temperature time-out: <input type=number name=tmo min=1 max=240 value=" + String(s.thermo.timeoutMinutes) + "> minutes"
          "<input type=hidden name=r value=settings> <button class=b>Save</button>"
          "<br><span class=dim>Fail-safe for the room sensor: when no room temperature has arrived for this long, the heater is switched off. It starts again by itself when a new value arrives.</span></form>";
  {
    bool noSensor = s.controlMode == CONTROL_FIREPLACE;                    // Auto needs a temperature (docs/design.md 5.8)
    String dis = noSensor ? " disabled" : "";
    form += "<h3>Auto heater power</h3><form action='/set'><select name=apon" + dis + "><option value=0" + (s.autoPower.enabled ? "" : " selected") + ">Off</option><option value=1" +
            (s.autoPower.enabled ? " selected" : "") + ">On</option></select> "
            "High power when the temperature is at least <input type=number name=aphi step=0.1 min=0.1 max=5 value=" + tenthsText(s.autoPower.highLimit) + dis + "> &deg;C below the setpoint, "
            "low power again when it is at most <input type=number name=aplo step=0.1 min=0.1 max=5 value=" + tenthsText(s.autoPower.lowLimit) + dis + "> &deg;C below it. "
            "<input type=hidden name=r value=settings> <button class=b" + dis + ">Save</button>"
            "<br><span class=dim>" + (noSensor ? "Needs a temperature sensor mode (room sensor or internal sensor). " : "") +
            "In between the power stays as it is. While Auto is on the manual choice low/high is switched off. The high limit must be at least 0.1 above the low limit.</span></form>";
  }
  static const struct { const char *value; const char *label; } zones[] = {
    { "CET-1CEST,M3.5.0,M10.5.0/3", "Central Europe (Amsterdam, Berlin, Paris)" }, { "GMT0BST,M3.5.0/1,M10.5.0", "United Kingdom, Ireland (London)" },
    { "WET0WEST,M3.5.0/1,M10.5.0", "Portugal (Lisbon)" }, { "EET-2EEST,M3.5.0/3,M10.5.0/4", "Eastern Europe (Helsinki, Athens)" }, { "UTC0", "UTC" } };
  form += "<h3>Time zone</h3><form action='/set'><select name=tz>";
  bool known = false;
  for (const auto &z : zones) { bool on = !strcmp(z.value, g_timeZone); known |= on; form += String("<option value='") + z.value + "'" + (on ? " selected" : "") + ">" + z.label + "</option>"; }
  form += String("</select><br>Or a TZ string: <input type=text name=tzcustom value='") + (known ? "" : htmlEscape(g_timeZone)) + "' maxlength=47 placeholder='e.g. CET-1CEST,M3.5.0,M10.5.0/3'>"
          "<input type=hidden name=r value=settings> <button class=b>Save</button>"
          "<br><span class=dim>Used by the weekly program and for the fireplace clock, with summer time. A TZ string filled in here wins over the list. Active now: " + htmlEscape(g_timeZone) + "</span></form>";
  form += "<h3>Factory reset</h3><p class=dim>Erases all settings (Wi-Fi, MQTT, fireplace, passkey and temperature control) and restarts the bridge in setup mode, like a physical reset button.</p>"
          "<a class='b warn' href='/reset'>Factory reset&hellip;</a>";
  sendPage(PAGE_SETTINGS, form);
}
// Debug page.
// Debug page: the live block plus the static "Last restart" section (why the bridge started, what the previous session
// was doing and its last log lines).
static void handleDebugPage() {
  String h = "<h3>Last restart</h3><p class=dim>Start #" + String((unsigned long) g_bootCount) + " &middot; reason: <b>" + htmlEscape(g_restartReason) + "</b></p>";
  if (g_previousLogValid) {
    h += "<p class=dim>The previous session was last doing: Bluetooth: <i>" + htmlEscape(g_previousBleStep) + "</i> &middot; MQTT: <i>" + htmlEscape(g_previousMqttStep) +
         "</i> &middot; web: <i>" + htmlEscape(g_previousWebStep) + "</i></p>"
         "<details><summary>Last log lines of the previous session</summary><pre style='font-size:80%;white-space:pre-wrap'>" + htmlEscape(g_previousLog) + "</pre></details>";
  } else h += "<p class=dim>No log of a previous session (power was off, or this is the first start).</p>";
  h += "<p class=dim><a href='/log'>Full log: previous and current session (text)</a></p>";
  sendPage(PAGE_DEBUG, h);
}
// The restart-proof log as plain text: the previous session first, then the latest lines of this one.
static void handleLog() {
  setWebStep("log");
  char current[LOG_RING_LINES * (LOG_RING_LINE_LENGTH + 1) + 1];
  xSemaphoreTake(g_logMutex, portMAX_DELAY); joinRingLines(g_rtcLog, current, sizeof(current)); xSemaphoreGive(g_logMutex);
  String out = String("Start #") + String((unsigned long) g_bootCount) + ", reason: " + g_restartReason + "\n\n=== previous session (last lines";
  out += g_previousLogValid ? String("), last steps: BLE: ") + g_previousBleStep + " / MQTT: " + g_previousMqttStep + " / web: " + g_previousWebStep + " ===\n" + g_previousLog
                            : String(") ===\n(none)\n");
  out += String("\n=== this session (last lines) ===\n") + current;
  g_webServer.send(200, "text/plain", out);
}
// Confirmation page for the factory reset (nothing is erased until the red button is pressed).
static void handleResetPage() {
  g_webServer.send(200, "text/html",
    "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width,initial-scale=1'><title>Factory reset</title></head>"
    "<body style='font-family:sans-serif;max-width:520px;margin:18px auto;padding:0 12px'><h2>Factory reset</h2>"
    "<p>This erases the Wi-Fi, MQTT, fireplace and passkey settings. The bridge restarts and opens the Wi-Fi network <b>Dimplex-Setup</b> (password dimplex123) "
    "so you can set it up again.</p><p><a href='/set?factory=confirm' style='background:#c0392b;color:#fff;padding:12px 16px;border-radius:8px;text-decoration:none'>Yes, erase everything</a> "
    "&nbsp; <a href='/settings'>Cancel</a></p></body></html>");
}
// Serve only the live block of one page (fetched by the page script).
static void handleLive() {
  setWebStep("live block");
  g_webServer.sendHeader("Cache-Control", "no-store");
  g_webServer.send(200, "text/html", buildLiveHtml(pageFromName(g_webServer.arg("p"))));
}
// Serve the complete status log as text, oldest first; one row per change (or per minute).
// With ?download=1 the browser saves it as a file.
static void handleCsv() {
  setWebStep("csv");
  copySnapshot(g_webSnapshot);
  const SharedState &s = g_webSnapshot;
  String out = "uptime_s;time;temp_c;temp_raw;effect;heater;heater_power;setpoint_c;flame_level;reg003c;reg0063;reg0051;reg0026;reg0036;reg0024\n";
  for (int i = s.historyCount - 1; i >= 0; i--) {
    const StatusSample &x = s.history[(s.historyHead - 1 - i + 2 * HISTORY_SIZE) % HISTORY_SIZE];
    char clockText[24] = "";
    if (x.epoch) { time_t e = x.epoch; struct tm t; localtime_r(&e, &t); strftime(clockText, sizeof(clockText), "%Y-%m-%d %H:%M:%S", &t); }
    bool heating = x.control0 != 0 && (x.heater0 & 0x04) == 0;
    char power[10]; if (x.heaterPower == 0x01) strcpy(power, "low"); else if (x.heaterPower == 0x03) strcpy(power, "high"); else snprintf(power, sizeof(power), "raw%02x", x.heaterPower);
    char reg63[6]; snprintf(reg63, sizeof(reg63), "%02x%02x", x.unknown63[0], x.unknown63[1]);
    char extra[24]; snprintf(extra, sizeof(extra), "%02x%02x;%02x;%02x%02x;%02x", x.extra51[0], x.extra51[1], x.extra26, x.extra36[0], x.extra36[1], x.extra24);
    out += String(x.uptimeSec) + ";" + clockText + ";" + x.temperatureText + ";" + x.temperatureRaw + ";" + (x.control0 ? "on" : "off") + ";" +
           (heating ? "on" : "off") + ";" + power + ";" + String(x.setpoint) + ";" + String(x.flameLevel) + ";" + String(x.unknown3c) + ";" + reg63 + ";" + extra + "\n";
  }
  if (g_webServer.hasArg("download")) g_webServer.sendHeader("Content-Disposition", "attachment; filename=dimplex-status-log.csv");
  g_webServer.send(200, g_webServer.hasArg("download") ? "text/csv" : "text/plain", out);
}
// Handle a button press or form: only parse the request and queue the command(s), then redirect back to the page
// it came from (argument r). The result appears in the live block once the BLE task has finished.
static void handleSet() {
  setWebStep("set (button or form)");
  bool queued = true;
  String back = g_webServer.arg("r");
  if (g_webServer.hasArg("diag")) { g_loopGapMaxUs = 0; g_webRequestMaxUs = 0; setWebMessage("Timing maxima reset"); }
  // queueCommand() returns false when the queue is full; only a queued request is shown as "waiting" (orange button).
  auto request = [&](CommandType type, int argument, AwaitedControl control, int target) {
    bool ok = queueCommand(type, argument, SOURCE_WEB);
    if (ok) awaitControl(control, target); else queued = false;
  };
  const SharedState &now = g_webSnapshot;               // last state shown to the page (for the +/- setpoint buttons)
  auto currentSetpoint = [&]() { return g_awaited[AW_SETPOINT].active ? g_awaited[AW_SETPOINT].target : displayedSetpoint(now); };
  auto clampSetpoint = [&](int degrees) { return degrees < now.setpointMin ? now.setpointMin : (degrees > now.setpointMax ? now.setpointMax : degrees); };
  if (g_webServer.hasArg("ble"))    { bool on = g_webServer.arg("ble") != "off"; request(on ? CMD_BLE_RESUME : CMD_BLE_RELEASE, 0, AW_BLE, on); }
  if (g_webServer.hasArg("fx"))     { bool on = g_webServer.arg("fx") == "on"; request(CMD_FLAME_EFFECT, on, AW_EFFECT, on); }
  if (g_webServer.hasArg("heater")) {
    bool on = g_webServer.arg("heater") == "on";
    bool effectWasOff = on && !isFlameEffectOn(now);       // one press starts the flame effect and then the heater
    request(CMD_HEATER, on ? 2 : 0, AW_HEATER, on);
    if (effectWasOff && queued) awaitControl(AW_EFFECT, 1);
  }
  if (g_webServer.hasArg("hpwr"))   { bool high = g_webServer.arg("hpwr") == "high"; request(CMD_HEATER_POWER, high, AW_HEATER_POWER, high); }
  if (g_webServer.hasArg("sp"))     { int degrees = g_webServer.arg("sp").toInt(); request(CMD_SETPOINT, degrees, AW_SETPOINT, clampSetpoint(degrees)); }
  if (g_webServer.hasArg("spd"))    { int delta = g_webServer.arg("spd").toInt(); request(CMD_SETPOINT_DELTA, delta, AW_SETPOINT, clampSetpoint(currentSetpoint() + delta)); }
  if (g_webServer.hasArg("ctl")) {                                                                 // temperature control: fireplace thermostat / room sensor (MQTT) / internal sensor
    String choice = g_webServer.arg("ctl");
    ControlMode mode = choice == "room" ? CONTROL_EXTERNAL : (choice == "internal" ? CONTROL_INTERNAL : CONTROL_FIREPLACE);
    request(CMD_CONTROL_MODE, mode, AW_CONTROL_MODE, mode);
  }
  if (g_webServer.hasArg("tmo")) {                                                                 // margins and time-out form on the Settings page (degrees -> tenths)
    auto tenthsOf = [&](const char *name) { return (int) lroundf(g_webServer.arg(name).toFloat() * 10.0f); };
    int values[5] = { tenthsOf("xoff"), tenthsOf("xon"), tenthsOf("ioff"), tenthsOf("ion"), g_webServer.arg("tmo").toInt() };
    stageThermostatSettings(values);                                                               // the BLE task validates and applies them
    queued &= queueCommand(CMD_APPLY_THERMOSTAT, 0, SOURCE_WEB);
  }
  if (g_webServer.hasArg("aphi")) {                                                                // Auto heater power form on the Settings page
    auto tenthsOf = [&](const char *name) { return (int) lroundf(g_webServer.arg(name).toFloat() * 10.0f); };
    int values[3] = { g_webServer.arg("apon") == "1" ? 1 : 0, tenthsOf("aphi"), tenthsOf("aplo") };
    stageAutoPowerSettings(values);                                                                // the BLE task validates and applies them
    queued &= queueCommand(CMD_APPLY_AUTOPOWER, 0, SOURCE_WEB);
  }
  if (g_webServer.hasArg("tz")) {                                                                  // time zone form on the Settings page
    String zone = g_webServer.arg("tzcustom"); zone.trim(); if (zone.length() == 0) zone = g_webServer.arg("tz");
    bool valid = zone.length() >= 3 && zone.length() < sizeof(g_timeZone);
    for (size_t i = 0; valid && i < zone.length(); i++) { char c = zone.c_str()[i]; valid = isalnum(c) || strchr("+-,./:<>_", c); }
    if (valid) {
      strlcpy(g_timeZone, zone.c_str(), sizeof(g_timeZone)); saveTimeZone(); setenv("TZ", g_timeZone, 1); tzset();
      scheduleReset(g_scheduleState);                                                              // the clock jumped: no catch-up
      setWebMessage("Time zone set to " + zone); logLine("cfg", "time zone %s", g_timeZone);
    } else setWebMessage("Time zone not changed: not a valid TZ string");
  }
  if (g_webServer.hasArg("flame"))  { int n = g_webServer.arg("flame").toInt(); n = n < 1 ? 1 : (n > 6 ? 6 : n); request(CMD_FLAME_LEVEL, n, AW_FLAME_LEVEL, n); }
  if (g_webServer.hasArg("sound"))  queued &= queueCommand(CMD_SET_HAS_SOUND, g_webServer.arg("sound") == "on" ? 1 : 0, SOURCE_WEB);
  if (g_webServer.hasArg("vol"))    { int n = g_webServer.arg("vol").toInt();   n = n < 0 ? 0 : (n > 6 ? 6 : n); request(CMD_VOLUME, n, AW_VOLUME, n); }
  if (g_webServer.hasArg("scan"))   queued &= queueCommand(CMD_SCAN, 0, SOURCE_WEB);
  if (g_webServer.hasArg("fpaddr") || g_webServer.hasArg("pkey")) {            // fireplace selection: the BLE task validates and applies it
    String address = g_webServer.arg("fpaddr"); address.trim(); if (address == "auto") address = "";
    String passkey = g_webServer.arg("pkey"); passkey.trim();
    stagePendingSettings(address, g_webServer.hasArg("fpaddr"), passkey, g_webServer.hasArg("pkey") && passkey.length() > 0);
    queued &= queueCommand(CMD_APPLY_SETTINGS, 0, SOURCE_WEB);
  }
  if (g_webServer.arg("factory") == "confirm") {
    queued &= queueCommand(CMD_FACTORY_RESET, 0, SOURCE_WEB);
    g_webServer.send(200, "text/html", "<!DOCTYPE html><html><body style='font-family:sans-serif;max-width:520px;margin:18px auto;padding:0 12px'>"
                     "<h2>Resetting&hellip;</h2><p>All settings are being erased and the bridge restarts. Join the Wi-Fi network <b>Dimplex-Setup</b> "
                     "(password dimplex123) to set it up again.</p></body></html>");
    return;
  }
  if (g_webServer.hasArg("restart")) {
    g_webServer.send(200, "text/html", "<!DOCTYPE html><html><body style='font-family:sans-serif;max-width:520px;margin:18px auto;padding:0 12px'>"
                     "<h2>Restarting&hellip;</h2><p>Reload <a href='/'>the page</a> in about 10 seconds.</p></body></html>");
    delay(300); restartDevice("restart button"); return;
  }
  if (!queued) setWebMessage("Busy: too many commands waiting, try again in a moment");
  g_webServer.sendHeader("Location", back == "settings" ? "/settings" : (back == "debug" ? "/debug" : "/")); g_webServer.send(303);
}
// ---- install as an app (PWA) ----
// The manifest tells the phone how to show the page as an app: name, icon, colour, no browser bar. The service worker does
// nothing except existing (Chrome wants one before it offers "Install app"); it caches nothing, so the page is always live.
// Chrome on Android only offers "Install app" on a secure origin (HTTPS, or localhost); see README for the options.
static const char APP_MANIFEST[] PROGMEM = R"JSON({
"id":"/","name":"Dimplex Control","short_name":"Dimplex","description":"Control the Dimplex fireplace",
"start_url":"/","scope":"/","display":"standalone","orientation":"portrait",
"background_color":"#ffffff","theme_color":"#e25822",
"icons":[
{"src":"/icon-192.png","sizes":"192x192","type":"image/png","purpose":"any"},
{"src":"/icon-192.png","sizes":"192x192","type":"image/png","purpose":"maskable"},
{"src":"/icon-512.png","sizes":"512x512","type":"image/png","purpose":"any"},
{"src":"/icon-512.png","sizes":"512x512","type":"image/png","purpose":"maskable"}]
})JSON";
static const char APP_SERVICE_WORKER[] PROGMEM =
  "self.addEventListener('install',function(){self.skipWaiting()});"
  "self.addEventListener('activate',function(e){e.waitUntil(self.clients.claim())});"
  "self.addEventListener('fetch',function(){});";
// Serve a file from flash that rarely changes; the phone may keep it for a day.
static void sendStaticFile(const char *contentType, const char *data, size_t length) {
  g_webServer.sendHeader("Cache-Control", "max-age=86400");
  g_webServer.send_P(200, contentType, data, length);
}
static void handleManifest()      { sendStaticFile("application/manifest+json", APP_MANIFEST, sizeof(APP_MANIFEST) - 1); }
static void handleServiceWorker() { sendStaticFile("application/javascript", APP_SERVICE_WORKER, sizeof(APP_SERVICE_WORKER) - 1); }
static void handleIcon192()       { sendStaticFile("image/png", (const char *) ICON_192_PNG, ICON_192_PNG_SIZE); }
static void handleIcon512()       { sendStaticFile("image/png", (const char *) ICON_512_PNG, ICON_512_PNG_SIZE); }

// Register the page handlers and start the web server.
static void startWebServer() {
  g_webServer.on("/", handleMainPage); g_webServer.on("/settings", handleSettingsPage); g_webServer.on("/program", handleProgramPage); g_webServer.on("/program/set", handleProgramSet); g_webServer.on("/debug", handleDebugPage);
  g_webServer.on("/reset", handleResetPage); g_webServer.on("/live", handleLive); g_webServer.on("/set", handleSet); g_webServer.on("/csv", handleCsv); g_webServer.on("/log", handleLog);
  g_webServer.on("/manifest.webmanifest", handleManifest); g_webServer.on("/sw.js", handleServiceWorker);
  g_webServer.on("/icon-192.png", handleIcon192); g_webServer.on("/icon-512.png", handleIcon512);
  g_webServer.begin(); g_webStarted = true;
}

// =====================================================================================================
// 8. STATUS LEDS (ledTask)
// =====================================================================================================

// Switch one LED (pin < 0 = not fitted).
static void setLed(int pin, bool on) { if (pin >= 0) digitalWrite(pin, (on == LED_ACTIVE_HIGH) ? HIGH : LOW); }
// "N short flashes, then a pause" pattern: returns whether the LED is on at time `nowMs`.
static bool flashPattern(uint32_t nowMs, int flashes) {
  uint32_t period = flashes * 300 + 1200, position = nowMs % period;
  if (position >= (uint32_t) flashes * 300) return false;
  return (position % 300) < 150;
}
// Decide the combined status LED from the connection flags (see the table at the top of this file).
static bool combinedLedState(uint32_t nowMs) {
  if (g_portalOpen) return (nowMs / 100) % 2 == 0;                 // setup portal: fast blink
  if (WiFi.status() != WL_CONNECTED) return flashPattern(nowMs, 1);
  if (!g_mqttUp) return flashPattern(nowMs, 2);
  if (!g_bleEnabled) return (nowMs / 1000) % 2 == 0;               // released for the original remote: slow blink
  if (!g_bleReady) return flashPattern(nowMs, 3);
  return true;                                                      // everything connected
}
// LED task: sets the pins every 50 ms. The combined LED follows combinedLedState(); the optional external
// LEDs show one connection each: on = connected, blinking = trying, off = down or released.
static void ledTask(void *) {
  for (;;) {
    uint32_t now = millis();
    bool blink = (now / 500) % 2 == 0;
    bool wifiUp = WiFi.status() == WL_CONNECTED;
    setLed(LED_PIN_STATUS, combinedLedState(now));
    setLed(LED_PIN_WIFI, wifiUp ? true : (g_portalOpen ? blink : false));
    setLed(LED_PIN_MQTT, g_mqttUp ? true : (wifiUp ? blink : false));
    setLed(LED_PIN_BLE,  g_bleReady ? true : (g_bleEnabled ? blink : false));
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}
// Configure the LED pins and start the LED task (before the blocking Wi-Fi setup so the portal can blink).
static void startLeds() {
  const int pins[4] = { LED_PIN_STATUS, LED_PIN_WIFI, LED_PIN_MQTT, LED_PIN_BLE };
  for (int pin : pins) if (pin >= 0) { pinMode(pin, OUTPUT); setLed(pin, false); }
  if (xTaskCreatePinnedToCore(ledTask, "led", 2048, nullptr, 1, nullptr, 1) != pdPASS) logLine("boot", "creating the LED task failed (memory?)");
}

// =====================================================================================================
// 9. SETUP PORTAL, setup() AND loop()
// =====================================================================================================

// Connect to the saved Wi-Fi, or open the 'Dimplex-Setup' portal (forced = opened by the button, or first boot).
// Blocks until Wi-Fi is up or the portal times out (180 s).
static void runSetupPortal(bool forced) {
  if (g_webStarted) { g_webServer.stop(); g_webStarted = false; }   // free port 80 for the AP portal
  g_wifiManager.setConfigPortalTimeout(180);
  g_wifiManager.setSaveParamsCallback(onPortalSettingsSaved);
  param_mqttHost.setValue(cfg_mqttHost, 40); param_mqttPort.setValue(cfg_mqttPort, 6);
  param_mqttUser.setValue(cfg_mqttUser, 32); param_mqttPassword.setValue(cfg_mqttPassword, 40);
  param_fireplaceAddress.setValue(cfg_fireplaceAddress, 19); param_passkey.setValue(cfg_passkeyText, 11);
  // scan for nearby fireplaces to fill the picker, but only when the portal will show (avoids delaying normal boots)
  if (forced || !g_wifiManager.getWiFiIsSaved()) buildPortalScanList();
  if (forced) logLine("cfg", "opening setup portal (join WiFi 'Dimplex-Setup' / pass 'dimplex123')");
  else        logLine("wifi", "connecting to saved network (opens 'Dimplex-Setup' portal only if none saved / connect fails)");
  g_portalOpen = forced || !g_wifiManager.getWiFiIsSaved();         // for the LED; autoConnect only opens the portal when it has to
  if (forced) g_wifiManager.startConfigPortal("Dimplex-Setup", "dimplex123");
  else        g_wifiManager.autoConnect("Dimplex-Setup", "dimplex123");
  g_portalOpen = false;
  loadSettings();            // pick up any changes
  g_brokerKnown = false;     // look up the broker again with the (possibly new) host
}

// Start-up: create the queue and mutex, load settings, start BLE and the LED task, connect Wi-Fi (or open the
// portal), then start bleTask and mqttTask on core 0. The web server starts in loop() once Wi-Fi is up.
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  startDiagnosticsSession();               // saves the previous session's log and starts a new one (before the first log line)
  logLine("boot", "Dimplex Control bridge (NimBLE + setup portal, task layout) starting...");
  logLine("boot", "start #%lu, reason: %s", (unsigned long) g_bootCount, g_restartReason);
  { String v = versionText(); v.replace("&middot;", "|"); logLine("boot", "%s", v.c_str()); String c = chipText(); c.replace("&middot;", "|"); logLine("boot", "%s", c.c_str()); }

  g_commandQueue = xQueueCreate(8, sizeof(Command));
  g_snapshotMutex = xSemaphoreCreateMutex();
  if (!g_commandQueue || !g_snapshotMutex) logLine("boot", "creating the command queue or snapshot mutex failed (memory?)");
  startLeds();

  loadSettings();
  logLine("cfg", "mqtt host=%s port=%s user=%s", cfg_mqttHost, cfg_mqttPort, cfg_mqttUser);

#ifdef BLE_MEM_HEADER_INCLUDED
  logLine("ble", "esp32-hal-alloc-ble-mem.h included (core 4.0 workaround)");
#else
  logLine("ble", "esp32-hal-alloc-ble-mem.h not available in this core");
#endif
  g_bleInitOk = NimBLEDevice::init("dimplex-control");
  if (g_bleInitOk) logLine("ble", "BLE stack started");
  else { logLine("ble", "BLE init FAILED: stack not started"); logLine("ble", "  check board package and NimBLE-Arduino versions"); }
  if (!NimBLEDevice::setPower(ESP_PWR_LVL_P9)) logLine("ble", "setPower failed");
  NimBLEDevice::setSecurityAuth(false, true, false);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_KEYBOARD_DISPLAY);

  g_wifiManager.addParameter(&param_scanList); g_wifiManager.addParameter(&param_fireplaceAddress); g_wifiManager.addParameter(&param_passkey);
  g_wifiManager.addParameter(&param_mqttHost); g_wifiManager.addParameter(&param_mqttPort);
  g_wifiManager.addParameter(&param_mqttUser); g_wifiManager.addParameter(&param_mqttPassword);
  g_wifiManager.setHostname("dimplex-control");          // reachable as dimplex-control.local

  runSetupPortal(false);

  WiFi.setAutoReconnect(true);             // explicit; checkWifiConnection() is the safety net when it does not work
  publishSnapshot();                       // initial snapshot (nothing connected yet)
  // Both worker tasks run on core 0 below the Wi-Fi/BT system tasks; loop() (web) keeps core 1 to itself.
  if (xTaskCreatePinnedToCore(bleTask,  "ble",  8192, nullptr, 1, nullptr, 0) != pdPASS) logLine("boot", "creating the BLE task failed (memory?)");
  if (xTaskCreatePinnedToCore(mqttTask, "mqtt", 8192, nullptr, 1, nullptr, 0) != pdPASS) logLine("boot", "creating the MQTT task failed (memory?)");
}

// Wi-Fi watchdog, called on every pass of loop(). The ESP32 reconnects by itself after a short outage, but not always (for
// example when the router or mesh was still starting and refused the first attempt). So: when Wi-Fi is down for
// WIFI_RECONNECT_AFTER_MS, ask for a new connection every 30 s; after WIFI_FULL_RECONNECT_AFTER_MS start again from the
// saved network; after WIFI_RESTART_AFTER_MS restart the bridge. The outages are counted and shown in Home Assistant.
static void checkWifiConnection() {
  static bool wasUp = true;
  static uint32_t downSinceMs = 0, lastActionMs = 0;
  static bool fullReconnectDone = false;
  bool up = WiFi.status() == WL_CONNECTED;
  uint32_t now = millis();
  if (up) {
    if (!wasUp) {
      g_wifiLastOutageSeconds = (now - downSinceMs) / 1000;
      logLine("wifi", "connection restored after %lu s (IP %s)", (unsigned long) g_wifiLastOutageSeconds, WiFi.localIP().toString().c_str());
      wasUp = true; fullReconnectDone = false;
    }
    return;
  }
  if (wasUp) {                                       // the connection has just been lost
    wasUp = false; downSinceMs = lastActionMs = now; fullReconnectDone = false;
    g_wifiDrops = g_wifiDrops + 1;
    logLine("wifi", "connection lost");
    return;
  }
  uint32_t downMs = now - downSinceMs;
  if (downMs > WIFI_RESTART_AFTER_MS) { restartDevice("Wi-Fi down for 10 minutes"); downSinceMs = now; return; }
  if (downMs > WIFI_FULL_RECONNECT_AFTER_MS && !fullReconnectDone) {
    fullReconnectDone = true; lastActionMs = now;
    logLine("wifi", "still down after %lu s: starting again with the saved network", (unsigned long) (downMs / 1000));
    WiFi.disconnect(); WiFi.begin();
    return;
  }
  if (downMs > WIFI_RECONNECT_AFTER_MS && now - lastActionMs > WIFI_RECONNECT_AFTER_MS) {      // first after the delay, then repeated at the same interval
    lastActionMs = now;
    logLine("wifi", "still down after %lu s: asking for a new connection", (unsigned long) (downMs / 1000));
    WiFi.reconnect();
  }
}

// Main loop (core 1): starts NTP, mDNS and the web server once Wi-Fi is up, then only serves web requests.
// It records the longest gap between two passes, which shows on the page as a responsiveness check.
void loop() {
  static uint32_t lastPassUs = 0;
  uint32_t nowUs = micros();
  if (lastPassUs && nowUs - lastPassUs > g_loopGapMaxUs) g_loopGapMaxUs = nowUs - lastPassUs;
  lastPassUs = nowUs;
  checkWifiConnection();
  if (WiFi.status() == WL_CONNECTED) {
    if (!g_ntpStarted) {            // time zone from the Settings page (default: Dutch time incl. summer time)
      sntp_set_time_sync_notification_cb(ntpSynced);
      configTzTime(g_timeZone, "pool.ntp.org", "time.google.com");
      g_ntpStarted = true;
    }
    if (!g_webStarted) {
      if (!MDNS.begin("dimplex-control")) logLine("web", "mDNS start failed: dimplex-control.local will not resolve");
      MDNS.addService("http", "tcp", 80);
      startWebServer();
      logLine("web", "control UI at http://dimplex-control.local/  (or http://%s/)", WiFi.localIP().toString().c_str());
      lastPassUs = 0; g_loopGapMaxUs = 0;     // do not count the one-time start-up work
    }
    programTick();
    uint32_t startUs = micros();
    g_webServer.handleClient();
    uint32_t durationUs = micros() - startUs;
    if (durationUs > g_webRequestMaxUs) g_webRequestMaxUs = durationUs;
    // A slow call blocks every other page request: keep what is known about it in the log (/log).
    if (durationUs >= SLOW_WEB_REQUEST_US)
      logLine("web", "slow request: %lu ms, last uri %s, free heap %lu, rssi %d", (unsigned long)(durationUs / 1000),
              g_webServer.uri().c_str(), (unsigned long) ESP.getFreeHeap(), (int) WiFi.RSSI());
  }
  delay(1);                          // everything else runs in bleTask, mqttTask and ledTask
}
