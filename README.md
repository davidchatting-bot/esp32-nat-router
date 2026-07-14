# esp32-nat-router

An ESP32 that broadcasts its own **open (no password) WiFi network** and bridges it to the internet over a home WiFi connection you configure through a captive portal — a pocket WiFi NAT router.

Join the open network, a setup page pops up automatically, pick your home WiFi and enter its password. Once connected, anyone on the open network gets real internet access, routed through the ESP32.

## How it works

- **AP** (always on) — open SSID `esp32-nat-router` at `192.168.4.1`, with its own DHCP server.
- **Captive portal** — a DNS server on `:53` answers every query with the AP's own IP so your OS pops the setup page automatically, plus the usual per-OS probe endpoints (`/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt`) so iOS/Android/Windows all trigger it correctly.
- **STA** — joins your home WiFi using credentials saved in NVS, auto-connecting on every boot. The setup page stays reachable at `192.168.4.1` at all times, so you can fix a wrong password or switch networks later.
- **NAT bridge** — once STA gets an IP, NAPT (`esp_netif_napt_enable`) forwards traffic from the open AP out through the STA connection. The DNS server switches from hijacking to forwarding queries to the real upstream DNS server at the same time — it only impersonates the internet while unconfigured.

Built with [PlatformIO](https://platformio.org/), `framework = espidf` (not Arduino) — NAT needs `sdkconfig` options that Arduino's prebuilt libraries don't expose.

## Build & flash

```bash
pio run                 # build
pio run -t upload       # flash over /dev/ttyUSB0
pio device monitor -b 921600
```

Targets an Adafruit HUZZAH32 Feather (`board = featheresp32`). Edit `platformio.ini` if your board or serial port differs.

## Network details

| Setting | Value |
|---|---|
| SSID | `esp32-nat-router` (open, no password) |
| AP IP | `192.168.4.1` |
| DHCP range | assigned by esp_netif's default AP config |

## Files

```
platformio.ini        — board/framework config
sdkconfig.defaults     — NAPT/forwarding flags
src/
  main.c               — app_main, wires everything together
  wifi_net.c/.h         — AP+STA setup, NVS credentials, NAPT enable
  captive_dns.c/.h      — DNS hijack (unconfigured) / forward (connected)
  http_portal.c/.h      — setup page, JSON API, OS captive-portal probes
```

## Status

Built, flashed, and confirmed bridging real internet traffic (DNS + HTTP + HTTPS tested end-to-end).
