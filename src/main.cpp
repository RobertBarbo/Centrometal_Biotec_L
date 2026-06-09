#include <Arduino.h>
#include <HardwareSerial.h>

// ===== WiFi / MQTT / OTA =====
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoOTA.h>
#include <Adafruit_NeoPixel.h>
#include <WebServer.h>
#include <Preferences.h>
#define WEB_SOCKET_LOG_ENABLED 0
#if WEB_SOCKET_LOG_ENABLED
#include <WebSocketsServer.h>
#endif
#include <time.h>
#include <esp_idf_version.h>
#include <esp_task_wdt.h>

/*
  Centrometal WiFiBox ESP32 Proxy + MQTT + Home Assistant Integration

  Features:
  - WiFiBox protocol implementation (ACK, POLL, command injection)
  - State machine with retry and confirmation
  - MQTT bridge with Home Assistant auto-discovery
  - WiFi diagnostics (IP, SSID, RSSI, uptime)
  - Arduino OTA for remote firmware updates
  - Non-blocking WiFi reconnect (survives WiFi drops without E29 errors)

  Wiring:
    Serial2 RX = GPIO16 (from boiler TX)
    Serial2 TX = GPIO17 (to boiler RX)
    BAUD 57600, 8N1

  MQTT topics (base = cm/biotec_l/<deviceId>):
    - Availability:   <base>/availability  (online/offline)
    - Per-key states: <base>/rx/<key>
    - Derived states: <base>/rx/pwr99 , <base>/rx/pwr129
    - TX log:         <base>/tx/json
    - Diagnostics:    <base>/status/ip, ssid, rssi, uptime_s

  MQTT control topics (subscribed):
    - <base>/cmd/pwr99     payload: ON/OFF/1/0
    - <base>/cmd/pwr129    payload: ON/OFF/1/0
    - <base>/cmd/refresh   payload: anything (button press)
    - <base>/cmd/raw       payload: {"ANY":123}
    - <base>/cmd/boiler_temp      payload: 75..90 (integer)
    - <base>/cmd/boiler_temp_query payload: anything (requests PRD 3 0)
    - <base>/cmd/dhw_temp          payload: 40..80 (integer)
    - <base>/cmd/dhw_temp_query    payload: anything (requests PRD 10 0)
    - <base>/cmd/buffer_min_temp       payload: 5..64 (integer)
    - <base>/cmd/buffer_min_temp_query payload: anything (requests PRD 15 0)
    - <base>/cmd/c2_room_temp_day       payload: 5.0..30.0 (float)
    - <base>/cmd/c2_room_temp_day_query payload: anything (requests PRD 140 0)
    - <base>/cmd/c2_room_temp_night       payload: 5.0..30.0 (float)
    - <base>/cmd/c2_room_temp_night_query payload: anything (requests PRD 141 0)

  Home Assistant discovery:
    - 2x switch: PWR 99, PWR 129
    - 1x button: REFRESH
    - Sensors: IP, SSID, RSSI, Uptime, auto-created per key

  Serial hotkeys (for manual testing):
    1  -> {"PWR 99":1}
    0  -> {"PWR 99":0}
    2  -> {"PWR 129":1}
    3  -> {"PWR 129":0}
    r  -> {"REFRESH":0}
    t  -> {"PRD 3 0":"ALL"}
    You can also paste a raw JSON line and press Enter.
*/

#define SERIAL_MAINBOARD_RX 16
#define SERIAL_MAINBOARD_TX 17
#define BAUD_RATE           57600

// ===== Status LED (ESP32-S3 DevKitC-1 RGB NeoPixel on GPIO48) =====
static constexpr bool LED_STATUS_ENABLED = true;
static constexpr uint8_t LED_PIN = 48;
static constexpr uint8_t LED_BRIGHTNESS = 255; // 0-255

// ===== Default setup values =====
// Keep these empty for public builds. Configure the device through AP setup
// at http://192.168.4.1/ on first boot.
static const char* DEFAULT_WIFI_SSID = "";
static const char* DEFAULT_WIFI_PASSWORD = "";
static const char* DEFAULT_MQTT_HOST = "";
static const uint16_t DEFAULT_MQTT_PORT = 1883;
static const char* DEFAULT_MQTT_USER = "";
static const char* DEFAULT_MQTT_PASS = "";
static const char* SETUP_AP_SSID = "Centrometal-WiFiBox-Setup";

static const char* HA_DISCOVERY_PREFIX = "homeassistant";
static const char* NTP_SERVER_1 = "pool.ntp.org";
static const char* NTP_SERVER_2 = "time.nist.gov";
static const char* NTP_SERVER_3 = "time.google.com";
static const char* TZ_INFO = "CET-1CEST,M3.5.0/2,M10.5.0/3";

// ===== OTA settings =====
static const char* OTA_HOSTNAME = "ESP-biotec-l-wifibox";
static const char* FW_VERSION = "wifibox-mqtt-v2.3";

// ===== Tuning =====
static constexpr uint8_t  CMD_QUEUE_CAPACITY   = 8;
static constexpr uint8_t  CMD_MAX_RETRIES      = 2;     // total sends = 1 + retries
static constexpr uint32_t CMD_CONFIRM_TIMEOUT  = 1500;  // ms until retry/fail (evaluated only on polls)
static constexpr bool     FILTER_TILDE_JSON    = true;  // hide any JSON containing '~'
static constexpr uint32_t DUPLICATE_SUPPRESS_MS = 2000; // suppress identical RX floods

// WiFi / MQTT intervals
static constexpr uint32_t WIFI_RECONNECT_INTERVAL = 10000;  // 10s
static constexpr uint32_t MQTT_RECONNECT_FAST_MS  = 1000;   // 1s during boot/WiFi reconnect window
static constexpr uint32_t MQTT_RECONNECT_FAST_WINDOW_MS = 60000; // 60s
static constexpr uint32_t MQTT_RECONNECT_BASE_MS  = 5000;   // 5s
static constexpr uint32_t MQTT_RECONNECT_MAX_MS   = 60000;  // 60s
static constexpr uint32_t MQTT_PROBE_TIMEOUT_MS   = 150;    // broker reachability check
static constexpr uint32_t SETUP_WIFI_TEST_TIMEOUT_MS = 15000; // setup form WiFi test
static constexpr uint32_t SETUP_MQTT_TEST_TIMEOUT_MS = 2500;  // setup form MQTT TCP/login test
static constexpr uint16_t MQTT_SOCKET_TIMEOUT_S   = 2;      // keep mqtt.connect() bounded
static constexpr uint16_t MQTT_KEEPALIVE_S        = 30;
static constexpr uint32_t MQTT_DISCOVERY_START_DELAY_MS = 2500;
static constexpr uint32_t MQTT_DISCOVERY_ITEM_GAP_MS = 30;
static constexpr uint32_t UPTIME_PUBLISH_INTERVAL = 60000;  // 60s
static constexpr uint32_t RSSI_PUBLISH_INTERVAL   = 60000;  // 60s
static constexpr uint32_t B_STATE_PUBLISH_INTERVAL_MS = 5000; // throttle B_STATE updates, sometimer changes rapidly
static constexpr bool     BOOT_QUERY_ON_START     = true;
static constexpr uint32_t BOOT_START_DELAY_MS     = 5000;   // wait after boot
static constexpr uint32_t BOOT_CMD_GAP_MS         = 1500;   // delay between boot commands

// Auto-discovery cap for arbitrary keys
static constexpr uint16_t DISCOVER_MAX_KEYS = 128;
static constexpr uint8_t  DISCOVER_KEY_MAX  = 40;   // sanitized key length
static constexpr uint8_t  DISCOVER_ORIGINAL_KEY_MAX = 90;
static constexpr uint16_t DISCOVERY_MSG_MAX = 650;  // enough for discovery JSON

// DEBUG: set to 1 to print WiFi/MQTT connect status and publish failures.
// Set back to 0 for clean production serial.
#define PRINT_STATUS 1

#if PRINT_STATUS
static void logStatus(const String& line);
#endif

#if PRINT_STATUS
  #define STATUSLN(x) logStatus(x)
#else
  #define STATUSLN(x) do{}while(0)
#endif

// ===== MQTT globals =====
static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);

struct AppConfig {
  char wifiSsid[64];
  char wifiPass[64];
  char mqttHost[64];
  uint16_t mqttPort;
  char mqttUser[48];
  char mqttPass[64];
};

static Preferences prefs;
static AppConfig appConfig{};
static bool configValid = false;
static bool setupApMode = false;
static bool settingsSavePendingReboot = false;
static uint32_t settingsSaveMs = 0;

static char deviceId[20] = {0};           // e.g. cm_a1b2c3d4e5f6
static char baseTopic[64] = {0};          // cm/biotec_l/<deviceId>
static char availabilityTopic[96] = {0};  // <base>/availability
static char txJsonTopic[96] = {0};        // <base>/tx/json

// WiFi diagnostics topics
static char ipTopic[96] = {0};            // <base>/status/ip
static char ssidTopic[96] = {0};          // <base>/status/ssid
static char rssiTopic[96] = {0};          // <base>/status/rssi
static char uptimeTopic[96] = {0};        // <base>/status/uptime_s

// WiFi / MQTT state tracking
static uint32_t lastWifiAttemptMs = 0;
static uint32_t lastMqttAttemptMs = 0;
static uint32_t lastUptimePublishMs = 0;
static uint32_t lastRssiPublishMs = 0;
static bool haDiscoveryPublished = false;
static bool wifiWasConnected = false;
static String lastPublishedIp = "";
static uint32_t mqttReconnectIntervalMs = MQTT_RECONNECT_BASE_MS;
static bool mqttWasConnected = false;
static uint32_t mqttFastReconnectUntilMs = 0;
static uint32_t mqttConnectedAtMs = 0;
static bool mqttDiscoveryPending = false;
static uint8_t mqttDiscoveryPhase = 0;
static size_t mqttDiscoveryIndex = 0;
static uint32_t mqttDiscoveryNextMs = 0;
static uint32_t mqttConnectFailCount = 0;
static char mqttStatusDetail[32] = "booting";
static uint32_t lastBStatePublishMs = 0;

// ===== Status LED =====
static Adafruit_NeoPixel statusLed(1, LED_PIN, NEO_GRB + NEO_KHZ800);
static uint32_t ledLastToggleMs = 0;
static bool ledBlinkOn = false;
static uint32_t ledLastColor = 0;

static bool otaInProgress = false;

// ===== HA time (for log timestamps) =====


// ===== Web UI =====
static WebServer webServer(80);
#if WEB_SOCKET_LOG_ENABLED
static WebSocketsServer webSocket(81);
#endif

static constexpr uint16_t WEBLOG_LINES = 200;
static constexpr uint16_t WEBLOG_BROWSER_LINES = 500;
static constexpr uint32_t WATCHDOG_TIMEOUT_S = 20;
static constexpr uint32_t WIFI_STALL_RESTART_MS = 180000;
static String webLogBuf[WEBLOG_LINES];
static uint16_t webLogHead = 0;
static uint16_t webLogCount = 0;

struct WebStateItem {
  const char* key;
  char value[32];
  uint32_t updatedMs;
};

static WebStateItem webStateItems[] = {
  {"B_Tak1_1", "", 0},
  {"B_Tak2_1", "", 0},
  {"B_Tdpl1", "", 0},
  {"B_Tpov1", "", 0},
  {"B_Tk1", "", 0},
  {"B_Tlo1", "", 0},
  {"B_Tptv1", "", 0},
  {"B_Tva1", "", 0},
  {"B_Oxy1", "", 0},
  {"B_fan", "", 0},
  {"B_priS", "", 0},
  {"B_secS", "", 0},
  {"B_STATE", "", 0},
  {"PVAL_3_0", "", 0},
  {"PVAL_10_0", "", 0},
  {"PVAL_15_0", "", 0},
  {"PVAL_99_0", "", 0},
  {"PVAL_129_0", "", 0},
  {"PVAL_140_0", "", 0},
  {"PVAL_141_0", "", 0},
  {"K1B_onOff", "", 0},
  {"K2B_onOff", "", 0}
};
static constexpr uint16_t WEB_STATE_ITEM_COUNT = (uint16_t)(sizeof(webStateItems) / sizeof(webStateItems[0]));
static uint32_t wifiDisconnectedSinceMs = 0;

static void webHandleApiState();
static void webHandleApiCmd();
static void webHandleApiLog();
static void webHandleStatusRoot();
static void webHandleSettingsRoot();
static void webHandleSettingsSave();
static void webHandleSettingsReset();
static void webHandleApiWifiScan();
static void webHandleApiSettingsTest();
static void webHandleSimpleLogRoot();
static bool webReadConfigFromRequest(AppConfig& cfg, bool keepExistingPasswords);
static void mqttSetStatusDetail(const char* detail);
static void watchdogSetup();
static void watchdogLoop();

static void webLogPush(const String& line) {
  webLogBuf[webLogHead] = line;
  webLogHead = (uint16_t)((webLogHead + 1) % WEBLOG_LINES);
  if (webLogCount < WEBLOG_LINES) webLogCount++;
}

static void webLogClear() {
  webLogHead = 0;
  webLogCount = 0;
}

static void strCopy(char* dst, size_t dstSz, const char* src) {
  if (!dst || dstSz == 0) return;
  if (!src) src = "";
  strncpy(dst, src, dstSz - 1);
  dst[dstSz - 1] = 0;
}

static bool appConfigHasRequiredFields() {
  return appConfig.wifiSsid[0] != 0 && appConfig.mqttHost[0] != 0 && appConfig.mqttPort > 0;
}

static bool appConfigSave(const AppConfig& cfg);

static void appConfigSetDefaults() {
  strCopy(appConfig.wifiSsid, sizeof(appConfig.wifiSsid), DEFAULT_WIFI_SSID);
  strCopy(appConfig.wifiPass, sizeof(appConfig.wifiPass), DEFAULT_WIFI_PASSWORD);
  strCopy(appConfig.mqttHost, sizeof(appConfig.mqttHost), DEFAULT_MQTT_HOST);
  appConfig.mqttPort = DEFAULT_MQTT_PORT;
  strCopy(appConfig.mqttUser, sizeof(appConfig.mqttUser), DEFAULT_MQTT_USER);
  strCopy(appConfig.mqttPass, sizeof(appConfig.mqttPass), DEFAULT_MQTT_PASS);
}

static bool appConfigLoad() {
  appConfigSetDefaults();
  prefs.begin("wifibox", true);
  const bool saved = prefs.getBool("valid", false);
  if (saved) {
    prefs.getString("wifi_ssid", appConfig.wifiSsid, sizeof(appConfig.wifiSsid));
    prefs.getString("wifi_pass", appConfig.wifiPass, sizeof(appConfig.wifiPass));
    prefs.getString("mqtt_host", appConfig.mqttHost, sizeof(appConfig.mqttHost));
    appConfig.mqttPort = prefs.getUShort("mqtt_port", DEFAULT_MQTT_PORT);
    prefs.getString("mqtt_user", appConfig.mqttUser, sizeof(appConfig.mqttUser));
    prefs.getString("mqtt_pass", appConfig.mqttPass, sizeof(appConfig.mqttPass));
  }
  prefs.end();
  return saved && appConfigHasRequiredFields();
}

static bool appConfigSave(const AppConfig& cfg) {
  prefs.begin("wifibox", false);
  prefs.putString("wifi_ssid", cfg.wifiSsid);
  prefs.putString("wifi_pass", cfg.wifiPass);
  prefs.putString("mqtt_host", cfg.mqttHost);
  prefs.putUShort("mqtt_port", cfg.mqttPort);
  prefs.putString("mqtt_user", cfg.mqttUser);
  prefs.putString("mqtt_pass", cfg.mqttPass);
  prefs.putBool("valid", true);
  prefs.end();
  appConfig = cfg;
  configValid = appConfigHasRequiredFields();
  return configValid;
}

static void appConfigClear() {
  prefs.begin("wifibox", false);
  prefs.clear();
  prefs.end();
  configValid = false;
}

static void startSetupApMode(const char* reason) {
  setupApMode = true;
  mqttWasConnected = false;
  mqttDiscoveryPending = false;
  haDiscoveryPublished = false;
  mqttSetStatusDetail("setup ap");
  WiFi.disconnect(false, true);
  delay(50);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SETUP_AP_SSID);
  Serial.println("Setup AP started");
  if (reason && *reason) {
    Serial.print("  reason: "); Serial.println(reason);
  }
  Serial.print("  SSID: "); Serial.println(SETUP_AP_SSID);
  Serial.print("  IP: "); Serial.println(WiFi.softAPIP());
}

static String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    const char c = s[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if ((uint8_t)c < 0x20) {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

static String htmlEscape(const char* s) {
  String out;
  if (!s) return out;
  while (*s) {
    const char c = *s++;
    if (c == '&') out += F("&amp;");
    else if (c == '<') out += F("&lt;");
    else if (c == '>') out += F("&gt;");
    else if (c == '"') out += F("&quot;");
    else out += c;
  }
  return out;
}

static String formatUptimeText() {
  const uint32_t totalSeconds = millis() / 1000;
  const uint32_t days = totalSeconds / 86400;
  const uint32_t hours = (totalSeconds % 86400) / 3600;
  const uint32_t minutes = (totalSeconds % 3600) / 60;
  char buf[16];
  if (days > 0) {
    snprintf(buf, sizeof(buf), "%lud %luh %lum",
             (unsigned long)days, (unsigned long)hours, (unsigned long)minutes);
  } else {
    snprintf(buf, sizeof(buf), "%luh %lum",
             (unsigned long)hours, (unsigned long)minutes);
  }
  return String(buf);
}


static String formatLogTime() {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 0)) {
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", &timeinfo);
    return String(buf);
  }
  return formatUptimeText();
}

static void webStateSet(const char* key, const char* value) {
  if (!key || !value) return;
  for (uint16_t i = 0; i < WEB_STATE_ITEM_COUNT; i++) {
    if (strcmp(webStateItems[i].key, key) == 0) {
      strncpy(webStateItems[i].value, value, sizeof(webStateItems[i].value) - 1);
      webStateItems[i].value[sizeof(webStateItems[i].value) - 1] = 0;
      webStateItems[i].updatedMs = millis();
      return;
    }
  }
}

static const char* webStateGet(const char* key) {
  if (!key) return "";
  for (uint16_t i = 0; i < WEB_STATE_ITEM_COUNT; i++) {
    if (strcmp(webStateItems[i].key, key) == 0) {
      return webStateItems[i].value;
    }
  }
  return "";
}

static void webLogBroadcast(const String& line) {
  webLogPush(line);
#if WEB_SOCKET_LOG_ENABLED
  String payload = "L";
  payload += line;
  payload += "\n";
  webSocket.broadcastTXT(payload);
#endif
}

static void logLine(const String& line) {
  const String withTs = formatLogTime() + " " + line;
  Serial.println(withTs);
  webLogBroadcast(withTs);
}

static void logStatus(const String& line) {
  const String withTs = formatLogTime() + " [STATUS] " + line;
  Serial.println(withTs);
  webLogBroadcast(withTs);
}

#if 0
// Legacy heavy dashboard disabled for protocol stability.
static void webHandleDashboardRoot() {
  static const char kPage[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Centrometal Biotec-L</title>
  <style>
    :root{color-scheme:dark;--bg:#101318;--panel:#181c21;--line:#34404d;--text:#f2f6fb;--muted:#9daaba;--blue:#0ca8d8;--hot:#e51e24;--cold:#377ce8;--ok:#33a852;--metal:#c7d5e1}
    *{box-sizing:border-box} body{margin:0;min-height:100vh;background:radial-gradient(circle at top left,#174556,#15121d 48%,#14051f);color:var(--text);font-family:Arial,Helvetica,sans-serif}
    header{position:sticky;top:0;z-index:5;display:flex;align-items:center;justify-content:space-between;gap:14px;padding:14px 18px;background:rgba(13,16,20,.86);border-bottom:1px solid #26313c;backdrop-filter:blur(8px)}
    h1{margin:0;font-size:20px}.status{color:#6fd6ff;font-size:13px} nav{display:flex;gap:10px;align-items:center}
    a,button{color:var(--text);background:#232a32;border:1px solid var(--line);border-radius:8px;padding:8px 11px;text-decoration:none;font-size:14px;cursor:pointer;transition:background .15s,border-color .15s,box-shadow .15s,transform .08s}
    a:hover,button:hover{background:#2f3a45;border-color:#5b7082;box-shadow:0 0 0 2px rgba(12,168,216,.18)}
    a:focus-visible,button:focus-visible{outline:2px solid #6fd6ff;outline-offset:2px}
    button:active{transform:translateY(1px);background:#0e7898;border-color:#6fd6ff;box-shadow:inset 0 2px 8px rgba(0,0,0,.35),0 0 0 2px rgba(111,214,255,.2)}
    button.queued{background:#0d6f44;border-color:#35d884;box-shadow:0 0 0 2px rgba(53,216,132,.18)}
    button.failed{background:#7a2e2e;border-color:#e27b7b;box-shadow:0 0 0 2px rgba(226,123,123,.18)}
    main{width:100%;max-width:1120px;margin:0 auto;padding:14px;display:grid;gap:14px}
    .schematic{position:relative;width:100%;max-width:850px;height:510px;margin:0 auto;border:1px solid #4f6477;border-radius:8px;background:linear-gradient(180deg,#247f8e,#247987 65%,#237484);overflow:hidden;box-shadow:0 16px 44px rgba(0,0,0,.28)}
    .schematic:before{content:"";position:absolute;inset:0;background:linear-gradient(90deg,rgba(255,255,255,.05),transparent 34%,rgba(0,0,0,.08));pointer-events:none}
    .plant{position:absolute;left:0;top:0;width:850px;height:510px;transform-origin:0 0}
    .pipe{position:absolute;border-radius:4px;box-shadow:0 1px 0 rgba(255,255,255,.18),inset 0 -1px 0 rgba(0,0,0,.22)}.hot-h{height:7px;background:var(--hot);left:198px;right:235px;top:200px}.hot-v{width:7px;background:linear-gradient(var(--hot) 0 42%,var(--cold) 42% 100%);left:318px;top:200px;height:225px}.hot-h2{height:7px;background:var(--hot);right:235px;width:105px;top:325px}
    .cold-h{height:7px;background:var(--cold);left:198px;right:235px;bottom:85px}.cold-v{display:none}
    .boiler{position:absolute;left:14px;top:80px;width:188px;height:390px;background:linear-gradient(90deg,#b4dedd 0 76%,#d7efed 76% 92%,#53adb3 92%);border:2px solid #158f94;box-shadow:inset -12px 0 0 rgba(20,120,126,.45),0 3px 0 rgba(0,0,0,.12)}
    .boiler:before{content:"";position:absolute;left:-2px;right:-2px;top:-34px;height:34px;background:linear-gradient(90deg,#38c2c0,#48d0c9 75%,#259ba0);border:1px solid #117982;transform:skewX(-10deg);box-shadow:0 4px 0 rgba(0,0,0,.12)}
    .chimney{position:absolute;left:82px;top:14px;width:48px;height:64px;background:linear-gradient(90deg,#dfe7eb,#8d989f 47%,#eef5f7);border:1px solid #52606a;border-radius:3px 3px 0 0;box-shadow:inset -7px 0 0 rgba(0,0,0,.12)}
    .chimney:before{content:"";position:absolute;left:-7px;right:-7px;top:-8px;height:9px;background:#e7eff2;border:1px solid #52606a;border-radius:3px}
    .chimney:after{content:"";position:absolute;right:-24px;top:-18px;width:42px;height:34px;border-top:3px solid rgba(255,255,255,.7);border-right:3px solid rgba(255,255,255,.55);transform:skewX(-22deg);opacity:.75}
    .fan-box,.burn-box,.ash-box{position:absolute;left:18px;right:28px;border:2px solid #33424b;border-radius:4px;background:rgba(234,249,248,.58)}.fan-box{top:36px;height:112px}.burn-box{top:252px;height:42px}.ash-box{bottom:3px;height:60px}
    .fan{width:74px;height:74px;position:absolute;left:38px;top:8px;border-radius:50%;background:radial-gradient(circle,#050607 0 8px,transparent 9px),conic-gradient(from 10deg,#9ba2a8 0 35deg,transparent 36deg 70deg,#9ba2a8 71deg 108deg,transparent 109deg 145deg,#9ba2a8 146deg 182deg,transparent 183deg 220deg,#9ba2a8 221deg 258deg,transparent 259deg 295deg,#9ba2a8 296deg 333deg,transparent 334deg);border:2px solid #0b0d10}
    .burn{position:absolute;left:22px;top:8px;width:98px;height:26px;background:linear-gradient(90deg,#641010,#ff7018,#e5d21b,#b90f0f);border-radius:4px}.tick{position:absolute;right:27px;top:0;width:24px;height:38px;border-right:6px solid #09a83a;border-bottom:6px solid #09a83a;transform:rotate(38deg)}
    .gear{position:absolute;left:30px;width:36px;height:36px;border-radius:50%;border:6px dashed #f1f1f1;opacity:.82}.g1{top:172px}.g2{top:222px}
    .tank,.dhw{position:absolute;background:linear-gradient(90deg,#a8b8c8 0,#eaf3f8 43%,#9eabc2 100%);border:2px solid #2c343c;border-radius:18px;box-shadow:inset -10px 0 0 rgba(45,75,165,.25),inset 11px 0 18px rgba(255,255,255,.22),0 3px 0 rgba(0,0,0,.12)}.tank{left:355px;top:162px;width:145px;height:292px}.dhw{right:130px;top:225px;width:115px;height:230px}
    .tank:after,.dhw:after{content:"";position:absolute;right:7px;top:26px;bottom:26px;width:3px;background:linear-gradient(#a84a64,#5748c8);border-radius:2px;opacity:.78}
    .label{position:absolute;min-width:86px;text-align:center;padding:8px 10px;color:#001fff;background:rgba(236,247,249,.82);border:1px solid #627381;border-radius:6px;font-size:26px;line-height:1;font-weight:700;white-space:nowrap;box-shadow:inset 0 1px 0 rgba(255,255,255,.65),0 1px 2px rgba(0,0,0,.18)}.small{position:absolute;font-size:23px;font-weight:700;color:#fff;text-shadow:0 2px 2px rgba(0,0,0,.58);white-space:nowrap}
    .boiler-title{right:38px;top:8px;color:#000;text-shadow:none}.fan-rpm{left:89px;top:124px;color:#000;text-shadow:none;font-size:20px}.air1{left:96px;top:181px;color:#000;text-shadow:none}.air2{left:96px;top:231px;color:#000;text-shadow:none}.ash-temp{left:68px;bottom:19px;color:#000;text-shadow:none}
    .pump{position:absolute;width:58px;height:58px;border-radius:50%;background:radial-gradient(circle,#82bed4 0 47%,#5faac5 48%);border:6px solid rgba(190,220,240,.45);box-shadow:0 2px 3px rgba(0,0,0,.25)}.pump:after{content:"";position:absolute;left:17px;top:11px;border-left:26px solid #f1c232;border-top:17px solid transparent;border-bottom:17px solid transparent}.p1{left:220px;bottom:56px}.p2{right:270px;top:296px}
    .valve{position:absolute;left:306px;bottom:90px;width:28px;height:28px;background:conic-gradient(from 45deg,#1c2228 0 25%,#90a5b6 0 50%,#1c2228 0 75%,#90a5b6 0);border-radius:50%;box-shadow:0 1px 2px rgba(0,0,0,.35)}
    .antenna{position:absolute;left:49%;top:28px;width:26px;height:40px;border-left:4px solid #fff;transform:rotate(18deg)}.antenna:before,.antenna:after{content:"";position:absolute;left:4px;width:13px;border-top:3px solid #fff}.antenna:before{top:10px}.antenna:after{top:24px}
    .person{position:absolute;left:43px;top:93px;width:34px;height:78px}.person:before{content:"";position:absolute;left:12px;top:7px;width:12px;height:12px;border-radius:50%;background:#1489c9;box-shadow:0 18px 0 2px #1489c9}.person:after{content:"";position:absolute;left:7px;top:45px;width:22px;height:34px;border-left:4px solid #1489c9;border-right:4px solid #1489c9;border-top:5px solid #1489c9}.shower{position:absolute;left:34px;top:72px;width:42px;height:32px;border-top:4px solid #1489c9}.shower:after{content:"";position:absolute;left:10px;top:8px;width:20px;height:20px;border-radius:50%;border-top:4px dotted #1489c9}
    .mode{position:absolute;right:10px;bottom:40px;width:104px;height:112px;border:2px solid #60f6ff;border-radius:20px;display:grid;place-items:center;font-size:23px;font-weight:700;background:rgba(25,139,151,.34)}.mode span{display:block;width:31px;height:36px;border-left:11px solid #16892f;border-right:11px solid #16892f;margin-top:6px}
    .top-flue{left:6px;top:13px}.top-oxy{left:128px;top:13px}.top-out{left:342px;top:34px}.room-flow{left:210px;bottom:96px}.tank-up{left:26px;top:40px}.tank-down{left:25px;bottom:36px}.dhw-val{left:16px;top:26px}
    .sections{display:grid;grid-template-columns:1fr 1fr;gap:14px}.panel{background:rgba(24,28,33,.96);border:1px solid #2f3945;border-radius:8px;padding:18px}.panel h2{margin:0 0 16px;font-size:28px;font-weight:500}
    .row{display:grid;grid-template-columns:44px minmax(150px,1fr) minmax(150px,300px) 88px;align-items:center;gap:12px;min-height:54px;border-top:1px solid rgba(255,255,255,.05)}.row:first-of-type{border-top:0}.ico{color:#5591c3;font-size:20px;text-align:center}.value{text-align:right;font-size:20px}.cmd-button{width:100%;max-width:300px;justify-self:stretch} input[type=range]{width:100%;accent-color:var(--blue)}
    .switch{justify-self:end;width:64px;height:34px;border-radius:99px;background:#555;border:0;position:relative;padding:0}.switch:before{content:"";position:absolute;width:28px;height:28px;left:3px;top:3px;border-radius:50%;background:#aaa;transition:transform .15s,background .15s}.switch.on{background:#0e7898}.switch.on:before{transform:translateX(30px);background:#fff}.switch:hover{box-shadow:0 0 0 3px rgba(111,214,255,.22)}
    .diag{display:grid;grid-template-columns:44px 1fr auto;align-items:center;gap:12px;min-height:48px;border-top:1px solid rgba(255,255,255,.05)}.diag:first-of-type{border-top:0}
    @media(max-width:840px){header{align-items:flex-start;flex-direction:column}.sections{grid-template-columns:1fr}.row{grid-template-columns:34px 1fr}.row input,.row .switch,.row .cmd-button{grid-column:2}.row .value{grid-column:2;text-align:left}}
  </style>
</head>
<body>
  <header><div><h1>Centrometal Biotec-L</h1><div class="status" id="status">connecting</div></div><nav><a href="/settings">Settings</a><a href="/log">Serial log</a></nav></header>
  <main>
    <section class="schematic">
      <div class="plant">
      <div class="pipe hot-h"></div><div class="pipe hot-v"></div><div class="pipe hot-h2"></div><div class="pipe cold-h"></div><div class="pipe cold-v"></div><div class="chimney"></div>
      <div class="small top-flue"><span data-v="flue">--</span> &deg;C</div><div class="small top-oxy"><span data-v="oxygen">--</span> %</div><div class="small top-out"><span data-v="outdoor">--</span> &deg;C</div><div class="antenna"></div>
      <div class="boiler"><div class="small boiler-title"><span data-v="boiler">--</span> &deg;C</div><div class="fan-box"><div class="fan"></div><div class="small fan-rpm"><span data-v="fan">--</span></div></div><div class="gear g1"></div><div class="small air1"><span data-v="primary_air">--</span>%</div><div class="gear g2"></div><div class="small air2"><span data-v="secondary_air">--</span>%</div><div class="burn-box"><div class="burn"></div><div class="tick"></div></div><div class="ash-box"></div><div class="small ash-temp"><span data-v="firebox">--</span> &deg;C</div></div>
      <div class="pump p1"></div><div class="small room-flow"><span data-v="mixer">--</span> &deg;C</div><div class="valve"></div>
      <div class="tank"><div class="label tank-up"><span data-v="buffer_up">--</span> &deg;C</div><div class="label tank-down"><span data-v="buffer_down">--</span> &deg;C</div></div><div class="pump p2"></div><div class="dhw"><div class="label dhw-val"><span data-v="dhw">--</span> &deg;C</div><div class="shower"></div><div class="person"></div></div><div class="mode">GLW2<span></span></div>
      </div>
    </section>
    <div class="sections">
      <section class="panel"><h2>Commands</h2>
        <div class="row"><div class="ico">C2</div><div>2nd heating circuit</div><button id="pwr129" class="switch" type="button" aria-label="2nd heating circuit"></button><div class="value" data-v="pwr129_text">--</div></div>
        <div class="row"><div class="ico">T</div><label for="boilerSet">Boiler Temp. Setpoint</label><input id="boilerSet" data-cmd="boiler_temp" type="range" min="75" max="90" step="1"><div class="value"><span data-v="boiler_set">--</span> &deg;C</div></div>
        <div class="row"><div class="ico">T</div><label for="bufferSet">Buffer Min Temperature</label><input id="bufferSet" data-cmd="buffer_min_temp" type="range" min="5" max="64" step="1"><div class="value"><span data-v="buffer_set">--</span> &deg;C</div></div>
        <div class="row"><div class="ico">T</div><label for="daySet">Day Room Temperature</label><input id="daySet" data-cmd="c2_room_temp_day" type="range" min="5" max="30" step="0.1"><div class="value"><span data-v="day_set">--</span> &deg;C</div></div>
        <div class="row"><div class="ico">T</div><label for="nightSet">Night Room Temperature</label><input id="nightSet" data-cmd="c2_room_temp_night" type="range" min="5" max="30" step="0.1"><div class="value"><span data-v="night_set">--</span> &deg;C</div></div>
        <div class="row"><div class="ico">T</div><label for="dhwSet">DHW Temperature Setpoint</label><input id="dhwSet" data-cmd="dhw_temp" type="range" min="40" max="80" step="1"><div class="value"><span data-v="dhw_set">--</span> &deg;C</div></div>
        <div class="row"><div class="ico">R</div><div>Read Statistics</div><button class="cmd-button" type="button" data-action="rstat">Press</button><div></div></div>
        <div class="row"><div class="ico">Re</div><div>Refresh</div><button class="cmd-button" type="button" data-action="refresh">Press</button><div></div></div>
      </section>
      <section class="panel"><h2>Diagnostics</h2>
        <div class="diag"><div class="ico">IP</div><div>IP Address</div><div data-v="ip">--</div></div><div class="diag"><div class="ico">Wi</div><div>WiFi SSID</div><div data-v="ssid">--</div></div><div class="diag"><div class="ico">dB</div><div>WiFi Signal (RSSI)</div><div><span data-v="rssi">--</span> dBm</div></div><div class="diag"><div class="ico">Up</div><div>Uptime</div><div data-v="uptime">--</div></div><div class="diag"><div class="ico">MQ</div><div>MQTT</div><div data-v="mqtt">--</div></div><div class="diag"><div class="ico">FW</div><div>Firmware</div><div data-v="fw">--</div></div><div class="diag"><div class="ico">Q</div><div>Command Queue</div><div data-v="queue">--</div></div><div class="diag"><div class="ico">Re</div><div>Reboot</div><button type="button" data-action="reset">Press</button></div>
      </section>
    </div>
  </main>
  <script>
    const statusEl=document.getElementById("status"),fieldMap=new Map([...document.querySelectorAll("[data-v]")].map(el=>[el.dataset.v,el])),sliders=[...document.querySelectorAll("input[type=range][data-cmd]")];let activeSlider=null;
    function fitPlant(){const shell=document.querySelector(".schematic"),plant=document.querySelector(".plant");if(!shell||!plant)return;const scale=Math.min(1,shell.clientWidth/850);shell.style.height=(510*scale)+"px";plant.style.transform=`scale(${scale})`}
    window.addEventListener("resize",fitPlant);
    function text(k,v){const el=fieldMap.get(k);if(el)el.textContent=(v===undefined||v==="")?"--":v} function num(v,f){const n=Number(v);return Number.isFinite(n)?n:f}
    function setSlider(id,value,min,max){const el=document.getElementById(id);if(!el)return;el.min=String(min);el.max=String(max);if(activeSlider!==el&&value!=="")el.value=String(num(value,min))}
    function flashButton(el,ok){if(!el)return;el.classList.add(ok?"queued":"failed");const old=el.textContent;if(ok)el.textContent="Queued";setTimeout(()=>{el.classList.remove("queued","failed");el.textContent=old},900)}
    async function cmd(name,value,el){statusEl.textContent="sending "+name;try{const qs=new URLSearchParams({p:name});if(value!==undefined)qs.set("v",value);const r=await fetch("/api/cmd?"+qs.toString(),{cache:"no-store"});const d=await r.json();flashButton(el,d.ok);statusEl.textContent=d.ok?"command queued":"command rejected: "+(d.error||"busy")}catch(e){flashButton(el,false);statusEl.textContent="command failed"}}
    function applyState(s){["flue","oxygen","outdoor","boiler","fan","primary_air","secondary_air","firebox","mixer","buffer_up","buffer_down","dhw","boiler_set","buffer_set","day_set","night_set","dhw_set","ip","ssid","rssi","uptime","mqtt","fw","queue"].forEach(k=>text(k,s[k]));const p=s.pwr129==="1",sw=document.getElementById("pwr129");sw.classList.toggle("on",p);text("pwr129_text",p?"ON":"OFF");setSlider("boilerSet",s.boiler_set,num(s.boiler_min,75),num(s.boiler_max,90));setSlider("bufferSet",s.buffer_set,num(s.buffer_min,5),num(s.buffer_max,64));setSlider("daySet",s.day_set,num(s.day_min,5),num(s.day_max,30));setSlider("nightSet",s.night_set,num(s.night_min,5),num(s.night_max,30));setSlider("dhwSet",s.dhw_set,num(s.dhw_min,40),num(s.dhw_max,80));statusEl.textContent="live"}
    async function pollState(){try{const r=await fetch("/api/state",{cache:"no-store"});if(r.ok)applyState(await r.json())}catch(e){statusEl.textContent="disconnected"}}
    sliders.forEach(el=>{el.addEventListener("pointerdown",()=>activeSlider=el);el.addEventListener("pointerup",()=>activeSlider=null);el.addEventListener("input",()=>text(el.id==="boilerSet"?"boiler_set":el.id==="bufferSet"?"buffer_set":el.id==="daySet"?"day_set":el.id==="nightSet"?"night_set":"dhw_set",el.value));el.addEventListener("change",()=>cmd(el.dataset.cmd,el.value))});
    document.getElementById("pwr129").onclick=e=>cmd("pwr129",document.getElementById("pwr129").classList.contains("on")?"0":"1",e.currentTarget);document.querySelectorAll("[data-action]").forEach(el=>el.onclick=e=>cmd(el.dataset.action,undefined,e.currentTarget));fitPlant();pollState();setInterval(pollState,5000);
  </script>
</body>
</html>
)HTML";

  webServer.send_P(200, "text/html", kPage);
}

static void webLogHandleRoot() {
  static const char kPage[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Centrometal ESP32 Log</title>
  <style>
    body { font-family: monospace; background:#0d0f12; color:#e6e6e6; margin:0; }
    #log { white-space: pre-wrap; padding: 12px; }
    .bar { position: sticky; top: 0; background:#11151a; padding: 8px 12px; border-bottom:1px solid #1f2730; display:flex; align-items:center; gap:12px; }
    button, a { background:#1f2730; color:#e6e6e6; border:1px solid #2a3542; padding:6px 10px; border-radius:6px; cursor:pointer; text-decoration:none; }
    .muted { color:#8aa0b2; font-size:12px; }
  </style>
</head>
<body>
  <div class="bar">
    <div>Centrometal ESP32 Log (read-only)</div>
    <a href="/">Dashboard</a>
    <button id="clear">Clear</button>
    <div class="muted" id="status">connecting...</div>
  </div>
  <div id="log"></div>
  <script>
    const log = document.getElementById('log');
    const statusEl = document.getElementById('status');
    const maxLines = 500;
    let lines = [];
    let retryMs = 1000;
    document.getElementById('clear').onclick = () => {
      lines = [];
      log.textContent = "";
      fetch("/clear");
    };
    function append(line) {
      const atBottom = (window.innerHeight + window.scrollY) >= (document.body.offsetHeight - 40);
      for (const part of line.split("\n")) {
        if (part) lines.push(part);
      }
      if (lines.length > maxLines) lines = lines.slice(lines.length - maxLines);
      log.textContent = lines.join("\n") + "\n";
      if (atBottom) window.scrollTo(0, document.body.scrollHeight);
    }
    function connect() {
      const ws = new WebSocket(`ws://${location.hostname}:81/`);
      ws.onopen = () => { retryMs = 1000; statusEl.textContent = "connected"; };
      ws.onclose = () => {
        statusEl.textContent = "disconnected, reconnecting";
        setTimeout(connect, retryMs);
        retryMs = Math.min(retryMs * 2, 10000);
      };
      ws.onmessage = (e) => {
        if (!e.data || e.data[0] !== "L") return;
        append(e.data.slice(1));
      };
    }
    connect();
  </script>
</body>
</html>
)HTML";

  webServer.send_P(200, "text/html", kPage);
}
#endif

#if WEB_SOCKET_LOG_ENABLED
static void webSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  (void)payload;
  (void)length;
  if (type == WStype_CONNECTED) {
    const uint16_t count = webLogCount;
    const uint16_t start = (webLogHead + WEBLOG_LINES - count) % WEBLOG_LINES;
    for (uint16_t i = 0; i < count; i++) {
      const uint16_t idx = (uint16_t)((start + i) % WEBLOG_LINES);
      String payload = "L";
      payload += webLogBuf[idx];
      payload += "\n";
      webSocket.sendTXT(num, payload);
    }
  }
}
#endif

// ===== Sensor metadata lookup table =====
struct SensorInfo {
  const char* key;          // Sensor key (e.g., "B_Tk1")
  const char* friendlyName; // Friendly name (e.g., "Boiler Temperature")
  const char* unit;         // Unit (e.g., "°C", "rpm", nullptr)
  const char* icon;         // Icon (e.g., "mdi:thermometer")
  const char* deviceClass;  // Device class (e.g., "temperature", nullptr)
};

// Sensor lookup table (based on sensor_names.md)
static const SensorInfo SENSOR_METADATA[] = {
  // BIOTEC_SENSOR_TEMPERATURES
  {"B_Tak1_1", "Buffer Tank Temperature Up", "°C", "mdi:thermometer", "temperature"},
  {"B_Tak2_1", "Buffer Tank Temperature Down", "°C", "mdi:thermometer", "temperature"},
  {"B_Tdpl1", "Flue Gas", "°C", "mdi:thermometer", "temperature"},
  {"B_Tpov1", "Mixer Temperature", "°C", "mdi:thermometer", "temperature"},
  {"B_Tk1", "Boiler Temperature", "°C", "mdi:thermometer", "temperature"},
  {"B_Tlo1", "Firebox Temperature", "°C", "mdi:thermometer", "temperature"},
  {"B_Tptv1", "Domestic Hot Water", "°C", "mdi:thermometer", "temperature"},
  {"K1B_Tpol", "Circuit 1 Flow Temperature (Set)", "°C", "mdi:thermometer", "temperature"},
  {"K1B_Tpol1", "Circuit 1 Flow Temperature (Measured)", "°C", "mdi:thermometer", "temperature"},
  {"K2B_Tpol", "Circuit 2 Flow Temperature (Set)", "°C", "mdi:thermometer", "temperature"},
  {"K2B_Tpol1", "Circuit 2 Flow Temperature (Measured)", "°C", "mdi:thermometer", "temperature"},
  {"PVAL_3_0", "Boiler Temperature Setpoint", "°C", "mdi:thermometer", "temperature"},
  {"PMIN_3_0", "Boiler Temperature Min", "°C", "mdi:thermometer", "temperature"},
  {"PMAX_3_0", "Boiler Temperature Max", "°C", "mdi:thermometer", "temperature"},
  {"PDEF_3_0", "Boiler Temperature Default", "°C", "mdi:thermometer", "temperature"},
  {"PVAL_10_0", "DHW Temperature Setpoint", "°C", "mdi:thermometer", "temperature"},
  {"PMIN_10_0", "DHW Temperature Min", "°C", "mdi:thermometer", "temperature"},
  {"PMAX_10_0", "DHW Temperature Max", "°C", "mdi:thermometer", "temperature"},
  {"PDEF_10_0", "DHW Temperature Default", "°C", "mdi:thermometer", "temperature"},
  {"PVAL_15_0", "Buffer Min Temperature Setpoint", "°C", "mdi:thermometer", "temperature"},
  {"PMIN_15_0", "Buffer Min Temperature Min", "°C", "mdi:thermometer", "temperature"},
  {"PMAX_15_0", "Buffer Min Temperature Max", "°C", "mdi:thermometer", "temperature"},
  {"PDEF_15_0", "Buffer Min Temperature Default", "°C", "mdi:thermometer", "temperature"},
  {"PVAL_140_0", "Circuit 2 Day Room Temperature", "°C", "mdi:thermometer", "temperature"},
  {"PMIN_140_0", "Circuit 2 Day Room Temperature Min", "°C", "mdi:thermometer", "temperature"},
  {"PMAX_140_0", "Circuit 2 Day Room Temperature Max", "°C", "mdi:thermometer", "temperature"},
  {"PDEF_140_0", "Circuit 2 Day Room Temperature Default", "°C", "mdi:thermometer", "temperature"},
  {"PVAL_141_0", "Circuit 2 Night Room Temperature", "°C", "mdi:thermometer", "temperature"},
  {"PMIN_141_0", "Circuit 2 Night Room Temperature Min", "°C", "mdi:thermometer", "temperature"},
  {"PMAX_141_0", "Circuit 2 Night Room Temperature Max", "°C", "mdi:thermometer", "temperature"},
  {"PDEF_141_0", "Circuit 2 Night Room Temperature Default", "°C", "mdi:thermometer", "temperature"},

  // BIOTEC_SENSOR_COUNTERS
  {"CNT_0", "Burner Work", "min", "mdi:timer", nullptr},
  {"CNT_4", "Fan Working Time", "min", "mdi:timer", nullptr},

  // BIOTEC_SENSOR_MISC
  {"B_fan", "Fan", "rpm", "mdi:fan", nullptr},
  {"B_Oxy1", "Lambda Sensor", "%", "mdi:gas-cylinder", nullptr},
  //{"B_Oxy1", "Lambda Sensor", "% O2", "mdi:gas-cylinder", nullptr},
  {"B_Tva1", "Outdoor Temperature", "°C", "mdi:thermometer", "temperature"},  
  {"B_cm2k", "CM2K Status", nullptr, "mdi:state-machine", nullptr},
  {"B_P1", "Boiler Pump", nullptr, "mdi:pump", nullptr},
  {"B_zahP1", "Boiler Pump Demand", nullptr, "mdi:pump", nullptr},
  {"B_P2", "Second Pump", nullptr, "mdi:pump", nullptr},
  {"B_zahP2", "Second Pump Demand", nullptr, "mdi:pump", nullptr},
  {"B_P3", "Third Pump", nullptr, "mdi:pump", nullptr},
  {"B_zahP3", "Third Pump Demand", nullptr, "mdi:pump", nullptr},
  {"B_priS", "Air Flow Engine Primary", "%", "mdi:air-filter", nullptr},
  {"B_secS", "Air Flow Engine Secondary", "%", "mdi:air-filter", nullptr},
  {"B_zar", "Glow", nullptr, "mdi:campfire", nullptr},
  {"B_korNum", "Accessories Value", nullptr, "mdi:counter", nullptr},
  {"B_zlj", "Operation Mode", nullptr, "mdi:book-open", nullptr},

  // GENERIC_SENSORS_COMMON
  {"B_STATE", "Boiler State", nullptr, "mdi:state-machine", nullptr},
  {"B_CMD", "Command Active", nullptr, "mdi:state-machine", nullptr},
  {"B_BRAND", "Brand", nullptr, "mdi:information", nullptr},
  {"B_INST", "Installation", nullptr, "mdi:information", nullptr},
  {"B_PRODNAME", "Product Name", nullptr, "mdi:information", nullptr},
  {"B_VER", "Firmware Version", nullptr, "mdi:information", nullptr},
  {"B_WifiVER", "Wifi Box Version", nullptr, "mdi:information", nullptr},
  {"B_sng", "Nominal Power", nullptr, "mdi:information", nullptr},

  // PVAL sensors for switch states
  {"PVAL_99_0", "PWR 99 State", nullptr, "mdi:power", nullptr},
  {"PVAL_129_0", "PWR 129 State", nullptr, "mdi:power", nullptr},
  {"K1B_onOff", "Circuit 1 On/Off", nullptr, "mdi:power", nullptr},
  {"K2B_onOff", "Circuit 2 On/Off", nullptr, "mdi:power", nullptr},
};

static constexpr size_t SENSOR_METADATA_COUNT = sizeof(SENSOR_METADATA) / sizeof(SENSOR_METADATA[0]);

static void makeSanitizedKey(const char* inKey, char* outKey, size_t outSz);

// Lookup function: returns SensorInfo pointer or nullptr if not found
static const SensorInfo* getSensorInfo(const char* key) {
  for (size_t i = 0; i < SENSOR_METADATA_COUNT; i++) {
    if (strcmp(SENSOR_METADATA[i].key, key) == 0) {
      return &SENSOR_METADATA[i];
    }
  }
  return nullptr;
}

static const SensorInfo* getSensorInfoBySanitizedKey(const char* sanitizedKey) {
  if (!sanitizedKey || !*sanitizedKey) return nullptr;
  char sanitized[DISCOVER_KEY_MAX];
  for (size_t i = 0; i < SENSOR_METADATA_COUNT; i++) {
    makeSanitizedKey(SENSOR_METADATA[i].key, sanitized, sizeof(sanitized));
    if (strcmp(sanitized, sanitizedKey) == 0) {
      return &SENSOR_METADATA[i];
    }
  }
  return nullptr;
}

static const SensorInfo* getResolvedSensorInfo(const char* originalKey, const char* sanitizedKey) {
  const SensorInfo* info = getSensorInfo(originalKey);
  if (info) return info;
  return getSensorInfoBySanitizedKey(sanitizedKey);
}

static const char* sensorStateClass(const SensorInfo* info) {
  if (!info) return nullptr;
  if (info->deviceClass && strcmp(info->deviceClass, "temperature") == 0) return "measurement";
  if (info->unit && (strcmp(info->unit, "%") == 0 || strcmp(info->unit, "rpm") == 0)) return "measurement";
  if (info->key && strncmp(info->key, "CNT_", 4) == 0) return "total_increasing";
  return nullptr;
}

// Derived states (stable topics for switches)
static int pwr99_state  = -1; // 0/1
static int pwr129_state = -1; // 0/1

// Discovered keys tracking (sanitized)
static char discoveredKeys[DISCOVER_MAX_KEYS][DISCOVER_KEY_MAX] = {{0}};
static char discoveredOriginalKeys[DISCOVER_MAX_KEYS][DISCOVER_ORIGINAL_KEY_MAX] = {{0}};
static uint16_t discoveredCount = 0;

// Per-key last published value (for publish-on-change)
static constexpr uint8_t LAST_VALUE_MAX = 96;
static char lastValueKeys[DISCOVER_MAX_KEYS][DISCOVER_KEY_MAX] = {{0}};
static char lastValueVals[DISCOVER_MAX_KEYS][LAST_VALUE_MAX] = {{0}};
static uint16_t lastValueCount = 0;

static int lastValueIndex(const char* key) {
  for (uint16_t i = 0; i < lastValueCount; i++) {
    if (strncmp(lastValueKeys[i], key, DISCOVER_KEY_MAX) == 0) return (int)i;
  }
  return -1;
}

static bool shouldPublishValue(const char* key, const char* val) {
  if (!key || !*key || !val) return false;
  const int idx = lastValueIndex(key);
  if (idx >= 0) {
    if (strcmp(lastValueVals[idx], val) == 0) return false;
    strncpy(lastValueVals[idx], val, LAST_VALUE_MAX - 1);
    lastValueVals[idx][LAST_VALUE_MAX - 1] = 0;
    return true;
  }
  if (lastValueCount >= DISCOVER_MAX_KEYS) return true; // no cache slot, still publish
  strncpy(lastValueKeys[lastValueCount], key, DISCOVER_KEY_MAX - 1);
  lastValueKeys[lastValueCount][DISCOVER_KEY_MAX - 1] = 0;
  strncpy(lastValueVals[lastValueCount], val, LAST_VALUE_MAX - 1);
  lastValueVals[lastValueCount][LAST_VALUE_MAX - 1] = 0;
  lastValueCount++;
  return true;
}

// ===== Protocol tables =====
const uint32_t CRC32_TABLE[256] = {
  0x00000000,0x04C11DB7,0x09823B6E,0x0D4326D9,0x130476DC,0x17C56B6B,0x1A864DB2,0x1E475005,
  0x2608EDB8,0x22C9F00F,0x2F8AD6D6,0x2B4BCB61,0x350C9B64,0x31CD86D3,0x3C8EA00A,0x384FBDBD,
  0x4C11DB70,0x48D0C6C7,0x4593E01E,0x4152FDA9,0x5F15ADAC,0x5BD4B01B,0x569796C2,0x52568B75,
  0x6A1936C8,0x6ED82B7F,0x639B0DA6,0x675A1011,0x791D4014,0x7DDC5DA3,0x709F7B7A,0x745E66CD,
  0x9823B6E0,0x9CE2AB57,0x91A18D8E,0x95609039,0x8B27C03C,0x8FE6DD8B,0x82A5FB52,0x8664E6E5,
  0xBE2B5B58,0xBAEA46EF,0xB7A96036,0xB3687D81,0xAD2F2D84,0xA9EE3033,0xA4AD16EA,0xA06C0B5D,
  0xD4326D90,0xD0F37027,0xDDB056FE,0xD9714B49,0xC7361B4C,0xC3F706FB,0xCEB42022,0xCA753D95,
  0xF23A8028,0xF6FB9D9F,0xFBB8BB46,0xFF79A6F1,0xE13EF6F4,0xE5FFEB43,0xE8BCCD9A,0xEC7DD02D,
  0x34867077,0x30476DC0,0x3D044B19,0x39C556AE,0x278206AB,0x23431B1C,0x2E003DC5,0x2AC12072,
  0x128E9DCF,0x164F8078,0x1B0CA6A1,0x1FCDBB16,0x018AEB13,0x054BF6A4,0x0808D07D,0x0CC9CDCA,
  0x7897AB07,0x7C56B6B0,0x71159069,0x75D48DDE,0x6B93DDDB,0x6F52C06C,0x6211E6B5,0x66D0FB02,
  0x5E9F46BF,0x5A5E5B08,0x571D7DD1,0x53DC6066,0x4D9B3063,0x495A2DD4,0x44190B0D,0x40D816BA,
  0xACA5C697,0xA864DB20,0xA527FDF9,0xA1E6E04E,0xBFA1B04B,0xBB60ADFC,0xB6238B25,0xB2E29692,
  0x8AAD2B2F,0x8E6C3698,0x832F1041,0x87EE0DF6,0x99A95DF3,0x9D684044,0x902B669D,0x94EA7B2A,
  0xE0B41DE7,0xE4750050,0xE9362689,0xEDF73B3E,0xF3B06B3B,0xF771768C,0xFA325055,0xFEF34DE2,
  0xC6BCF05F,0xC27DEDE8,0xCF3ECB31,0xCBFFD686,0xD5B88683,0xD1799B34,0xDC3ABDED,0xD8FBA05A,
  0x690CE0EE,0x6DCDFD59,0x608EDB80,0x644FC637,0x7A089632,0x7EC98B85,0x738AAD5C,0x774BB0EB,
  0x4F040D56,0x4BC510E1,0x46863638,0x42472B8F,0x5C007B8A,0x58C1663D,0x558240E4,0x51435D53,
  0x251D3B9E,0x21DC2629,0x2C9F00F0,0x285E1D47,0x36194D42,0x32D850F5,0x3F9B762C,0x3B5A6B9B,
  0x0315D626,0x07D4CB91,0x0A97ED48,0x0E56F0FF,0x1011A0FA,0x14D0BD4D,0x19939B94,0x1D528623,
  0xF12F560E,0xF5EE4BB9,0xF8AD6D60,0xFC6C70D7,0xE22B20D2,0xE6EA3D65,0xEBA91BBC,0xEF68060B,
  0xD727BBB6,0xD3E6A601,0xDEA580D8,0xDA649D6F,0xC423CD6A,0xC0E2D0DD,0xCDA1F604,0xC960EBB3,
  0xBD3E8D7E,0xB9FF90C9,0xB4BCB610,0xB07DABA7,0xAE3AFBA2,0xAAFBE615,0xA7B8C0CC,0xA379DD7B,
  0x9B3660C6,0x9FF77D71,0x92B45BA8,0x9675461F,0x8832161A,0x8CF30BAD,0x81B02D74,0x857130C3,
  0x5D8A9099,0x594B8D2E,0x5408ABF7,0x50C9B640,0x4E8EE645,0x4A4FFBF2,0x470CDD2B,0x43CDC09C,
  0x7B827D21,0x7F436096,0x7200464F,0x76C15BF8,0x68860BFD,0x6C47164A,0x61043093,0x65C52D24,
  0x119B4BE9,0x155A565E,0x18197087,0x1CD86D30,0x029F3D35,0x065E2082,0x0B1D065B,0x0FDC1BEC,
  0x3793A651,0x3352BBE6,0x3E119D3F,0x3AD08088,0x2497D08D,0x2056CD3A,0x2D15EBE3,0x29D4F654,
  0xC5A92679,0xC1683BCE,0xCC2B1D17,0xC8EA00A0,0xD6AD50A5,0xD26C4D12,0xDF2F6BCB,0xDBEE767C,
  0xE3A1CBC1,0xE760D676,0xEA23F0AF,0xEEE2ED18,0xF0A5BD1D,0xF464A0AA,0xF9278673,0xFDE69BC4,
  0x89B8FD09,0x8D79E0BE,0x803AC667,0x84FBDBD0,0x9ABC8BD5,0x9E7D9662,0x933EB0BB,0x97FFAD0C,
  0xAFB010B1,0xAB710D06,0xA6322BDF,0xA2F33668,0xBCB4666D,0xB8757BDA,0xB5365D03,0xB1F740B4
};

const uint8_t CHECKSUM_TABLE[256] = {
  0x00,0x07,0x0E,0x09,0x1C,0x1B,0x12,0x15,0x38,0x3F,0x36,0x31,0x24,0x23,0x2A,0x2D,
  0x70,0x77,0x7E,0x79,0x6C,0x6B,0x62,0x65,0x48,0x4F,0x46,0x41,0x54,0x53,0x5A,0x5D,
  0xE0,0xE7,0xEE,0xE9,0xFC,0xFB,0xF2,0xF5,0xD8,0xDF,0xD6,0xD1,0xC4,0xC3,0xCA,0xCD,
  0x90,0x97,0x9E,0x99,0x8C,0x8B,0x82,0x85,0xA8,0xAF,0xA6,0xA1,0xB4,0xB3,0xBA,0xBD,
  0xC7,0xC0,0xC9,0xCE,0xDB,0xDC,0xD5,0xD2,0xFF,0xF8,0xF1,0xF6,0xE3,0xE4,0xED,0xEA,
  0xB7,0xB0,0xB9,0xBE,0xAB,0xAC,0xA5,0xA2,0x8F,0x88,0x81,0x86,0x93,0x94,0x9D,0x9A,
  0x27,0x20,0x29,0x2E,0x3B,0x3C,0x35,0x32,0x1F,0x18,0x11,0x16,0x03,0x04,0x0D,0x0A,
  0x57,0x50,0x59,0x5E,0x4B,0x4C,0x45,0x42,0x6F,0x68,0x61,0x66,0x73,0x74,0x7D,0x7A,
  0x89,0x8E,0x87,0x80,0x95,0x92,0x9B,0x9C,0xB1,0xB6,0xBF,0xB8,0xAD,0xAA,0xA3,0xA4,
  0xF9,0xFE,0xF7,0xF0,0xE5,0xE2,0xEB,0xEC,0xC1,0xC6,0xCF,0xC8,0xDD,0xDA,0xD3,0xD4,
  0x69,0x6E,0x67,0x60,0x75,0x72,0x7B,0x7C,0x51,0x56,0x5F,0x58,0x4D,0x4A,0x43,0x44,
  0x19,0x1E,0x17,0x10,0x05,0x02,0x0B,0x0C,0x21,0x26,0x2F,0x28,0x3D,0x3A,0x33,0x34,
  0x4E,0x49,0x40,0x47,0x52,0x55,0x5C,0x5B,0x76,0x71,0x78,0x7F,0x6A,0x6D,0x64,0x63,
  0x3E,0x39,0x30,0x37,0x22,0x25,0x2C,0x2B,0x06,0x01,0x08,0x0F,0x1A,0x1D,0x14,0x13,
  0xAE,0xA9,0xA0,0xA7,0xB2,0xB5,0xBC,0xBB,0x96,0x91,0x98,0x9F,0x8A,0x8D,0x84,0x83,
  0xDE,0xD9,0xD0,0xD7,0xC2,0xC5,0xCC,0xCB,0xE6,0xE1,0xE8,0xEF,0xFA,0xFD,0xF4,0xF3
};

static uint32_t calculate_crc32(const uint8_t* data, int len) {
  uint32_t crc = 0xFFFFFFFF;
  for (int i = 0; i < len; i++) {
    uint8_t b = data[i];
    uint8_t rev = 0;
    for (int j = 0; j < 8; j++) { rev = (rev << 1) | (b & 1); b >>= 1; }
    uint8_t top = (crc >> 24) & 0xFF;
    crc = ((crc << 8) & 0xFFFFFFFF) ^ CRC32_TABLE[rev ^ top];
  }
  uint32_t final = 0;
  for (int j = 0; j < 31; j++) {
    uint32_t b = crc & 1;
    crc >>= 1;
    final = (b | final) << 1;
    final &= 0xFFFFFFFF;
  }
  crc &= 1;
  return ~(crc | final) & 0xFFFFFFFF;
}

// ===== Framing RX (BB..EE with AA escape) =====
struct RxState {
  uint8_t buffer[4096];
  int index = 0;
  bool receiving = false;
  bool escapeNext = false;
};
static RxState rx;

// ===== Command queue + state machine =====
enum class CmdKind : uint8_t {
  RAW=0,
  PWR99=1,
  PWR129=2,
  REFRESH=3,
  RSTAT=4,
  PRD3=5,
  PWR3=6,
  PRD10=7,
  PWR10=8,
  PRD15=9,
  PWR15=10,
  PRD140=11,
  PWR140=12,
  PRD141=13,
  PWR141=14
};

enum class BootCmdKind : uint8_t {
  PRD3=0,
  PRD10=1,
  PRD15=2,
  PRD140=3,
  PRD141=4,
  RSTAT=5,
  REFRESH=6
};

struct Cmd {
  CmdKind kind;
  int16_t desired;         // 0/1 for PWR, -1 for REFRESH/RAW, scaled x10 for float setpoints
  uint8_t key;             // 99/129 for PWR, 0 otherwise
  char json[220];          // command JSON as ASCII
};

static Cmd queueBuf[CMD_QUEUE_CAPACITY];
static uint8_t qHead = 0, qTail = 0, qCount = 0;

static bool qPush(const Cmd& c) {
  if (qCount >= CMD_QUEUE_CAPACITY) return false;
  queueBuf[qTail] = c;
  qTail = (uint8_t)((qTail + 1) % CMD_QUEUE_CAPACITY);
  qCount++;
  return true;
}
static bool qPop(Cmd& out) {
  if (qCount == 0) return false;
  out = queueBuf[qHead];
  qHead = (uint8_t)((qHead + 1) % CMD_QUEUE_CAPACITY);
  qCount--;
  return true;
}

static bool queueJsonSingle(CmdKind kind, uint8_t key, int16_t desired, const char* json);
static bool boilerTempBoundsKnown();
static bool updateBoilerTempBoundsFromJson(const char* json);
static bool queueBoilerTempSetpoint(int value);
static bool requestBoilerTempBounds();
static void boilerTempTrySendPending();
static bool dhwTempBoundsKnown();
static bool updateDhwTempBoundsFromJson(const char* json);
static bool queueDhwTempSetpoint(int value);
static bool requestDhwTempBounds();
static void dhwTempTrySendPending();
static bool bufferMinTempBoundsKnown();
static bool updateBufferMinTempBoundsFromJson(const char* json);
static bool queueBufferMinTempSetpoint(int value);
static bool requestBufferMinTempBounds();
static void bufferMinTempTrySendPending();
static bool roomDayTempBoundsKnown();
static bool updateRoomDayTempBoundsFromJson(const char* json);
static bool queueRoomDayTempSetpoint(int16_t value10);
static bool requestRoomDayTempBounds();
static void roomDayTempTrySendPending();
static bool roomNightTempBoundsKnown();
static bool updateRoomNightTempBoundsFromJson(const char* json);
static bool queueRoomNightTempSetpoint(int16_t value10);
static bool requestRoomNightTempBounds();
static void roomNightTempTrySendPending();

struct InFlight {
  bool active = false;
  Cmd cmd{};
  uint8_t attempts = 0;        // number of sends already performed
  uint32_t lastSendMs = 0;
};
static InFlight inflight;

// ===== Boiler temperature setpoint (PVAL_3_0) =====
static int16_t boilerTempMin = -1;
static int16_t boilerTempMax = -1;
static int16_t boilerTempDef = -1;
static int16_t boilerTempCur = -1;
static int16_t boilerTempPending = -1;

// ===== DHW temperature setpoint (PVAL_10_0) =====
static int16_t dhwTempMin = -1;
static int16_t dhwTempMax = -1;
static int16_t dhwTempDef = -1;
static int16_t dhwTempCur = -1;
static int16_t dhwTempPending = -1;

// ===== Minimal buffer tank temperature (PVAL_15_0) =====
static int16_t bufferMinTempMin = -1;
static int16_t bufferMinTempMax = -1;
static int16_t bufferMinTempDef = -1;
static int16_t bufferMinTempCur = -1;
static int16_t bufferMinTempPending = -1;

// ===== Circuit 2 room temperatures (scaled by 10) =====
static int16_t roomDayTempMin10 = -1;
static int16_t roomDayTempMax10 = -1;
static int16_t roomDayTempDef10 = -1;
static int16_t roomDayTempCur10 = -1;
static int16_t roomDayTempPending10 = -1;

static int16_t roomNightTempMin10 = -1;
static int16_t roomNightTempMax10 = -1;
static int16_t roomNightTempDef10 = -1;
static int16_t roomNightTempCur10 = -1;
static int16_t roomNightTempPending10 = -1;

// ===== Boot query sequence =====
static const BootCmdKind BOOT_CMDS[] = {
  BootCmdKind::REFRESH,
  BootCmdKind::RSTAT,
  BootCmdKind::PRD3,
  BootCmdKind::PRD10,
  BootCmdKind::PRD15,
  BootCmdKind::PRD140,
  BootCmdKind::PRD141
};
static constexpr uint8_t BOOT_CMD_COUNT = (uint8_t)(sizeof(BOOT_CMDS) / sizeof(BOOT_CMDS[0]));
static uint8_t bootCmdIndex = 0;
static uint32_t bootLastCmdMs = 0;
static uint32_t bootStartMs = 0;
static bool bootSequenceDone = false;

// ===== Web dashboard state =====
static void webJsonAppendEscaped(char* out, size_t outSz, int* pos, const char* value) {
  if (!out || !pos || *pos < 0 || (size_t)*pos >= outSz) return;
  if (!value) value = "";
  for (const char* p = value; *p && (size_t)(*pos + 2) < outSz; p++) {
    const char c = *p;
    if (c == '"' || c == '\\') {
      out[(*pos)++] = '\\';
      out[(*pos)++] = c;
    } else if ((uint8_t)c < 0x20) {
      out[(*pos)++] = ' ';
    } else {
      out[(*pos)++] = c;
    }
  }
  out[*pos] = 0;
}

static void webJsonPair(char* out, size_t outSz, int* pos, const char* key, const char* value) {
  if (!out || !pos || !key || *pos < 0 || (size_t)*pos >= outSz) return;
  if (*pos > 1) {
    *pos += snprintf(out + *pos, outSz - *pos, ",");
  }
  *pos += snprintf(out + *pos, outSz - *pos, "\"%s\":\"", key);
  webJsonAppendEscaped(out, outSz, pos, value);
  if ((size_t)(*pos + 2) < outSz) {
    out[(*pos)++] = '"';
    out[*pos] = 0;
  }
}

static const char* webValueOrDash(const char* value) {
  return (value && *value) ? value : "";
}

static void webJsonPairState(char* out, size_t outSz, int* pos, const char* outKey, const char* stateKey) {
  webJsonPair(out, outSz, pos, outKey, webValueOrDash(webStateGet(stateKey)));
}

static void webJsonPairInt(char* out, size_t outSz, int* pos, const char* key, int value) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", value);
  webJsonPair(out, outSz, pos, key, buf);
}

static void webJsonPairScaled10(char* out, size_t outSz, int* pos, const char* key, int16_t value10, const char* fallback) {
  if (value10 < 0) {
    webJsonPair(out, outSz, pos, key, fallback);
    return;
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%.1f", value10 / 10.0f);
  webJsonPair(out, outSz, pos, key, buf);
}

static void webBuildStateJson(char* out, size_t outSz) {
  if (!out || outSz == 0) return;
  int pos = 0;
  out[pos++] = '{';
  out[pos] = 0;

  webJsonPairState(out, outSz, &pos, "flue", "B_Tdpl1");
  webJsonPairState(out, outSz, &pos, "oxygen", "B_Oxy1");
  webJsonPairState(out, outSz, &pos, "outdoor", "B_Tva1");
  webJsonPairState(out, outSz, &pos, "boiler", "B_Tk1");
  webJsonPairState(out, outSz, &pos, "fan", "B_fan");
  webJsonPairState(out, outSz, &pos, "primary_air", "B_priS");
  webJsonPairState(out, outSz, &pos, "secondary_air", "B_secS");
  webJsonPairState(out, outSz, &pos, "firebox", "B_Tlo1");
  webJsonPairState(out, outSz, &pos, "mixer", "B_Tpov1");
  webJsonPairState(out, outSz, &pos, "buffer_up", "B_Tak1_1");
  webJsonPairState(out, outSz, &pos, "buffer_down", "B_Tak2_1");
  webJsonPairState(out, outSz, &pos, "dhw", "B_Tptv1");

  webJsonPairState(out, outSz, &pos, "boiler_set", "PVAL_3_0");
  webJsonPairState(out, outSz, &pos, "buffer_set", "PVAL_15_0");
  webJsonPairState(out, outSz, &pos, "day_set", "PVAL_140_0");
  webJsonPairState(out, outSz, &pos, "night_set", "PVAL_141_0");
  webJsonPairState(out, outSz, &pos, "dhw_set", "PVAL_10_0");

  webJsonPairInt(out, outSz, &pos, "boiler_min", boilerTempMin >= 0 ? boilerTempMin : 75);
  webJsonPairInt(out, outSz, &pos, "boiler_max", boilerTempMax >= 0 ? boilerTempMax : 90);
  webJsonPairInt(out, outSz, &pos, "buffer_min", bufferMinTempMin >= 0 ? bufferMinTempMin : 5);
  webJsonPairInt(out, outSz, &pos, "buffer_max", bufferMinTempMax >= 0 ? bufferMinTempMax : 64);
  webJsonPairScaled10(out, outSz, &pos, "day_min", roomDayTempMin10, "5.0");
  webJsonPairScaled10(out, outSz, &pos, "day_max", roomDayTempMax10, "30.0");
  webJsonPairScaled10(out, outSz, &pos, "night_min", roomNightTempMin10, "5.0");
  webJsonPairScaled10(out, outSz, &pos, "night_max", roomNightTempMax10, "30.0");
  webJsonPairInt(out, outSz, &pos, "dhw_min", dhwTempMin >= 0 ? dhwTempMin : 40);
  webJsonPairInt(out, outSz, &pos, "dhw_max", dhwTempMax >= 0 ? dhwTempMax : 80);

  char pwr99Buf[8] = "";
  if (pwr99_state >= 0) {
    snprintf(pwr99Buf, sizeof(pwr99Buf), "%d", pwr99_state);
  } else {
    const char* k1 = webStateGet("K1B_onOff");
    if (k1 && *k1) strncpy(pwr99Buf, k1, sizeof(pwr99Buf) - 1);
    else {
      const char* pval = webStateGet("PVAL_99_0");
      if (pval && *pval) strncpy(pwr99Buf, pval, sizeof(pwr99Buf) - 1);
    }
    pwr99Buf[sizeof(pwr99Buf) - 1] = 0;
  }
  webJsonPair(out, outSz, &pos, "pwr99", pwr99Buf);

  char pwr129Buf[8] = "";
  if (pwr129_state >= 0) {
    snprintf(pwr129Buf, sizeof(pwr129Buf), "%d", pwr129_state);
  } else {
    const char* k2 = webStateGet("K2B_onOff");
    if (k2 && *k2) strncpy(pwr129Buf, k2, sizeof(pwr129Buf) - 1);
    else {
      const char* pval = webStateGet("PVAL_129_0");
      if (pval && *pval) strncpy(pwr129Buf, pval, sizeof(pwr129Buf) - 1);
    }
    pwr129Buf[sizeof(pwr129Buf) - 1] = 0;
  }
  webJsonPair(out, outSz, &pos, "pwr129", pwr129Buf);

  String ip = WiFi.localIP().toString();
  String ssid = WiFi.SSID();
  char rssiBuf[16];
  snprintf(rssiBuf, sizeof(rssiBuf), "%d", WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  String uptime = formatUptimeText();

  webJsonPair(out, outSz, &pos, "ip", WiFi.status() == WL_CONNECTED ? ip.c_str() : "");
  webJsonPair(out, outSz, &pos, "ssid", WiFi.status() == WL_CONNECTED ? ssid.c_str() : "");
  webJsonPair(out, outSz, &pos, "rssi", WiFi.status() == WL_CONNECTED ? rssiBuf : "");
  webJsonPair(out, outSz, &pos, "uptime", uptime.c_str());
  webJsonPair(out, outSz, &pos, "mqtt", mqtt.connected() ? "online" : "offline");
  webJsonPairInt(out, outSz, &pos, "mqtt_state", mqtt.connected() ? 0 : mqtt.state());
  webJsonPair(out, outSz, &pos, "mqtt_detail", mqttStatusDetail);
  webJsonPairInt(out, outSz, &pos, "mqtt_retry_s", (int)((mqttReconnectIntervalMs + 999) / 1000));
  webJsonPairInt(out, outSz, &pos, "mqtt_fails", (int)mqttConnectFailCount);
  webJsonPair(out, outSz, &pos, "discovery", mqttDiscoveryPending ? "pending" : (haDiscoveryPublished ? "published" : "waiting"));
  webJsonPair(out, outSz, &pos, "fw", FW_VERSION);
  webJsonPair(out, outSz, &pos, "queue", (inflight.active || qCount > 0) ? "busy" : "idle");

  if ((size_t)(pos + 2) < outSz) {
    out[pos++] = '}';
    out[pos] = 0;
  } else {
    out[outSz - 2] = '}';
    out[outSz - 1] = 0;
  }
}

static void webHandleApiState() {
  static char json[1500];
  webBuildStateJson(json, sizeof(json));
  webServer.send(200, "application/json", json);
}

static const char* webWifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS: return "idle";
    case WL_NO_SSID_AVAIL: return "ssid not found";
    case WL_SCAN_COMPLETED: return "scan completed";
    case WL_CONNECTED: return "connected";
    case WL_CONNECT_FAILED: return "connect failed";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED: return "disconnected";
    default: return "unknown";
  }
}

static const char* webMqttStateName(int state) {
  switch (state) {
    case MQTT_CONNECTION_TIMEOUT: return "connection timeout";
    case MQTT_CONNECTION_LOST: return "connection lost";
    case MQTT_CONNECT_FAILED: return "connect failed";
    case MQTT_DISCONNECTED: return "disconnected";
    case MQTT_CONNECTED: return "connected";
    case MQTT_CONNECT_BAD_PROTOCOL: return "bad protocol";
    case MQTT_CONNECT_BAD_CLIENT_ID: return "bad client id";
    case MQTT_CONNECT_UNAVAILABLE: return "server unavailable";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "bad credentials";
    case MQTT_CONNECT_UNAUTHORIZED: return "unauthorized";
    default: return "unknown";
  }
}

static void webSendSettingsTestJson(bool ok, const char* step, const char* message,
                                    const char* ip = "", int rssi = 0, int mqttState = 0) {
  String json;
  json.reserve(220);
  json += F("{\"ok\":");
  json += ok ? F("true") : F("false");
  json += F(",\"step\":\"");
  json += jsonEscape(step ? String(step) : String(""));
  json += F("\",\"message\":\"");
  json += jsonEscape(message ? String(message) : String(""));
  json += F("\",\"ip\":\"");
  json += jsonEscape(ip ? String(ip) : String(""));
  json += F("\",\"rssi\":");
  json += String(rssi);
  json += F(",\"mqtt_state\":");
  json += String(mqttState);
  json += F("}");
  webServer.send(ok ? 200 : 400, "application/json", json);
}

static void webHandleApiWifiScan() {
  if (!setupApMode) {
    webSendSettingsTestJson(false, "mode", "WiFi scan is available only in setup AP mode.");
    return;
  }

  WiFi.mode(WIFI_AP_STA);
  esp_task_wdt_reset();
  const int found = WiFi.scanNetworks(false, true);
  esp_task_wdt_reset();

  if (found < 0) {
    webServer.send(500, "application/json", "{\"ok\":false,\"message\":\"WiFi scan failed\",\"networks\":[]}");
    return;
  }

  String json;
  json.reserve(1800);
  json += F("{\"ok\":true,\"count\":");
  json += String(found);
  json += F(",\"networks\":[");
  uint8_t emitted = 0;
  for (int i = 0; i < found && emitted < 18; i++) {
    const String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    if (emitted > 0) json += ',';
    json += F("{\"ssid\":\"");
    json += jsonEscape(ssid);
    json += F("\",\"rssi\":");
    json += String(WiFi.RSSI(i));
    json += F(",\"secure\":");
    json += (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? F("false") : F("true");
    json += F("}");
    emitted++;
  }
  json += F("]}");
  WiFi.scanDelete();
  webServer.send(200, "application/json", json);
}

static void webHandleApiSettingsTest() {
  if (!setupApMode) {
    webSendSettingsTestJson(false, "mode", "Connection test is available only in setup AP mode.");
    return;
  }

  AppConfig cfg{};
  if (!webReadConfigFromRequest(cfg, false)) {
    webSendSettingsTestJson(false, "input", "WiFi SSID, MQTT host and MQTT port are required.");
    return;
  }

  WiFi.mode(WIFI_AP_STA);
  WiFi.disconnect(false, true);
  delay(100);
  esp_task_wdt_reset();
  WiFi.begin(cfg.wifiSsid, cfg.wifiPass);

  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < SETUP_WIFI_TEST_TIMEOUT_MS) {
    esp_task_wdt_reset();
    delay(250);
  }

  const wl_status_t wifiStatus = WiFi.status();
  if (wifiStatus != WL_CONNECTED) {
    String msg = F("WiFi failed: ");
    msg += webWifiStatusName(wifiStatus);
    webSendSettingsTestJson(false, "wifi", msg.c_str());
    return;
  }

  const String ip = WiFi.localIP().toString();
  const int rssi = WiFi.RSSI();

  WiFiClient probe;
  const bool tcpOk = probe.connect(cfg.mqttHost, cfg.mqttPort, (int)SETUP_MQTT_TEST_TIMEOUT_MS);
  probe.stop();
  esp_task_wdt_reset();
  if (!tcpOk) {
    webSendSettingsTestJson(false, "mqtt_tcp", "MQTT host/port is not reachable.", ip.c_str(), rssi);
    return;
  }

  WiFiClient testWifiClient;
  PubSubClient testMqtt(testWifiClient);
  testMqtt.setServer(cfg.mqttHost, cfg.mqttPort);
  testMqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  testMqtt.setSocketTimeout(3);

  char testClientId[40];
  snprintf(testClientId, sizeof(testClientId), "%s_test", deviceId);
  const bool mqttOk = (cfg.mqttUser[0] || cfg.mqttPass[0])
    ? testMqtt.connect(testClientId, cfg.mqttUser, cfg.mqttPass)
    : testMqtt.connect(testClientId);
  const int mqttState = testMqtt.state();
  if (mqttOk) testMqtt.disconnect();
  testWifiClient.stop();
  esp_task_wdt_reset();

  if (!mqttOk) {
    String msg = F("MQTT login failed: ");
    msg += webMqttStateName(mqttState);
    webSendSettingsTestJson(false, "mqtt_login", msg.c_str(), ip.c_str(), rssi, mqttState);
    return;
  }

  webSendSettingsTestJson(true, "ok", "WiFi and MQTT login OK.", ip.c_str(), rssi, mqttState);
}

static void webSendSettingsPage(const char* message) {
  const bool setup = setupApMode;
  String page;
  page.reserve(setup ? 9000 : 5600);
  page += F("<!doctype html><html><head><meta charset='utf-8'>");
  page += F("<meta name='viewport' content='width=device-width,initial-scale=1'>");
  page += F("<title>Centrometal WiFiBox Settings</title><style>");
  page += F(":root{color-scheme:dark;--bg:#0b1016;--bar:#0f141b;--panel:#141b23;--line:#2d3947;--text:#f4f7fb;--muted:#9fb0c2;--blue:#1ea7d8}");
  page += F("*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font-family:Arial,sans-serif}");
  page += F(".topbar{position:sticky;top:0;z-index:2;display:flex;align-items:center;justify-content:space-between;gap:12px;padding:14px 18px;background:var(--bar);border-bottom:1px solid var(--line)}.brand h1{margin:0;font-size:21px;line-height:1.1}.brand .sub{margin-top:4px;color:var(--muted);font-size:13px}.top-actions{display:flex;flex-wrap:wrap;gap:10px}");
  page += F("main{max-width:900px;margin:0 auto;padding:24px}h1{margin:0 0 6px;font-size:30px}.sub{color:var(--muted);margin-bottom:20px}.page-head{margin-bottom:2px}");
  page += F(".panel{background:var(--panel);border:1px solid var(--line);border-radius:10px;padding:18px;margin-bottom:14px}");
  page += F(".grid{display:grid;grid-template-columns:170px 1fr;gap:12px;align-items:center}.row{display:contents}");
  page += F("label{color:#c7d5e5}input,select{width:100%;padding:10px 12px;border:1px solid #3a4b5e;border-radius:7px;background:#0d131a;color:var(--text);font-size:16px}");
  page += F(".input-action{display:grid;grid-template-columns:minmax(0,1fr) auto;gap:8px}.scan-select{grid-column:2;display:grid;gap:7px;margin-top:-4px}.scan-meta{color:var(--muted);font-size:13px}.test-msg{border-left:4px solid var(--line);padding:10px 12px;background:#101923;margin-top:14px}.test-msg.ok{border-color:#18bd6f}.test-msg.bad{border-color:#dd5d5d}.test-msg[hidden]{display:none}");
  page += F(".hint{grid-column:2;color:var(--muted);font-size:13px;margin-top:-8px}.actions{display:grid;grid-template-columns:1fr auto 1fr;align-items:center;gap:12px;margin-top:24px;margin-bottom:34px}.actions .primary{justify-self:start;min-width:190px}.nav-actions{grid-column:2;display:flex;gap:10px;justify-content:center}.reset-panel{margin-top:34px}");
  page += F("button,a{background:#1d2a36;color:var(--text);border:1px solid #35485c;border-radius:7px;padding:10px 14px;text-decoration:none;font-size:15px;cursor:pointer;text-align:center}.top-actions .navlink{min-height:42px;border:1px solid #354657;border-radius:7px;background:#202a35;color:var(--text);padding:9px 14px;font-size:15px;text-decoration:none;cursor:pointer;transition:background .15s,border-color .15s,box-shadow .15s,transform .08s}");
  page += F("button:hover,a:hover,.top-actions .navlink:hover{background:#2b3846;border-color:#597189;box-shadow:0 0 0 2px rgba(32,169,216,.18)}button:active,a:active,.top-actions .navlink:active{transform:translateY(1px);background:#0f7898;border-color:#78d9ff;box-shadow:inset 0 2px 8px rgba(0,0,0,.35)}");
  page += F("button.primary{background:var(--blue);border-color:var(--blue);color:#001018}.danger{background:#3a1720;border-color:#693040}.msg{border-left:4px solid var(--blue);padding:10px 12px;background:#101923;margin-bottom:14px}");
  page += F("@media(max-width:640px){.topbar{align-items:flex-start;flex-direction:column}.top-actions{width:100%;display:grid;grid-template-columns:1fr 1fr}main{padding:16px}.grid{grid-template-columns:1fr}.hint,.scan-select{grid-column:1}.row{display:block;margin-bottom:12px}label{display:block;margin-bottom:6px}.input-action{grid-template-columns:1fr}.actions{grid-template-columns:1fr;margin-bottom:24px}.actions .primary,.nav-actions{grid-column:1;justify-self:stretch}.nav-actions{display:grid;grid-template-columns:1fr 1fr}.actions button,.actions a,.input-action button,.top-actions a{width:100%}.reset-panel{margin-top:24px}}@media(max-width:420px){.nav-actions,.top-actions{grid-template-columns:1fr}}");
  page += F("</style></head><body>");
  if (!setup) {
    page += F("<header class='topbar'><div class='brand'><h1>Centrometal Biotec-L</h1><div class='sub'>network settings</div></div><nav class='top-actions'><a class='navlink' href='/'>Dashboard</a><a class='navlink' href='/log'>Serial log</a></nav></header>");
  }
  page += F("<main>");
  if (setup) {
    page += F("<h1>WiFiBox Setup</h1><div class='sub'>Connect the ESP to your WiFi and MQTT broker.</div>");
  } else {
    page += F("<section class='page-head'><h1>Network Settings</h1><div class='sub'>Current WiFi/MQTT configuration. Password fields are blank by design.</div></section>");
  }
  if (message && *message) {
    page += F("<div class='msg'>");
    page += htmlEscape(message);
    page += F("</div>");
  }
  if (setup) {
    page += F("<div class='panel'><b>Setup AP:</b> ");
    page += htmlEscape(SETUP_AP_SSID);
    page += F("<br><b>Address:</b> 192.168.4.1</div>");
  }
  page += F("<form id='settingsForm' method='post' action='/settings/save'><div class='panel'><h2>WiFi</h2><div class='grid'>");
  page += F("<div class='row'><label for='wifi_ssid'>WiFi SSID</label>");
  if (setup) page += F("<div class='input-action'>");
  page += F("<input id='wifi_ssid' name='wifi_ssid' required maxlength='63' value='");
  page += htmlEscape(appConfig.wifiSsid);
  page += F("'>");
  if (setup) page += F("<button id='scanWifiBtn' type='button'>Scan WiFi</button></div>");
  page += F("</div>");
  if (setup) page += F("<div class='scan-select'><select id='wifi_networks'><option value=''>Select scanned WiFi network...</option></select><div class='scan-meta' id='scan_status'>Press Scan WiFi to refresh the list.</div></div>");
  page += F("<div class='row'><label for='wifi_pass'>WiFi password</label><input id='wifi_pass' name='wifi_pass' type='password' maxlength='63' autocomplete='new-password'></div>");
  page += setup ? F("<div class='hint'>Enter the WiFi password.</div>") : F("<div class='hint'>Leave blank to keep current password.</div>");
  page += F("</div></div><div class='panel'><h2>MQTT</h2><div class='grid'>");
  page += F("<div class='row'><label for='mqtt_host'>MQTT host</label><input id='mqtt_host' name='mqtt_host' required maxlength='63' value='");
  page += htmlEscape(appConfig.mqttHost);
  page += F("'></div>");
  page += F("<div class='row'><label for='mqtt_port'>MQTT port</label><input id='mqtt_port' name='mqtt_port' type='number' min='1' max='65535' required value='");
  page += String(appConfig.mqttPort ? appConfig.mqttPort : DEFAULT_MQTT_PORT);
  page += F("'></div>");
  page += F("<div class='row'><label for='mqtt_user'>MQTT user</label><input id='mqtt_user' name='mqtt_user' maxlength='47' value='");
  page += htmlEscape(appConfig.mqttUser);
  page += F("'></div>");
  page += F("<div class='row'><label for='mqtt_pass'>MQTT password</label><input id='mqtt_pass' name='mqtt_pass' type='password' maxlength='63' autocomplete='new-password'></div>");
  page += setup ? F("<div class='hint'>Enter the MQTT password if your broker requires one.</div>") : F("<div class='hint'>Leave blank to keep current password.</div>");
  page += F("</div>");
  if (setup) page += F("<div id='testResult' class='test-msg' hidden></div>");
  page += F("</div><div class='actions'><button class='primary' type='submit'>Save and reboot</button>");
  if (setup) page += F("<div class='nav-actions'><button id='testSettingsBtn' type='button'>Test WiFi/MQTT</button></div>");
  page += F("</div></form>");
  if (!setup) {
    page += F("<form method='post' action='/settings/reset' onsubmit=\"return confirm('Clear saved WiFi/MQTT settings and reboot into setup AP?')\"><div class='panel reset-panel'><h2>Reset</h2><p class='sub'>Clear saved network settings and reboot into setup AP mode.</p><button class='danger' type='submit'>Reset network settings</button></div></form>");
  }
  if (setup) {
    page += F(R"JS(<script>
const form=document.getElementById('settingsForm');
const scanBtn=document.getElementById('scanWifiBtn');
const testBtn=document.getElementById('testSettingsBtn');
const scanSelect=document.getElementById('wifi_networks');
const scanStatus=document.getElementById('scan_status');
const testResult=document.getElementById('testResult');
const ssidInput=document.getElementById('wifi_ssid');
function showTest(ok,msg){
  testResult.hidden=false;
  testResult.className='test-msg '+(ok?'ok':'bad');
  testResult.textContent=msg;
}
function renderNetworks(items){
  scanSelect.innerHTML='<option value="">Select scanned WiFi network...</option>';
  if(!items||!items.length){
    scanStatus.textContent='No WiFi networks found.';
    return;
  }
  items.forEach(n=>{
    const opt=document.createElement('option');
    opt.value=n.ssid;
    opt.textContent=n.ssid+' ('+n.rssi+' dBm, '+(n.secure?'locked':'open')+')';
    scanSelect.appendChild(opt);
  });
  scanStatus.textContent=items.length+' networks found. Choose one from the dropdown.';
}
scanBtn.onclick=async()=>{
  scanBtn.disabled=true;
  scanStatus.textContent='Scanning...';
  try{
    const r=await fetch('/api/wifi_scan',{cache:'no-store'});
    const j=await r.json();
    if(!j.ok) throw new Error(j.message||'Scan failed');
    renderNetworks(j.networks);
  }catch(e){
    scanStatus.textContent='Scan failed: '+e.message;
  }finally{
    scanBtn.disabled=false;
  }
};
scanSelect.onchange=()=>{
  if(!scanSelect.value)return;
  ssidInput.value=scanSelect.value;
  showTest(true,'SSID selected: '+scanSelect.value);
};
testBtn.onclick=async()=>{
  testBtn.disabled=true;
  showTest(false,'Testing WiFi and MQTT...');
  try{
    const r=await fetch('/api/settings/test',{method:'POST',body:new FormData(form)});
    const j=await r.json();
    showTest(!!j.ok,j.message+(j.ip?' IP '+j.ip+', RSSI '+j.rssi+' dBm':''));
  }catch(e){
    showTest(false,'Test failed: '+e.message);
  }finally{
    testBtn.disabled=false;
  }
};
</script>)JS");
  }
  page += F("</main></body></html>");
  webServer.send(200, "text/html", page);
}

static bool webReadConfigFromRequest(AppConfig& cfg, bool keepExistingPasswords) {
  memset(&cfg, 0, sizeof(cfg));
  strCopy(cfg.wifiSsid, sizeof(cfg.wifiSsid), webServer.arg("wifi_ssid").c_str());
  strCopy(cfg.mqttHost, sizeof(cfg.mqttHost), webServer.arg("mqtt_host").c_str());
  cfg.mqttPort = (uint16_t)webServer.arg("mqtt_port").toInt();
  strCopy(cfg.mqttUser, sizeof(cfg.mqttUser), webServer.arg("mqtt_user").c_str());

  const String wifiPass = webServer.arg("wifi_pass");
  const String mqttPass = webServer.arg("mqtt_pass");
  if (keepExistingPasswords && wifiPass.length() == 0) strCopy(cfg.wifiPass, sizeof(cfg.wifiPass), appConfig.wifiPass);
  else strCopy(cfg.wifiPass, sizeof(cfg.wifiPass), wifiPass.c_str());
  if (keepExistingPasswords && mqttPass.length() == 0) strCopy(cfg.mqttPass, sizeof(cfg.mqttPass), appConfig.mqttPass);
  else strCopy(cfg.mqttPass, sizeof(cfg.mqttPass), mqttPass.c_str());

  return cfg.wifiSsid[0] != 0 && cfg.mqttHost[0] != 0 && cfg.mqttPort > 0;
}

static void scheduleRebootAfterSettingsSave() {
  settingsSavePendingReboot = true;
  settingsSaveMs = millis();
}

static void webHandleSettingsRoot() {
  webSendSettingsPage(nullptr);
}

static void webHandleSettingsSave() {
  AppConfig cfg{};
  if (!webReadConfigFromRequest(cfg, configValid)) {
    webSendSettingsPage("WiFi SSID, MQTT host and MQTT port are required.");
    return;
  }
  appConfigSave(cfg);
  webSendSettingsPage("Settings saved. ESP will reboot in a moment.");
  scheduleRebootAfterSettingsSave();
}

static void webHandleSettingsReset() {
  appConfigClear();
  webSendSettingsPage("Settings cleared. ESP will reboot into setup AP mode.");
  scheduleRebootAfterSettingsSave();
}

static void webHandleStatusRoot() {
  if (setupApMode) {
    webSendSettingsPage(nullptr);
    return;
  }
  static const char kPage[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Centrometal Biotec-L</title>
  <style>
    :root{color-scheme:dark;--bg:#0d1117;--panel:#151a21;--panel2:#10151c;--line:#2c3846;--line2:#22303d;--text:#f4f7fb;--muted:#a9b8c8;--accent:#20a9d8;--ok:#22b66d;--warn:#f0a433;--bad:#dd5d5d}
    *{box-sizing:border-box}
    body{margin:0;min-height:100vh;background:var(--bg);color:var(--text);font-family:Arial,Helvetica,sans-serif;letter-spacing:0}
    .topbar{position:sticky;top:0;z-index:2;display:flex;align-items:center;justify-content:space-between;gap:12px;padding:14px 18px;background:#0f141b;border-bottom:1px solid var(--line)}
    .brand h1{margin:0;font-size:21px;line-height:1.1}.brand .sub{margin-top:4px;color:var(--muted);font-size:13px}
    main{width:min(1180px,100%);margin:0 auto;padding:18px;display:grid;gap:16px}
    .panel{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:18px;box-shadow:0 10px 28px rgba(0,0,0,.16)}
    .panel-head{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:14px}
    h2{margin:0;font-size:22px;font-weight:700}.muted{color:var(--muted)}
    .summary{display:grid;grid-template-columns:1.2fr .8fr .8fr .8fr;gap:12px}
    .tile{background:var(--panel2);border:1px solid var(--line2);border-radius:8px;padding:14px;min-height:86px}
    .tile .label{color:var(--muted);font-size:13px}.tile .value{margin-top:10px;font-size:28px;font-weight:800;line-height:1.05;word-break:break-word}
    .tile .value.compact{font-size:24px;white-space:nowrap;word-break:normal}
    .layout{display:grid;grid-template-columns:1.25fr .75fr;gap:16px}
    .metrics{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px}
    .metric{background:var(--panel2);border:1px solid var(--line2);border-radius:8px;padding:14px;min-height:92px}
    .metric .label{color:var(--muted);font-size:14px}.metric .value{margin-top:10px;font-size:30px;font-weight:800;line-height:1}.unit{color:var(--text);font-size:.72em;margin-left:3px}
    .rows{display:grid;gap:2px}.row{display:grid;grid-template-columns:minmax(110px,1fr) auto;align-items:center;gap:14px;min-height:43px;border-top:1px solid rgba(255,255,255,.06)}
    .row:first-child{border-top:0}.row .label{color:var(--muted)}.row .value{font-weight:700;text-align:right;font-size:17px;word-break:break-word}
    .badge{display:inline-flex;align-items:center;gap:7px;min-height:30px;border-radius:99px;border:1px solid var(--line);background:#1d2630;color:var(--text);padding:5px 11px;font-weight:700;text-transform:lowercase}
    .badge:before{content:"";width:8px;height:8px;border-radius:50%;background:var(--muted)}.badge.ok:before{background:var(--ok)}.badge.warn:before{background:var(--warn)}.badge.bad:before{background:var(--bad)}
    .actions{display:flex;flex-wrap:wrap;gap:10px}.actions button,.navlink{min-height:42px;border:1px solid #354657;border-radius:7px;background:#202a35;color:var(--text);padding:9px 14px;font-size:15px;text-decoration:none;cursor:pointer;transition:background .15s,border-color .15s,box-shadow .15s,transform .08s}
    .actions button:hover,.navlink:hover{background:#2b3846;border-color:#597189;box-shadow:0 0 0 2px rgba(32,169,216,.18)}
    .actions button:active,.navlink:active{transform:translateY(1px);background:#0f7898;border-color:#78d9ff;box-shadow:inset 0 2px 8px rgba(0,0,0,.35)}
    .actions button.ok{background:#0f6743;border-color:var(--ok)}.actions button.bad{background:#713030;border-color:var(--bad)}
    .switch-row{display:grid;grid-template-columns:minmax(190px,1fr) auto auto;align-items:center;gap:14px;width:100%;border-top:1px solid rgba(255,255,255,.06);padding:10px 0}
    .switch-row:first-child{border-top:0}.switch-title{font-weight:700}.switch-sub{color:var(--muted);font-size:13px;margin-top:2px}.switch-state{min-width:42px;text-align:right;font-weight:800}
    .switch{position:relative;width:58px;height:32px;border:0;border-radius:99px;background:#424b55;padding:0;cursor:pointer;transition:background .15s,box-shadow .15s}
    .switch:before{content:"";position:absolute;left:4px;top:4px;width:24px;height:24px;border-radius:50%;background:#b9c2cc;transition:transform .15s,background .15s}
    .switch.on{background:#11855a}.switch.on:before{transform:translateX(26px);background:#fff}.switch:hover{box-shadow:0 0 0 3px rgba(32,169,216,.18)}.switch:active:before{width:27px}
    @media(max-width:900px){.summary{grid-template-columns:repeat(2,minmax(0,1fr))}.layout{grid-template-columns:1fr}.metrics{grid-template-columns:repeat(2,minmax(0,1fr))}}
    @media(max-width:560px){.topbar{align-items:flex-start;flex-direction:column}.summary,.metrics{grid-template-columns:1fr}.tile .value,.tile .value.compact,.metric .value{font-size:25px}.row{grid-template-columns:1fr}.row .value{text-align:left}.actions button,.navlink{width:100%;text-align:center}.switch-row{grid-template-columns:1fr auto auto}}
  </style>
</head>
<body>
  <header class="topbar">
    <div class="brand"><h1>Centrometal Biotec-L</h1><div class="sub" id="state">loading</div></div>
    <nav class="actions"><a class="navlink" href="/settings">Settings</a><a class="navlink" href="/log">Serial log</a></nav>
  </header>
  <main>
    <section class="panel">
      <div class="panel-head"><h2>System</h2><span class="badge" id="mqttBadge" data-k="mqtt">--</span></div>
      <div class="summary">
        <div class="tile"><div class="label">Firmware</div><div class="value" data-k="fw">--</div></div>
        <div class="tile"><div class="label">IP Address</div><div class="value compact" data-k="ip">--</div></div>
        <div class="tile"><div class="label">Uptime</div><div class="value" data-k="uptime">--</div></div>
        <div class="tile"><div class="label">WiFi RSSI</div><div class="value"><span data-k="rssi">--</span><span class="unit">dBm</span></div></div>
      </div>
    </section>
    <div class="layout">
      <section class="panel">
        <div class="panel-head"><h2>Temperatures</h2><span class="muted">live values</span></div>
        <div class="metrics">
          <div class="metric"><div class="label">Boiler</div><div class="value"><span data-k="boiler">--</span><span class="unit">&deg;C</span></div></div>
          <div class="metric"><div class="label">Flue Gas</div><div class="value"><span data-k="flue">--</span><span class="unit">&deg;C</span></div></div>
          <div class="metric"><div class="label">Buffer Up</div><div class="value"><span data-k="buffer_up">--</span><span class="unit">&deg;C</span></div></div>
          <div class="metric"><div class="label">Buffer Down</div><div class="value"><span data-k="buffer_down">--</span><span class="unit">&deg;C</span></div></div>
          <div class="metric"><div class="label">DHW</div><div class="value"><span data-k="dhw">--</span><span class="unit">&deg;C</span></div></div>
          <div class="metric"><div class="label">Outdoor</div><div class="value"><span data-k="outdoor">--</span><span class="unit">&deg;C</span></div></div>
        </div>
      </section>
      <section class="panel">
        <div class="panel-head"><h2>MQTT</h2><span class="badge" id="discBadge" data-k="discovery">--</span></div>
        <div class="rows">
          <div class="row"><span class="label">Status</span><span class="value" data-k="mqtt">--</span></div>
          <div class="row"><span class="label">Detail</span><span class="value" data-k="mqtt_detail">--</span></div>
          <div class="row"><span class="label">State</span><span class="value" data-k="mqtt_state">--</span></div>
          <div class="row"><span class="label">Retry</span><span class="value"><span data-k="mqtt_retry_s">--</span> s</span></div>
          <div class="row"><span class="label">Failures</span><span class="value" data-k="mqtt_fails">--</span></div>
          <div class="row"><span class="label">Queue</span><span class="value" data-k="queue">--</span></div>
        </div>
      </section>
    </div>
    <section class="panel">
      <div class="panel-head"><h2>Manual Commands</h2><span class="muted">on demand</span></div>
      <div class="rows">
        <div class="switch-row">
          <div><div class="switch-title">1st heating circuit</div><div class="switch-sub">PWR 99</div></div>
          <div class="switch-state" data-k="pwr99_text">--</div>
          <button id="pwr99Switch" class="switch" type="button" aria-label="1st heating circuit"></button>
        </div>
        <div class="switch-row">
          <div><div class="switch-title">2nd heating circuit</div><div class="switch-sub">PWR 129</div></div>
          <div class="switch-state" data-k="pwr129_text">--</div>
          <button id="pwr129Switch" class="switch" type="button" aria-label="2nd heating circuit"></button>
        </div>
      </div>
      <div class="actions">
        <button type="button" id="refreshStatus">Refresh values</button>
        <button type="button" data-cmd="refresh">Boiler refresh</button>
        <button type="button" data-cmd="rstat">Read statistics</button>
        <button type="button" data-cmd="reset">Reboot ESP</button>
      </div>
    </section>
  </main>
  <script>
    const stateEl=document.getElementById("state");
    function setBadge(id,state){const el=document.getElementById(id);if(!el)return;el.classList.remove("ok","warn","bad");const v=(state||"").toLowerCase();if(v==="online"||v==="published")el.classList.add("ok");else if(v==="pending"||v==="busy")el.classList.add("warn");else el.classList.add("bad")}
    function circuitOn(v){return v==="1"||String(v).toUpperCase()==="ON"||String(v).toLowerCase()==="true"}
    function setSwitch(id,on){const el=document.getElementById(id);if(el)el.classList.toggle("on",!!on)}
    function put(s){document.querySelectorAll("[data-k]").forEach(el=>{const v=s[el.dataset.k];el.textContent=(v===undefined||v==="")?"--":v});const p99=circuitOn(s.pwr99),p129=circuitOn(s.pwr129);setSwitch("pwr99Switch",p99);setSwitch("pwr129Switch",p129);document.querySelector('[data-k="pwr99_text"]').textContent=s.pwr99===""?"--":(p99?"ON":"OFF");document.querySelector('[data-k="pwr129_text"]').textContent=s.pwr129===""?"--":(p129?"ON":"OFF");setBadge("mqttBadge",s.mqtt);setBadge("discBadge",s.discovery);stateEl.textContent="updated "+new Date().toLocaleTimeString()}
    async function load(){stateEl.textContent="loading";try{const r=await fetch("/api/state",{cache:"no-store"});if(!r.ok)throw new Error("status");put(await r.json())}catch(e){stateEl.textContent="offline"}}
    function flash(btn,ok,text){const old=btn.textContent;btn.classList.add(ok?"ok":"bad");btn.textContent=text;setTimeout(()=>{btn.classList.remove("ok","bad");btn.textContent=old},1000)}
    async function sendCmd(name,btn){try{btn.textContent="Sending";const r=await fetch("/api/cmd?p="+encodeURIComponent(name),{cache:"no-store"});const d=await r.json();flash(btn,!!d.ok,d.ok?"Queued":"Failed");load()}catch(e){flash(btn,false,"Failed")}}
    async function sendSwitch(name,current,btn){try{btn.disabled=true;const qs=new URLSearchParams({p:name,v:current?"0":"1"});const r=await fetch("/api/cmd?"+qs.toString(),{cache:"no-store"});const d=await r.json();btn.classList.toggle("on",d.ok?!current:current);setTimeout(load,500)}catch(e){setTimeout(load,500)}finally{btn.disabled=false}}
    document.getElementById("refreshStatus").onclick=load;
    document.getElementById("pwr99Switch").onclick=e=>sendSwitch("pwr99",e.currentTarget.classList.contains("on"),e.currentTarget);
    document.getElementById("pwr129Switch").onclick=e=>sendSwitch("pwr129",e.currentTarget.classList.contains("on"),e.currentTarget);
    document.querySelectorAll("[data-cmd]").forEach(btn=>btn.onclick=()=>sendCmd(btn.dataset.cmd,btn));
    load();
  </script>
</body>
</html>
)HTML";

  webServer.send_P(200, "text/html", kPage);
}

static void webHandleSimpleLogRoot() {
  static const char kPage[] PROGMEM = R"HTML(
<!doctype html>
<html>
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Centrometal ESP32 Log</title>
  <style>
    :root{color-scheme:dark;--bg:#0d0f12;--panel:#111820;--line:#2b3743;--text:#e9eef4;--muted:#8fa4b7;--accent:#19a7d8}
    *{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font-family:Consolas,Menlo,monospace}
    .bar{position:sticky;top:0;display:flex;align-items:center;gap:10px;flex-wrap:wrap;padding:10px 12px;background:var(--panel);border-bottom:1px solid var(--line)}
    .title{font-family:Arial,Helvetica,sans-serif;font-weight:700;margin-right:auto}
    button,a{border:1px solid #344556;border-radius:7px;background:#202a34;color:var(--text);padding:8px 11px;text-decoration:none;cursor:pointer;transition:background .15s,border-color .15s,box-shadow .15s,transform .08s}
    button:hover,a:hover{background:#2b3845;border-color:#526a7f;box-shadow:0 0 0 2px rgba(25,167,216,.18)}
    button:active{transform:translateY(1px);background:#0e7898;border-color:#6fd6ff}
    #status{color:var(--muted);font-family:Arial,Helvetica,sans-serif;font-size:12px}
    pre{margin:0;padding:12px;white-space:pre-wrap;word-break:break-word;line-height:1.38;font-size:13px}
  </style>
</head>
<body>
  <div class="bar">
    <div class="title">Centrometal ESP32 Log</div>
    <a href="/">Status</a>
    <button id="reload" type="button">Refresh</button>
    <button id="clear" type="button">Clear</button>
    <span id="status">loading</span>
  </div>
  <pre id="log"></pre>
  <script>
    const log=document.getElementById("log"),statusEl=document.getElementById("status");
    async function load(){statusEl.textContent="loading";try{const r=await fetch("/api/log",{cache:"no-store"});if(!r.ok)throw new Error("log");log.textContent=await r.text();statusEl.textContent="updated "+new Date().toLocaleTimeString()}catch(e){statusEl.textContent="offline"}}
    document.getElementById("reload").onclick=load;
    document.getElementById("clear").onclick=async()=>{await fetch("/clear",{cache:"no-store"});log.textContent="";statusEl.textContent="cleared"};
    load();
  </script>
</body>
</html>
)HTML";

  webServer.send_P(200, "text/html", kPage);
}

static void webHandleApiLog() {
  webServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  webServer.send(200, "text/plain", "");

  const uint16_t count = webLogCount;
  const uint16_t start = (webLogHead + WEBLOG_LINES - count) % WEBLOG_LINES;
  for (uint16_t i = 0; i < count; i++) {
    const uint16_t idx = (uint16_t)((start + i) % WEBLOG_LINES);
    webServer.sendContent(webLogBuf[idx]);
    webServer.sendContent("\n");
  }
  webServer.sendContent("");
}

// ===== TX buffers (static to keep stack small) =====
static uint8_t txHeader[5 + 220];
static uint8_t txRaw[640];
static uint8_t txFinal[1300];

// ===== JSON utilities =====
static bool extractJson(const uint8_t* payload, int payloadLen, char* out, size_t outSz) {
  int s = -1, e = -1;
  for (int i = 0; i < payloadLen; i++) {
    char c = (char)payload[i];
    if (c == '{' && s < 0) s = i;
    if (c == '}') e = i;
  }
  if (s < 0 || e <= s) return false;
  int n = e - s + 1;
  if (n <= 0) return false;
  if ((size_t)(n + 1) > outSz) n = (int)outSz - 1;
  for (int i = 0; i < n; i++) out[i] = (char)payload[s + i];
  out[n] = 0;
  return true;
}

static bool parseIntAfterKey(const char* json, const char* key, int* outVal) {
  const char* p = strstr(json, key);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  p++; // after ':'
  while (*p == ' ' || *p == '\t') p++;
  bool neg = false;
  if (*p == '-') { neg = true; p++; }
  if (*p < '0' || *p > '9') return false;
  int v = 0;
  while (*p >= '0' && *p <= '9') { v = (v * 10) + (*p - '0'); p++; }
  if (neg) v = -v;
  *outVal = v;
  return true;
}

static bool parseFloatAfterKey(const char* json, const char* key, float* outVal) {
  const char* p = strstr(json, key);
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  p++; // after ':'
  while (*p == ' ' || *p == '\t') p++;
  char* endp = nullptr;
  float v = strtof(p, &endp);
  if (endp == p) return false;
  *outVal = v;
  return true;
}

static int16_t floatToScaled10(float v) {
  if (v >= 0.0f) return (int16_t)(v * 10.0f + 0.5f);
  return (int16_t)(v * 10.0f - 0.5f);
}

static bool jsonShouldPrint(const char* json) {
  if (!FILTER_TILDE_JSON) return true;
  return (strchr(json, '~') == nullptr);
}

// ===== MQTT helpers =====
static inline bool mqttConnected() {
  return mqtt.connected();
}

static void ledSetColor(uint32_t color) {
  if (!LED_STATUS_ENABLED) return;
  if (color == ledLastColor) return;
  statusLed.setPixelColor(0, color);
  statusLed.show();
  ledLastColor = color;
}

static void ledSetOff() {
  ledSetColor(0);
}

static void ledUpdate() {
  if (!LED_STATUS_ENABLED) return;

  const uint32_t now = millis();
  const bool wifiUp = (WiFi.status() == WL_CONNECTED);
  const bool mqttUp = mqttConnected();
  // Priority: OTA -> WiFi -> MQTT -> OK
  uint32_t color = 0;
  bool blink = false;
  uint32_t blinkIntervalMs = 500;

  if (otaInProgress) {
    color = statusLed.Color(0, 0, 255); // blue blink = OTA
    blink = true;
  } else if (!wifiUp) {
    color = statusLed.Color(255, 0, 0); // red blink = WiFi down
    blink = true;
  } else if (!mqttUp) {
    color = statusLed.Color(255, 120, 0); // orange blink = MQTT down
    blink = true;
  } else {
    color = statusLed.Color(0, 255, 0); // green = OK
    blink = true;
    blinkIntervalMs = 1000;
  }

  if (blink) {
    if (now - ledLastToggleMs >= blinkIntervalMs) {
      ledLastToggleMs = now;
      ledBlinkOn = !ledBlinkOn;
    }
    if (ledBlinkOn) ledSetColor(color);
    else ledSetOff();
  } else {
    ledBlinkOn = false;
    ledSetColor(color);
  }
}

static void mqttPublish(const char* topic, const char* payload, bool retained) {
  if (!mqttConnected() || !topic || !payload) return;
  const bool ok = mqtt.publish(topic, payload, retained);
  if (!ok) {
    STATUSLN("MQTT publish FAILED");
    if (PRINT_STATUS) {
      Serial.print("  topic: "); Serial.println(topic);
    }
  }
}

static void mqttPublishInt(const char* topic, int v, bool retained) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", v);
  mqttPublish(topic, buf, retained);
}

static void makeSanitizedKey(const char* inKey, char* outKey, size_t outSz) {
  // Lowercase; replace non [a-z0-9] with '_'; collapse multiple '_' ; trim.
  if (!inKey || !outKey || outSz == 0) return;
  size_t o = 0;
  bool lastUnderscore = false;
  for (size_t i = 0; inKey[i] && o + 1 < outSz; i++) {
    char c = inKey[i];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (!ok) {
      if (!lastUnderscore && o + 1 < outSz) {
        outKey[o++] = '_';
        lastUnderscore = true;
      }
      continue;
    }
    outKey[o++] = c;
    lastUnderscore = false;
  }
  // trim trailing underscores
  while (o > 0 && outKey[o-1] == '_') o--;
  outKey[o] = 0;
  if (outKey[0] == 0) {
    strncpy(outKey, "key", outSz - 1);
    outKey[outSz - 1] = 0;
  }
}

static bool discoveredKeyExists(const char* sanitized) {
  for (uint16_t i = 0; i < discoveredCount; i++) {
    if (strncmp(discoveredKeys[i], sanitized, DISCOVER_KEY_MAX) == 0) return true;
  }
  return false;
}

static void rememberDiscoveredKey(const char* original, const char* sanitized) {
  if (discoveredCount >= DISCOVER_MAX_KEYS) return;
  strncpy(discoveredKeys[discoveredCount], sanitized, DISCOVER_KEY_MAX - 1);
  discoveredKeys[discoveredCount][DISCOVER_KEY_MAX - 1] = 0;
  if (original) {
    strncpy(discoveredOriginalKeys[discoveredCount], original, DISCOVER_ORIGINAL_KEY_MAX - 1);
    discoveredOriginalKeys[discoveredCount][DISCOVER_ORIGINAL_KEY_MAX - 1] = 0;
  }
  discoveredCount++;
}

static void publishDiscoverySensorForKey(const char* originalKey, const char* sanitizedKey) {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  // Topic: homeassistant/sensor/<deviceId>/<sanitizedKey>/config
  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/%s/config", HA_DISCOVERY_PREFIX, deviceId, sanitizedKey);

  // State topic: <base>/rx/<sanitizedKey>
  char stateTopic[160];
  snprintf(stateTopic, sizeof(stateTopic), "%s/rx/%s", baseTopic, sanitizedKey);

  // Look up sensor metadata. Reconnect re-publish may only know the sanitized
  // key, so resolve it back to the original metadata entry before publishing.
  const SensorInfo* info = getResolvedSensorInfo(originalKey, sanitizedKey);

  // Name: use friendly name from metadata if available, otherwise original key
  const char* name = (info && info->friendlyName) ? info->friendlyName : originalKey;

  // Unique ID
  char uniq[120];
  snprintf(uniq, sizeof(uniq), "%s_%s", deviceId, sanitizedKey);

  // Build discovery payload with metadata (friendly name, icon, unit, device_class)
  char payload[DISCOVERY_MSG_MAX];
  int pos = 0;

  pos += snprintf(payload + pos, sizeof(payload) - pos,
                  "{"
                  "\"name\":\"%s\","
                  "\"uniq_id\":\"%s\","
                  "\"stat_t\":\"%s\","
                  "\"avty_t\":\"%s\","
                  "\"pl_avail\":\"online\","
                  "\"pl_not_avail\":\"offline\"",
                  name, uniq, stateTopic, availabilityTopic);

  // Add unit of measurement if available
  if (info && info->unit) {
    pos += snprintf(payload + pos, sizeof(payload) - pos, ",\"unit_of_meas\":\"%s\"", info->unit);
  }

  // Add icon if available
  if (info && info->icon) {
    pos += snprintf(payload + pos, sizeof(payload) - pos, ",\"icon\":\"%s\"", info->icon);
  }

  // Add device class if available
  if (info && info->deviceClass) {
    pos += snprintf(payload + pos, sizeof(payload) - pos, ",\"dev_cla\":\"%s\"", info->deviceClass);
  }

  const char* stateClass = sensorStateClass(info);
  if (stateClass) {
    pos += snprintf(payload + pos, sizeof(payload) - pos, ",\"state_class\":\"%s\"", stateClass);
  }

  // Add device block
  pos += snprintf(payload + pos, sizeof(payload) - pos,
                  ",\"dev\":{"
                  "\"ids\":[\"%s\"],"
                  "\"name\":\"Centrometal Biotec-L\","
                  "\"mf\":\"Centrometal\","
                  "\"mdl\":\"Biotec L\","
                  "\"sw\":\"%s\""
                  "}"
                  "}",
                  deviceId, FW_VERSION);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryBoilerTempNumber() {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  const int minV = boilerTempMin >= 0 ? boilerTempMin : 0;
  const int maxV = boilerTempMax >= 0 ? boilerTempMax : 100;

  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/number/%s/boiler_temp/config", HA_DISCOVERY_PREFIX, deviceId);

  char cmdTopic[160];
  snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/boiler_temp", baseTopic);

  char stTopic[160];
  snprintf(stTopic, sizeof(stTopic), "%s/rx/pval_3_0", baseTopic);

  char payload[DISCOVERY_MSG_MAX];
  snprintf(payload, sizeof(payload),
           "{"
           "\"name\":\"Boiler Temperature Setpoint\","
           "\"uniq_id\":\"%s_boiler_temp\","
           "\"cmd_t\":\"%s\","
           "\"stat_t\":\"%s\","
           "\"min\":%d,"
           "\"max\":%d,"
           "\"step\":1,"
           "\"mode\":\"slider\","
           "\"unit_of_meas\":\"°C\","
           "\"dev_cla\":\"temperature\","
           "\"icon\":\"mdi:thermometer\","
           "\"avty_t\":\"%s\","
           "\"pl_avail\":\"online\","
           "\"pl_not_avail\":\"offline\","
           "\"dev\":{"
             "\"ids\":[\"%s\"],"
             "\"name\":\"Centrometal Biotec-L\","
             "\"mf\":\"Centrometal\","
             "\"mdl\":\"Biotec L\","
             "\"sw\":\"wifibox-mqtt-v2.3\""
           "}"
           "}",
           deviceId, cmdTopic, stTopic, minV, maxV, availabilityTopic, deviceId);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryDhwTempNumber() {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  const int minV = dhwTempMin >= 0 ? dhwTempMin : 0;
  const int maxV = dhwTempMax >= 0 ? dhwTempMax : 100;

  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/number/%s/dhw_temp/config", HA_DISCOVERY_PREFIX, deviceId);

  char cmdTopic[160];
  snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/dhw_temp", baseTopic);

  char stTopic[160];
  snprintf(stTopic, sizeof(stTopic), "%s/rx/pval_10_0", baseTopic);

  char payload[DISCOVERY_MSG_MAX];
  snprintf(payload, sizeof(payload),
           "{"
           "\"name\":\"DHW Temperature Setpoint\","
           "\"uniq_id\":\"%s_dhw_temp\","
           "\"cmd_t\":\"%s\","
           "\"stat_t\":\"%s\","
           "\"min\":%d,"
           "\"max\":%d,"
           "\"step\":1,"
           "\"mode\":\"slider\","
           "\"unit_of_meas\":\"°C\","
           "\"dev_cla\":\"temperature\","
           "\"icon\":\"mdi:thermometer\","
           "\"avty_t\":\"%s\","
           "\"pl_avail\":\"online\","
           "\"pl_not_avail\":\"offline\","
           "\"dev\":{"
             "\"ids\":[\"%s\"],"
             "\"name\":\"Centrometal Biotec-L\","
             "\"mf\":\"Centrometal\","
             "\"mdl\":\"Biotec L\","
             "\"sw\":\"wifibox-mqtt-v2.3\""
           "}"
           "}",
           deviceId, cmdTopic, stTopic, minV, maxV, availabilityTopic, deviceId);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryBufferMinTempNumber() {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  const int minV = bufferMinTempMin >= 0 ? bufferMinTempMin : 0;
  const int maxV = bufferMinTempMax >= 0 ? bufferMinTempMax : 100;

  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/number/%s/buffer_min_temp/config", HA_DISCOVERY_PREFIX, deviceId);

  char cmdTopic[160];
  snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/buffer_min_temp", baseTopic);

  char stTopic[160];
  snprintf(stTopic, sizeof(stTopic), "%s/rx/pval_15_0", baseTopic);

  char payload[DISCOVERY_MSG_MAX];
  snprintf(payload, sizeof(payload),
           "{"
           "\"name\":\"Buffer Min Temperature Setpoint\","
           "\"uniq_id\":\"%s_buffer_min_temp\","
           "\"cmd_t\":\"%s\","
           "\"stat_t\":\"%s\","
           "\"min\":%d,"
           "\"max\":%d,"
           "\"step\":1,"
           "\"mode\":\"slider\","
           "\"unit_of_meas\":\"°C\","
           "\"dev_cla\":\"temperature\","
           "\"icon\":\"mdi:thermometer\","
           "\"avty_t\":\"%s\","
           "\"pl_avail\":\"online\","
           "\"pl_not_avail\":\"offline\","
           "\"dev\":{"
             "\"ids\":[\"%s\"],"
             "\"name\":\"Centrometal Biotec-L\","
             "\"mf\":\"Centrometal\","
             "\"mdl\":\"Biotec L\","
             "\"sw\":\"wifibox-mqtt-v2.3\""
           "}"
           "}",
           deviceId, cmdTopic, stTopic, minV, maxV, availabilityTopic, deviceId);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryRoomDayTempNumber() {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  const float minV = roomDayTempMin10 >= 0 ? (roomDayTempMin10 / 10.0f) : 0.0f;
  const float maxV = roomDayTempMax10 >= 0 ? (roomDayTempMax10 / 10.0f) : 30.0f;

  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/number/%s/c2_room_temp_day/config", HA_DISCOVERY_PREFIX, deviceId);

  char cmdTopic[160];
  snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/c2_room_temp_day", baseTopic);

  char stTopic[160];
  snprintf(stTopic, sizeof(stTopic), "%s/rx/pval_140_0", baseTopic);

  char payload[DISCOVERY_MSG_MAX];
  snprintf(payload, sizeof(payload),
           "{"
           "\"name\":\"Circuit 2 Day Room Temperature Setpoint\","
           "\"uniq_id\":\"%s_c2_room_temp_day\","
           "\"cmd_t\":\"%s\","
           "\"stat_t\":\"%s\","
           "\"min\":%.1f,"
           "\"max\":%.1f,"
           "\"step\":0.1,"
           "\"mode\":\"slider\","
           "\"unit_of_meas\":\"°C\","
           "\"dev_cla\":\"temperature\","
           "\"icon\":\"mdi:thermometer\","
           "\"avty_t\":\"%s\","
           "\"pl_avail\":\"online\","
           "\"pl_not_avail\":\"offline\","
           "\"dev\":{"
             "\"ids\":[\"%s\"],"
             "\"name\":\"Centrometal Biotec-L\","
             "\"mf\":\"Centrometal\","
             "\"mdl\":\"Biotec L\","
             "\"sw\":\"wifibox-mqtt-v2.3\""
           "}"
           "}",
           deviceId, cmdTopic, stTopic, minV, maxV, availabilityTopic, deviceId);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryRoomNightTempNumber() {
  if (!mqttConnected() || !haDiscoveryPublished) return;

  const float minV = roomNightTempMin10 >= 0 ? (roomNightTempMin10 / 10.0f) : 0.0f;
  const float maxV = roomNightTempMax10 >= 0 ? (roomNightTempMax10 / 10.0f) : 30.0f;

  char cfgTopic[160];
  snprintf(cfgTopic, sizeof(cfgTopic), "%s/number/%s/c2_room_temp_night/config", HA_DISCOVERY_PREFIX, deviceId);

  char cmdTopic[160];
  snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/c2_room_temp_night", baseTopic);

  char stTopic[160];
  snprintf(stTopic, sizeof(stTopic), "%s/rx/pval_141_0", baseTopic);

  char payload[DISCOVERY_MSG_MAX];
  snprintf(payload, sizeof(payload),
           "{"
           "\"name\":\"Circuit 2 Night Room Temperature Setpoint\","
           "\"uniq_id\":\"%s_c2_room_temp_night\","
           "\"cmd_t\":\"%s\","
           "\"stat_t\":\"%s\","
           "\"min\":%.1f,"
           "\"max\":%.1f,"
           "\"step\":0.1,"
           "\"mode\":\"slider\","
           "\"unit_of_meas\":\"°C\","
           "\"dev_cla\":\"temperature\","
           "\"icon\":\"mdi:thermometer\","
           "\"avty_t\":\"%s\","
           "\"pl_avail\":\"online\","
           "\"pl_not_avail\":\"offline\","
           "\"dev\":{"
             "\"ids\":[\"%s\"],"
             "\"name\":\"Centrometal Biotec-L\","
             "\"mf\":\"Centrometal\","
             "\"mdl\":\"Biotec L\","
             "\"sw\":\"wifibox-mqtt-v2.3\""
           "}"
           "}",
           deviceId, cmdTopic, stTopic, minV, maxV, availabilityTopic, deviceId);

  mqttPublish(cfgTopic, payload, true);
}

static void publishDiscoveryBaseEntities() {
  if (!mqttConnected()) return;

  // Switch PWR99
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/switch/%s/pwr99/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/pwr99", baseTopic);

    char stTopic[160];
    snprintf(stTopic, sizeof(stTopic), "%s/rx/pwr99", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"PWR 99 - 1st heating circuit\","
             "\"uniq_id\":\"%s_pwr99\","
             "\"cmd_t\":\"%s\","
             "\"stat_t\":\"%s\","
             "\"pl_on\":\"ON\","
             "\"pl_off\":\"OFF\","
             "\"stat_on\":\"1\","
             "\"stat_off\":\"0\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, stTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Switch PWR129
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/switch/%s/pwr129/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/pwr129", baseTopic);

    char stTopic[160];
    snprintf(stTopic, sizeof(stTopic), "%s/rx/pwr129", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"PWR 129 - 2nd heating circuit\","
             "\"uniq_id\":\"%s_pwr129\","
             "\"cmd_t\":\"%s\","
             "\"stat_t\":\"%s\","
             "\"pl_on\":\"ON\","
             "\"pl_off\":\"OFF\","
             "\"stat_on\":\"1\","
             "\"stat_off\":\"0\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, stTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Binary sensor: WiFiBox online status
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/binary_sensor/%s/online/config", HA_DISCOVERY_PREFIX, deviceId);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"WiFiBox Online\","
             "\"uniq_id\":\"%s_online\","
             "\"stat_t\":\"%s\","
             "\"pl_on\":\"online\","
             "\"pl_off\":\"offline\","
             "\"dev_cla\":\"connectivity\","
             "\"ent_cat\":\"diagnostic\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: REFRESH
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/refresh/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/refresh", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Refresh\","
             "\"uniq_id\":\"%s_refresh\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: RSTAT (Read Statistics)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/rstat/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/rstat", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Read Statistics\","
             "\"uniq_id\":\"%s_rstat\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:counter\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: Boiler Temp Range (PRD 3 0)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/boiler_temp_query/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/boiler_temp_query", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Boiler Temp Range\","
             "\"uniq_id\":\"%s_boiler_temp_query\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:thermometer-lines\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: DHW Temp Range (PRD 10 0)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/dhw_temp_query/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/dhw_temp_query", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"DHW Temp Range\","
             "\"uniq_id\":\"%s_dhw_temp_query\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:thermometer-lines\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: Buffer Min Temp Range (PRD 15 0)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/buffer_min_temp_query/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/buffer_min_temp_query", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Buffer Min Temp Range\","
             "\"uniq_id\":\"%s_buffer_min_temp_query\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:thermometer-lines\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: Circuit 2 Day Room Temp Range (PRD 140 0)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/c2_room_temp_day_query/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/c2_room_temp_day_query", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Circuit 2 Day Temp Range\","
             "\"uniq_id\":\"%s_c2_room_temp_day_query\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:thermometer-lines\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: Circuit 2 Night Room Temp Range (PRD 141 0)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/c2_room_temp_night_query/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/c2_room_temp_night_query", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Circuit 2 Night Temp Range\","
             "\"uniq_id\":\"%s_c2_room_temp_night_query\","
             "\"cmd_t\":\"%s\","
             "\"payload_press\":\"1\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"icon\":\"mdi:thermometer-lines\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Numbers: Setpoints
  publishDiscoveryBoilerTempNumber();
  publishDiscoveryDhwTempNumber();
  publishDiscoveryBufferMinTempNumber();
  publishDiscoveryRoomDayTempNumber();
  publishDiscoveryRoomNightTempNumber();


  // Sensor: IP Address
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/ip/config", HA_DISCOVERY_PREFIX, deviceId);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"IP Address\","
             "\"uniq_id\":\"%s_ip\","
             "\"stat_t\":\"%s\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"ent_cat\":\"diagnostic\","
             "\"icon\":\"mdi:ip-network\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, ipTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Sensor: SSID
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/ssid/config", HA_DISCOVERY_PREFIX, deviceId);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"WiFi SSID\","
             "\"uniq_id\":\"%s_ssid\","
             "\"stat_t\":\"%s\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"ent_cat\":\"diagnostic\","
             "\"icon\":\"mdi:wifi\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, ssidTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Sensor: RSSI (signal strength)
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/rssi/config", HA_DISCOVERY_PREFIX, deviceId);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"WiFi Signal (RSSI)\","
             "\"uniq_id\":\"%s_rssi\","
             "\"stat_t\":\"%s\","
             "\"unit_of_meas\":\"dBm\","
             "\"dev_cla\":\"signal_strength\","
             "\"state_class\":\"measurement\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"ent_cat\":\"diagnostic\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, rssiTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Sensor: Uptime
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/uptime/config", HA_DISCOVERY_PREFIX, deviceId);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Uptime\","
             "\"uniq_id\":\"%s_uptime\","
             "\"stat_t\":\"%s\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"ent_cat\":\"diagnostic\","
             "\"icon\":\"mdi:clock-outline\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, uptimeTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }

  // Button: Restart ESP32
  {
    char cfgTopic[160];
    snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/restart/config", HA_DISCOVERY_PREFIX, deviceId);

    char cmdTopic[160];
    snprintf(cmdTopic, sizeof(cmdTopic), "%s/cmd/reset", baseTopic);

    char payload[DISCOVERY_MSG_MAX];
    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"Restart ESP32\","
             "\"uniq_id\":\"%s_restart\","
             "\"cmd_t\":\"%s\","
             "\"avty_t\":\"%s\","
             "\"pl_avail\":\"online\","
             "\"pl_not_avail\":\"offline\","
             "\"dev_cla\":\"restart\","
             "\"ent_cat\":\"diagnostic\","
             "\"dev\":{"
               "\"ids\":[\"%s\"],"
               "\"name\":\"Centrometal Biotec-L\","
               "\"mf\":\"Centrometal\","
               "\"mdl\":\"Biotec L\","
               "\"sw\":\"wifibox-mqtt-v2.3\""
             "}"
             "}",
             deviceId, cmdTopic, availabilityTopic, deviceId);

    mqttPublish(cfgTopic, payload, true);
  }
}


static void publishDiscoveryAllMetadataKeys() {
  if (!mqttConnected() || !haDiscoveryPublished) return;
  for (size_t i = 0; i < SENSOR_METADATA_COUNT; i++) {
    const char* key = SENSOR_METADATA[i].key;
    if (!key || !*key) continue;
    char sanitized[DISCOVER_KEY_MAX];
    makeSanitizedKey(key, sanitized, sizeof(sanitized));
    publishDiscoverySensorForKey(key, sanitized);
  }
}

static void publishAllKnownKeyDiscoveries() {
  // Re-publish discovery configs for keys already discovered in this runtime.
  for (uint16_t i = 0; i < discoveredCount; i++) {
    const char* original = discoveredOriginalKeys[i][0] ? discoveredOriginalKeys[i] : discoveredKeys[i];
    const SensorInfo* info = getSensorInfoBySanitizedKey(discoveredKeys[i]);
    if (info) original = info->key;
    publishDiscoverySensorForKey(original, discoveredKeys[i]);
  }
}

static void ensureDiscoveryForKey(const char* originalKey, const char* sanitizedKey) {
  if (!sanitizedKey || !*sanitizedKey) return;
  if (discoveredKeyExists(sanitizedKey)) return;
  rememberDiscoveredKey(originalKey, sanitizedKey);
  publishDiscoverySensorForKey(originalKey, sanitizedKey);
}

static void publishKeyValue(const char* originalKey, const char* valueStr) {
  if (!mqttConnected() || !originalKey || !valueStr) return;

  char key[DISCOVER_KEY_MAX];
  makeSanitizedKey(originalKey, key, sizeof(key));

  // Per-key state topic
  char topic[160];
  snprintf(topic, sizeof(topic), "%s/rx/%s", baseTopic, key);

  const bool isBState = (strcmp(originalKey, "B_STATE") == 0);
  if (isBState) {
    const uint32_t now = millis();
    if (now - lastBStatePublishMs < B_STATE_PUBLISH_INTERVAL_MS) {
      return;
    }
  }

  if (!shouldPublishValue(key, valueStr)) {
    return;
  }

  mqttPublish(topic, valueStr, true);
  ensureDiscoveryForKey(originalKey, key);
  if (isBState) {
    lastBStatePublishMs = millis();
  }
}

static void parseAndPublishFlatJson(const char* json) {
  // Very small flat-object parser:
  //  {"key":123,"k2":"str",...}
  // No nesting/arrays. Good enough for Centrometal frames.
  if (!json || json[0] != '{') return;

  const char* p = json;
  while (*p) {
    while (*p && *p != '"') p++;
    if (!*p) break;
    p++; // after '"'

    // Key
    char key[90];
    size_t k = 0;
    while (*p && *p != '"' && k + 1 < sizeof(key)) {
      if (*p == '\\' && p[1]) { // skip escape
        p++;
      }
      key[k++] = *p++;
    }
    key[k] = 0;
    if (*p != '"') break;
    p++; // after ending quote

    while (*p && *p != ':') p++;
    if (*p != ':') break;
    p++; // after ':'
    while (*p == ' ' || *p == '\t') p++;

    // Value
    char val[140];
    size_t v = 0;
    if (*p == '"') {
      p++;
      while (*p && *p != '"' && v + 1 < sizeof(val)) {
        if (*p == '\\' && p[1]) { // keep escaped char as-is (best effort)
          p++;
        }
        val[v++] = *p++;
      }
      val[v] = 0;
      if (*p == '"') p++;
    } else {
      // number/bool/null until comma/}
      while (*p && *p != ',' && *p != '}' && v + 1 < sizeof(val)) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
          val[v++] = *p;
        }
        p++;
      }
      val[v] = 0;
    }

    if (key[0] != 0) {
      webStateSet(key, val);
      publishKeyValue(key, val);

      // Derived PWR states for HA switches (stable topics)
      int vv;
      if ((strcmp(key, "PVAL_99_0") == 0 || strcmp(key, "K1B_onOff") == 0) && (sscanf(val, "%d", &vv) == 1)) {
        if (pwr99_state != vv) {
          pwr99_state = vv;
          char t[160];
          snprintf(t, sizeof(t), "%s/rx/pwr99", baseTopic);
          mqttPublishInt(t, pwr99_state, true);
        }
      }
      if ((strcmp(key, "PVAL_129_0") == 0 || strcmp(key, "K2B_onOff") == 0) && (sscanf(val, "%d", &vv) == 1)) {
        if (pwr129_state != vv) {
          pwr129_state = vv;
          char t[160];
          snprintf(t, sizeof(t), "%s/rx/pwr129", baseTopic);
          mqttPublishInt(t, pwr129_state, true);
        }
      }
    }

    while (*p && *p != ',' && *p != '}') p++;
    if (*p == ',') p++;
    if (*p == '}') break;
  }
}

static void mqttOnMessage(char* topic, byte* payload, unsigned int length);

static void mqttSetup() {
  mqtt.setServer(appConfig.mqttHost, appConfig.mqttPort);
  mqtt.setCallback(mqttOnMessage);
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);

  // IMPORTANT: HA discovery payloads are larger than PubSubClient defaults.
  mqtt.setBufferSize(1024);
}

static void mqttBuildTopics() {
  // deviceId from MAC
  uint64_t mac = ESP.getEfuseMac();
  snprintf(deviceId, sizeof(deviceId), "cm_%02x%02x%02x%02x%02x%02x",
           (uint8_t)(mac >> 40), (uint8_t)(mac >> 32), (uint8_t)(mac >> 24),
           (uint8_t)(mac >> 16), (uint8_t)(mac >> 8), (uint8_t)(mac >> 0));

  snprintf(baseTopic, sizeof(baseTopic), "cm/biotec_l/%s", deviceId);
  snprintf(availabilityTopic, sizeof(availabilityTopic), "%s/availability", baseTopic);
  snprintf(txJsonTopic, sizeof(txJsonTopic), "%s/tx/json", baseTopic);

  // WiFi diagnostics topics
  snprintf(ipTopic, sizeof(ipTopic), "%s/status/ip", baseTopic);
  snprintf(ssidTopic, sizeof(ssidTopic), "%s/status/ssid", baseTopic);
  snprintf(rssiTopic, sizeof(rssiTopic), "%s/status/rssi", baseTopic);
  snprintf(uptimeTopic, sizeof(uptimeTopic), "%s/status/uptime_s", baseTopic);
}

static void mqttSubscribeTopics() {
  char t[160];
  snprintf(t, sizeof(t), "%s/cmd/#", baseTopic);
  mqtt.subscribe(t);
}

static void mqttPublishAvailability(bool online) {
  mqttPublish(availabilityTopic, online ? "online" : "offline", true);
}

static void mqttPublishDiscovery() {
  // one-time guard per MQTT connection
  publishDiscoveryBaseEntities();
  publishDiscoveryAllMetadataKeys();
  publishAllKnownKeyDiscoveries();
}

static void mqttPublishWiFiDiagnostics() {
  if (!mqttConnected()) return;

  // IP address (only on change)
  String currentIp = WiFi.localIP().toString();
  if (currentIp != lastPublishedIp) {
    mqttPublish(ipTopic, currentIp.c_str(), true);
    lastPublishedIp = currentIp;
  }

  // SSID (retained, publish on connect)
  mqttPublish(ssidTopic, WiFi.SSID().c_str(), true);

  // RSSI (published periodically, see loop)
  int rssi = WiFi.RSSI();
  mqttPublishInt(rssiTopic, rssi, false);
}

static void mqttSetStatusDetail(const char* detail) {
  if (!detail) detail = "";
  strncpy(mqttStatusDetail, detail, sizeof(mqttStatusDetail) - 1);
  mqttStatusDetail[sizeof(mqttStatusDetail) - 1] = 0;
}

static bool mqttFastReconnectActive(uint32_t now) {
  return (int32_t)(mqttFastReconnectUntilMs - now) > 0;
}

static void mqttStartFastReconnect() {
  const uint32_t now = millis();
  mqttFastReconnectUntilMs = now + MQTT_RECONNECT_FAST_WINDOW_MS;
  mqttReconnectIntervalMs = MQTT_RECONNECT_FAST_MS;
  lastMqttAttemptMs = 0;
}

static void mqttBackoff() {
  const uint32_t now = millis();
  if (mqttFastReconnectActive(now)) {
    mqttReconnectIntervalMs = MQTT_RECONNECT_FAST_MS;
    return;
  }
  if (mqttReconnectIntervalMs < MQTT_RECONNECT_BASE_MS) {
    mqttReconnectIntervalMs = MQTT_RECONNECT_BASE_MS;
    return;
  }
  if (mqttReconnectIntervalMs < MQTT_RECONNECT_MAX_MS) {
    mqttReconnectIntervalMs = (mqttReconnectIntervalMs * 2 > MQTT_RECONNECT_MAX_MS)
      ? MQTT_RECONNECT_MAX_MS
      : mqttReconnectIntervalMs * 2;
  }
}

static void mqttScheduleDiscovery() {
  mqttConnectedAtMs = millis();
  mqttDiscoveryPending = true;
  mqttDiscoveryPhase = 0;
  mqttDiscoveryIndex = 0;
  mqttDiscoveryNextMs = 0;
  haDiscoveryPublished = false;
}

static void mqttDiscoveryLoop() {
  if (!mqttConnected() || !mqttDiscoveryPending) return;

  const uint32_t now = millis();
  if (now - mqttConnectedAtMs < MQTT_DISCOVERY_START_DELAY_MS) return;
  if (mqttDiscoveryNextMs != 0 && now - mqttDiscoveryNextMs < MQTT_DISCOVERY_ITEM_GAP_MS) return;

  // Allow discovery helpers and newly observed keys to publish while the staged
  // discovery replay is running.
  haDiscoveryPublished = true;

  if (mqttDiscoveryPhase == 0) {
    STATUSLN("MQTT discovery start");
    publishDiscoveryBaseEntities();
    mqttDiscoveryPhase = 1;
    mqttDiscoveryIndex = 0;
    mqttDiscoveryNextMs = now;
    return;
  }

  if (mqttDiscoveryPhase == 1) {
    if (mqttDiscoveryIndex < SENSOR_METADATA_COUNT) {
      const char* key = SENSOR_METADATA[mqttDiscoveryIndex].key;
      if (key && *key) {
        char sanitized[DISCOVER_KEY_MAX];
        makeSanitizedKey(key, sanitized, sizeof(sanitized));
        publishDiscoverySensorForKey(key, sanitized);
      }
      mqttDiscoveryIndex++;
      mqttDiscoveryNextMs = now;
      return;
    }
    mqttDiscoveryPhase = 2;
    mqttDiscoveryIndex = 0;
  }

  if (mqttDiscoveryPhase == 2) {
    if (mqttDiscoveryIndex < discoveredCount) {
      const char* original = discoveredOriginalKeys[mqttDiscoveryIndex][0]
        ? discoveredOriginalKeys[mqttDiscoveryIndex]
        : discoveredKeys[mqttDiscoveryIndex];
      const SensorInfo* info = getSensorInfoBySanitizedKey(discoveredKeys[mqttDiscoveryIndex]);
      if (info) original = info->key;
      publishDiscoverySensorForKey(original, discoveredKeys[mqttDiscoveryIndex]);
      mqttDiscoveryIndex++;
      mqttDiscoveryNextMs = now;
      return;
    }
    mqttDiscoveryPending = false;
    mqttDiscoveryPhase = 0;
    mqttDiscoveryIndex = 0;
    mqttSetStatusDetail("connected");
    STATUSLN("MQTT discovery done");
  }
}

static bool mqttBrokerReachable() {
  WiFiClient probe;
  const bool ok = probe.connect(appConfig.mqttHost, appConfig.mqttPort, (int)MQTT_PROBE_TIMEOUT_MS);
  probe.stop();
  return ok;
}

static void mqttEnsureConnectedNonBlocking() {
  if (mqttConnected()) return;

  const uint32_t now = millis();
  if (lastMqttAttemptMs != 0 && now - lastMqttAttemptMs < mqttReconnectIntervalMs) return;
  lastMqttAttemptMs = now;

  if (WiFi.status() != WL_CONNECTED) return;
  if (!mqttBrokerReachable()) {
    STATUSLN("MQTT broker unreachable");
    mqttSetStatusDetail("broker unreachable");
    mqttConnectFailCount++;
    mqttBackoff();
    return;
  }

  // LWT: offline retained
  STATUSLN("MQTT connect attempt...");
  mqttSetStatusDetail("connecting");
  esp_task_wdt_reset();
  mqtt.connect(deviceId, appConfig.mqttUser, appConfig.mqttPass, availabilityTopic, 1, true, "offline");
  esp_task_wdt_reset();
  if (!mqttConnected()) {
    const int state = mqtt.state();
    char detail[32];
    snprintf(detail, sizeof(detail), "connect failed %d", state);
    mqttSetStatusDetail(detail);
    mqttConnectFailCount++;
    if (PRINT_STATUS) {
      Serial.print("MQTT connect failed, state="); Serial.println(state);
    }
    mqttBackoff();
    return;
  }
  STATUSLN("MQTT connected");
  mqttSetStatusDetail("connected");
  mqttConnectFailCount = 0;
  mqttReconnectIntervalMs = MQTT_RECONNECT_BASE_MS;
  mqttWasConnected = true;

  mqttPublishAvailability(true);
  mqttSubscribeTopics();

  mqttScheduleDiscovery();

  // Publish WiFi diagnostics on connect
  mqttPublishWiFiDiagnostics();
}

static void wifiCheckAndReconnect() {
  if (setupApMode || !configValid) return;
  const bool wifiUp = (WiFi.status() == WL_CONNECTED);

  if (wifiUp && !wifiWasConnected) {
    // Just connected!
    wifiWasConnected = true;
    mqttStartFastReconnect();
    mqttSetStatusDetail("wifi ready");
    mqttWasConnected = false;
    mqttDiscoveryPending = false;
    haDiscoveryPublished = false;
    lastPublishedIp = "";
    Serial.println("WiFi connected!");
    Serial.print("  IP: "); Serial.println(WiFi.localIP());
    Serial.print("  SSID: "); Serial.println(WiFi.SSID());
    Serial.print("  RSSI: "); Serial.print(WiFi.RSSI()); Serial.println(" dBm");
    return;
  }

  if (!wifiUp && wifiWasConnected) {
    // Lost connection
    wifiWasConnected = false;
    mqttWasConnected = false;
    mqttDiscoveryPending = false;
    haDiscoveryPublished = false;
    mqttStartFastReconnect();
    mqttSetStatusDetail("wifi offline");
    Serial.println("WiFi disconnected!");
  }

  if (!wifiUp) {
    // Try to reconnect (non-blocking, max 1x per WIFI_RECONNECT_INTERVAL)
    const uint32_t now = millis();
    if (now - lastWifiAttemptMs >= WIFI_RECONNECT_INTERVAL) {
      lastWifiAttemptMs = now;
      Serial.println("WiFi reconnecting...");
      WiFi.begin(appConfig.wifiSsid, appConfig.wifiPass);
    }
  }
}

static void mqttLoopNonBlocking() {
  if (setupApMode || !configValid) return;
  wifiCheckAndReconnect();

  if (WiFi.status() != WL_CONNECTED) {
    if (mqttWasConnected) {
      mqttWasConnected = false;
      STATUSLN("MQTT disconnected");
    }
    return;
  }

  mqttEnsureConnectedNonBlocking();

  if (mqttConnected()) {
    mqttWasConnected = true;
    mqtt.loop();
    mqttDiscoveryLoop();

    const uint32_t now = millis();

    // Periodic uptime publish (10s) - formatted as compact text, e.g. "10d 17h 50m"
    if (now - lastUptimePublishMs >= UPTIME_PUBLISH_INTERVAL) {
      lastUptimePublishMs = now;
      String uptime = formatUptimeText();
      mqttPublish(uptimeTopic, uptime.c_str(), false);
    }

    // Periodic RSSI publish (60s)
    if (now - lastRssiPublishMs >= RSSI_PUBLISH_INTERVAL) {
      lastRssiPublishMs = now;
      int rssi = WiFi.RSSI();
      mqttPublishInt(rssiTopic, rssi, false);
    }
  } else if (mqttWasConnected) {
    mqttWasConnected = false;
    mqttDiscoveryPending = false;
    haDiscoveryPublished = false;
    mqttStartFastReconnect();
    mqttSetStatusDetail("disconnected");
    STATUSLN("MQTT disconnected");
  }
}

static void mqttOnMessage(char* topic, byte* payload, unsigned int length) {
  if (!topic || !payload || length == 0) return;

  // Copy payload to a safe null-terminated buffer
  static char msg[260];
  unsigned int n = (length >= sizeof(msg)) ? (sizeof(msg) - 1) : length;
  memcpy(msg, payload, n);
  msg[n] = 0;

  // Topics are: <base>/cmd/<sub>
  const char* p = strstr(topic, "/cmd/");
  if (!p) return;
  p += 5; // after "/cmd/"

  if (strcmp(p, "pwr99") == 0) {
    if (strcasecmp(msg, "ON") == 0 || strcmp(msg, "1") == 0) {
      queueJsonSingle(CmdKind::PWR99, 99, 1, "{\"PWR 99\":1}");
    } else if (strcasecmp(msg, "OFF") == 0 || strcmp(msg, "0") == 0) {
      queueJsonSingle(CmdKind::PWR99, 99, 0, "{\"PWR 99\":0}");
    }
    return;
  }

  if (strcmp(p, "pwr129") == 0) {
    if (strcasecmp(msg, "ON") == 0 || strcmp(msg, "1") == 0) {
      queueJsonSingle(CmdKind::PWR129, 129, 1, "{\"PWR 129\":1}");
    } else if (strcasecmp(msg, "OFF") == 0 || strcmp(msg, "0") == 0) {
      queueJsonSingle(CmdKind::PWR129, 129, 0, "{\"PWR 129\":0}");
    }
    return;
  }

  if (strcmp(p, "refresh") == 0) {
    queueJsonSingle(CmdKind::REFRESH, 0, -1, "{\"REFRESH\":0}");
    return;
  }

  if (strcmp(p, "rstat") == 0) {
    queueJsonSingle(CmdKind::RSTAT, 0, -1, "{\"RSTAT\":\"ALL\"}");
    return;
  }

  if (strcmp(p, "boiler_temp_query") == 0) {
    requestBoilerTempBounds();
    return;
  }

  if (strcmp(p, "boiler_temp") == 0) {
    char* endp = nullptr;
    long v = strtol(msg, &endp, 10);
    if (endp == msg) return;
    if (!boilerTempBoundsKnown()) {
      boilerTempPending = (int16_t)v;
      if (!requestBoilerTempBounds()) {
        STATUSLN("BOILER_TEMP_BOUNDS_PENDING");
      }
      return;
    }
    queueBoilerTempSetpoint((int)v);
    return;
  }

  if (strcmp(p, "dhw_temp_query") == 0) {
    requestDhwTempBounds();
    return;
  }

  if (strcmp(p, "dhw_temp") == 0) {
    char* endp = nullptr;
    long v = strtol(msg, &endp, 10);
    if (endp == msg) return;
    if (!dhwTempBoundsKnown()) {
      dhwTempPending = (int16_t)v;
      if (!requestDhwTempBounds()) {
        STATUSLN("DHW_TEMP_BOUNDS_PENDING");
      }
      return;
    }
    queueDhwTempSetpoint((int)v);
    return;
  }

  if (strcmp(p, "buffer_min_temp_query") == 0) {
    requestBufferMinTempBounds();
    return;
  }

  if (strcmp(p, "buffer_min_temp") == 0) {
    char* endp = nullptr;
    long v = strtol(msg, &endp, 10);
    if (endp == msg) return;
    if (!bufferMinTempBoundsKnown()) {
      bufferMinTempPending = (int16_t)v;
      if (!requestBufferMinTempBounds()) {
        STATUSLN("BUFFER_MIN_TEMP_BOUNDS_PENDING");
      }
      return;
    }
    queueBufferMinTempSetpoint((int)v);
    return;
  }

  if (strcmp(p, "c2_room_temp_day_query") == 0) {
    requestRoomDayTempBounds();
    return;
  }

  if (strcmp(p, "c2_room_temp_day") == 0) {
    char* endp = nullptr;
    float v = strtof(msg, &endp);
    if (endp == msg) return;
    const int16_t v10 = floatToScaled10(v);
    if (!roomDayTempBoundsKnown()) {
      roomDayTempPending10 = v10;
      if (!requestRoomDayTempBounds()) {
        STATUSLN("ROOM_DAY_TEMP_BOUNDS_PENDING");
      }
      return;
    }
    queueRoomDayTempSetpoint(v10);
    return;
  }

  if (strcmp(p, "c2_room_temp_night_query") == 0) {
    requestRoomNightTempBounds();
    return;
  }

  if (strcmp(p, "c2_room_temp_night") == 0) {
    char* endp = nullptr;
    float v = strtof(msg, &endp);
    if (endp == msg) return;
    const int16_t v10 = floatToScaled10(v);
    if (!roomNightTempBoundsKnown()) {
      roomNightTempPending10 = v10;
      if (!requestRoomNightTempBounds()) {
        STATUSLN("ROOM_NIGHT_TEMP_BOUNDS_PENDING");
      }
      return;
    }
    queueRoomNightTempSetpoint(v10);
    return;
  }

  if (strcmp(p, "raw") == 0) {
    // expects JSON string
    if (msg[0] == '{') {
      queueJsonSingle(CmdKind::RAW, 0, -1, msg);
    }
    return;
  }

  if (strcmp(p, "reset") == 0) {
    Serial.println("RESTART command received via MQTT - restarting ESP32...");
    delay(100); // Give time to send any pending MQTT messages
    ESP.restart();
    return;
  }
}

// ===== TX builder =====
// BOX -> BOILER (unescaped):
//   71 80 LEN CRC32(4)  [pktTypeOut][seqHi][seqLo][1F][39] [payload...]  chkHi/chkLo
static void sendBoxFrame(uint8_t pktTypeOut, uint8_t seqHi, uint8_t seqLo, const uint8_t* payload, int payloadLen) {
  int hLen = 0;
  txHeader[hLen++] = pktTypeOut;
  txHeader[hLen++] = seqHi;
  txHeader[hLen++] = seqLo;
  txHeader[hLen++] = 0x1F;
  txHeader[hLen++] = 0x39;

  for (int i = 0; i < payloadLen && hLen < (int)sizeof(txHeader); i++) {
    txHeader[hLen++] = payload[i];
  }

  const uint8_t LEN = (uint8_t)hLen;
  const uint32_t crc = calculate_crc32(txHeader, hLen);

  int rIdx = 0;
  txRaw[rIdx++] = 0x71;
  txRaw[rIdx++] = 0x80;
  txRaw[rIdx++] = LEN;
  txRaw[rIdx++] = (crc >> 0) & 0xFF;
  txRaw[rIdx++] = (crc >> 8) & 0xFF;
  txRaw[rIdx++] = (crc >> 16) & 0xFF;
  txRaw[rIdx++] = (crc >> 24) & 0xFF;
  for (int i = 0; i < hLen; i++) txRaw[rIdx++] = txHeader[i];

  int fIdx = 0;
  txFinal[fIdx++] = 0xBB;
  uint8_t checksum = CHECKSUM_TABLE[0xBB ^ 0];

  for (int i = 0; i < rIdx; i++) {
    uint8_t b = txRaw[i];
    if (b == 0xBB || b == 0xCC || b == 0xCD || b == 0xEE || b == 0xAA) {
      txFinal[fIdx++] = 0xAA;
      uint8_t escCode = 0;
      if (b==0xBB) escCode=0; else if (b==0xCC) escCode=1; else if (b==0xCD) escCode=2; else if (b==0xEE) escCode=3; else if (b==0xAA) escCode=4;
      txFinal[fIdx++] = escCode;
      checksum = CHECKSUM_TABLE[0xAA ^ checksum];
      checksum = CHECKSUM_TABLE[escCode ^ checksum];
    } else {
      txFinal[fIdx++] = b;
      checksum = CHECKSUM_TABLE[b ^ checksum];
    }
  }

  uint8_t chkHi = (checksum & 0x80) ? 0xCD : 0xCC;
  uint8_t chkLo = checksum & 0x7F;
  txFinal[fIdx++] = chkHi;
  txFinal[fIdx++] = chkLo;
  txFinal[fIdx++] = 0xEE;

  Serial2.write(txFinal, fIdx);
  Serial2.flush();
}

static void sendAck(uint8_t seqHi, uint8_t seqLo) {
  sendBoxFrame(0x0A, seqHi, seqLo, nullptr, 0);
}

static void sendPollReply(uint8_t seqHi, uint8_t seqLo) {
  sendBoxFrame(0x0B, seqHi, seqLo, nullptr, 0);
}

static void sendCommandOnPoll(uint8_t seqHi, uint8_t seqLo, const char* json) {
  const uint8_t* payload = (const uint8_t*)json;
  const int payloadLen = (int)strlen(json);
  sendBoxFrame(0x0B, seqHi, seqLo, payload, payloadLen);

  // Clean TX log
  logLine(String("TX ") + json);

  // MQTT TX log
  mqttPublish(txJsonTopic, json, false);
}

// ===== Confirm logic =====
static bool isConfirmForInFlight(const char* json) {
  if (!inflight.active) return false;

  if (inflight.cmd.kind == CmdKind::PWR99) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_99_0\"", &v) || parseIntAfterKey(json, "\"K1B_onOff\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR129) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_129_0\"", &v) || parseIntAfterKey(json, "\"K2B_onOff\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR3) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_3_0\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR10) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_10_0\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR15) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PVAL_15_0\"", &v)) {
      return (v == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR140) {
    float v = 0.0f;
    if (parseFloatAfterKey(json, "\"PVAL_140_0\"", &v)) {
      return (floatToScaled10(v) == inflight.cmd.desired);
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PWR141) {
    float v = 0.0f;
    if (parseFloatAfterKey(json, "\"PVAL_141_0\"", &v)) {
      return (floatToScaled10(v) == inflight.cmd.desired);
    }
    return false;
  }

  // REFRESH: Send once and mark as done immediately.
  // The boiler enters a "flooding" mode after REFRESH, continuously
  // sending sensor data packets. We confirm on the FIRST packet to
  // prevent retries, then let the boiler finish its data stream naturally.
  // The flooding will stop when the boiler is done (usually after ~10-20 packets).
  if (inflight.cmd.kind == CmdKind::REFRESH) {
    return true;  // Confirm on first response to prevent retries
  }

  // RSTAT: Confirm on first response (contains CNT_ counter values)
  if (inflight.cmd.kind == CmdKind::RSTAT) {
    return true;  // Confirm on first response
  }

  // PRD 3 0: Confirm on first response that includes min/max/default
  if (inflight.cmd.kind == CmdKind::PRD3) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PMIN_3_0\"", &v) || parseIntAfterKey(json, "\"PMAX_3_0\"", &v)) {
      return true;
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PRD10) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PMIN_10_0\"", &v) || parseIntAfterKey(json, "\"PMAX_10_0\"", &v)) {
      return true;
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PRD15) {
    int v = -999;
    if (parseIntAfterKey(json, "\"PMIN_15_0\"", &v) || parseIntAfterKey(json, "\"PMAX_15_0\"", &v)) {
      return true;
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PRD140) {
    float v = 0.0f;
    if (parseFloatAfterKey(json, "\"PMIN_140_0\"", &v) || parseFloatAfterKey(json, "\"PMAX_140_0\"", &v)) {
      return true;
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::PRD141) {
    float v = 0.0f;
    if (parseFloatAfterKey(json, "\"PMIN_141_0\"", &v) || parseFloatAfterKey(json, "\"PMAX_141_0\"", &v)) {
      return true;
    }
    return false;
  }

  if (inflight.cmd.kind == CmdKind::RAW) {
    (void)json;
    return true;
  }

  return false;
}

static void markInFlightDone(bool ok) {
  if (!inflight.active) return;

  if (!ok) STATUSLN(String("FAIL ") + inflight.cmd.json);
  else STATUSLN(String("OK ") + inflight.cmd.json);

  inflight.active = false;
  inflight.attempts = 0;
  inflight.lastSendMs = 0;
}

// ===== Incoming frame handler =====
static char jsonBuf[512];
static char lastRxJson[512] = {0};  // Track last RX JSON to detect duplicates (flooding)
static uint32_t lastRxJsonMs = 0;

static void handleFrame(const uint8_t* pkt, int len) {
  // Bi-directional sniff: handle both MB->BOX and BOX->MB packets
  //  MB -> WiFiBox: 80 71 LEN CRC32(4) [pktType][seqHi][seqLo] [payload...] chk(2)
  //  WiFiBox -> MB: 71 80 LEN CRC32(4) [pktType][seqHi][seqLo][1F][39] [payload...] chk(2)
  if (len < 12) return;

  enum Dir : uint8_t { MB2BOX=0, BOX2MB=1, UNKNOWN=2 };
  Dir dir = UNKNOWN;

  if (pkt[0] == 0x80 && pkt[1] == 0x71) dir = MB2BOX;
  else if (pkt[0] == 0x71 && pkt[1] == 0x80) dir = BOX2MB;
  else return;

  const uint8_t LEN = pkt[2];
  const int minLen = 7 + LEN + 2;
  if (len < minLen) return;

  const uint8_t pktType = pkt[7];
  const uint8_t seqHi   = pkt[8];
  const uint8_t seqLo   = pkt[9];

  const uint8_t* payload = nullptr;
  int payloadLen = 0;

  if (dir == MB2BOX) {
    // header inside LEN is 3 bytes: [pktType][seqHi][seqLo]
    if (LEN < 3) return;
    payload = &pkt[10];
    payloadLen = (int)LEN - 3;
  } else { // BOX2MB
    // header inside LEN is 5 bytes: [pktType][seqHi][seqLo][1F][39]
    if (LEN < 5) return;
    payload = &pkt[12];
    payloadLen = (int)LEN - 5;
  }

  // If JSON exists, optionally print it (clean) and publish to MQTT
  if (payloadLen > 0 && extractJson(payload, payloadLen, jsonBuf, sizeof(jsonBuf))) {
    const bool printable = jsonShouldPrint(jsonBuf);

    if (printable) {
      if (dir == MB2BOX) {
        const bool boilerBoundsChanged = updateBoilerTempBoundsFromJson(jsonBuf);
        if (boilerBoundsChanged) {
          publishDiscoveryBoilerTempNumber();
        }
        const bool dhwBoundsChanged = updateDhwTempBoundsFromJson(jsonBuf);
        if (dhwBoundsChanged) {
          publishDiscoveryDhwTempNumber();
        }
        const bool bufferMinBoundsChanged = updateBufferMinTempBoundsFromJson(jsonBuf);
        if (bufferMinBoundsChanged) {
          publishDiscoveryBufferMinTempNumber();
        }
        const bool roomDayBoundsChanged = updateRoomDayTempBoundsFromJson(jsonBuf);
        if (roomDayBoundsChanged) {
          publishDiscoveryRoomDayTempNumber();
        }
        const bool roomNightBoundsChanged = updateRoomNightTempBoundsFromJson(jsonBuf);
        if (roomNightBoundsChanged) {
          publishDiscoveryRoomNightTempNumber();
        }
        const uint32_t now = millis();
        const bool isDuplicate = (strcmp(jsonBuf, lastRxJson) == 0);
        const bool suppress = isDuplicate && (now - lastRxJsonMs) < DUPLICATE_SUPPRESS_MS;

        if (!suppress) {
          // Serial + web log: print with direction tag
          String line = "RX(MB->BOX) ";
          line += jsonBuf;
          logLine(line);

          // MQTT: only publish MB->BOX (boiler responses), NOT BOX->MB commands
          parseAndPublishFlatJson(jsonBuf);

          // Save this JSON as last received
          strncpy(lastRxJson, jsonBuf, sizeof(lastRxJson) - 1);
          lastRxJson[sizeof(lastRxJson) - 1] = '\0';
          lastRxJsonMs = now;
        } else {
          lastRxJsonMs = now;
        }
      } else {
        // Serial + web log: print BOX->MB with direction tag
        String line = "RX(BOX->MB) ";
        line += jsonBuf;
        logLine(line);
      }
    }

    // Confirmation check (only meaningful for our injected commands)
    if (inflight.active && printable && isConfirmForInFlight(jsonBuf)) {
      markInFlightDone(true);
    }

    if (printable && dir == MB2BOX) {
      boilerTempTrySendPending();
      dhwTempTrySendPending();
      bufferMinTempTrySendPending();
      roomDayTempTrySendPending();
      roomNightTempTrySendPending();
    }
  }

  // Only act as WiFiBox (ACK/POLL/Inject) on MB->BOX traffic.
  if (dir != MB2BOX) return;

  // Always ACK data frames (handshake/status)
  if (pktType == 0x0A) {
    sendAck(seqHi, seqLo);
    return;
  }

  // POLL frames (LEN == 3) -> either send queued command (or retry) OR send empty poll reply.
  if (pktType == 0x0B && LEN == 3) {
    const uint32_t now = millis();

    // Retry logic (only on poll)
    if (inflight.active) {
      const bool timedOut = (now - inflight.lastSendMs) > CMD_CONFIRM_TIMEOUT;
      if (timedOut) {
        if (inflight.attempts <= (1 + CMD_MAX_RETRIES)) {
          // resend same command on this poll
          if (inflight.attempts <= CMD_MAX_RETRIES) {
            inflight.attempts++;
            inflight.lastSendMs = now;
            STATUSLN("RETRY " + String(inflight.attempts) + " " + String(inflight.cmd.json));
            sendCommandOnPoll(seqHi, seqLo, inflight.cmd.json);
            return;
          } else {
            markInFlightDone(false);
          }
        } else {
          markInFlightDone(false);
        }
      }
      // still waiting -> send plain poll reply
      sendPollReply(seqHi, seqLo);
      return;
    }

    // If no inflight, pick next queued command
    Cmd next{};
    if (qPop(next)) {
      inflight.active = true;
      inflight.cmd = next;
      inflight.attempts = 1;
      inflight.lastSendMs = now;

      sendCommandOnPoll(seqHi, seqLo, inflight.cmd.json);
      return;
    }

    // Nothing to do -> normal poll reply
    sendPollReply(seqHi, seqLo);
    return;
  }
}

// ===== Byte stream parser =====
static void processByte(uint8_t b, RxState &s) {
  if (b == 0xBB && !s.receiving) { s.receiving = true; s.index = 0; s.escapeNext = false; return; }
  if (b == 0xEE && s.receiving && !s.escapeNext) {
    s.receiving = false;
    handleFrame(s.buffer, s.index);
    return;
  }
  if (!s.receiving) return;

  if (b == 0xAA && !s.escapeNext) { s.escapeNext = true; return; }
  uint8_t val = b;
  if (s.escapeNext) {
    if (b == 0x00) val = 0xBB;
    else if (b == 0x01) val = 0xCC;
    else if (b == 0x02) val = 0xCD;
    else if (b == 0x03) val = 0xEE;
    else if (b == 0x04) val = 0xAA;
    s.escapeNext = false;
  }
  if (s.index < (int)sizeof(s.buffer)) s.buffer[s.index++] = val;
  else s.receiving = false;
}

// ===== Console input (clean) =====
static char lineBuf[256];
static uint16_t lineLen = 0;

static void queueJson(CmdKind kind, uint8_t key, int16_t desired, const char* json) {
  Cmd c{};
  c.kind = kind;
  c.key = key;
  c.desired = desired;
  strncpy(c.json, json, sizeof(c.json) - 1);
  c.json[sizeof(c.json) - 1] = 0;

  if (!qPush(c)) {
    STATUSLN(String("QUEUE_FULL ") + c.json);
  }
}

static bool queueJsonSingle(CmdKind kind, uint8_t key, int16_t desired, const char* json) {
  if (inflight.active || qCount > 0) {
    STATUSLN(String("QUEUE_BUSY ") + json);
    return false;
  }
  queueJson(kind, key, desired, json);
  return true;
}

static bool boilerTempBoundsKnown() {
  return (boilerTempMin >= 0 && boilerTempMax >= 0);
}

static bool updateBoilerTempBoundsFromJson(const char* json) {
  bool changed = false;
  int v = 0;
  if (parseIntAfterKey(json, "\"PVAL_3_0\"", &v)) {
    if (boilerTempCur != v) {
      boilerTempCur = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMIN_3_0\"", &v)) {
    if (boilerTempMin != v) {
      boilerTempMin = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMAX_3_0\"", &v)) {
    if (boilerTempMax != v) {
      boilerTempMax = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PDEF_3_0\"", &v)) {
    if (boilerTempDef != v) {
      boilerTempDef = (int16_t)v;
      changed = true;
    }
  }
  return changed;
}

static bool queueBoilerTempSetpoint(int value) {
  if (boilerTempBoundsKnown()) {
    if (value < boilerTempMin || value > boilerTempMax) {
      STATUSLN(String("BOILER_TEMP_OUT_OF_RANGE ") + value);
      return false;
    }
  }

  char json[32];
  snprintf(json, sizeof(json), "{\"PWR 3\":%d}", value);
  return queueJsonSingle(CmdKind::PWR3, 3, (int16_t)value, json);
}

static bool requestBoilerTempBounds() {
  return queueJsonSingle(CmdKind::PRD3, 3, -1, "{\"PRD 3 0\":\"ALL\"}");
}

static void boilerTempTrySendPending() {
  if (boilerTempPending < 0) return;
  if (!boilerTempBoundsKnown()) return;
  if (inflight.active || qCount > 0) return;
  if (queueBoilerTempSetpoint(boilerTempPending)) {
    boilerTempPending = -1;
  } else {
    boilerTempPending = -1;
  }
}

static bool dhwTempBoundsKnown() {
  return (dhwTempMin >= 0 && dhwTempMax >= 0);
}

static bool updateDhwTempBoundsFromJson(const char* json) {
  bool changed = false;
  int v = 0;
  if (parseIntAfterKey(json, "\"PVAL_10_0\"", &v)) {
    if (dhwTempCur != v) {
      dhwTempCur = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMIN_10_0\"", &v)) {
    if (dhwTempMin != v) {
      dhwTempMin = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMAX_10_0\"", &v)) {
    if (dhwTempMax != v) {
      dhwTempMax = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PDEF_10_0\"", &v)) {
    if (dhwTempDef != v) {
      dhwTempDef = (int16_t)v;
      changed = true;
    }
  }
  return changed;
}

static bool queueDhwTempSetpoint(int value) {
  if (dhwTempBoundsKnown()) {
    if (value < dhwTempMin || value > dhwTempMax) {
      STATUSLN(String("DHW_TEMP_OUT_OF_RANGE ") + value);
      return false;
    }
  }

  char json[32];
  snprintf(json, sizeof(json), "{\"PWR 10\":%d}", value);
  return queueJsonSingle(CmdKind::PWR10, 10, (int16_t)value, json);
}

static bool requestDhwTempBounds() {
  return queueJsonSingle(CmdKind::PRD10, 10, -1, "{\"PRD 10 0\":\"ALL\"}");
}

static void dhwTempTrySendPending() {
  if (dhwTempPending < 0) return;
  if (!dhwTempBoundsKnown()) return;
  if (inflight.active || qCount > 0) return;
  if (queueDhwTempSetpoint(dhwTempPending)) {
    dhwTempPending = -1;
  } else {
    dhwTempPending = -1;
  }
}

static bool bufferMinTempBoundsKnown() {
  return (bufferMinTempMin >= 0 && bufferMinTempMax >= 0);
}

static bool updateBufferMinTempBoundsFromJson(const char* json) {
  bool changed = false;
  int v = 0;
  if (parseIntAfterKey(json, "\"PVAL_15_0\"", &v)) {
    if (bufferMinTempCur != v) {
      bufferMinTempCur = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMIN_15_0\"", &v)) {
    if (bufferMinTempMin != v) {
      bufferMinTempMin = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PMAX_15_0\"", &v)) {
    if (bufferMinTempMax != v) {
      bufferMinTempMax = (int16_t)v;
      changed = true;
    }
  }
  if (parseIntAfterKey(json, "\"PDEF_15_0\"", &v)) {
    if (bufferMinTempDef != v) {
      bufferMinTempDef = (int16_t)v;
      changed = true;
    }
  }
  return changed;
}

static bool queueBufferMinTempSetpoint(int value) {
  if (bufferMinTempBoundsKnown()) {
    if (value < bufferMinTempMin || value > bufferMinTempMax) {
      STATUSLN(String("BUFFER_MIN_TEMP_OUT_OF_RANGE ") + value);
      return false;
    }
  }

  char json[32];
  snprintf(json, sizeof(json), "{\"PWR 15\":%d}", value);
  return queueJsonSingle(CmdKind::PWR15, 15, (int16_t)value, json);
}

static bool requestBufferMinTempBounds() {
  return queueJsonSingle(CmdKind::PRD15, 15, -1, "{\"PRD 15 0\":\"ALL\"}");
}

static void bufferMinTempTrySendPending() {
  if (bufferMinTempPending < 0) return;
  if (!bufferMinTempBoundsKnown()) return;
  if (inflight.active || qCount > 0) return;
  if (queueBufferMinTempSetpoint(bufferMinTempPending)) {
    bufferMinTempPending = -1;
  } else {
    bufferMinTempPending = -1;
  }
}

static bool roomDayTempBoundsKnown() {
  return (roomDayTempMin10 >= 0 && roomDayTempMax10 >= 0);
}

static bool updateRoomDayTempBoundsFromJson(const char* json) {
  bool changed = false;
  float v = 0.0f;
  if (parseFloatAfterKey(json, "\"PVAL_140_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomDayTempCur10 != sv) {
      roomDayTempCur10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PMIN_140_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomDayTempMin10 != sv) {
      roomDayTempMin10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PMAX_140_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomDayTempMax10 != sv) {
      roomDayTempMax10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PDEF_140_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomDayTempDef10 != sv) {
      roomDayTempDef10 = sv;
      changed = true;
    }
  }
  return changed;
}

static bool queueRoomDayTempSetpoint(int16_t value10) {
  if (roomDayTempBoundsKnown()) {
    if (value10 < roomDayTempMin10 || value10 > roomDayTempMax10) {
      STATUSLN(String("ROOM_DAY_TEMP_OUT_OF_RANGE ") + (value10 / 10.0f));
      return false;
    }
  }

  char json[32];
  snprintf(json, sizeof(json), "{\"PWR 140\":%.1f}", value10 / 10.0f);
  return queueJsonSingle(CmdKind::PWR140, 140, value10, json);
}

static bool requestRoomDayTempBounds() {
  return queueJsonSingle(CmdKind::PRD140, 140, -1, "{\"PRD 140 0\":\"ALL\"}");
}

static void roomDayTempTrySendPending() {
  if (roomDayTempPending10 < 0) return;
  if (!roomDayTempBoundsKnown()) return;
  if (inflight.active || qCount > 0) return;
  if (queueRoomDayTempSetpoint(roomDayTempPending10)) {
    roomDayTempPending10 = -1;
  } else {
    roomDayTempPending10 = -1;
  }
}

static bool roomNightTempBoundsKnown() {
  return (roomNightTempMin10 >= 0 && roomNightTempMax10 >= 0);
}

static bool updateRoomNightTempBoundsFromJson(const char* json) {
  bool changed = false;
  float v = 0.0f;
  if (parseFloatAfterKey(json, "\"PVAL_141_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomNightTempCur10 != sv) {
      roomNightTempCur10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PMIN_141_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomNightTempMin10 != sv) {
      roomNightTempMin10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PMAX_141_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomNightTempMax10 != sv) {
      roomNightTempMax10 = sv;
      changed = true;
    }
  }
  if (parseFloatAfterKey(json, "\"PDEF_141_0\"", &v)) {
    const int16_t sv = floatToScaled10(v);
    if (roomNightTempDef10 != sv) {
      roomNightTempDef10 = sv;
      changed = true;
    }
  }
  return changed;
}

static bool queueRoomNightTempSetpoint(int16_t value10) {
  if (roomNightTempBoundsKnown()) {
    if (value10 < roomNightTempMin10 || value10 > roomNightTempMax10) {
      STATUSLN(String("ROOM_NIGHT_TEMP_OUT_OF_RANGE ") + (value10 / 10.0f));
      return false;
    }
  }

  char json[32];
  snprintf(json, sizeof(json), "{\"PWR 141\":%.1f}", value10 / 10.0f);
  return queueJsonSingle(CmdKind::PWR141, 141, value10, json);
}

static bool requestRoomNightTempBounds() {
  return queueJsonSingle(CmdKind::PRD141, 141, -1, "{\"PRD 141 0\":\"ALL\"}");
}

static void roomNightTempTrySendPending() {
  if (roomNightTempPending10 < 0) return;
  if (!roomNightTempBoundsKnown()) return;
  if (inflight.active || qCount > 0) return;
  if (queueRoomNightTempSetpoint(roomNightTempPending10)) {
    roomNightTempPending10 = -1;
  } else {
    roomNightTempPending10 = -1;
  }
}

static void webApiSendResult(bool ok, const char* error = nullptr) {
  char payload[160];
  if (ok) {
    snprintf(payload, sizeof(payload), "{\"ok\":true}");
  } else {
    snprintf(payload, sizeof(payload), "{\"ok\":false,\"error\":\"%s\"}", error ? error : "failed");
  }
  webServer.send(ok ? 200 : 409, "application/json", payload);
}

static bool webParseBoolArg(const String& value, bool* out) {
  if (!out) return false;
  if (value == "1" || strcasecmp(value.c_str(), "ON") == 0 || strcasecmp(value.c_str(), "true") == 0) {
    *out = true;
    return true;
  }
  if (value == "0" || strcasecmp(value.c_str(), "OFF") == 0 || strcasecmp(value.c_str(), "false") == 0) {
    *out = false;
    return true;
  }
  return false;
}

static void webHandleApiCmd() {
  if (!webServer.hasArg("p")) {
    webApiSendResult(false, "missing_command");
    return;
  }

  const String cmd = webServer.arg("p");
  const String value = webServer.arg("v");
  bool ok = false;

  if (cmd == "pwr99") {
    bool on = false;
    if (!webParseBoolArg(value, &on)) {
      webApiSendResult(false, "bad_value");
      return;
    }
    ok = queueJsonSingle(CmdKind::PWR99, 99, on ? 1 : 0, on ? "{\"PWR 99\":1}" : "{\"PWR 99\":0}");
    webApiSendResult(ok, ok ? nullptr : "queue_busy");
    return;
  }

  if (cmd == "pwr129") {
    bool on = false;
    if (!webParseBoolArg(value, &on)) {
      webApiSendResult(false, "bad_value");
      return;
    }
    ok = queueJsonSingle(CmdKind::PWR129, 129, on ? 1 : 0, on ? "{\"PWR 129\":1}" : "{\"PWR 129\":0}");
    webApiSendResult(ok, ok ? nullptr : "queue_busy");
    return;
  }

  if (cmd == "refresh") {
    ok = queueJsonSingle(CmdKind::REFRESH, 0, -1, "{\"REFRESH\":0}");
    webApiSendResult(ok, ok ? nullptr : "queue_busy");
    return;
  }

  if (cmd == "rstat") {
    ok = queueJsonSingle(CmdKind::RSTAT, 0, -1, "{\"RSTAT\":\"ALL\"}");
    webApiSendResult(ok, ok ? nullptr : "queue_busy");
    return;
  }

  if (cmd == "boiler_temp") {
    const int v = value.toInt();
    if (!boilerTempBoundsKnown()) {
      boilerTempPending = (int16_t)v;
      ok = requestBoilerTempBounds();
      webApiSendResult(ok, ok ? nullptr : "queue_busy");
      return;
    }
    ok = queueBoilerTempSetpoint(v);
    webApiSendResult(ok, ok ? nullptr : "queue_busy_or_range");
    return;
  }

  if (cmd == "dhw_temp") {
    const int v = value.toInt();
    if (!dhwTempBoundsKnown()) {
      dhwTempPending = (int16_t)v;
      ok = requestDhwTempBounds();
      webApiSendResult(ok, ok ? nullptr : "queue_busy");
      return;
    }
    ok = queueDhwTempSetpoint(v);
    webApiSendResult(ok, ok ? nullptr : "queue_busy_or_range");
    return;
  }

  if (cmd == "buffer_min_temp") {
    const int v = value.toInt();
    if (!bufferMinTempBoundsKnown()) {
      bufferMinTempPending = (int16_t)v;
      ok = requestBufferMinTempBounds();
      webApiSendResult(ok, ok ? nullptr : "queue_busy");
      return;
    }
    ok = queueBufferMinTempSetpoint(v);
    webApiSendResult(ok, ok ? nullptr : "queue_busy_or_range");
    return;
  }

  if (cmd == "c2_room_temp_day") {
    const int16_t v10 = floatToScaled10(value.toFloat());
    if (!roomDayTempBoundsKnown()) {
      roomDayTempPending10 = v10;
      ok = requestRoomDayTempBounds();
      webApiSendResult(ok, ok ? nullptr : "queue_busy");
      return;
    }
    ok = queueRoomDayTempSetpoint(v10);
    webApiSendResult(ok, ok ? nullptr : "queue_busy_or_range");
    return;
  }

  if (cmd == "c2_room_temp_night") {
    const int16_t v10 = floatToScaled10(value.toFloat());
    if (!roomNightTempBoundsKnown()) {
      roomNightTempPending10 = v10;
      ok = requestRoomNightTempBounds();
      webApiSendResult(ok, ok ? nullptr : "queue_busy");
      return;
    }
    ok = queueRoomNightTempSetpoint(v10);
    webApiSendResult(ok, ok ? nullptr : "queue_busy_or_range");
    return;
  }

  if (cmd == "reset") {
    webServer.send(200, "application/json", "{\"ok\":true}");
    delay(100);
    ESP.restart();
    return;
  }

  webApiSendResult(false, "unknown_command");
}

static void watchdogSetup() {
#if ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t wdtConfig = {};
  wdtConfig.timeout_ms = WATCHDOG_TIMEOUT_S * 1000;
  wdtConfig.idle_core_mask = (1 << portNUM_PROCESSORS) - 1;
  wdtConfig.trigger_panic = true;
  esp_task_wdt_init(&wdtConfig);
#else
  esp_task_wdt_init(WATCHDOG_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(nullptr);
}

static void watchdogLoop() {
  esp_task_wdt_reset();

  if (setupApMode || !configValid) {
    wifiDisconnectedSinceMs = 0;
    return;
  }

  const uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    wifiDisconnectedSinceMs = 0;
    return;
  }

  if (wifiDisconnectedSinceMs == 0) {
    wifiDisconnectedSinceMs = now;
    return;
  }

  if (now - wifiDisconnectedSinceMs > WIFI_STALL_RESTART_MS) {
    Serial.println("WATCHDOG: WiFi offline too long, starting setup AP");
    startSetupApMode("wifi offline too long");
    wifiDisconnectedSinceMs = 0;
  }
}

static bool queueBootCommand(BootCmdKind cmd) {
  switch (cmd) {
    case BootCmdKind::PRD3:
      return requestBoilerTempBounds();
    case BootCmdKind::PRD10:
      return requestDhwTempBounds();
    case BootCmdKind::PRD15:
      return requestBufferMinTempBounds();
    case BootCmdKind::PRD140:
      return requestRoomDayTempBounds();
    case BootCmdKind::PRD141:
      return requestRoomNightTempBounds();
    case BootCmdKind::RSTAT:
      return queueJsonSingle(CmdKind::RSTAT, 0, -1, "{\"RSTAT\":\"ALL\"}");
    case BootCmdKind::REFRESH:
      return queueJsonSingle(CmdKind::REFRESH, 0, -1, "{\"REFRESH\":0}");
    default:
      return false;
  }
}

static void bootSequenceLoop() {
  if (!BOOT_QUERY_ON_START || bootSequenceDone) return;
  const uint32_t now = millis();
  if (now - bootStartMs < BOOT_START_DELAY_MS) return;
  if (inflight.active || qCount > 0) return;
  if (bootCmdIndex >= BOOT_CMD_COUNT) {
    bootSequenceDone = true;
    return;
  }
  if (bootLastCmdMs != 0 && (now - bootLastCmdMs) < BOOT_CMD_GAP_MS) return;

  if (queueBootCommand(BOOT_CMDS[bootCmdIndex])) {
    bootLastCmdMs = now;
    bootCmdIndex++;
    if (bootCmdIndex >= BOOT_CMD_COUNT) {
      bootSequenceDone = true;
    }
  }
}

static void handleCommandLine(const char* s) {
  if (!s || !*s) return;

  if (strcmp(s, "1") == 0) { queueJsonSingle(CmdKind::PWR99, 99, 1, "{\"PWR 99\":1}"); return; }
  if (strcmp(s, "0") == 0) { queueJsonSingle(CmdKind::PWR99, 99, 0, "{\"PWR 99\":0}"); return; }
  if (strcmp(s, "2") == 0) { queueJsonSingle(CmdKind::PWR129, 129, 1, "{\"PWR 129\":1}"); return; }
  if (strcmp(s, "3") == 0) { queueJsonSingle(CmdKind::PWR129, 129, 0, "{\"PWR 129\":0}"); return; }
  if (strcmp(s, "r") == 0 || strcmp(s, "R") == 0) { queueJsonSingle(CmdKind::REFRESH, 0, -1, "{\"REFRESH\":0}"); return; }
  if (strcmp(s, "s") == 0 || strcmp(s, "S") == 0) { queueJsonSingle(CmdKind::RSTAT, 0, -1, "{\"RSTAT\":\"ALL\"}"); return; }
  if (strcmp(s, "t") == 0 || strcmp(s, "T") == 0) { requestBoilerTempBounds(); return; }

  // Raw JSON
  if (s[0] == '{') {
    queueJsonSingle(CmdKind::RAW, 0, -1, s);
    return;
  }
}

static void handleConsoleChar(char c) {
  if (c == '\r') return;

  // single-key quick commands (no echo)
  if (c == '1' || c == '0' || c == '2' || c == '3' || c == 'r' || c == 'R' || c == 's' || c == 'S' || c == 't' || c == 'T') {
    char tmp[2] = { c, 0 };
    handleCommandLine(tmp);
    return;
  }

  if (c == '\n') {
    lineBuf[lineLen] = 0;
    // trim whitespace ends
    while (lineLen > 0 && (lineBuf[lineLen-1] == ' ' || lineBuf[lineLen-1] == '\t')) {
      lineBuf[lineLen-1] = 0; lineLen--;
    }
    // trim leading spaces
    const char* p = lineBuf;
    while (*p == ' ' || *p == '\t') p++;
    handleCommandLine(p);
    lineLen = 0;
    return;
  }

  if (lineLen < sizeof(lineBuf) - 1) {
    lineBuf[lineLen++] = c;
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(BAUD_RATE, SERIAL_8N1, SERIAL_MAINBOARD_RX, SERIAL_MAINBOARD_TX);

  if (LED_STATUS_ENABLED) {
    statusLed.begin();
    statusLed.setBrightness(LED_BRIGHTNESS);
    ledSetOff();
  }

  // Build MQTT topics (based on MAC)
  mqttBuildTopics();

  configValid = appConfigLoad();

  // WiFi setup (non-blocking in normal mode, AP setup when config is missing)
  WiFi.setSleep(false);
  if (configValid) {
    setupApMode = false;
    WiFi.mode(WIFI_STA);
    WiFi.begin(appConfig.wifiSsid, appConfig.wifiPass);
    Serial.println("WiFi connecting...");
  } else {
    startSetupApMode("missing config");
  }

  configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);

  // MQTT setup
  mqttSetup();

  watchdogSetup();

  // Web UI
  webServer.on("/", webHandleStatusRoot);
  webServer.on("/settings", webHandleSettingsRoot);
  webServer.on("/settings/save", HTTP_POST, webHandleSettingsSave);
  webServer.on("/settings/reset", HTTP_POST, webHandleSettingsReset);
  webServer.on("/api/wifi_scan", HTTP_GET, webHandleApiWifiScan);
  webServer.on("/api/settings/test", HTTP_POST, webHandleApiSettingsTest);
  webServer.on("/log", webHandleSimpleLogRoot);
  webServer.on("/api/state", webHandleApiState);
  webServer.on("/api/cmd", webHandleApiCmd);
  webServer.on("/api/log", webHandleApiLog);
  webServer.on("/favicon.ico", []() {
    webServer.send(204, "text/plain", "");
  });
  webServer.on("/clear", []() {
    webLogClear();
    webServer.send(200, "text/plain", "OK");
  });
  webServer.begin();
#if WEB_SOCKET_LOG_ENABLED
  webSocket.begin();
  webSocket.onEvent(webSocketEvent);
#endif

  // OTA setup
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    esp_task_wdt_reset();
    ledBlinkOn = false;
    ledLastToggleMs = 0;
    ledSetColor(statusLed.Color(0, 0, 255)); // force blue at OTA start
    String type;
    if (ArduinoOTA.getCommand() == U_FLASH) {
      type = "sketch";
    } else { // U_SPIFFS
      type = "filesystem";
    }
    Serial.println("OTA: Start updating " + type);
  });
  ArduinoOTA.onEnd([]() {
    esp_task_wdt_reset();
    otaInProgress = false;
    ledLastToggleMs = 0;
    ledSetOff();
    Serial.println("\nOTA: Update complete");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    esp_task_wdt_reset();
    static uint32_t lastBlinkMs = 0;
    const uint32_t now = millis();
    if (now - lastBlinkMs >= 200) {
      lastBlinkMs = now;
      ledBlinkOn = !ledBlinkOn;
      if (ledBlinkOn) ledSetColor(statusLed.Color(0, 0, 255));
      else ledSetOff();
    }
    Serial.printf("OTA Progress: %u%%\r", (progress / (total / 100)));
  });
  ArduinoOTA.onError([](ota_error_t error) {
    otaInProgress = false;
    ledLastToggleMs = 0;
    ledSetOff();
    Serial.printf("OTA Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
    else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
    else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
    else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
    else if (error == OTA_END_ERROR) Serial.println("End Failed");
  });
  ArduinoOTA.begin();
  Serial.println("OTA ready");

  // Minimal marker only
  Serial.println("READY");

  bootStartMs = millis();

  if (PRINT_STATUS) {
    Serial.print("deviceId="); Serial.println(deviceId);
    Serial.print("baseTopic="); Serial.println(baseTopic);
    Serial.print("OTA hostname="); Serial.println(OTA_HOSTNAME);
  }
}

void loop() {
  // CRITICAL: Serial2 processing FIRST (highest priority!)
  // WiFiBox protocol must continue even if WiFi is down!
  while (Serial.available()) handleConsoleChar((char)Serial.read());
  while (Serial2.available()) {
    processByte(Serial2.read(), rx);
  }

  // OTA handle (non-blocking, short)
  ArduinoOTA.handle();

  // MQTT / WiFi maintenance (non-blocking)
  mqttLoopNonBlocking();

  if (settingsSavePendingReboot && millis() - settingsSaveMs >= 1200) {
    ESP.restart();
  }

  // Boot query sequence (non-blocking)
  bootSequenceLoop();

  // Web log (non-blocking)
  webServer.handleClient();
#if WEB_SOCKET_LOG_ENABLED
  webSocket.loop();
#endif

  // Status LED update (non-blocking)
  ledUpdate();

  watchdogLoop();
}
