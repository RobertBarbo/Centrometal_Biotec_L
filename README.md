# Centrometal Biotec-L ESP32 WiFiBox Proxy

ESP32-S3 WiFiBox proxy/replacement for a Centrometal Biotec-L boiler.

The firmware speaks the local boiler serial protocol, keeps the boiler heartbeat alive, publishes telemetry to MQTT, and exposes Home Assistant entities through MQTT discovery.

> Safety note: this project controls heating equipment. Test changes carefully, keep the boiler protocol timing as the first priority, and do not send commands outside the POLL reply window.

## Features

- Replaces or proxies the original Centrometal WiFiBox on the boiler serial bus.
- Sniffs and forwards boiler telemetry, then publishes it to MQTT for Home Assistant.
- Injects commands only on POLL frames (PWR 99, PWR 129, REFRESH, RSTAT, boiler temp setpoint).
- Uses Home Assistant auto-discovery for sensors, switches, buttons, numbers, and diagnostics.
- Adds a lightweight local web status page at `/` and a manual web serial log at `/log`.
- Supports OTA updates and NTP time for log timestamps.
- Stores WiFi/MQTT settings in ESP32 NVS and provides a setup AP when configuration is missing.
- Optional status LED (NeoPixel) for WiFi/MQTT/OTA states.

Current firmware discovery version: `wifibox-mqtt-v2.3`.

## Project Layout

```text
.
|-- src/main.cpp
|-- platformio.ini
|-- MQTT.md
|-- Send_Commands.md
|-- sensor_names.md
|-- CHANGELOG.md
|-- ROADMAP.md
|-- SECURITY.md
|-- Agent.md
|-- Centrometal_WiFiBox_Project_Notes_EN.md
|-- Home_Assistant_Dashboard_Card/
|   |-- HA_card.yaml
|   |-- card2.yaml
|   `-- README.md
`-- GITHUB_PUBLISH_CHECKLIST.md
```

## Main Docs

- `MQTT.md` - MQTT topics, HA discovery, and behavior details.
- `Send_Commands.md` - known boiler commands and confirmation values.
- `sensor_names.md` - sensor metadata used for MQTT discovery.
- `CHANGELOG.md` - version history and notable changes.
- `ROADMAP.md` - possible future versions and upgrade ideas.
- `Agent.md` - handoff notes for a future AI/coding agent.
- `Centrometal_WiFiBox_Project_Notes_EN.md` - protocol reverse engineering notes.
- `GITHUB_PUBLISH_CHECKLIST.md` - things to check before publishing this repository.
- `SECURITY.md` - credential, network exposure, and equipment safety notes.

## Dashboard Cards

- `Home_Assistant_Dashboard_Card/HA_card.yaml` - schematic picture-elements card.
- `Home_Assistant_Dashboard_Card/card2.yaml` - commands and diagnostics list.

## Quick Start

1. Install VS Code + PlatformIO.
2. Open this project folder.
3. For the first upload, use USB and comment OTA upload settings in `platformio.ini` if needed.
4. If no saved configuration exists, connect to AP `Centrometal-WiFiBox-Setup` and open `http://192.168.4.1/`.
5. Use `Scan WiFi` if desired, enter WiFi/MQTT settings, and run `Test WiFi/MQTT`.
6. Save settings; the ESP stores them in NVS and reboots into normal mode.
7. After first boot, set `upload_port` in `platformio.ini` to the ESP IP and use OTA.
8. Configure Home Assistant MQTT integration.
9. Copy the files from `Home_Assistant_Dashboard_Card/pictures/` to `/config/www/centrometal/` in Home Assistant.
10. Paste `Home_Assistant_Dashboard_Card/HA_card.yaml` into a Manual card.

## GitHub / Public Repository Warning

Before publishing this repository, remove or rotate any real secrets:

- saved ESP NVS settings on any physical device that was already configured
- local IP addresses if you do not want them public
- Any logs that may contain private network data

See `GITHUB_PUBLISH_CHECKLIST.md`.

Security notes are in `SECURITY.md`.

## Current v2.1 changes

- MQTT discovery now re-publishes stable metadata for all known sensors after reconnect, including unit, device class, and state class for measurement sensors.
- MQTT reconnect is faster after boot/WiFi reconnect: immediate first attempt, short retry window, bounded socket timeout, and staged discovery replay.
- Home Assistant gets a `WiFiBox Online` binary sensor (`binary_sensor.centrometal_biotec_l_wifibox_online`) from MQTT availability.
- The local web UI was simplified for stability: no WebSocket dashboard, no automatic polling loop, manual `/log`, and on-demand `/api/state`.
- Web controls include `Refresh values`, `Boiler refresh`, `Read statistics`, `Reboot ESP`, and toggles for `1st heating circuit` (`PWR 99`) and `2nd heating circuit` (`PWR 129`).
- Watchdog is enabled and OTA callbacks feed the watchdog during long OTA uploads.
- The HA picture-elements card includes the WiFiBox online indicator and an embedded 3-day weather forecast from `weather.forecast_home`.
- Uptime is displayed as compact text, for example `10d 17h 50m`, instead of long-hour format like `257:50:01`.

## Current v2.2 changes

- WiFi and MQTT settings are stored in ESP32 NVS using `Preferences`.
- Hardcoded WiFi/MQTT credentials were removed from the firmware defaults.
- If no saved configuration exists, ESP starts setup AP mode:
  - AP SSID: `Centrometal-WiFiBox-Setup`
  - setup page: `http://192.168.4.1/`
- In normal WiFi mode, `/` remains the existing dashboard.
- In normal WiFi mode, `/settings` shows the WiFi/MQTT configuration page.
- Password fields are intentionally blank on `/settings`; leave blank to keep the existing saved password.
- Saved settings trigger a reboot so the ESP starts with the new WiFi/MQTT configuration.
- `/settings` also includes a reset action that clears saved network settings and reboots into setup AP mode.
- Web pages are kept responsive for desktop, tablet, and mobile widths.

## Current v2.3 changes

- Setup AP page includes `Scan WiFi` with a compact dropdown so SSID can be selected instead of typed manually.
- Setup AP page includes `Test WiFi/MQTT` before saving settings.
- The test temporarily joins the entered WiFi, checks MQTT host/port reachability, and verifies MQTT login credentials.
- Setup AP mode runs as `WIFI_AP_STA`, so the setup AP remains available while scan/test actions run.

## Protocol Overview

- Boiler <-> WiFiBox uses a framed serial protocol (BB..EE with escaping), with CRC32 + checksum.
- The boiler sends POLL frames; the WiFiBox must ACK and reply quickly.
- Handshake/config uses `~` JSON messages; the WiFiBox answers with its ID/version so the boiler accepts it.
- Heartbeat is the continuous POLL/ACK exchange; missing replies cause disconnects or E29 errors.
- Commands are accepted only when sent as a POLL reply (PWR / REFRESH / RSTAT / PWR 3).
- This project implements the same timing rules: listen, ACK/POLL properly, and inject commands only on POLL.

## License

No standard open-source license has been selected yet. See `GITHUB_PUBLISH_CHECKLIST.md` before publishing publicly.
