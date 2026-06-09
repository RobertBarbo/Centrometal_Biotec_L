# Security Notes

This project is intended for local network use with a Centrometal boiler and Home Assistant.

## Credentials

Do not publish real WiFi or MQTT credentials.

Current firmware stores WiFi/MQTT settings in ESP32 NVS using `Preferences`. The public firmware defaults in `src/main.cpp` should remain empty.

First boot / missing config starts setup AP mode:

```text
AP SSID: Centrometal-WiFiBox-Setup
URL: http://192.168.4.1/
```

The normal `/settings` page intentionally does not send saved passwords back to the browser. Leave password fields blank to keep the existing saved password.

## Network Exposure

The ESP web interface and OTA update endpoint should stay on a trusted local network.

Do not expose the ESP directly to the internet.

## Physical Safety

This firmware can send commands to heating equipment. Test command behavior manually before leaving the system unattended.

Keep the boiler serial heartbeat and POLL/ACK timing as the highest priority when changing firmware behavior.
