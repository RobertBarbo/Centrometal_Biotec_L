# Changelog

## wifibox-mqtt-v2.3 - 2026-05-17

### Setup AP / Configuration

- Add WiFi scan on setup AP page:
  - endpoint: `/api/wifi_scan`
  - UI button: `Scan WiFi`
  - scanned networks are shown in a compact dropdown, which is easier to use on mobile
  - selecting a scanned network fills the SSID field
- Add setup connection test before saving:
  - endpoint: `/api/settings/test`
  - UI button: `Test WiFi/MQTT`
  - temporarily joins the entered WiFi in `WIFI_AP_STA` mode while keeping the setup AP available
  - checks MQTT host/port reachability with TCP
  - verifies MQTT username/password by performing a real MQTT login
  - returns visible success/failure feedback without exposing passwords
- Setup AP mode now uses `WIFI_AP_STA` so scan/test can run while the browser remains connected to `192.168.4.1`.
- Update temporary `setup_ap_preview.html` to show the new scan/test layout.
- Move normal `/settings` navigation into a dashboard-style top bar with `Dashboard` and `Serial log` actions on the right.

## wifibox-mqtt-v2.2 - 2026-05-17

### Configuration

- Add ESP32 NVS/`Preferences` storage for WiFi and MQTT settings.
- Remove hardcoded WiFi/MQTT credentials from firmware defaults.
- Add first-boot setup AP mode when no saved configuration exists:
  - AP SSID: `Centrometal-WiFiBox-Setup`
  - setup page: `http://192.168.4.1/`
- Keep `/` as the setup page while ESP is in AP setup mode.
- Keep `/` as the normal dashboard while ESP is connected to the configured WiFi.
- Add `/settings` in normal mode to view/change WiFi and MQTT settings.
- Add `Settings` navigation link to the active web dashboard top bar.
- Improve `/settings` layout:
  - `Save and reboot` stays left-aligned.
  - `Dashboard` and `Serial log` stay centered.
  - reset panel has clearer spacing below navigation actions.
  - controls wrap cleanly on tablet/mobile widths.
- Add temporary root-level `setup_ap_preview.html` for viewing the AP setup page layout without connecting to setup AP mode.
- Passwords are not sent back to the browser on `/settings`; leave password fields blank to keep the existing saved password.
- Add reset option on `/settings` to clear saved network settings and reboot into setup AP mode.
- Installed-device migration completed by first seeding current settings into NVS with a temporary OTA build, then removing the temporary seed values and uploading the clean v2.2 firmware.

### Safety / Runtime

- MQTT and WiFi reconnect loops are skipped in setup AP mode.
- If configured WiFi is offline too long, firmware switches to setup AP mode instead of repeatedly restarting.
- Boiler serial handling remains first priority in the main loop.
- Clean v2.2 OTA verified online after migration: `/api/state` reported MQTT `online` and discovery `published`.

## wifibox-mqtt-v2.1 - 2026-05-06

### MQTT / Home Assistant

- Re-publish MQTT discovery metadata after reconnect for all known sensors.
- Resolve sanitized keys back to original metadata keys, so Home Assistant keeps friendly names, units, device classes, and line graphs after HA/MQTT restarts.
- Add `state_class: measurement` where appropriate.
- Add `WiFiBox Online` diagnostic binary sensor from MQTT availability:
  - `binary_sensor.centrometal_biotec_l_wifibox_online`
- Add retained availability handling for online/offline state.
- Stage discovery replay after MQTT reconnect instead of sending one large burst.
- Improve MQTT reconnect behavior after boot and WiFi reconnect:
  - immediate first attempt
  - short retry window
  - bounded socket timeout
  - MQTT status diagnostics in `/api/state`

### Web UI

- Replace the heavy WebSocket dashboard with a lightweight local web status/control page.
- Keep `/log` as a manual HTTP serial log view.
- Avoid automatic polling loops from the browser to reduce load on the ESP and protect boiler heartbeat timing.
- Format uptime as compact text, e.g. `10d 17h 50m`, instead of long-hour format such as `257:50:01`.
- OTA upload verified after the uptime format change; `/api/state` returned the new format (`0h 0m` immediately after reboot).
- Rename web button from `Refresh status` to `Refresh values`.
- Add web controls:
  - `Refresh values`
  - `Boiler refresh`
  - `Read statistics`
  - `Reboot ESP`
  - `1st heating circuit` (`PWR 99`)
  - `2nd heating circuit` (`PWR 129`)

### Stability / OTA

- Enable watchdog.
- Feed watchdog during OTA progress callbacks.
- Add WiFi stall recovery behavior.
- Keep boiler serial/POLL handling as the main priority.

### Home Assistant Dashboard Card

- Update `Home_Assistant_Dashboard_Card/HA_card.yaml`.
- Add green/red WiFiBox online indicator.
- Add blinking red offline indicator.
- Document icon sizing with `--mdc-icon-size`.
- Add embedded 3-day weather forecast using `weather.forecast_home`.
- Keep weather placement and transparency configurable in YAML.

### Documentation

- Update `README.md`, `MQTT.md`, `Send_Commands.md`, `Home_Assistant_Dashboard_Card/README.md`, and project notes.
- Add `GITHUB_PUBLISH_CHECKLIST.md`.
- Add `SECURITY.md`.
