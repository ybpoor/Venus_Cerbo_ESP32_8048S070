# Victron Venus OS MQTT Topics

This document lists the Venus OS `dbus-mqtt` topics parsed by [src/main.cpp](../src/main.cpp), along with state/mode mappings and CLI debugging commands.

Replace `<portal>` with your **VRM Portal ID** (e.g. `b827eb123456`) and `<instance>` with the discovered Victron D-Bus device instance (e.g. `276`, `279`, `288`).

---

## Protocol Overview

- **Subscribe:** `N/<portal>/#` (or `N/#` when Portal ID is blank for auto-discovery)
- **Keepalive publish:** `R/<portal>/keepalive` with payload `{}` every **30 seconds**
- **Payload format:** JSON object containing a `value` key, e.g. `{"value": 87.5}` or `{"value": "SmartShunt 500A/50mV"}`
- **Packet buffer:** `2048` bytes (`-DMQTT_MAX_PACKET_SIZE=2048`)
- **Staleness timeout:** `90` seconds (`STALE_MS`), after which unrefreshed metrics display `--`
- **Read-only:** No `W/` write topics are ever published.

---

## Subscribed & Parsed Topics

### Device Metadata (all services)
| Topic | Usage |
| --- | --- |
| `N/<portal>/<service>/<instance>/ProductName` | Friendly hardware model name |
| `N/<portal>/<service>/<instance>/CustomName` | User-assigned name from VictronConnect / Venus OS (preferred over `ProductName`) |

### System Aggregates (`system/0`)
| Topic | Metric |
| --- | --- |
| `N/<portal>/system/0/Dc/Battery/Soc` | System battery State of Charge (%) |
| `N/<portal>/system/0/Dc/Battery/Voltage` | System battery voltage (V) |
| `N/<portal>/system/0/Dc/Battery/Current` | System battery current (A) |
| `N/<portal>/system/0/Dc/Battery/Power` | System battery power (W, positive = charging) |
| `N/<portal>/system/0/Dc/Battery/State` | Battery state (`0` = idle, `1` = charging, `2` = discharging) |
| `N/<portal>/system/0/Dc/Battery/TimeToGo` | Estimated time remaining (seconds) |
| `N/<portal>/system/0/Dc/Pv/Power` | Total PV power across all solar chargers (W) |
| `N/<portal>/system/0/Ac/Consumption/L1/Power` | AC consumption phase L1 (W) |
| `N/<portal>/system/0/Ac/Consumption/L2/Power` | AC consumption phase L2 (W) |
| `N/<portal>/system/0/Ac/Consumption/L3/Power` | AC consumption phase L3 (W) |
| `N/<portal>/system/0/Ac/ActiveIn/L1/P` | Active AC input power phase L1 (W) |
| `N/<portal>/system/0/Ac/ActiveIn/L2/P` | Active AC input power phase L2 (W) |
| `N/<portal>/system/0/Ac/ActiveIn/L3/P` | Active AC input power phase L3 (W) |
| `N/<portal>/system/0/Ac/Grid/L1/Power` | Grid meter power L1 fallback (W, if `ActiveIn` unavailable) |
| `N/<portal>/system/0/Ac/Grid/L2/Power` | Grid meter power L2 fallback (W) |
| `N/<portal>/system/0/Ac/Grid/L3/Power` | Grid meter power L3 fallback (W) |
| `N/<portal>/system/0/Ac/ActiveIn/L1/V` | Grid / AC input voltage (V) |
| `N/<portal>/system/0/Ac/ActiveIn/L1/F` | Grid / AC input frequency (Hz) |
| `N/<portal>/system/0/Ac/ActiveIn/Source` | Active AC input source enum |

### Battery Monitor (`battery/<instance>`)
| Topic | Metric |
| --- | --- |
| `N/<portal>/battery/<instance>/Soc` | Battery State of Charge (%) |
| `N/<portal>/battery/<instance>/Dc/0/Voltage` | Battery voltage (V) |
| `N/<portal>/battery/<instance>/Dc/0/Current` | Battery current (A) |
| `N/<portal>/battery/<instance>/Dc/0/Power` | Battery power (W) |
| `N/<portal>/battery/<instance>/Dc/0/Temperature` | Battery temperature (°C) |
| `N/<portal>/battery/<instance>/TimeToGo` | Estimated time remaining (seconds) |
| `N/<portal>/battery/<instance>/ConsumedAmphours` | Consumed Ah |

### Solar Charger / MPPT (`solarcharger/<instance>`)
| Topic | Metric |
| --- | --- |
| `N/<portal>/solarcharger/<instance>/Yield/Power` | Instantaneous PV output power (W) |
| `N/<portal>/solarcharger/<instance>/Pv/V` | Solar array voltage (V) |
| `N/<portal>/solarcharger/<instance>/Pv/I` | Solar array current (A) |
| `N/<portal>/solarcharger/<instance>/History/Daily/0/Yield` | Today's solar yield (kWh) |
| `N/<portal>/solarcharger/<instance>/History/Daily/1/Yield` | Yesterday's solar yield (kWh) |
| `N/<portal>/solarcharger/<instance>/History/Daily/0/MaxPower` | Today's peak solar power (W) |
| `N/<portal>/solarcharger/<instance>/State` | Charger state enum |
| `N/<portal>/solarcharger/<instance>/ErrorCode` | Charger error code (`0` = none) |
| `N/<portal>/solarcharger/<instance>/Dc/0/Voltage` | Battery voltage measured at the MPPT (V) |

### VE.Bus / Inverter (`vebus/<instance>` or `inverter/<instance>`)
| Topic | Metric |
| --- | --- |
| `N/<portal>/<svc>/<instance>/Ac/Out/L1/P` | AC output load power (W) |
| `N/<portal>/<svc>/<instance>/Ac/Out/L1/V` | AC output voltage (V) |
| `N/<portal>/<svc>/<instance>/Ac/Out/L1/F` | AC output frequency (Hz) |
| `N/<portal>/<svc>/<instance>/Ac/ActiveIn/L1/P` | AC input power (W) |
| `N/<portal>/<svc>/<instance>/Ac/ActiveIn/L1/V` | AC input voltage (V) |
| `N/<portal>/<svc>/<instance>/Ac/ActiveIn/L1/F` | AC input frequency (Hz) |
| `N/<portal>/<svc>/<instance>/Ac/ActiveIn/Connected` | AC input connected flag (`0` / `1`) |
| `N/<portal>/<svc>/<instance>/State` | Inverter / VE.Bus state enum |
| `N/<portal>/<svc>/<instance>/Mode` | Inverter mode enum |
| `N/<portal>/<svc>/<instance>/Soc` | Fallback SoC (%) when no battery monitor is present |

---

## Decoded Enum Values

### Solar Charger State (`solarcharger/*/State`)
| Code | Label |
| --- | --- |
| `0` | Off |
| `2` | Fault |
| `3` | Bulk |
| `4` | Absorption |
| `5` | Float |
| `6` | Storage |
| `7` | Equalize |
| `11` | Other / Hub-1 |
| `245` | Starting up |
| `247` | Auto equalize |
| `252` | External control |

### Inverter / VE.Bus State (`vebus/*/State`)
| Code | Label |
| --- | --- |
| `0` | Off |
| `1` | Low power |
| `2` | Fault |
| `3` | Bulk |
| `4` | Absorption |
| `5` | Float |
| `6` | Storage |
| `7` | Equalize |
| `8` | Passthrough |
| `9` | Inverting |
| `10` | Power assist |

### Inverter Mode (`vebus/*/Mode`)
| Code | Label |
| --- | --- |
| `1` | Charger only |
| `2` | Inverter only |
| `3` | On |
| `4` | Off |

### Active AC Input Source (`system/0/Ac/ActiveIn/Source`)
| Code | Label |
| --- | --- |
| `0` | None |
| `1` | Grid |
| `2` | Generator |
| `3` | Shore power |

---

## Testing MQTT Manually on Your LAN

From any Linux/macOS machine with `mosquitto-clients` installed:

```bash
# Terminal 1: watch all Venus notifications
mosquitto_sub -h <CERBO_IP> -t 'N/#' -v

# Terminal 2: trigger a full Venus publish with a keepalive
mosquitto_pub -h <CERBO_IP> -t 'R/<PORTAL_ID>/keepalive' -m '{}'
```

Add `-u <username> -P <password>` if authentication is enabled on your broker.
