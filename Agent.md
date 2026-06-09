# Agent Notes - Centrometal Biotec-L ESP32 WiFiBox Proxy

This file is for a future AI/coding agent opening this project in a new conversation.

Read this first, then inspect the linked documentation and code before making changes.

## Project Summary

This is a PlatformIO Arduino project for an ESP32-S3 that behaves as a Centrometal Biotec-L WiFiBox proxy/replacement.

Main responsibilities:

- maintain the boiler serial heartbeat/protocol
- parse boiler telemetry from the serial bus
- publish values to MQTT
- create Home Assistant entities through MQTT discovery
- expose a lightweight local web UI
- support OTA updates

The boiler protocol timing is critical. Do not introduce blocking work in the main loop or in serial handling.

## First Files To Read

Read in this order:

1. `README.md` - current project overview and setup.
2. `CHANGELOG.md` - current version changes.
3. `MQTT.md` - MQTT topics, discovery behavior, OTA notes.
4. `Home_Assistant_Dashboard_Card/README.md` - HA card behavior.
5. `Send_Commands.md` - known boiler commands and confirmations.
6. `sensor_names.md` - sensor metadata used for discovery.
7. `Centrometal_WiFiBox_Project_Notes_EN.md` - protocol reverse engineering notes.
8. `src/main.cpp` - firmware implementation.

Also check:

- `platformio.ini` - board/upload configuration.
- `ROADMAP.md` - planned future upgrades.
- `GITHUB_PUBLISH_CHECKLIST.md` - before public publishing.
- `SECURITY.md` - credential and safety notes.

## Current Firmware State

Current firmware discovery version:

```text
wifibox-mqtt-v2.3
```

Board/environment:

```text
PlatformIO env: esp32s3
Board: esp32-s3-devkitc-1
Framework: Arduino
```

OTA target in `platformio.ini`:

```text
192.168.1.50
```

Use this only as a placeholder. Before OTA, set `upload_port` to the actual ESP IP address on the local network.

Build command:

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" run
```

OTA upload command:

```powershell
& "$env:USERPROFILE\.platformio\penv\Scripts\platformio.exe" run -t upload
```

After OTA, verify:

```powershell
Invoke-WebRequest -UseBasicParsing -Uri "http://<ESP_IP>/api/state"
```

## Critical Design Rules

- Serial boiler handling has priority over web/MQTT work.
- Commands must only be sent as a POLL reply.
- Always keep ACK/POLL timing stable.
- Avoid automatic browser polling loops and WebSocket floods.
- MQTT discovery must be retained and re-published after reconnect.
- Discovery replay is staged so it does not disturb boiler heartbeat timing.
- Keep watchdog feeding around long OTA work.
- Do not change command behavior without checking confirmations.

## Important Runtime Behavior

MQTT/Home Assistant:

- Discovery resolves sanitized keys back to original metadata.
- Measurement sensors should keep unit, device class, and `state_class: measurement` where appropriate.
- `WiFiBox Online` is exposed as:

```text
binary_sensor.centrometal_biotec_l_wifibox_online
```

- Availability topic drives HA online/offline state.
- Uptime is currently formatted as compact text:

```text
10d 17h 50m
```

Web UI:

- `/` is a lightweight status/control page.
- `/log` is manual HTTP log view.
- `/api/state` returns current web state JSON.
- There is no heavy live WebSocket dashboard in current firmware.

HA card:

- Main schematic card: `Home_Assistant_Dashboard_Card/HA_card.yaml`
- Uses green/red online indicator.
- Red offline indicator blinks.
- Offline values are visually replaced with placeholders such as `-- °C`, `-- %`, `-- rpm`, while HA entities remain correctly `unavailable`.
- Weather forecast uses `weather.forecast_home`.
- For icon size in HA `type: icon`, use `--mdc-icon-size`, not `font-size`.

## Known Commands

Commands are queued and sent only on POLL.

Common commands:

- `PWR 99` - 1st heating circuit
- `PWR 129` - 2nd heating circuit
- `REFRESH` - refresh values
- `RSTAT` - read statistics
- `PWR 3` - boiler temperature setpoint
- `PWR 10` - DHW temperature setpoint
- `PWR 15` - buffer min temperature
- `PWR 140` - day room temperature, 2nd circuit
- `PWR 141` - night room temperature, 2nd circuit

Check `Send_Commands.md` before changing or adding commands.

## Sensitive Data

`src/main.cpp` should not contain real WiFi/MQTT credentials. Network settings are stored on the ESP in NVS after setup.

Before GitHub/public release:

- do not commit temporary migration builds that seed real credentials
- remove or rotate any real secrets found in logs, screenshots, old backups, or local test files
- consider clearing NVS on devices before sharing or selling hardware

`src/secrets.h` is ignored in `.gitignore` if a future branch temporarily needs a local secrets file.

## v2.2/v2.3 Configuration Behavior

Implemented for `wifibox-mqtt-v2.3`:

- on first boot or missing config, start ESP AP mode
- AP SSID example: `Centrometal-WiFiBox-Setup`
- setup page at `http://192.168.4.1/`
- configure WiFi SSID/password and MQTT host/user/password
- store config in ESP32 NVS/Preferences
- reboot into normal mode
- normal mode keeps `/` as the dashboard
- normal mode exposes `/settings` to edit/reset network/MQTT settings
- password fields are blank on `/settings`; leave blank to keep the saved password
- setup AP runs as `WIFI_AP_STA` so scan/test actions can run while the setup AP remains reachable
- setup AP has `Scan WiFi`, backed by `/api/wifi_scan`; render scan results as a compact dropdown/select for mobile usability
- setup AP has `Test WiFi/MQTT`, backed by `/api/settings/test`
- the test temporarily joins the entered WiFi, checks MQTT host/port reachability, and verifies MQTT login credentials without saving or exposing passwords

This removes hardcoded credentials from firmware defaults.

See `ROADMAP.md` for the broader future plan.

## Editing Guidance

- Use existing code patterns in `src/main.cpp`.
- Keep changes small and testable.
- For docs-only changes, do not build or OTA unless asked.
- For firmware changes, run PlatformIO build.
- For OTA changes, verify `/api/state` afterwards.
- Do not reset/revert unrelated user edits.
- Keep Home Assistant card YAML valid; if editing, parse-check it when possible.
- Any web UI or Home Assistant dashboard change must be responsive for desktop, tablets, and mobile phones. Check layout constraints, button wrapping, readable text sizes, and spacing so controls do not overlap or become awkward on narrow screens.

## Current Verification Baseline

Recent verified behavior:

- OTA upload works when `upload_port` is set to the installed ESP IP address.
- `/api/state` responds after OTA.
- MQTT connects and discovery publishes.
- HA sees entities.
- HA card online indicator works.
- Offline HA card display uses placeholders and blinking red indicator.
- Uptime format changed from long-hour `257:50:01` to compact `10d 17h 50m`.
- v2.3 build succeeds with AP setup/NVS configuration support.
- Installed ESP has already been migrated: NVS contains WiFi/MQTT settings, and the clean firmware without temporary seed credentials was OTA uploaded successfully.
- v2.3 adds setup AP WiFi scan and WiFi/MQTT connection test before saving settings.
