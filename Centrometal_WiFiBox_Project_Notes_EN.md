# Centrometal WiFiBox Reverse‑Engineering & ESP32 Proxy (RS485/UART) — Project Notes

> This document summarizes findings and hands-on implementation work from developing an ESP32 “WiFiBox” replacement/proxy for a Centrometal boiler (e.g., Biotec L), with the goal of **sniffing** and **controlled command injection** (PWR 99 / PWR 129 / REFRESH) on the serial bus between the boiler and the original WiFiBox module.

**Date written:** 2025-12-18

---

## 1) Project goal

The original *Centrometal WiFiBox* is a module that is connected:
- to the **boiler / main board** via a serial link (physically typically through an RS485 transceiver),
- to the **internet / cloud** (portal) via MQTT (visible from “~URL”, “~UPORT”, “~MQPU”, “~MQSU”, “~KEY1..4”, etc. in handshake messages).

The goals of this project are:
1. **Sniffing (passive):** reading and logging JSON data flowing between the boiler and the WiFiBox.
2. **Proxy / WiFiBox replacement:** the ESP32 identifies as a WiFiBox (handshake + heartbeat), so the boiler keeps outputting telemetry normally.
3. **Controlled command sending (active):** injecting commands **only during the “POLL” phase** so the boiler accepts them (e.g., `{"PWR 99":1}`, `{"PWR 129":0}`, `{"REFRESH":0}`).

---

## 2) Physical layer: RS485, but “plain UART”

On the microcontroller side (ESP32), the connection is handled as **UART**:

- Baud: **57600**
- Format: **8N1**
- ESP32 typically uses `Serial2` (RX/TX on GPIO 16/17 in our examples)

If the installation uses RS485 (a differential line), there is an RS485 transceiver in between. In code we still treat it as “plain serial”, but physically it can be RS485.

---

## 3) Protocol layers: 2 levels of framing + integrity

Traffic has multiple layers:

### 3.1 Outer frame (framing): `0xBB ... 0xEE` + escape `0xAA`

The entire packet is wrapped in a “frame”:

- **Start byte:** `0xBB`
- **End byte:** `0xEE`
- **Escape:** `0xAA`

Because `0xBB`, `0xCC`, `0xCD`, `0xEE`, `0xAA` can also appear inside the payload, they are escaped:

| Original byte | Encoded |
|---|---|
| `0xBB` | `0xAA 0x00` |
| `0xCC` | `0xAA 0x01` |
| `0xCD` | `0xAA 0x02` |
| `0xEE` | `0xAA 0x03` |
| `0xAA` | `0xAA 0x04` |

The **parser** therefore acts as a small state machine:

1. Waits for `0xBB` → starts collecting.
2. If it sees `0xAA` → interprets the next byte as the escape code (0–4) and expands it back to the original byte.
3. When it sees `0xEE` (and it is not in “escapeNext”) → finishes the packet and passes it to the decoder.

### 3.2 Inner “raw” packet (MB↔BOX): `80 71` or `71 80`

After unescaping, the payload typically contains an inner packet starting with:

- **MB → WiFiBox** (boiler/mainboard to box): `0x80 0x71`
- **WiFiBox → MB** (box to boiler): `0x71 0x80`

In both cases it is followed by:
- `LEN` (1 byte)
- `CRC32` (4 bytes, little-endian)
- then **LEN bytes** of “header+payload”
- then 2 bytes of “checksum” (described below)

Structure for **MB → BOX**:

```
80 71  LEN  CRC32(4)  [pktType][seqHi][seqLo]  [payload ...]  [chkHi/chkLo]
```

Structure for **BOX → MB** (we observed additional constant bytes in the header):

```
71 80  LEN  CRC32(4)  [pktType][seqHi][seqLo][1F][39]  [payload ...]  [chkHi/chkLo]
```

Important: this difference (`[1F][39]`) was critical for correctly forming packets used for commands.

---

## 4) Integrity: CRC32 and “checksum” (CC/CD + 7-bit)

The packet has two independent protections:

### 4.1 CRC32 over the LEN bytes (header+payload)

CRC32 is computed over the **LEN bytes** (i.e., over the `[pktType..]` section), not over the entire outer frame.

Findings:
- CRC uses a `CRC32_TABLE[256]`.
- Before lookup, the byte is **bit-reversed** (LSB↔MSB) (“reverse bits”).
- At the end, CRC is additionally “bit-twiddled” and negated (implementation-specific).

In code, this is implemented in a function similar to:

- init `crc = 0xFFFFFFFF`
- for each byte:
  - reverse bits byte → `rev`
  - `top = (crc >> 24) & 0xFF`
  - `crc = (crc << 8) ^ CRC32_TABLE[rev ^ top]`
- final bit-twiddle + `~crc`

### 4.2 Additional checksum (CHECKSUM_TABLE) + “marker” CC/CD

At the end of the inner packet there are 2 bytes:
- **chkHi:** `0xCC` or `0xCD`
- **chkLo:** `checksum & 0x7F` (7-bit)

Logic:
- checksum is an 8-bit value updated with `CHECKSUM_TABLE[x ^ checksum]` across the relevant bytes.
- the “sign bit” (MSB, `0x80`) is encoded into `chkHi`:
  - if MSB=0 → `0xCC`
  - if MSB=1 → `0xCD`
- `chkLo` carries only the lower 7 bits.

This matters because:
- a correct CRC32 alone is not sufficient,
- the “checksum + CC/CD” must also match, otherwise the boiler ignores or rejects the packet.

---

## 5) Packet types: `0x0A` and `0x0B` + “POLL”

In practice, we observed at least two key `pktType` values:

- **`0x0A`**: “data” / handshake / telemetry (the boiler sends JSON which the box ACKs)
- **`0x0B`**: “poll” (a short packet with `LEN=3`), where the boiler “queries” the box and expects a response

**POLL** in our logs looks like a packet with:
- `pktType = 0x0B`
- `LEN = 3`
- practically no payload (only `[pktType][seqHi][seqLo]`)

---

## 6) Handshake and “heartbeat” (high level)

When the boiler “connects” to the WiFiBox, it sends a series of JSON messages containing the `~` character, for example:

- `{"~RESET":"CONNECTION"}`
- `{"~ITYPE":2}`
- `{"~URL":"portal.centrometal.hr"}`
- `{"~UPORT":1883}`
- `{"~MQPU":"cm.inst.biotec"}`
- `{"~MQSU":"cm.srv.biotec"}`
- `{"~KEY1":"..."} ... {"~KEY4":"..."}`
- `{"~SAVE":""}`

The WiFiBox typically responds with its identity, for example:

- `{"_MQTT_ID":"<id>","_WIFI_VER":"v1.11"}`

In the “clean” code we intentionally **do not print** these `~` JSON messages so that the serial monitor stays clean, but we still **ACK** them so communication continues.

**Heartbeat** in this implementation means:
- for every POLL from the boiler, the WiFiBox must respond (even if it has no command), otherwise the boiler eventually resets the connection.
- the “POLL reply” is simply a `pktType=0x0B` response with the correct `seq`.

---

## 7) Why commands did not work until they were “POLL-only”

Key finding:
- The boiler accepts command JSON only if the WiFiBox sends it **in the correct time slot** — practically **as a reply to POLL**.
- If you send a command “randomly” (outside POLL), the boiler ignores it or the protocol loses synchronization.

Therefore the project rule is:
**Never send a command outside POLL.**

---

## 8) Commands we use (project focus)

We focus on three commands:

1. **PWR 99** — circuit 1 (e.g., pump / heating circuit 1)
   - `{"PWR 99":1}` ON
   - `{"PWR 99":0}` OFF

2. **PWR 129** — circuit 2 (pump / heating circuit 2)
   - `{"PWR 129":1}` ON
   - `{"PWR 129":0}` OFF

3. **REFRESH**
   - `{"REFRESH":0}`

Observed confirmation from the boiler (example for PWR 99):
- after `{"PWR 99":1}` an answer arrives, e.g.:
  - `{"PVAL_99_0":1,"K1B_onOff":1}`

---

## 9) Confirmation (confirm) and retry — state machine

To avoid “false successes”, a command is not “OK” just because we sent it. We need confirmation.

### 9.1 Confirm rules

- For **PWR 99**: success when we see `PVAL_99_0` or `K1B_onOff` = desired value.
- For **PWR 129**: success when we see `PVAL_129_0` or `K2B_onOff` = desired value.

### 9.2 Retry rules

- After first send on POLL, the command enters an “in-flight” state.
- If there is no confirmation within a defined time (e.g., ~1500 ms), the command is sent again **on the next POLL**.
- Retries are limited (e.g., 2) so the system does not get “stuck”.

This is implemented with:
- a ring-buffer queue (FIFO)
- an `inflight { active, cmd, attempts, lastSendMs }` structure
- timeout checks *only on POLL events*.

---

## 10) “Clean” logging: what is printed and what is not

The goal of the “clean” version is that Serial Monitor shows only relevant data:

- **RX:** JSON messages from traffic that do not contain `~` (telemetry, PVAL, E29, SE.., B_.., K1/K2..)
- **TX:** only command JSON sent by the ESP32 (PWR/REFRESH etc.)

We do not print:
- ACKs
- empty POLL replies
- handshake/config `~` messages

For sniffing with the original WiFiBox:
- “bidirectional sniff” logic is added so that `BOX->MB` commands are also printed (e.g., those triggered from the web portal).

---

## 11) Sniffer topologies (practical)

### 11.1 “One-way sniffer”

If the ESP listens to only one TX line, you see only half of the traffic:
- either MB→BOX,
- or BOX→MB.

### 11.2 “Two-way sniffer”

For a complete log in both directions, the cleanest approach is:
- **2× RX** on the ESP32 (e.g., Serial1 and Serial2),
- no TX (so you do not interfere),
- then merge the log in software (or tag direction in the log).

---

## 12) Common issues and how we solved them

### 12.1 Commands “do not take”

Cause: command sent outside POLL or with incorrect structure (missing `[1F][39]`, wrong seq, CRC/checksum mismatch).

Fix: “POLL-only inject” + correct BOX→MB structure.

### 12.2 E29 / SE errors and resets

Cause: protocol de-synchronization (wrong poll reply, wrong packet format, sending out of phase).

Fix: strictly:
- ACK `0x0A` packets,
- always reply to `0x0B` poll (even if you have no command),
- send commands only as poll replies.

---

## 13) Artifacts / files (example names)

- `Centrometal_WiFiBox_Clean_PollOnly_StateMachine.ino`
  - clean logging, poll-only inject, queue + confirm + retry
- `Centrometal_WiFiBox_Clean_PollOnly_StateMachine_BiDirSniff.ino`
  - additionally decodes the BOX→MB direction so you can see `{"PWR 99":1}` triggered from the web portal

---

## 14) Security and responsibility

This is reverse-engineering of a protocol for your own equipment. In such projects:
- Test carefully (start with sniffer mode).
- Commands can affect heating operation — verify safety conditions (temperature, pressure, boiler protections).
- Start with “read-only” and only then move to injection.

---

## 15) Next steps (if the project continues)

1. **Expand PWR commands** (other PWR keys supported by the boiler)
2. **Stricter confirm** for REFRESH (e.g., waiting for a specific “snapshot” of data after REFRESH)
3. **Dual-UART sniffer** (true simultaneous bi-directional capture without mixing)
4. **Local bridge** (MQTT into Home Assistant) — without cloud dependence, but with the same serial “truth”

---


## 16) Recent changes (2025-12-19)

- **ESP32-S3 build target**: switched PlatformIO environment to ESP32-S3 DevKitC-1 (N16R8).
- **Status LED (NeoPixel)**: added GPIO48 RGB NeoPixel status indicator with priority colors and blink patterns.
- **Web log (read-only, historical)**: initially added a browser log at `http://<esp_ip>/` with WebSocket streaming and a Clear button; in v2.1 this was replaced with manual HTTP log loading for stability.
- **Log timestamps**: added real-time timestamps from NTP (CET/CEST auto DST), fallback to uptime if NTP not yet synced.
- **MQTT discovery robustness**: discovery re-published for all known metadata keys after MQTT reconnect to restore friendly names/units.
- **Sensor metadata**: added friendly names for `K1B_Tpol`, `K1B_Tpol1`, `K2B_Tpol`, `K2B_Tpol1`.
- **Single-command gating**: only one command can be queued/in-flight at a time to prevent burst retries (new commands are rejected as busy).
- **Duplicate RX suppression**: identical MB→BOX JSON packets are suppressed in logs/MQTT for a short window to keep REFRESH bursts clean.
- **Boiler temp setpoint**: added PRD/PWR flow for `PVAL_3_0` (min/max/default tracking, range validation).
- **Additional setpoints**: added PRD/PWR flows and HA controls for DHW temp (PVAL_10_0), buffer min temp (PVAL_15_0), and circuit 2 day/night room temps (PVAL_140_0 / PVAL_141_0).

- **HA UI controls**: added Number entity for boiler temp setpoint and a query button (PRD 3 0), plus a separate commands/diagnostics dashboard card (`Home_Assistant_Dashboard_Card/card2.yaml`).

- **MQTT publish-on-change**: per-key dedupe to avoid re-publishing unchanged values and reduce HA load.
- **MQTT load reduction**: removed raw JSON and last_rx topics/discovery to avoid event floods in HA.
- **MQTT reconnect robustness**: added broker reachability probe with exponential backoff and explicit disconnect logging.
- **B_STATE throttle**: boiler state publishing limited to every 5 seconds to reduce UI churn.
- **Boot query sequence**: on startup, queues REFRESH -> RSTAT -> PRD 3/10/15/140/141 with delays to prefill min/max/default.

Details about MQTT discovery and NeoPixel behavior are documented in `MQTT.md`.

---

## 16.1 Recent changes (2026-05-06, firmware v2.1)

- **Firmware label**: current discovery version is `wifibox-mqtt-v2.1`.
- **MQTT discovery after HA/MQTT restart**: discovery now resolves sanitized keys back to original sensor metadata, so entities keep friendly names, units, device classes, and `state_class: measurement`.
- **HA online diagnostic**: added `binary_sensor.centrometal_biotec_l_wifibox_online`, driven by the retained MQTT availability topic.
- **MQTT reconnect**: first reconnect attempt is immediate after WiFi comes back, retry is faster during the first recovery window, MQTT socket waits are bounded, and discovery replay is staged.
- **Web UI stability**: the heavy WebSocket dashboard was disabled; the local web interface is now a lightweight status/control page with manual `/log` and on-demand `/api/state`.
- **Web controls**: added `Refresh values`, `Boiler refresh`, `Read statistics`, `Reboot ESP`, `1st heating circuit` (`PWR 99`), and `2nd heating circuit` (`PWR 129`).
- **Watchdog/OTA**: watchdog is enabled and OTA progress callbacks feed it during long uploads; WiFi stalls can recover by restart.
- **Home Assistant card**: `Home_Assistant_Dashboard_Card/HA_card.yaml` now includes a green/red WiFiBox online indicator and a compact 3-day weather forecast from `weather.forecast_home`.

---

## 16.2 Recent changes (2026-05-17, firmware v2.2)

- **Stored configuration**: WiFi and MQTT settings are stored in ESP32 NVS using `Preferences`.
- **Setup AP**: if no saved config exists, ESP starts `Centrometal-WiFiBox-Setup` and serves the setup page at `http://192.168.4.1/`.
- **Normal web UI**: when connected to configured WiFi, `/` remains the existing dashboard and `/settings` edits WiFi/MQTT settings.
- **Password handling**: saved passwords are not sent back to the browser; leave password fields blank to keep existing saved passwords.
- **Fallback behavior**: if configured WiFi stays offline too long, firmware switches to setup AP mode instead of repeatedly restarting.

---

## 17) Short summary of the most critical rules

1. **Outer frame:** `BB ... EE`, with `AA` escaping.
2. **Inner packet:** MB→BOX (`80 71`), BOX→MB (`71 80`), and the header difference.
3. **Integrity:** CRC32 + additional checksum (CC/CD + 7-bit).
4. **ACK:** always ACK `pktType=0x0A`.
5. **POLL:** always respond to `pktType=0x0B` / `LEN=3`.
6. **Commands:** send **only on POLL** (as a poll-reply).
7. **Confirm:** PWR is successful only when you see `PVAL_*`/`K*B_onOff`.

---

If someone continues this project: first ensure stable “WiFiBox behavior” (ACK+POLL), and only then proceed with injection using confirm/retry.
