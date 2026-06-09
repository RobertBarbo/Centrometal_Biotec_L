# GitHub Publish Checklist

Use this checklist before making the repository public.

## 1) Remove Secrets

Check and replace real values before publishing:

- WiFi password in `src/main.cpp`
- MQTT password in `src/main.cpp`
- MQTT username if it should stay private
- Local SSID if it should stay private
- Local IP addresses if you do not want to expose your network layout
- Any log files with private data

Current v2.3 firmware stores WiFi/MQTT settings in ESP32 NVS using `Preferences`. Keep firmware defaults in `src/main.cpp` empty for public builds.

The following local/private files are intentionally ignored by `.gitignore`:

- `logs_test_logs.txt` and other `*.log` / `*_logs.txt` files
- `Home_Assistant_Dashboard_Card/card3.yaml`
- `Home_Assistant_Dashboard_Card/Centrometal_LCD/`

## 2) Check Build Files

- Keep `.pio/` ignored.
- Keep machine-specific VS Code files ignored.
- Verify `platformio.ini` contains a generic or documented `upload_port`.
- Mention in README that the first upload can be done by USB and later uploads by OTA.
- Remove temporary preview files such as `setup_ap_preview.html` if they are no longer useful.

## 3) Check Home Assistant Files

- Verify `Home_Assistant_Dashboard_Card/HA_card.yaml` uses entity IDs that are either generic enough or documented.
- Verify image paths use `/local/centrometal/...`.
- Make sure no private HA tokens or URLs are present.

## 4) Check Documentation

- `README.md` should explain what the project does, safety constraints, setup, and where detailed docs are.
- `MQTT.md` should describe current MQTT topics and discovery behavior.
- `Send_Commands.md` should list known commands and confirmation values.
- `sensor_names.md` should describe sensor metadata.

## 5) License Decision

No standard open-source license has been selected yet.

If you publish without a license, others can read the code but do not automatically receive permission to reuse, modify, or redistribute it. Before publishing as an open-source project, choose a license intentionally.

Common options:

- MIT: permissive, simple reuse.
- Apache-2.0: permissive with explicit patent terms.
- GPL-3.0: derivatives must remain GPL.
- No license: public code, but no explicit reuse rights.

## 6) Safety Notice

This project interacts with heating equipment. Keep a clear warning in the README:

- commands can affect heating operation
- protocol timing matters
- testing should start with read-only/sniffer behavior
- firmware changes should be tested locally before unattended use
