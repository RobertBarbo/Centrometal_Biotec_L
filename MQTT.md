# MQTT Integration Guide — Centrometal WiFiBox ESP32 Proxy with Home Assistant

> **Date:** 2025-12-19
> **Purpose:** Complete guide for integrating the ESP32 WiFiBox proxy with Home Assistant via MQTT, including auto-discovery, diagnostics, OTA updates, bi-directional command sniffing, and pre-configured dashboard card.

---

## Table of Contents

1. [Overview](#1-overview)
2. [Architecture](#2-architecture)
3. [Prerequisites](#3-prerequisites)
4. [MQTT Broker Setup](#4-mqtt-broker-setup)
5. [ESP32 MQTT Client Implementation](#5-esp32-mqtt-client-implementation)
6. [Home Assistant MQTT Integration](#6-home-assistant-mqtt-integration)
7. [Auto-Discovery Protocol](#7-auto-discovery-protocol)
8. [Entity Types and Configuration](#8-entity-types-and-configuration)
9. [Non-Blocking WiFi and MQTT Reconnect](#9-non-blocking-wifi-and-mqtt-reconnect)
10. [Bi-Directional Sniffing](#10-bi-directional-sniffing)
11. [Arduino OTA Updates](#11-arduino-ota-updates)
11.5. [Status LED (NeoPixel)](#115-status-led-neopixel)
12. [First Upload and Workflow](#12-first-upload-and-workflow)
13. [Troubleshooting](#13-troubleshooting)
14. [Topics Reference](#14-topics-reference)
15. [Home Assistant Dashboard Card](#15-home-assistant-dashboard-card)

---

## 1) Overview

This project integrates an ESP32-based Centrometal WiFiBox proxy with Home Assistant using MQTT. The ESP32:

- **Replaces/proxies** the original WiFiBox module
- **Maintains** the critical RS485/UART protocol with the boiler (handshake, heartbeat, poll-only commands)
- **Publishes** boiler telemetry to MQTT (temperatures, states, pump statuses, etc.)
- **Receives** commands from Home Assistant (PWR 99, PWR 129, REFRESH) via MQTT
- **Operates locally** — no cloud dependency
- **Supports OTA** firmware updates via Arduino OTA (PlatformIO)
- **Provides WiFi diagnostics** (IP, SSID, RSSI, uptime) as diagnostic entities in HA
- **Sniffs bi-directionally** to see commands from both boiler→box and box→boiler (Serial Monitor only)

**Key Requirements:**

- **Non-blocking WiFi/MQTT**: Must NEVER block Serial2 processing, as this causes E29 errors and connection loss with the boiler
- **Poll-only command injection**: Commands must only be sent during POLL phase (pktType=0x0B)
- **Home Assistant auto-discovery**: Entities appear automatically in HA without manual YAML configuration

### Current implementation notes (2026-06-09, firmware v2.3)

Current discovery firmware version: `wifibox-mqtt-v2.3`.

v2.2+ stores WiFi and MQTT settings in ESP32 NVS (`Preferences`). If no saved configuration exists, the ESP starts AP setup mode:

- AP SSID: `Centrometal-WiFiBox-Setup`
- setup page: `http://192.168.4.1/`
- normal dashboard remains on `/` after the ESP connects to configured WiFi
- normal settings page is available on `/settings`
- password fields are intentionally blank on `/settings`; leave them blank to keep existing saved passwords
- v2.3 adds `Scan WiFi` and `Test WiFi/MQTT` on the setup AP page
- `/api/wifi_scan` lists nearby WiFi networks while in setup AP mode
- `/api/settings/test` temporarily joins the entered WiFi, checks MQTT host/port reachability, and verifies MQTT login credentials before saving

Changes implemented in this version:

- MQTT discovery resolves sanitized entity keys back to original metadata keys on reconnect, so HA keeps friendly names, units, device classes, and line graphs after HA/MQTT restarts.
- Measurement sensors publish `state_class: measurement`; temperature sensors keep `device_class: temperature` and unit `°C`.
- Fan entity uses `rpm`.
- MQTT reconnect is faster after boot and WiFi reconnect: immediate first attempt, 1 second retry during the first 60 seconds, bounded MQTT socket timeout, and staged discovery replay.
- Discovery replay is staged instead of sent as one large burst immediately after MQTT connect.
- HA gets a diagnostic connectivity entity: `binary_sensor.centrometal_biotec_l_wifibox_online`.
- Local web UI is a lightweight status/control page. The previous heavy WebSocket dashboard is disabled for boiler protocol stability.
- `/log` is manual HTTP log loading, not live WebSocket streaming.
- Web controls include `Refresh values`, `Boiler refresh`, `Read statistics`, `Reboot ESP`, `1st heating circuit` (`PWR 99`), and `2nd heating circuit` (`PWR 129`).
- Watchdog is enabled and OTA progress callbacks feed the watchdog during long OTA uploads.

---

## 2) Architecture

```
┌─────────────────────┐
│  Centrometal Boiler │
│   (Biotec-L)        │
└──────────┬──────────┘
           │ RS485/UART (57600 baud, 8N1)
           │ GPIO16 (RX2) / GPIO17 (TX2)
           │
┌──────────▼──────────┐
│     ESP32           │
│  WiFiBox Proxy      │
│                     │
│  - Handshake/ACK    │
│  - Poll heartbeat   │
│  - Command inject   │
│  - Bi-dir sniff     │
└──────────┬──────────┘
           │ WiFi (YOUR_WIFI_SSID)
           │
┌──────────▼──────────┐
│  MQTT Broker        │
│  192.168.x.x:1883│
│  User: YOUR_MQTT_USER    │
└──────────┬──────────┘
           │
┌──────────▼──────────┐
│  Home Assistant     │
│  2025.11.3          │
│                     │
│  - Auto-discovery   │
│  - Switches (PWR)   │
│  - Button (REFRESH) │
│  - Sensors          │
│  - Diagnostics      │
└─────────────────────┘
```

---

## 3) Prerequisites

### Hardware
- **ESP32 DevKit** (or compatible board)
- **RS485 transceiver** (if boiler uses differential signaling)
- **Centrometal boiler** with WiFiBox connector (e.g., Biotec-L)

### Software
- **PlatformIO** (VS Code extension or CLI)
- **MQTT Broker** running on local network (e.g., Mosquitto)
- **Home Assistant** with MQTT integration enabled

### Network
- **WiFi SSID**: YOUR_WIFI_SSID
- **WiFi Password**: (user-provided)
- **MQTT Broker IP**: 192.168.x.x
- **MQTT Port**: 1883
- **MQTT User**: YOUR_MQTT_USER
- **MQTT Password**: (user-provided)

---

## 4) MQTT Broker Setup

### 4.1 Install Mosquitto (Example on Linux/Raspberry Pi)

```bash
sudo apt update
sudo apt install mosquitto mosquitto-clients
sudo systemctl enable mosquitto
sudo systemctl start mosquitto
```

### 4.2 Configure User Authentication

Create a password file:

```bash
sudo mosquitto_passwd -c /etc/mosquitto/passwd YOUR_MQTT_USER
# Enter password when prompted
```

Edit `/etc/mosquitto/mosquitto.conf`:

```conf
listener 1883
allow_anonymous false
password_file /etc/mosquitto/passwd
```

Restart broker:

```bash
sudo systemctl restart mosquitto
```

### 4.3 Test Broker

From another machine:

```bash
# Subscribe to test topic
mosquitto_sub -h 192.168.x.x -p 1883 -u YOUR_MQTT_USER -P YOUR_PASSWORD -t test

# Publish test message (in another terminal)
mosquitto_pub -h 192.168.x.x -p 1883 -u YOUR_MQTT_USER -P YOUR_PASSWORD -t test -m "Hello MQTT"
```

If you see "Hello MQTT" in the subscriber, the broker is working correctly.

### 4.4 Mosquitto Add-on (Home Assistant) Persistence

If you use the **Mosquitto broker add-on** in Home Assistant, enable persistence so retained discovery survives broker restarts (keeps friendly names):

1) **Add-on Options** (Settings -> Add-ons -> Mosquitto broker -> Configuration):
```yaml
logins: []
require_certificate: false
certfile: fullchain.pem
keyfile: privkey.pem
customize:
  active: true
  folder: mosquitto
```

2) **Create config file** in `/share/mosquitto/custom.conf`:
```conf
persistence true
persistence_location /share/mosquitto/
persistence_file mosquitto.db
autosave_interval 1800
```

3) **Restart** the Mosquitto add-on.

**Verify:** retained topics should survive broker restarts (discovery names stay in HA).

**Quick test (retained):**
1) In HA -> Developer Tools -> MQTT -> Publish:
   - Topic: `test/retained`
   - Payload: `hello`
   - Retain: **ON**
2) Restart the Mosquitto add-on.
3) In HA -> Developer Tools -> MQTT -> Listen to `test/retained` and confirm the message is still there.

---

## 5) ESP32 MQTT Client Implementation

### 5.1 Library Dependency

We use the **PubSubClient** library by Nick O'Leary.

In `platformio.ini`:

```ini
lib_deps =
    knolleary/PubSubClient@^2.8
```

This library provides:
- Publish/subscribe to MQTT topics
- QoS support (we use QoS 0 for speed)
- Retained message support (for auto-discovery configs)
- Non-blocking operation (when used correctly with `client.loop()`)

### 5.2 MQTT Client Configuration

Current firmware does not hardcode WiFi or MQTT credentials in `main.cpp`.
Settings are entered through the setup AP or `/settings`, then stored in ESP32 NVS using `Preferences`.

Public builds should keep firmware defaults empty and avoid committing any temporary migration build that seeds real credentials.

MQTT runtime settings:

- host: stored as `mqtt_host`
- port: stored as `mqtt_port`
- username: stored as `mqtt_user`
- password: stored as `mqtt_pass`
- client ID: generated from `MQTT_CLIENT_ID_PREFIX`

### 5.3 MQTT Topics Structure

All topics are under a device-specific base:

```
centrometal/biotec-l/
  status              -> "online" / "offline" (LWT)
  tx                  -> Commands sent to boiler (BOX->MB packets)
  cmd                 -> Command input from HA (subscribed)
  last_tx             -> Timestamp of last TX packet (ms)
  wifi/
    ip                -> ESP32 IP address
    ssid              -> Connected WiFi SSID
    rssi              -> Signal strength (dBm)
    uptime            -> Compact uptime text, e.g. 10d 17h 50m
  sensor/
    B_Tk1             -> Individual sensor values (auto-published)
    B_Oxy1            -> Lambda sensor
    B_fan             -> Fan RPM
    ...               -> (one topic per sensor key)
```

Note: Per-key telemetry is published only when the value changes (publish-on-change) to reduce HA load.


### 5.4 Last Will and Testament (LWT)

The ESP32 publishes its availability status to `centrometal/biotec-l/status`:

- **"online"** when connected to MQTT
- **"offline"** when disconnected (sent by broker via LWT)

This allows Home Assistant to show when the device is unavailable.

```cpp
mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS,
                   statusTopic, 1, true, "offline");
```

After successful connection:

```cpp
mqttPublish(statusTopic, "online", true);
```

---

## 6) Home Assistant MQTT Integration

### 6.1 Enable MQTT Integration

1. In Home Assistant, go to **Settings → Devices & Services**
2. Click **Add Integration**
3. Search for **MQTT**
4. Enter broker details:
   - **Broker**: 192.168.x.x
   - **Port**: 1883
   - **Username**: YOUR_MQTT_USER
   - **Password**: (your password)
5. Click **Submit**

### 6.2 Verify MQTT Integration

Go to **Developer Tools → MQTT**:

- **Listen to topic**: `centrometal/biotec-l/#`
- You should see messages appearing when the ESP32 is running

---

## 7) Auto-Discovery Protocol

Home Assistant supports **MQTT Discovery**, where devices announce themselves by publishing configuration messages to special topics.

### 7.1 Discovery Topic Format

```
homeassistant/<component>/<device_id>/<entity_id>/config
```

Example for a switch:

```
homeassistant/switch/ESP_biotec_l_wifibox/pwr_99/config
```

### 7.2 Discovery Payload Structure

The payload is a JSON object with entity configuration:

```json
{
  "name": "PWR 99",
  "unique_id": "ESP_biotec_l_wifibox_pwr_99",
  "command_topic": "centrometal/biotec-l/cmd",
  "state_topic": "centrometal/biotec-l/sensor/PVAL_99_0",
  "payload_on": "{\"PWR 99\":1}",
  "payload_off": "{\"PWR 99\":0}",
  "state_on": 1,
  "state_off": 0,
  "optimistic": false,
  "availability": {
    "topic": "centrometal/biotec-l/status"
  },
  "device": {
    "identifiers": ["ESP_biotec_l_wifibox"],
    "name": "Centrometal Biotec-L",
    "manufacturer": "Centrometal",
    "model": "Biotec-L WiFiBox Proxy",
    "sw_version": "1.0"
  }
}
```

### 7.3 Publishing Discovery Messages

In `main.cpp`, the function `publishDiscoveryMessages()` publishes all entity configurations on startup (after MQTT connects):

```cpp
static void publishDiscoveryMessages() {
  publishPwr99Discovery();
  publishPwr129Discovery();
  publishRefreshDiscovery();
  publishWifiDiagnostics();
  publishMqttMetaDiscovery();
}
```

**IMPORTANT:**
- Discovery messages are published with **retained = true**, so they persist in the broker
- Home Assistant reads them on startup or when MQTT integration reloads
- To remove an entity, publish an **empty payload** to its config topic with retained=true

**Recovery after broker/HA restart:**
- On every MQTT reconnect the firmware re-publishes discovery for **all known sensor metadata**
  (friendly names, units, device class). This prevents missing °C units or “raw” topic names
  after a reboot.
- v2.1 also republishes `state_class: measurement` where appropriate and resolves sanitized keys
  (for example `b_tak1_1`) back to original metadata keys (for example `B_Tak1_1`).
- Discovery replay is staged after MQTT connect so the boiler heartbeat remains the priority.

---

## 8) Entity Types and Configuration

### 8.1 Switches: PWR 99 and PWR 129

These control heating circuits (pumps/mixers) on the boiler.

**Component:** `switch`

**PWR 99 Discovery:**

```cpp
char cfgTopic[160];
snprintf(cfgTopic, sizeof(cfgTopic), "%s/switch/%s/pwr_99/config",
         HA_DISCOVERY_PREFIX, deviceId);

char payload[DISCOVERY_MSG_MAX];
snprintf(payload, sizeof(payload),
         "{"
         "\"name\":\"PWR 99\","
         "\"uniq_id\":\"%s_pwr_99\","
         "\"cmd_t\":\"%s\","
         "\"stat_t\":\"%s\","
         "\"pl_on\":\"{\\\"PWR 99\\\":1}\","
         "\"pl_off\":\"{\\\"PWR 99\\\":0}\","
         "\"stat_on\":1,"
         "\"stat_off\":0,"
         "\"opt\":false,"
         "\"avty\":{\"t\":\"%s\"},"
         "\"dev\":{"
         "\"ids\":[\"%s\"],"
         "\"name\":\"Centrometal Biotec-L\","
         "\"mf\":\"Centrometal\","
         "\"mdl\":\"Biotec-L WiFiBox Proxy\","
         "\"sw\":\"1.0\""
         "}"
         "}",
         deviceId, cmdTopic, pval99Topic, availabilityTopic, deviceId);

mqttPublish(cfgTopic, payload, true);
```

**Key parameters:**
- `cmd_t`: Topic where HA publishes commands (`centrometal/biotec-l/cmd`)
- `stat_t`: Topic with current state (`centrometal/biotec-l/sensor/PVAL_99_0`)
- `pl_on`/`pl_off`: JSON payloads sent when switch is toggled
- `stat_on`/`stat_off`: Values from state topic that represent ON/OFF
- `opt: false`: Not optimistic — waits for boiler confirmation before showing state change
- `avty`: Availability topic (shows "unavailable" if ESP32 is offline)

**PWR 129** follows the same pattern with `PVAL_129_0` state topic.

### 8.2 Button: REFRESH

Forces the boiler to send a complete telemetry snapshot.

**Component:** `button`

**Discovery:**

```cpp
char cfgTopic[160];
snprintf(cfgTopic, sizeof(cfgTopic), "%s/button/%s/refresh/config",
         HA_DISCOVERY_PREFIX, deviceId);

char payload[DISCOVERY_MSG_MAX];
snprintf(payload, sizeof(payload),
         "{"
         "\"name\":\"Refresh\","
         "\"uniq_id\":\"%s_refresh\","
         "\"cmd_t\":\"%s\","
         "\"payload_press\":\"1\","
         "\"avty\":{\"t\":\"%s\"},"
         "\"dev\":{"
         "\"ids\":[\"%s\"],"
         "\"name\":\"Centrometal Biotec-L\","
         "\"mf\":\"Centrometal\","
         "\"mdl\":\"Biotec-L WiFiBox Proxy\","
         "\"sw\":\"1.0\""
         "}"
         "}",
         deviceId, cmdRefreshTopic, availabilityTopic, deviceId);

mqttPublish(cfgTopic, payload, true);
```

**Key parameters:**
- `cmd_t`: Topic where HA publishes button press (`centrometal/biotec-l/cmd_refresh`)
- `payload_press`: Payload sent when button is pressed (we ignore the value, just trigger `{\"REFRESH\":0}`)

**Note:** Button platform requires Home Assistant 2025.11.3 or newer.

#### REFRESH Flooding Behavior

**Important:** After receiving a REFRESH command, the Centrometal boiler enters a "flooding mode" where it continuously sends sensor data packets for several seconds. This is **expected boiler behavior**, not a bug.

**What happens when you press REFRESH:**

1. ESP32 sends `{"REFRESH":0}` to boiler during next POLL phase
2. Boiler immediately starts sending 10-20+ identical sensor data packets
3. ESP32 confirms the command on the **first packet** to prevent retries
4. Boiler continues flooding for ~5-10 seconds
5. Flooding stops naturally when boiler completes its data stream

**Expected Serial Monitor output:**
```
TX {"REFRESH":0}
RX {"B_Tk1":45.0,"B_Tlo1":850,...}  // First packet - marks REFRESH as confirmed
RX {"B_Tk1":45.0,"B_Tlo1":850,...}  // Duplicate
RX {"B_Tk1":45.0,"B_Tlo1":850,...}  // Duplicate
...
(continues for 10-20 packets)
...
(flooding stops)
```

**Why this happens:**
The boiler firmware sends a complete telemetry burst after REFRESH to ensure all sensors are updated.

**How ESP32 handles flooding:**
The ESP32 uses **duplicate packet suppression** to prevent E29 errors during flooding:

1. **First packet** received → Published to MQTT + logged + saved as reference
2. **Duplicate packets** (identical JSON within ~2s) → **Suppressed** in log and MQTT, but ACK/POLL replies are STILL sent
3. **Different packet** → Published to MQTT + logged + saved as new reference

This ensures:
- **No E29 errors** - ESP32 still responds to POLL frames immediately (doesn't block on MQTT)
- **Reduced load** - Only unique packets are published to MQTT (~3-5 packets instead of 40+)
- **All data preserved** - You still get all sensor updates, just without duplicates

**Serial Monitor output:**
You will see only **unique packets** in the log; duplicates within the suppression window are hidden to keep the output clean.

**Do NOT spam REFRESH** - one press is enough. Wait for the flooding to complete before sending another REFRESH.

**Command queue gating:**
To prevent bursts, the firmware allows only **one queued/in-flight command** at a time. If a command is already pending, new commands are rejected and a `[STATUS] QUEUE_BUSY ...` line is logged.

**Boot query sequence (optional):**
At boot the firmware can queue a startup sequence with delays: REFRESH -> RSTAT -> PRD 3/10/15/140/141.
This preloads min/max/default values before first setpoint updates.
Delays are controlled by `BOOT_START_DELAY_MS` and `BOOT_CMD_GAP_MS`.

### 8.2.1 Number: Boiler Temperature Setpoint (PVAL_3_0)

Sets the boiler temperature setpoint using `{"PWR 3":<value>}`. The firmware validates the value against the boiler-provided min/max range.

**Component:** `number`

**MQTT command topic:**
- `<base>/cmd/boiler_temp` (payload is an integer, e.g. `89`)

**State topic:**
- `<base>/rx/pval_3_0` (current setpoint from boiler)

**Range handling:**
- If min/max are known (from PRD 3 0), values outside the range are rejected.
- If min/max are not known yet, the value is queued and a PRD query is triggered automatically.

### 8.2.2 Button: Boiler Temp Range (PRD 3 0)

Requests the boiler min/max/default for PVAL_3_0.

**Component:** `button`

**MQTT command topic:**
- `<base>/cmd/boiler_temp_query` (payload can be anything)

**Boiler response:**
```
{"PVAL_3_0":90,"PMIN_3_0":75,"PMAX_3_0":90,"PDEF_3_0":85}
```


### 8.2.3 Number: DHW Temperature Setpoint (PVAL_10_0)

Sets the domestic hot water setpoint using `{"PWR 10":<value>}`.

**MQTT command topic:**
- `<base>/cmd/dhw_temp` (payload integer, e.g. `53`)

**State topic:**
- `<base>/rx/pval_10_0`

**Range handling:**
- Uses `PRD 10 0` to learn min/max/default.

### 8.2.4 Number: Buffer Min Temperature Setpoint (PVAL_15_0)

Sets the minimal buffer tank temperature using `{"PWR 15":<value>}`.

**MQTT command topic:**
- `<base>/cmd/buffer_min_temp` (payload integer, e.g. `30`)

**State topic:**
- `<base>/rx/pval_15_0`

**Range handling:**
- Uses `PRD 15 0` to learn min/max/default.

### 8.2.5 Number: Circuit 2 Day Room Temperature Setpoint (PVAL_140_0)

Sets the circuit 2 day room temperature using `{"PWR 140":<value>}`.

**MQTT command topic:**
- `<base>/cmd/c2_room_temp_day` (payload float, step `0.1`, e.g. `23.1`)

**State topic:**
- `<base>/rx/pval_140_0`

**Range handling:**
- Uses `PRD 140 0` to learn min/max/default.

### 8.2.6 Number: Circuit 2 Night Room Temperature Setpoint (PVAL_141_0)

Sets the circuit 2 night room temperature using `{"PWR 141":<value>}`.

**MQTT command topic:**
- `<base>/cmd/c2_room_temp_night` (payload float, step `0.1`, e.g. `21.0`)

**State topic:**
- `<base>/rx/pval_141_0`

**Range handling:**
- Uses `PRD 141 0` to learn min/max/default.

### 8.3 Sensors: Telemetry Values

Individual sensor values (temperatures, RPM, states, etc.) are published as separate sensors.

**Component:** `sensor`

**Example: Lambda Sensor (B_Oxy1):**

```cpp
char cfgTopic[160];
snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/b_oxy1/config",
         HA_DISCOVERY_PREFIX, deviceId);

char payload[DISCOVERY_MSG_MAX];
snprintf(payload, sizeof(payload),
         "{"
         "\"name\":\"B_Oxy1\","
         "\"uniq_id\":\"%s_b_oxy1\","
         "\"stat_t\":\"%s\","
         "\"unit_of_meas\":\"% O2\","
         "\"icon\":\"mdi:gas-cylinder\","
         "\"avty\":{\"t\":\"%s\"},"
         "\"dev\":{"
         "\"ids\":[\"%s\"],"
         "\"name\":\"Centrometal Biotec-L\","
         "\"mf\":\"Centrometal\","
         "\"mdl\":\"Biotec-L WiFiBox Proxy\","
         "\"sw\":\"1.0\""
         "}"
         "}",
         deviceId, oxyTopic, availabilityTopic, deviceId);

mqttPublish(cfgTopic, payload, true);
```

**Automated sensor discovery:**

The code also supports **dynamic sensor creation** by parsing the flat JSON and publishing to individual sensor topics:

```cpp
static void parseAndPublishFlatJson(const char* jsonBuf) {
  // Parse JSON, extract key-value pairs
  // Publish each to centrometal/biotec-l/sensor/<key>
  // Example: {"B_Tk1":85} → centrometal/biotec-l/sensor/B_Tk1 = "85"
}
```

Home Assistant MQTT integration can then be configured to **automatically create sensors** for any topic matching `centrometal/biotec-l/sensor/+`.

**B_STATE throttling:**
To reduce UI churn when boiler state flips rapidly (D4-1/D4-2/D4-3, etc.), `B_STATE` publishes are throttled to every 5 seconds via `B_STATE_PUBLISH_INTERVAL_MS`.

### 8.4 Diagnostics: WiFi Status

WiFi diagnostics (IP, SSID, RSSI, Uptime) are published as sensors with **entity_category = "diagnostic"**.

This makes them appear in a separate "Diagnostics" section on the device page in HA, not mixed with regular sensors.

**Example: IP Address:**

```cpp
char cfgTopic[160];
snprintf(cfgTopic, sizeof(cfgTopic), "%s/sensor/%s/ip/config",
         HA_DISCOVERY_PREFIX, deviceId);

char payload[DISCOVERY_MSG_MAX];
snprintf(payload, sizeof(payload),
         "{"
         "\"name\":\"IP Address\","
         "\"uniq_id\":\"%s_ip\","
         "\"stat_t\":\"%s\","
         "\"ent_cat\":\"diagnostic\","  // <-- KEY: entity_category
         "\"icon\":\"mdi:ip-network\","
         "\"avty\":{\"t\":\"%s\"},"
         "\"dev\":{"
         "\"ids\":[\"%s\"],"
         "\"name\":\"Centrometal Biotec-L\","
         "\"mf\":\"Centrometal\","
         "\"mdl\":\"Biotec-L WiFiBox Proxy\","
         "\"sw\":\"1.0\""
         "}"
         "}",
         deviceId, ipTopic, availabilityTopic, deviceId);

mqttPublish(cfgTopic, payload, true);
```

**Other diagnostic sensors:**
- **SSID** (`ent_cat: "diagnostic"`, icon: `mdi:wifi`)
- **RSSI** (`ent_cat: "diagnostic"`, icon: `mdi:wifi-strength-2`, unit: `dBm`, device_class: `signal_strength`)
- **Uptime** (`ent_cat: "diagnostic"`, icon: `mdi:clock-outline`, compact text such as `10d 17h 50m`)
- **WiFiBox Online** (`binary_sensor`, `device_class: connectivity`, `ent_cat: "diagnostic"`)

`WiFiBox Online` is discovered from the retained availability topic:

```text
binary_sensor.centrometal_biotec_l_wifibox_online
```

It is `on` when `<base>/availability` is `online`, and `off` when the MQTT LWT publishes `offline`.

**Publishing interval:**
- **RSSI**: Every 60 seconds
- **IP, SSID, Uptime**: On WiFi connect and periodically while connected

### 8.5 Friendly Names and Sensor Metadata

The ESP32 uses a lookup table to provide **friendly names**, **icons**, **units**, and **device classes** for all known sensor keys.

**Metadata source:** `sensor_names.md`

**Implementation:** `SENSOR_METADATA[]` array in `main.cpp` (lines 135-181)

#### 8.5.1 How It Works

When a sensor value is received from the boiler (e.g., `{"B_Tk1":85}`), the code:

1. Parses the JSON key-value pair
2. **Looks up metadata** using `getSensorInfo(key)`
3. Publishes discovery payload with:
   - **Friendly name** (e.g., "Boiler Temperature" instead of "B_Tk1")
   - **Icon** (e.g., "mdi:thermometer")
   - **Unit** (e.g., "°C")
   - **Device class** (e.g., "temperature")

**Example discovery payload (with metadata):**

```json
{
  "name": "Boiler Temperature",
  "uniq_id": "cm_a1b2c3d4e5f6_b_tk1",
  "stat_t": "cm/biotec_l/cm_a1b2c3d4e5f6/rx/b_tk1",
  "unit_of_meas": "°C",
  "icon": "mdi:thermometer",
  "dev_cla": "temperature",
  "avty_t": "cm/biotec_l/cm_a1b2c3d4e5f6/availability",
  "pl_avail": "online",
  "pl_not_avail": "offline",
  "dev": {
    "ids": ["cm_a1b2c3d4e5f6"],
    "name": "Centrometal Biotec-L",
    "mf": "Centrometal",
    "mdl": "Biotec L",
    "sw": "wifibox-mqtt-v2.3"
  }
}
```

**Without metadata**, the sensor would appear as "B_Tk1" with no icon or unit.

#### 8.5.2 Sensor Metadata Table (Excerpt)

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_Tk1 | Boiler Temperature | °C | mdi:thermometer | temperature |
| B_Oxy1 | Lambda Sensor | % O2 | mdi:gas-cylinder | - |
| B_fan | Fan | rpm | mdi:fan | - |
| B_P1 | Boiler Pump | - | mdi:pump | - |
| B_STATE | Boiler State | - | mdi:state-machine | - |

**Full table:** See `sensor_names.md` for complete list of 37+ sensors.

#### 8.5.3 Code Implementation

**Lookup function:**

```cpp
static const SensorInfo* getSensorInfo(const char* key) {
  for (size_t i = 0; i < SENSOR_METADATA_COUNT; i++) {
    if (strcmp(SENSOR_METADATA[i].key, key) == 0) {
      return &SENSOR_METADATA[i];
    }
  }
  return nullptr; // Not found - use original key as name
}
```

**Discovery publish function (with metadata):**

```cpp
static void publishDiscoverySensorForKey(const char* originalKey, const char* sanitizedKey) {
  // Look up sensor metadata
  const SensorInfo* info = getSensorInfo(originalKey);

  // Name: use friendly name from metadata if available, otherwise original key
  const char* name = (info && info->friendlyName) ? info->friendlyName : originalKey;

  // Build discovery payload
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

  // ... device block ...
}
```

#### 8.5.4 Home Assistant Display

**Before (without friendly names):**
- Entity name: "B_Tk1"
- No icon
- No unit
- Generic sensor

**After (with friendly names):**
- Entity name: "Boiler Temperature"
- Icon: 🌡️ (thermometer)
- Unit: °C
- Device class: Temperature (with proper graphs/history)

**Result:** Much better UX in Home Assistant!

#### 8.5.5 Adding New Sensors

When new sensors are discovered from the boiler:

1. **Add to `sensor_names.md`** (appropriate section)
2. **Update `SENSOR_METADATA[]`** in `main.cpp` (lines 135-181):
   ```cpp
   {"B_NewSensor", "My New Sensor", "kW", "mdi:flash", nullptr},
   ```
3. **Rebuild and upload** firmware (via OTA)
4. **Reload MQTT integration** in HA or delete old entity

**Note:** Sensors without metadata will still work, but will use the original key as the name (e.g., "B_NewSensor").

---

## 9) Non-Blocking WiFi and MQTT Reconnect

### 9.1 Critical Requirement

**The Serial2 processing (RS485/UART with boiler) must NEVER be blocked.**

If WiFi/MQTT operations block the main loop for too long:
- Handshake fails → E29 error
- Poll heartbeat is missed → Connection reset
- Serial2 RX buffer overflows → Packet loss

### 9.2 Implementation Strategy

#### WiFi Reconnect (Non-Blocking)

```cpp
static void wifiCheckAndReconnect() {
  const bool wifiUp = (WiFi.status() == WL_CONNECTED);

  if (wifiUp && !wifiWasConnected) {
    // Just connected
    wifiWasConnected = true;
    Serial.println("WiFi connected!");
    Serial.print("  IP: ");
    Serial.println(WiFi.localIP());
    Serial.print("  SSID: ");
    Serial.println(WiFi.SSID());
    Serial.print("  RSSI: ");
    Serial.println(WiFi.RSSI());

    // Publish WiFi diagnostics
    publishWifiDiagnostics();
  }

  if (!wifiUp) {
    wifiWasConnected = false;

    // Non-blocking reconnect attempt (max once every 10 seconds)
    const uint32_t now = millis();
    if (now - lastWifiAttemptMs >= WIFI_RECONNECT_INTERVAL) {
      lastWifiAttemptMs = now;
      Serial.println("WiFi reconnecting...");
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      // WiFi.begin() is non-blocking! Connection happens in background
    }
  }
}
```

**Key points:**
- `WiFi.begin()` is **non-blocking** — returns immediately
- Connection attempt happens in background
- We only retry every **10 seconds** (configurable via `WIFI_RECONNECT_INTERVAL`)
- If WiFi is down, we simply skip MQTT operations and continue processing Serial2

#### MQTT Reconnect (Non-Blocking)

```cpp
static void mqttCheckAndReconnect() {
  const bool wifiUp = (WiFi.status() == WL_CONNECTED);
  if (!wifiUp) {
    mqttWasConnected = false;
    return; // Can't connect MQTT without WiFi
  }

  const bool mqttUp = mqttClient.connected();

  if (mqttUp && !mqttWasConnected) {
    // Just connected
    mqttWasConnected = true;
    Serial.println("MQTT connected!");

    mqttPublish(statusTopic, "online", true);
    mqttClient.subscribe(cmdTopic);
    mqttClient.subscribe(cmdRefreshTopic);

    publishDiscoveryMessages();
  }

  if (!mqttUp) {
    mqttWasConnected = false;

    // Non-blocking reconnect attempt (max once every 5 seconds)
    const uint32_t now = millis();
    if (now - lastMqttAttemptMs >= MQTT_RECONNECT_INTERVAL) {
      lastMqttAttemptMs = now;
      Serial.println("MQTT reconnecting...");

      if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS,
                             statusTopic, 1, true, "offline")) {
        // Connection succeeded immediately
        Serial.println("MQTT connected!");
        mqttWasConnected = true;
        mqttPublish(statusTopic, "online", true);
        mqttClient.subscribe(cmdTopic);
        mqttClient.subscribe(cmdRefreshTopic);
        publishDiscoveryMessages();
      } else {
        // Connection failed, will retry on next interval
        Serial.print("MQTT connect failed, rc=");
        Serial.println(mqttClient.state());
      }
    }
  }
}
```

**Key points:**
- MQTT reconnect only attempted if WiFi is up
- Reconnect limited to once every **5 seconds** (configurable)
- Discovery messages are re-published after reconnect (in case broker restarted)
- Subscriptions are re-established after reconnect
- Broker reachability probe (short TCP connect) gates `mqtt.connect()`, with exponential backoff and status logs ("MQTT broker unreachable" / "MQTT disconnected")

#### Current v2.3 MQTT behavior

Firmware `wifibox-mqtt-v2.3` uses a more aggressive reconnect sequence immediately after boot or WiFi recovery:

- first MQTT attempt is immediate when WiFi is available
- retry interval is shortened during the first recovery window, then returns to normal spacing
- MQTT keepalive and socket timeout are configured to avoid long blocking waits
- Home Assistant discovery is not published in one large burst; it is staged after MQTT connect
- discovery metadata is rebuilt from the original sensor keys, so sanitized keys such as `b_tak1_1` keep the correct name, unit, device class and `state_class`
- the retained availability topic drives `binary_sensor.centrometal_biotec_l_wifibox_online`

#### MQTT Loop

```cpp
static void mqttLoopNonBlocking() {
  wifiCheckAndReconnect();
  mqttCheckAndReconnect();

  if (mqttClient.connected()) {
    mqttClient.loop(); // Process incoming MQTT messages (non-blocking)
  }

  // Periodic tasks
  const uint32_t now = millis();

  // Publish RSSI every 60 seconds
  if (WiFi.status() == WL_CONNECTED) {
    if (now - lastRssiPublishMs >= RSSI_PUBLISH_INTERVAL) {
      lastRssiPublishMs = now;
      publishRssi();
      publishUptime();
    }
  }
}
```

### 9.3 Main Loop Priority

The `loop()` function processes tasks in strict priority order:

```cpp
void loop() {
  // PRIORITY 1: Serial2 (RS485/UART with boiler) — MUST NEVER BE BLOCKED!
  while (Serial.available()) handleConsoleChar((char)Serial.read());
  while (Serial2.available()) processByte(Serial2.read(), rx);

  // PRIORITY 2: OTA updates (short, non-blocking)
  ArduinoOTA.handle();

  // PRIORITY 3: MQTT / WiFi maintenance (non-blocking)
  mqttLoopNonBlocking();
}
```

**Why this order:**
1. **Serial2 first**: If we don't process incoming boiler packets immediately, the RX buffer overflows
2. **OTA second**: `ArduinoOTA.handle()` is very fast when no update is in progress
3. **MQTT last**: Can tolerate delays without breaking protocol

---

## 10) Bi-Directional Sniffing

### 10.1 Purpose

The ESP32 can operate in two modes:

1. **WiFiBox Replacement** (active): ESP32 sends commands to boiler
2. **Sniffer** (passive): ESP32 monitors traffic between original WiFiBox and boiler

When sniffing, we want to see:
- **MB→BOX**: Boiler telemetry (what the boiler sends to the WiFiBox)
- **BOX→MB**: Commands (what the WiFiBox sends to the boiler, e.g., from web portal)

### 10.2 Packet Direction Detection

Packets are distinguished by their header:

- **MB→BOX**: Starts with `0x80 0x71`
- **BOX→MB**: Starts with `0x71 0x80`

### 10.3 Payload Offset Difference

**Critical finding:** The two directions have different header structures.

**MB→BOX header** (3 bytes):
```
[pktType][seqHi][seqLo]
```

**BOX→MB header** (5 bytes):
```
[pktType][seqHi][seqLo][0x1F][0x39]
```

This means:
- MB→BOX: Payload starts at `pkt[10]` (after `80 71 LEN CRC32(4) [3-byte header]`)
- BOX→MB: Payload starts at `pkt[12]` (after `71 80 LEN CRC32(4) [5-byte header]`)

### 10.4 Implementation

```cpp
static void handleFrame(const uint8_t* pkt, int len) {
  if (len < 12) return;

  // Detect direction
  enum Dir : uint8_t { MB2BOX=0, BOX2MB=1, UNKNOWN=2 };
  Dir dir = UNKNOWN;

  if (pkt[0] == 0x80 && pkt[1] == 0x71) dir = MB2BOX;
  else if (pkt[0] == 0x71 && pkt[1] == 0x80) dir = BOX2MB;
  else return;

  uint8_t LEN = pkt[2];
  if (len < LEN + 9) return;

  uint8_t pktType = (dir == MB2BOX) ? pkt[7] : pkt[7];

  // Extract payload
  const uint8_t* payload;
  int payloadLen;

  if (dir == MB2BOX) {
    payload = &pkt[10];  // 3-byte header
    payloadLen = (int)LEN - 3;
  } else { // BOX2MB
    payload = &pkt[12];  // 5-byte header [pktType][seqHi][seqLo][1F][39]
    payloadLen = (int)LEN - 5;
  }

  // Check if payload is printable JSON
  bool printable = true;
  for (int i = 0; i < payloadLen; i++) {
    uint8_t c = payload[i];
    if (c == 0 || (c < 32 && c != '\n' && c != '\r' && c != '\t')) {
      printable = false;
      break;
    }
  }

  if (printable) {
    char jsonBuf[512];
    memcpy(jsonBuf, payload, payloadLen);
    jsonBuf[payloadLen] = '\0';

    // Filter out handshake messages (containing '~')
    if (strchr(jsonBuf, '~') != nullptr) {
      return; // Don't print handshake/config messages
    }

    // Print to Serial with direction tag
    Serial.print(dir == MB2BOX ? "RX(MB->BOX) " : "RX(BOX->MB) ");
    Serial.println(jsonBuf);

    // Publish to MQTT ONLY for MB→BOX (boiler responses)
    // BOX→MB commands are NOT published to MQTT (only shown in Serial)
    if (dir == MB2BOX) {
      mqttPublish(rxJsonTopic, jsonBuf, false);
      mqttPublishInt(lastRxTopic, (int)millis(), false);
      parseAndPublishFlatJson(jsonBuf);
    }
  }

  // ... ACK/POLL handling ...
}
```

### 10.5 Why BOX→MB is Serial-Only

**User requirement:** See commands from web portal in Serial Monitor, but **do not publish them to MQTT**.

**Reason:**
- MQTT should only carry "ground truth" from the boiler (MB→BOX)
- Commands from external sources (web portal) are logged for debugging/learning, but not treated as state

**Example output in Serial Monitor:**

```
RX(MB->BOX) {"B_Tk1":82,"B_fan":1850}
RX(BOX->MB) {"PWR 99":1}
RX(MB->BOX) {"PVAL_99_0":1,"K1B_onOff":1}
TX {"PWR 129":1}
RX(MB->BOX) {"PVAL_129_0":1,"K2B_onOff":1}
```

This shows:
- Boiler sent `B_Tk1` and `B_fan` telemetry
- Web portal sent `PWR 99:1` command (via original WiFiBox)
- Boiler confirmed with `PVAL_99_0:1`
- ESP32 sent `PWR 129:1` command
- Boiler confirmed with `PVAL_129_0:1`

---

## 11) Arduino OTA Updates

### 11.1 Why OTA

After the first USB upload, the ESP32 is typically installed in a location that's hard to access (e.g., near the boiler). OTA (Over-The-Air) updates allow firmware updates over WiFi without physical access.

### 11.2 PlatformIO Configuration

In `platformio.ini`:

```ini
[env:esp32dev]
platform = espressif32
board = esp32dev
framework = arduino

monitor_speed = 115200

lib_deps =
    knolleary/PubSubClient@^2.8

; OTA settings
upload_protocol = espota
upload_port = 192.168.1.50  ; Replace with your ESP IP address
```

**Note:** For the **first upload**, comment out the OTA lines and upload via USB. After that, uncomment and use OTA.

### 11.3 Code Setup

```cpp
#include <ArduinoOTA.h>

static const char* OTA_HOSTNAME = "ESP-biotec-l-wifibox";

void setup() {
  // ... WiFi setup ...

  // OTA setup
  ArduinoOTA.setHostname(OTA_HOSTNAME);

  ArduinoOTA.onStart([]() {
    String type;
    if (ArduinoOTA.getCommand() == U_FLASH) {
      type = "sketch";
    } else { // U_SPIFFS
      type = "filesystem";
    }
    Serial.println("OTA: Start updating " + type);
  });

  ArduinoOTA.onEnd([]() {
    Serial.println("\nOTA: End");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    Serial.printf("OTA Progress: %u%%\r", (progress / (total / 100)));
  });

  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
    else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
    else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
    else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
    else if (error == OTA_END_ERROR) Serial.println("End Failed");
  });

  ArduinoOTA.begin();
  Serial.println("OTA ready");
}

void loop() {
  // ... Serial2 processing ...

  ArduinoOTA.handle(); // Must be called regularly (non-blocking when no update)

  // ... MQTT loop ...
}
```

### 11.4 OTA Update Process

1. **Verify ESP32 is online**: Check Serial Monitor or ping `<ESP_IP>`
2. **Update `upload_port` in `platformio.ini`** to match ESP32 IP (if it changed)
3. **Make code changes** in `main.cpp`
4. **Build and upload**:
   - Click "Upload" button in PlatformIO
   - Or run: `pio run -t upload`
5. **Monitor progress**: You'll see OTA progress in console
6. **ESP32 reboots** automatically after successful upload

**Important:**
- Ensure the boiler is **not in active operation** during OTA (user requirement)
- OTA uses WiFi, so it won't work if WiFi is down
- If OTA fails, you can always fall back to USB upload
- The watchdog is fed during OTA progress so a long upload should not trigger a reset in the middle of flashing
- PlatformIO `espota.py` can sometimes time out while waiting for the final response even after the firmware has booted; verify with `/api/state` or the web page before retrying

---

### 11.5 Status LED (NeoPixel)

For ESP32‑S3‑DevKitC‑1 (N16R8), the onboard NeoPixel on **GPIO48** is used as a status LED.

**Status priority (highest first):**

1. **OTA in progress**: **blue blink** (fast) while upload is running
2. **WiFi down**: **red blink**
3. **MQTT down**: **orange blink**
4. **OK**: **green blink** 1s on / 1s off (not solid)

**Notes:**
- Boiler error/warning codes (keys starting with `E`/`W`) are **not** shown on the LED.
- Brightness is controlled by `LED_BRIGHTNESS` (0–255). Current default: **255** (max).

---

## 12) First Upload and Workflow

### 12.1 Initial Setup

1. **Clone/download the project**
2. **Open in VS Code with PlatformIO**
3. **Comment out OTA settings in `platformio.ini` for the first USB upload**:
   ```ini
   ; upload_protocol = espota
   ; upload_port = 192.168.1.50
   ```

4. **Connect ESP32 via USB**

5. **Upload firmware**:
   - Click "Upload" button in PlatformIO
   - Wait for upload to complete

6. **Open Serial Monitor** (115200 baud)

7. **Configure WiFi/MQTT from setup AP**:
   - Connect to AP `Centrometal-WiFiBox-Setup`
   - Open `http://192.168.4.1/`
   - Use `Scan WiFi` or type SSID manually
   - Enter WiFi and MQTT settings
   - Run `Test WiFi/MQTT`
   - Save and reboot

8. **Verify normal startup**:
   ```
   Centrometal WiFiBox Proxy - MQTT + HA Discovery + BiDir Sniff
   OTA ready
   WiFi reconnecting...
   WiFi connected!
     IP: <ESP_IP>
     SSID: <WIFI_SSID>
     RSSI: -45
   MQTT reconnecting...
   MQTT connected!
   Discovery messages published.
   ```

9. **Note the IP address** (you'll need it for OTA uploads)

10. **Edit `platformio.ini`** with the ESP32 IP:
    ```ini
    upload_protocol = espota
    upload_port = <ESP_IP>
    ```

11. **From now on, use OTA for updates** (no USB needed)

### 12.2 Home Assistant Discovery

1. **Go to Settings → Devices & Services → MQTT**
2. **You should see a new device**: "Centrometal Biotec-L"
3. **Click on it** to see all entities:
   - Switches: PWR 99, PWR 129
   - Button: Refresh
   - Sensors: (any telemetry values received)
   - Diagnostics: IP Address, SSID, RSSI, Uptime

### 12.3 Testing Commands

1. **Toggle PWR 99 switch** in Home Assistant
2. **Watch Serial Monitor**:
   ```
   MQTT RX: {"PWR 99":1}
   Will send {"PWR 99":1} on next POLL
   TX {"PWR 99":1}
   RX(MB->BOX) {"PVAL_99_0":1,"K1B_onOff":1}
   Cmd {"PWR 99":1} confirmed OK
   ```
3. **Switch state updates** in HA to reflect boiler confirmation

### 12.4 Normal Operation

- **Serial Monitor** shows:
  - Boiler telemetry: `RX(MB->BOX) {...}`
  - Commands sent: `TX {...}`
  - WiFi status updates
  - MQTT connection status

- **Home Assistant** shows:
  - Live sensor values (temperatures, fan, pumps, etc.)
  - Switch states (PWR 99, PWR 129)
  - WiFi diagnostics

- **MQTT broker** (can be monitored with MQTT Explorer):
  - `centrometal/biotec-l/status` → "online"
  - `centrometal/biotec-l/sensor/*` → Individual sensor values

---

## 13) Troubleshooting

### 13.1 E29 Error on Boiler

**Symptom:** Boiler shows E29 error, loses connection with ESP32

**Causes:**
- WiFi/MQTT code is blocking Serial2 processing
- Poll heartbeat is missed (ESP32 not responding to 0x0B packets)
- Command sent outside POLL phase
- Incorrect packet structure (CRC/checksum mismatch)

**Fixes:**
- Ensure `loop()` processes Serial2 first (highest priority)
- Verify `mqttLoopNonBlocking()` is truly non-blocking (no `delay()` calls)
- Check that poll replies are being sent
- Monitor Serial output for "POLL-reply sent" messages

### 13.2 WiFi Not Connecting

**Symptom:** Serial shows "WiFi reconnecting..." repeatedly

**Fixes:**
- Verify SSID and password in code
- Check WiFi signal strength (move ESP32 closer to router)
- Check router DHCP settings (ensure IPs available)
- Try fixed IP instead of DHCP:
  ```cpp
  WiFi.config(IPAddress(192,168,64,100),
              IPAddress(192,168,64,1),
              IPAddress(255,255,255,0));
  ```

### 13.3 MQTT Not Connecting

**Symptom:** WiFi connects, but MQTT shows "connect failed, rc=-2" (or other error codes)

**Error codes:**
- `-4`: MQTT_CONNECTION_TIMEOUT (broker unreachable)
- `-3`: MQTT_CONNECTION_LOST
- `-2`: MQTT_CONNECT_FAILED (network issue)
- `1`: MQTT_CONNECT_BAD_PROTOCOL
- `2`: MQTT_CONNECT_BAD_CLIENT_ID
- `4`: MQTT_CONNECT_BAD_CREDENTIALS (wrong username/password)
- `5`: MQTT_CONNECT_UNAUTHORIZED

**Fixes:**
- Verify broker IP, port, username, password
- Test broker with `mosquitto_sub`:
  ```bash
  mosquitto_sub -h 192.168.x.x -p 1883 -u YOUR_MQTT_USER -P password -t test
  ```
- Check broker logs: `sudo journalctl -u mosquitto -f`
- Ensure broker allows anonymous=false and password_file is correct

### 13.4 Entities Not Appearing in Home Assistant

**Symptom:** MQTT connects, but no entities in HA

**Fixes:**
1. **Check MQTT integration is enabled** in HA (Settings → Integrations → MQTT)
2. **Listen to discovery topics** in HA Developer Tools → MQTT:
   - Topic: `homeassistant/#`
   - You should see config messages when ESP32 connects
3. **Check discovery prefix** matches HA configuration:
   - Default HA prefix: `homeassistant`
   - Code uses: `#define HA_DISCOVERY_PREFIX "homeassistant"`
4. **Reload MQTT integration**:
   - Settings → Devices & Services → MQTT → "..." → Reload
5. **Delete and re-publish discovery**:
   - Restart ESP32 (forces re-publish of discovery messages)

### 13.5 Switch Shows Wrong State (PWR 99 Issue)

**Symptom:** Switch entity exists, but shows "unavailable" or wrong state

**Cause:** Stale entity from previous code version

**Fix:**
1. **Delete the entity**:
   - Settings → Devices & Services → MQTT → Centrometal Biotec-L
   - Click on "PWR 99" entity
   - Click "..." → Delete
2. **Reload MQTT integration**:
   - Settings → Devices & Services → MQTT → "..." → Reload
3. **Restart ESP32**:
   - Power cycle or press reset button
4. **Entity should reappear** with correct configuration

**Alternative:** User reported "samo od sebe se je popravlo" (it fixed itself automatically) after waiting a few minutes. HA sometimes takes time to process discovery updates.

### 13.6 Commands Not Working

**Symptom:** Toggle switch in HA, but boiler doesn't respond

**Debug steps:**
1. **Check Serial Monitor for MQTT RX**:
   ```
   MQTT RX: {"PWR 99":1}
   ```
   If missing → MQTT subscription problem

2. **Check command is queued**:
   ```
   Will send {"PWR 99":1} on next POLL
   ```
   If missing → Command parsing problem

3. **Check command is sent on POLL**:
   ```
   TX {"PWR 99":1}
   ```
   If missing → POLL not happening (E29 likely)

4. **Check boiler confirmation**:
   ```
   RX(MB->BOX) {"PVAL_99_0":1,"K1B_onOff":1}
   Cmd {"PWR 99":1} confirmed OK
   ```
   If missing → Boiler rejected command (check CRC/checksum)

### 13.7 OTA Upload Fails

**Symptom:** PlatformIO shows "Error: No answer from device"

**Fixes:**
- Verify ESP32 is online: `ping <ESP_IP>`
- Check `upload_port` matches ESP32 IP
- Ensure ESP32 is not stuck in loop (Serial Monitor shows activity)
- Check firewall/network (OTA uses port 3232)
- If all else fails, use USB upload as fallback
- If upload reaches 100% but PlatformIO reports no final answer, check the web UI or `/api/state`; the firmware may already be running

---

## 14) Topics Reference

### 14.1 Topic List

Current firmware `wifibox-mqtt-v2.3` uses this base topic:

```text
cm/biotec_l/<deviceId>
```

| Topic | Direction | Retained | Purpose |
|-------|-----------|----------|---------|
| `<base>/availability` | ESP32 -> MQTT | Yes | Device availability (`online`/`offline`) and HA online binary sensor |
| `<base>/rx/<key>` | ESP32 -> MQTT | Yes | Individual boiler values from MB->BOX packets |
| `<base>/rx/pwr99` | ESP32 -> MQTT | Yes | 1st heating circuit confirmed state |
| `<base>/rx/pwr129` | ESP32 -> MQTT | Yes | 2nd heating circuit confirmed state |
| `<base>/tx` | ESP32 -> MQTT | No | Raw JSON sent to boiler (BOX->MB packets) |
| `<base>/cmd/pwr99` | HA/Web -> ESP32 | No | 1st heating circuit toggle command (`PWR 99`) |
| `<base>/cmd/pwr129` | HA/Web -> ESP32 | No | 2nd heating circuit toggle command (`PWR 129`) |
| `<base>/cmd/refresh` | HA/Web -> ESP32 | No | Refresh values command |
| `<base>/cmd/rstat` | HA/Web -> ESP32 | No | Read statistics command |
| `<base>/cmd/reset` | HA/Web -> ESP32 | No | Reboot ESP command |
| `<base>/cmd/<setpoint>` | HA/Web -> ESP32 | No | Setpoint writes, depending on discovered command entity |
| `<base>/status/ip` | ESP32 -> MQTT | Yes | ESP32 IP address |
| `<base>/status/ssid` | ESP32 -> MQTT | Yes | Connected WiFi SSID |
| `<base>/status/rssi` | ESP32 -> MQTT | Yes | WiFi signal strength (dBm) |
| `<base>/status/uptime_s` | ESP32 -> MQTT | Yes | Uptime text, e.g. `10d 17h 50m` |

Legacy topic names below are kept only as historical reference for older firmware notes:

| Topic | Direction | Retained | Purpose |
|-------|-----------|----------|---------|
| `centrometal/biotec-l/status` | ESP32 → MQTT | Yes | Device availability ("online"/"offline") |
| `centrometal/biotec-l/tx` | ESP32 → MQTT | No | Raw JSON sent to boiler (BOX→MB packets) |
| `centrometal/biotec-l/cmd` | HA → ESP32 | No | Command input (switch payloads) |
| `centrometal/biotec-l/cmd_refresh` | HA → ESP32 | No | Refresh button command |
| `centrometal/biotec-l/cmd/boiler_temp` | HA → ESP32 | No | Boiler temp setpoint (payload integer, 75-90) |
| `centrometal/biotec-l/cmd/boiler_temp_query` | HA → ESP32 | No | Query PRD 3 0 (min/max/default) |
| `centrometal/biotec-l/last_tx` | ESP32 → MQTT | No | Timestamp (ms) of last TX |
| `centrometal/biotec-l/wifi/ip` | ESP32 → MQTT | No | ESP32 IP address |
| `centrometal/biotec-l/wifi/ssid` | ESP32 → MQTT | No | Connected WiFi SSID |
| `centrometal/biotec-l/wifi/rssi` | ESP32 → MQTT | No | WiFi signal strength (dBm) |
| `centrometal/biotec-l/wifi/uptime` | ESP32 → MQTT | No | Legacy uptime topic from older firmware |
| `centrometal/biotec-l/sensor/<key>` | ESP32 → MQTT | No | Individual sensor values (dynamic) |

### 14.2 Discovery Topics

Current v2.1 discovery topics:

| Entity Type | Config Topic | Purpose |
|-------------|--------------|---------|
| Binary sensor | `homeassistant/binary_sensor/<deviceId>/online/config` | WiFiBox Online connectivity diagnostic |
| Switch | `homeassistant/switch/<deviceId>/pwr99/config` | PWR 99 / 1st heating circuit control |
| Switch | `homeassistant/switch/<deviceId>/pwr129/config` | PWR 129 / 2nd heating circuit control |
| Button | `homeassistant/button/<deviceId>/refresh/config` | Refresh values command |
| Button | `homeassistant/button/<deviceId>/rstat/config` | Read statistics command |
| Sensor | `homeassistant/sensor/<deviceId>/ip/config` | IP address diagnostic |
| Sensor | `homeassistant/sensor/<deviceId>/ssid/config` | SSID diagnostic |
| Sensor | `homeassistant/sensor/<deviceId>/rssi/config` | RSSI diagnostic |
| Sensor | `homeassistant/sensor/<deviceId>/uptime/config` | Uptime diagnostic |
| Sensor | `homeassistant/sensor/<deviceId>/<key>/config` | Dynamic boiler sensors |

Legacy discovery examples below are kept only as historical reference:

| Entity Type | Config Topic | Purpose |
|-------------|--------------|---------|
| Switch | `homeassistant/switch/ESP_biotec_l_wifibox/pwr_99/config` | PWR 99 control |
| Switch | `homeassistant/switch/ESP_biotec_l_wifibox/pwr_129/config` | PWR 129 control |
| Button | `homeassistant/button/ESP_biotec_l_wifibox/refresh/config` | REFRESH command |
| Sensor | `homeassistant/sensor/ESP_biotec_l_wifibox/ip/config` | IP address diagnostic |
| Sensor | `homeassistant/sensor/ESP_biotec_l_wifibox/ssid/config` | SSID diagnostic |
| Sensor | `homeassistant/sensor/ESP_biotec_l_wifibox/rssi/config` | RSSI diagnostic |
| Sensor | `homeassistant/sensor/ESP_biotec_l_wifibox/uptime/config` | Uptime diagnostic |
| Sensor | `homeassistant/sensor/ESP_biotec_l_wifibox/last_tx/config` | Last TX timestamp |

**Note:** Discovery topics are published with **retained=true**, so they persist in the broker and survive restarts. In v2.1 the discovery replay is staged after reconnect, which avoids a burst that could disturb the boiler serial/heartbeat timing.

---

## 15) Home Assistant Dashboard Card

### 15.1 Overview

A pre-configured **picture-elements** dashboard card is available in [`Home_Assistant_Dashboard_Card/HA_card.yaml`](Home_Assistant_Dashboard_Card/HA_card.yaml). This card provides a visual schematic interface for monitoring and controlling the Centrometal Biotec-L boiler.

An additional **commands/diagnostics** card is available in [`Home_Assistant_Dashboard_Card/card2.yaml`](Home_Assistant_Dashboard_Card/card2.yaml), which lists all command entities and diagnostic sensors in a simple entities card.

### 15.2 Card Type

**Type:** `picture-elements`

The card uses a background image (`biotecL-template.png`) with overlaid elements (temperatures, animations, switches) positioned at specific coordinates.

### 15.3 Card Features

#### Visual Elements

1. **Background Image** — Schematic diagram of heating system
   - Shows boiler, buffer tank, firebox, DHW, and piping

2. **PWR Control Switches** (top left) — Toggle heating circuits
   - PWR 99 - 1st heating circuit (On/Off)
   - PWR 129 - 2nd heating circuit (On/Off)

3. **Temperature Labels** — Real-time temperatures at key locations
   - **Buffer Tank:** Up (45%), Down (84%)
   - **Boiler:** Center of boiler body
   - **Firebox:** Bottom left
   - **Flue Gas & Lambda:** Top left (small text)
   - **Outdoor:** Top center
   - **Mixer:** Bottom center
   - **Domestic Hot Water (DHW):** Right side

4. **Air Flow Indicators**
   - Primary air flow engine (%)
   - Secondary air flow engine (%)

5. **Fan Animation & RPM** — Animated GIF when fan is running
   - **Animated:** When B_fan > 0 (fan running)
   - **Static:** When B_fan = 0 (fan off)
   - **RPM Label:** Below fan image

6. **Glow Animation** — Red glow image when firebox active
   - Shows when B_zar = 1

7. **Pump Animation** — Rotating pump icon when pump active
   - Shows when B_P1 = 1

8. **Boiler State Indicator** (bottom right)
   - **State label:** Current boiler state (D4-1, GLW2, etc.)
   - **Play animation:** When state is D4-1/D4-2/D4-3/D4-4
   - **Pause icon:** When state is GLW2

9. **WiFiBox Online Indicator** (top right)
   - Uses `binary_sensor.centrometal_biotec_l_wifibox_online`
   - Green when the retained availability topic is `online`
   - Red when the device is offline/unavailable
   - Size is controlled with `--mdc-icon-size` on both green and red conditional icon elements; `font-size` does not reliably resize Home Assistant icons

10. **3-Day Weather Forecast** (top right area)
    - Uses `weather.forecast_home`
    - Embedded as a Home Assistant `weather-forecast` card via `custom:hui-element`
    - Shows a compact daily forecast with icon and temperatures
    - `card_mod` can make the background more transparent

### 15.3 Installation Instructions

#### Option 1: Using the UI (Recommended)

1. **Open your Home Assistant dashboard** in edit mode (click three dots → Edit Dashboard)

2. **Add a new card:**
   - Click "Add Card" button
   - Scroll down and select "Manual" (or "Manual Card" / "YAML Card")

3. **Copy the configuration:**
   - Open `Home_Assistant_Dashboard_Card/HA_card.yaml` in a text editor
   - Copy the entire YAML configuration

4. **Paste into the card editor:**
   - Paste the YAML into the card configuration editor
   - Click "Save"

5. **Position the card:**
   - Drag and drop to desired location on your dashboard
   - Click "Done" to exit edit mode

#### Option 2: Using YAML Dashboard Configuration

If you're using YAML mode for your entire dashboard:

1. Open your dashboard YAML file (e.g., `ui-lovelace.yaml`)
2. Add the card configuration under the appropriate view
3. Reload the dashboard

Example:
```yaml
views:
  - title: Heating
    path: heating
    cards:
      # ... paste the card configuration here ...
```

### 15.4 Customization

#### Adjusting Entity IDs

If your device was auto-discovered with a different name, you'll need to adjust entity IDs:

1. **Find your device ID:**
   - Go to Settings → Devices & Services → MQTT
   - Find "Centrometal Biotec-L" device
   - Click on any entity and note the entity ID format
   - Example: `sensor.esp_biotec_l_wifibox_b_tk1`

2. **Replace entity IDs:**
   - The default device ID is `esp_biotec_l_wifibox`
   - Use Find & Replace to update all entity IDs if different

#### Adjusting Weather Placement

The weather forecast block in `HA_card.yaml` is the `custom:hui-element` card that wraps `card_type: weather-forecast`.

Useful properties:
- `left` moves it left/right
- `top` moves it up/down
- `width` changes the card width
- `transform: translate(-50%, -50%) scale(...)` changes the visual size
- `card_mod` `background: rgba(...)` controls transparency

#### Removing Unwanted Sections

If you don't need certain sections (e.g., Third Pump), simply delete that card from the `vertical-stack`:

```yaml
type: vertical-stack
cards:
  - type: entities
    title: 🔥 Centrometal Biotec-L
    # ... keep this ...

  # - type: entities          <-- Delete entire card section
  #   title: 💧 Pumps         <-- including this
  #   entities:               <-- and this
  #     - entity: ...         <-- and all entities
```

#### Alternative Layouts

The `HA_card.yaml` file includes commented alternative layouts at the bottom:

- **Compact Grid Layout** — 3-column glance card for quick status
- **Gauge Cards** — Visual gauges for temperature sensors with color-coded severity

Uncomment these sections to try different visualizations.

### 15.5 Card Appearance

The card uses:
- **Icons** from Material Design Icons (mdi:*)
- **Entity categories** to separate diagnostics from main sensors
- **Dividers** to group related entities
- **Descriptive names** from the sensor metadata system

### 15.6 Troubleshooting

**Problem:** Some entities show as "unavailable"

**Solution:**
- Wait for sensors to receive first data from boiler
- Press the REFRESH button to update all values
- Check MQTT topics in MQTT Explorer to verify data is being published

**Problem:** Entity IDs don't match

**Solution:**
- Check the actual entity IDs in Settings → Devices & Services → MQTT
- Replace `esp_biotec_l_wifibox` with your actual device ID in the YAML

**Problem:** Card looks wrong or doesn't render

**Solution:**
- Check YAML syntax (indentation must be exact)
- Ensure all entity IDs exist in your system
- Check browser console for errors (F12 → Console tab)

### 15.7 Mobile View

The card is responsive and works on mobile devices. For better mobile experience:

- Use the built-in Home Assistant mobile app
- Collapse sections you don't need to check frequently
- Consider creating a separate "Quick View" dashboard with only the Glance card

---

## Conclusion

This MQTT integration provides:

✅ **Local-only operation** (no cloud dependency)
✅ **Home Assistant auto-discovery** (zero manual YAML configuration)
✅ **Pre-configured dashboard card** (ready-to-use UI in `HA_card.yaml`)
✅ **Friendly sensor names** (descriptive names, icons, units, device classes)
✅ **Non-blocking WiFi/MQTT** (no E29 errors, stable boiler protocol)
✅ **Bi-directional sniffing** (learn new commands from web portal)
✅ **OTA updates** (remote firmware updates via PlatformIO)
✅ **WiFi diagnostics** (IP, SSID, RSSI, uptime in compact text format)
✅ **Command confirmation** (switches show real boiler state, not optimistic)

The system is production-ready and has been tested with:
- Centrometal Biotec-L boiler
- ESP32 DevKit
- Mosquitto MQTT broker
- Home Assistant 2025.11.3

For sensor definitions and metadata, see [`sensor_names.md`](sensor_names.md).
For dashboard card configuration, see [`Home_Assistant_Dashboard_Card/HA_card.yaml`](Home_Assistant_Dashboard_Card/HA_card.yaml).

---

**Author:** Project developed 2025-12-18
**License:** Educational/Personal Use
**Support:** See GitHub issues or Centrometal community forums
