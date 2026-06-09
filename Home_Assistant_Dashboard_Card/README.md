# Home Assistant Dashboard Cards - Centrometal Biotec-L

Dashboard cards are provided:

1) `HA_card.yaml` (picture-elements, schematic view)
2) `card2.yaml` (entities list, commands + diagnostics)
3) `template.yaml` (older reference card)

---

## 1) Overview

The picture-elements card shows:
- Background schematic image of the system
- Live temperature labels at key points
- Animations (fan, pump, glow) when devices are active
- Boiler state indicator (play/pause)
- WiFiBox online indicator in the upper right corner
- Embedded 3-day weather forecast from `weather.forecast_home`
- Clean offline placeholders (`-- °C`, `-- %`, `-- rpm`) instead of showing `unavailable` on the schematic

The entities card shows:
- All command controls (PWR 99/129, Refresh, RSTAT, boiler temp setpoint, restart)
- All diagnostic sensors (IP, SSID, RSSI, uptime, last RX, raw JSON)

---

## 2) Files

| File | Purpose |
|------|---------|
| `HA_card.yaml` | Main picture-elements schematic card |
| `card2.yaml` | Commands + diagnostics entities card |
| `card.yaml`, `card3.yaml` | Older/reference picture-elements variants |
| `template.yaml` | Original template (reference) |
| `pictures/` | Image assets for the schematic |
| `README.md` | This guide |

---

## 3) Image Assets

Copy all files from `pictures/` to Home Assistant:

```
/config/www/centrometal/
```

Required files:
- `biotecL-template.png`
- `fan.gif`
- `pumpaokrece.gif`
- `glow.png`
- `upperBoiler.png`
- `dhw_part.png`
- `senzor_vodoravni.png`
- `senzor_vodoravni_2.png`
- `vanjska.png`
- `playradi.gif`
- `pauza.png`
- `stopradi.gif`
- `pumpaStojiDesno.png`
- `half_room_part.png`
- `pipeline_0.png`

Images are referenced as `/local/centrometal/...`.

---

## 4) Add the Cards in Home Assistant

### Option A: UI (recommended)
1. Open your dashboard in edit mode.
2. Add card -> Manual (YAML).
3. Paste the full content of `HA_card.yaml` or `card2.yaml`.
4. Save.

### Option B: YAML dashboard
Add the card content under your view in `ui-lovelace.yaml`.

---

## 5) Entity IDs

Entity IDs are generated from MQTT discovery. The examples in the YAML use:

- `sensor.centrometal_biotec_l_*`
- `switch.centrometal_biotec_l_*`
- `button.centrometal_biotec_l_*`
- `number.centrometal_biotec_l_*`

If your IDs differ, replace the prefix with your actual device ID.

Where to check:
Settings -> Devices & Services -> MQTT -> Centrometal Biotec-L device -> entities

Important entities used by `HA_card.yaml`:

- `binary_sensor.centrometal_biotec_l_wifibox_online` - green/red online indicator.
- `weather.forecast_home` - embedded 3-day weather forecast.
- `sensor.centrometal_biotec_l_*` - boiler temperatures, state, fan, pump, glow, and airflow values.

---

## 6) Card2 (Commands + Diagnostics)

`card2.yaml` includes:

Commands:
- Boiler Temperature Setpoint (number slider)
- Boiler Temp Range (button, PRD 3 0)
- Refresh (button)
- Read Statistics (button)
- PWR 99 / PWR 129 (switches)
- Restart ESP32 (button)

Diagnostics:
- IP Address
- WiFi SSID
- WiFi Signal (RSSI)
- Uptime
- Last RX (ms)
- Raw JSON

---

## 7) Customization

### Positions in picture-elements
Adjust `left` and `top` values (percent). Use small steps and test on desktop and mobile.

### Weather forecast placement
In `HA_card.yaml`, the embedded weather forecast block starts at the `custom:hui-element` weather card. Adjust:

- `left` - move left/right.
- `top` - move up/down.
- `width` - change available card width.
- `transform: ... scale(...)` - change visual size.
- `card_mod -> background: rgba(...)` - change transparency if `card-mod` is installed.

The last `rgba` value controls opacity. Example: `0.20` is more transparent, `0.50` is darker.

### WiFiBox online indicator
The top-right indicator uses `binary_sensor.centrometal_biotec_l_wifibox_online`:

- Green circle when the binary sensor is `on`.
- Red circle when the binary sensor is not `on`.
- The red offline circle blinks using a `card_mod` CSS animation.

Both conditional elements must use the same placement and size so the circle does not jump when the state changes:

- `top` - move up/down.
- `left` - move left/right.
- `--mdc-icon-size` - change circle size.

For Home Assistant `type: icon`, use `--mdc-icon-size`; `font-size` usually does not change the icon size.

Offline blink speed is controlled on the red icon with:

```yaml
animation: wifibox-offline-blink 1s ease-in-out infinite
```

Change `1s` to a lower value for faster blinking or a higher value for slower blinking.

Example:

```yaml
style:
  top: 7%
  left: 96%
  transform: translate(-50%, -50%)
  --mdc-icon-size: 30px
```

### Colors
Text colors are standard CSS names (blue/white/black). Change as needed.

### Animations
Conditional elements use entity states to show GIFs. Make sure the corresponding entities exist.

---

## 8) Troubleshooting

Images not visible:
- Verify files exist in `/config/www/centrometal/`
- Check the URL path `/local/centrometal/...`

Entities show unavailable:
- Check entity IDs in MQTT integration
- Wait for boiler data or press Refresh
- In the schematic card, important values are intentionally replaced with `--` placeholders when the WiFiBox is offline. The underlying HA entities still remain `unavailable`, which is the correct MQTT availability behavior.

Weather forecast not visible:
- Check that `weather.forecast_home` exists in Developer Tools -> States.
- The embedded forecast card uses Home Assistant's built-in `weather-forecast` card.

Weather background not transparent:
- Install/enable `card-mod`, or remove the `card_mod` block and accept the HA default card background.

Animations not working:
- Confirm entity states in Developer Tools -> States
- Verify GIF files are present

---

## 9) Notes

- `card2.yaml` is a quick control panel.
- `HA_card.yaml` is the visual schematic view currently used for this project.

---

Created: 2025-12-19
Updated: 2026-05-06
