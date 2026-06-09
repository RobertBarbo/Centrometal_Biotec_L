# Centrometal Biotec-L Sensor Names and Metadata

This file contains friendly names, units, icons, and device classes for all known sensor keys from the Centrometal Biotec-L boiler.

---

## Temperature Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_Tak1_1 | Buffer Tank Temperature Up | °C | mdi:thermometer | temperature |
| B_Tak2_1 | Buffer Tank Temperature Down | °C | mdi:thermometer | temperature |
| B_Tdpl1 | Flue Gas | °C | mdi:thermometer | temperature |
| B_Tpov1 | Mixer Temperature | °C | mdi:thermometer | temperature |
| B_Tk1 | Boiler Temperature | °C | mdi:thermometer | temperature |
| B_Tlo1 | Firebox Temperature | °C | mdi:thermometer | temperature |
| B_Tptv1 | Domestic Hot Water | °C | mdi:thermometer | temperature |
| B_Tva1 | Outdoor Temperature | °C | mdi:thermometer | temperature |
| K1B_Tpol | Circuit 1 Flow Temperature (Set) | °C | mdi:thermometer | temperature |
| K1B_Tpol1 | Circuit 1 Flow Temperature (Measured) | °C | mdi:thermometer | temperature |
| K2B_Tpol | Circuit 2 Flow Temperature (Set) | °C | mdi:thermometer | temperature |
| K2B_Tpol1 | Circuit 2 Flow Temperature (Measured) | °C | mdi:thermometer | temperature |
| PVAL_3_0 | Boiler Temperature Setpoint | °C | mdi:thermometer | temperature |
| PMIN_3_0 | Boiler Temperature Min | °C | mdi:thermometer | temperature |
| PMAX_3_0 | Boiler Temperature Max | °C | mdi:thermometer | temperature |
| PDEF_3_0 | Boiler Temperature Default |
| PVAL_10_0 | DHW Temperature Setpoint | °C | mdi:thermometer | temperature |
| PMIN_10_0 | DHW Temperature Min | °C | mdi:thermometer | temperature |
| PMAX_10_0 | DHW Temperature Max | °C | mdi:thermometer | temperature |
| PDEF_10_0 | DHW Temperature Default | °C | mdi:thermometer | temperature |
| PVAL_15_0 | Buffer Min Temperature Setpoint | °C | mdi:thermometer | temperature |
| PMIN_15_0 | Buffer Min Temperature Min | °C | mdi:thermometer | temperature |
| PMAX_15_0 | Buffer Min Temperature Max | °C | mdi:thermometer | temperature |
| PDEF_15_0 | Buffer Min Temperature Default | °C | mdi:thermometer | temperature |
| PVAL_140_0 | Circuit 2 Day Room Temperature | °C | mdi:thermometer | temperature |
| PMIN_140_0 | Circuit 2 Day Room Temperature Min | °C | mdi:thermometer | temperature |
| PMAX_140_0 | Circuit 2 Day Room Temperature Max | °C | mdi:thermometer | temperature |
| PDEF_140_0 | Circuit 2 Day Room Temperature Default | °C | mdi:thermometer | temperature |
| PVAL_141_0 | Circuit 2 Night Room Temperature | °C | mdi:thermometer | temperature |
| PMIN_141_0 | Circuit 2 Night Room Temperature Min | °C | mdi:thermometer | temperature |
| PMAX_141_0 | Circuit 2 Night Room Temperature Max | °C | mdi:thermometer | temperature |
| PDEF_141_0 | Circuit 2 Night Room Temperature Default | °C | mdi:thermometer | temperature | °C | mdi:thermometer | temperature |

---

## Counters (Time-based)

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| CNT_0 | Burner Work | min | mdi:timer | - |
| CNT_4 | Fan Working Time | min | mdi:timer | - |

---

## Operational Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_fan | Fan | rpm | mdi:fan | - |
| B_Oxy1 | Lambda Sensor | % O2 | mdi:gas-cylinder | - |
| B_priS | Air Flow Engine Primary | % | mdi:air-filter | - |
| B_secS | Air Flow Engine Secondary | % | mdi:air-filter | - |

---

## Pump Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_P1 | Boiler Pump | - | mdi:pump | - |
| B_zahP1 | Boiler Pump Demand | - | mdi:pump | - |
| B_P2 | Second Pump | - | mdi:pump | - |
| B_zahP2 | Second Pump Demand | - | mdi:pump | - |
| B_P3 | Third Pump | - | mdi:pump | - |
| B_zahP3 | Third Pump Demand | - | mdi:pump | - |

---

## State and Control Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_STATE | Boiler State | - | mdi:state-machine | - |
| B_CMD | Command Active | - | mdi:state-machine | - |
| B_cm2k | CM2K Status | - | mdi:state-machine | - |
| B_zar | Glow | - | mdi:campfire | - |
| B_korNum | Accessories Value | - | mdi:counter | - |
| B_zlj | Operation Mode | - | mdi:book-open | - |

---

## System Information Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| B_BRAND | Brand | - | mdi:information | - |
| B_INST | Installation | - | mdi:information | - |
| B_PRODNAME | Product Name | - | mdi:information | - |
| B_VER | Firmware Version | - | mdi:information | - |
| B_WifiVER | Wifi Box Version | - | mdi:information | - |
| B_sng | Nominal Power | - | mdi:information | - |

---

## Power Control State Sensors

| Sensor Key | Friendly Name | Unit | Icon | Device Class |
|------------|---------------|------|------|--------------|
| PVAL_99_0 | PWR 99 State | - | mdi:power | - |
| PVAL_129_0 | PWR 129 State | - | mdi:power | - |
| K1B_onOff | Circuit 1 On/Off | - | mdi:power | - |
| K2B_onOff | Circuit 2 On/Off | - | mdi:power | - |

---

## Notes

- **Unit "-"** means no unit of measurement (binary sensors, state sensors)
- **Device Class "-"** means no specific Home Assistant device class
- Temperature sensors use **device_class: "temperature"** for proper display in HA
- All metadata is used in MQTT auto-discovery payloads
- This file is the source of truth for the `SENSOR_METADATA[]` lookup table in `main.cpp`

---

## Adding New Sensors

When new sensors are discovered:

1. Add entry to appropriate section in this file
2. Update `SENSOR_METADATA[]` array in `main.cpp` (lines 135-181)
3. Rebuild and upload firmware
4. Reload MQTT integration in Home Assistant (or delete old entity and let it recreate)

---

**Last updated:** 2025-12-19
