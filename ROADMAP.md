# Roadmap

Possible future improvements for this project.

The current development line is `wifibox-mqtt-v2.3`.

## v2.2 - AP Setup and Stored Configuration

Goal: remove hardcoded WiFi/MQTT credentials from firmware.

Status: implemented and tested on the installed device.

Implemented behavior:

- On first boot, or when no saved config exists, ESP starts AP mode.
- Example AP SSID: `Centrometal-WiFiBox-Setup`.
- Setup page available at `http://192.168.4.1`.
- Setup page fields:
  - WiFi SSID
  - WiFi password
  - MQTT host
  - MQTT port
  - MQTT username
  - MQTT password
  - optional device name/device ID
- Store config in ESP32 NVS using `Preferences`.
- Reboot after saving config and start normal WiFi/MQTT operation.
- Add a web UI option at `/settings` to edit or reset saved network/MQTT settings.
- Keep a safe recovery method if WiFi settings are wrong:
  - fallback AP after repeated WiFi failures
  - or a reset-config button/action

Notes:

- Do not let setup/AP handling block boiler serial processing when already in normal operation.
- Avoid adding heavy captive-portal logic unless needed.
- Keep the setup page small and static.
- Keep credentials out of `src/main.cpp` before publishing publicly.

## v2.3 - Setup Validation and WiFi Scan

Goal: make first setup easier and reduce bad saved configuration.

Status: implemented and tested on the installed device.

Implemented behavior:

- Setup AP page includes `Scan WiFi`.
- Scan results are shown as a compact dropdown/select for mobile usability.
- Setup AP page includes `Test WiFi/MQTT`.
- Test temporarily joins the entered WiFi, checks MQTT host/port reachability, and verifies MQTT login credentials before saving.
- Setup AP runs as `WIFI_AP_STA`, so the setup AP remains reachable while scan/test actions run.

## v2.4 - Better Diagnostics

Possible additions:

- Last restart reason.
- WiFi reconnect counter.
- MQTT reconnect counter.
- MQTT failure reason/history.
- Boiler communication status sensor.
- Last successful boiler RX timestamp.
- POLL/ACK timeout counters.
- HA binary sensor for `Boiler communication OK`.

## v2.5 - Web UI Polish

Possible additions:

- Cleaner local web dashboard while keeping it lightweight.
- Separate settings page.
- Separate diagnostics page.
- Better command feedback on buttons/toggles.
- Keep manual/on-demand refresh behavior; avoid aggressive browser polling.

## v2.6 - MQTT / HA Cleanup

Possible additions:

- Add a new `uptime_text` topic while keeping old `uptime_s` for compatibility.
- Optionally add numeric uptime seconds as a separate diagnostic sensor.
- Review unique IDs and entity naming for a public GitHub release.
- Review MQTT retained behavior and discovery cleanup paths.

## v3.0 - Code Structure Refactor

Possible larger refactor after behavior is stable:

- Split `src/main.cpp` into modules:
  - boiler protocol
  - command queue/confirm handling
  - MQTT client
  - Home Assistant discovery
  - web UI
  - diagnostics
  - config storage
- Keep protocol timing tests/manual verification close during any refactor.
- Do not refactor timing-sensitive serial code casually.
