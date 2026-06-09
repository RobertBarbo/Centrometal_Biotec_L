# Boiler Command Notes

Current firmware queues commands and sends them only as a boiler POLL reply. Do not send commands outside the POLL window.

## Implemented Commands

| Command | Purpose | Confirm state |
|---------|---------|---------------|
| `{"PWR 99":1}` / `{"PWR 99":0}` | 1st heating circuit on/off | `PVAL_99_0` / `K1B_onOff` |
| `{"PWR 129":1}` / `{"PWR 129":0}` | 2nd heating circuit on/off | `PVAL_129_0` / `K2B_onOff` |
| `{"REFRESH":0}` | Refresh values | next telemetry snapshot |
| `{"RSTAT":0}` | Read statistics | statistics response |
| `{"PRD 3 0":"ALL"}` | Read boiler temperature setpoint range | `PVAL_3_0`, `PMIN_3_0`, `PMAX_3_0`, `PDEF_3_0` |
| `{"PWR 3":<value>}` | Boiler temperature setpoint | `PVAL_3_0` |
| `{"PWR 10":<value>}` | DHW temperature setpoint | `PVAL_10_0` |
| `{"PWR 15":<value>}` | Buffer minimum temperature | `PVAL_15_0` |
| `{"PWR 140":<value>}` | Day room temperature, 2nd circuit | `PVAL_140_0` |
| `{"PWR 141":<value>}` | Night room temperature, 2nd circuit | `PVAL_141_0` |

## Recorded Examples

### Boiler Temperature Setpoint

```text
RX(BOX->MB) {"PRD 3 0":"ALL"}
RX(MB->BOX) {"PVAL_3_0":90,"PMIN_3_0":75,"PMAX_3_0":90,"PDEF_3_0":85}
RX(BOX->MB) {"PWR 3":89}
RX(MB->BOX) {"PVAL_3_0":89}
RX(MB->BOX) {"K2B_Tpol1":44.3}
RX(BOX->MB) {"PWR 3":90}
RX(MB->BOX) {"PVAL_3_0":90}
```

`PVAL_3_0` is bounded by `PMIN_3_0` and `PMAX_3_0`. In the observed data the allowed range was 75 to 90 C, with default 85 C. The command step is 1 C with no decimal value.

### Buffer Minimum Temperature

```text
RX(BOX->MB) {"PRD 15 0":"ALL"}
RX(MB->BOX) {"PVAL_129_0":1,"PVAL_15_0":25,"PMIN_15_0":5,"PMAX_15_0":64,"PDEF_15_0":20}
RX(BOX->MB) {"PWR 15":30}
RX(MB->BOX) {"PVAL_15_0":30}
```

### DHW Temperature

```text
RX(BOX->MB) {"PRD 10 0":"ALL"}
RX(MB->BOX) {"PVAL_10_0":52,"PMIN_10_0":40,"PMAX_10_0":80,"PDEF_10_0":50}
RX(BOX->MB) {"PWR 10":53}
RX(MB->BOX) {"PVAL_10_0":53}
```

### Day Room Temperature, 2nd Circuit

```text
RX(BOX->MB) {"PRD 140 0":"ALL"}
RX(MB->BOX) {"PVAL_140_0":23.0,"PMIN_140_0":5.0,"PMAX_140_0":30.0,"PDEF_140_0":20.0}
RX(BOX->MB) {"PWR 140":23.1}
RX(MB->BOX) {"PVAL_140_0":23.1}
RX(BOX->MB) {"PWR 140":23}
RX(MB->BOX) {"PVAL_140_0":23.0}
```

### Night Room Temperature, 2nd Circuit

```text
RX(BOX->MB) {"PRD 141 0":"ALL"}
RX(MB->BOX) {"PVAL_141_0":21.0,"PMIN_141_0":5.0,"PMAX_141_0":30.0,"PDEF_141_0":20.0}
RX(BOX->MB) {"PWR 141":21.1}
RX(MB->BOX) {"PVAL_141_0":21.1}
RX(BOX->MB) {"PWR 141":21}
RX(MB->BOX) {"PVAL_141_0":21.0}
```

## Observed But Not Implemented

### Glow / Ember State

```text
RX(MB->BOX) {"PVAL_578_0":0,"B_zar":0}
RX(MB->BOX) {"PVAL_578_0":1,"B_zar":1}
```

Observed value is `0` or `1`. This is intentionally left unimplemented.

### Boiler Return Temperature

```text
RX(MB->BOX) {"PVAL_9_0":64}
RX(MB->BOX) {"PVAL_9_0":65}
```

Observed range appears to be 60 to 70 C. This is currently read-only.
