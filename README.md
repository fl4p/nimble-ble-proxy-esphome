# nimble-ble-proxy

A standalone ESP32-S3 firmware that speaks the [aioesphomeapi](https://github.com/esphome/aioesphomeapi)
plaintext protocol so unmodified Home Assistant treats it as a regular ESPHome
Bluetooth proxy — but with **[NimBLE](https://github.com/h2zero/esp-nimble-cpp)**
as the BLE backend instead of Bluedroid.

Flash prebuilt releases from the browser: https://fl4p.github.io/nimble-ble-proxy-esphome/

I started this little project because the regular esphome proxy didn't connect
to my sketchy Bluetooth BMS, so I [vide-coded](docs/vibe.md) my own. This began as fun-project, and it
has become a more stable, complete and energy saving Wifi/Ble/Repeater/Bridge than other esp32 NAT routers I have used.
Specifically it is or can be:

* Esphome BLE proxy, you can use it outside of esphome env with their client libr (`TODO`)
* BLE cloner/repeater: connect to a device, copy all its ble services/characteristics and start advertising them and
  passthrough all reads/writes/notifies. Useful for ble range extension without wifi.
* BLE scanner: decodes BTHome enconded advertisement packages and looks up vendor detaisls
* SoftAP NAT router with port-mappings
* Many energy saving knobs to explore the power saving capabilities of an esp32/s3 chip
* Several API client connections at once, limit set at runtime (stock esphome proxy firmware supports only 1)
* Boilerplate for any coex WiFi/Bluetooth projects with web-interface

## Why

Home Assistant's ESPHome integration is the easy path to extending Bluetooth
coverage: HA connects to an ESPHome device over native aioesphomeapi, asks it
to scan, and pipes raw BLE advertisements + GATT operations through the
device. ESPHome implements this on top of **Bluedroid**
(`CONFIG_BT_BLUEDROID_ENABLED`), which is heavier and less flexible for
raw-advertisement throughput than NimBLE — and locked into ESPHome's whole
YAML/codegen/runtime stack.

This firmware is the minimum needed to look like an ESPHome Bluetooth proxy to
HA, with none of the rest of ESPHome attached. The motivation is a lighter,
more responsive BLE bridge under direct control, with room to layer custom
scan-filtering, batching, or peripheral-specific logic later. To my knowledge
nothing else does this on an ESP32 directly — `aioesphomeserver` (Python,
alpha) and `bleak_esphome`/`habluetooth` (Python middleware) exist, but no
native firmware.

## What it does

Implements just enough of the aioesphomeapi plaintext protocol that HA's
client accepts the device as a Bluetooth proxy:

- **Handshake & housekeeping** — `Hello`, `Connect`, `Ping`, `DeviceInfo`,
  `ListEntities`/`ListEntitiesDone`, `SubscribeLogs` (silently accepted).
- **Bluetooth proxy surface** (~15 messages) —
    - Raw advertisement subscribe/unsubscribe + batched
      `BluetoothLERawAdvertisementsResponse` stream.
    - Connection-slot bookkeeping
      (`SubscribeBluetoothConnectionsFree` / `BluetoothConnectionsFreeResponse`).
    - GATT connect / disconnect with MTU exchange.
    - GATT service / characteristic / descriptor discovery (chunked).
    - GATT read / write / notify (with CCCD subscription).
    - Pairing / unpairing (`BLUETOOTH_DEVICE_REQUEST_TYPE_PAIR` / `UNPAIR`,
      `CONFIG_NBP_SMP`) and a no-op `CLEAR_CACHE` — see
      [**Bonding**](#bonding) below.
- **Feature flags** advertised: `PASSIVE_SCAN | ACTIVE_CONNECTIONS |
  REMOTE_CACHING | PAIRING | CACHE_CLEARING | RAW_ADVERTISEMENTS` (`0x3f`;
  `PAIRING` drops out at `0x37` when built without `CONFIG_NBP_SMP`).
- **mDNS** — announces `_esphomelib._tcp` with the TXT records HA's discovery
  flow expects (`platform=ESP32`, `network=wifi`, `mac=…`, `version=…`, etc.).
- **Concurrent BLE links and API clients**: 2 and 2 on the no-PSRAM base
  build, up to 4 and 4 with `sdkconfig.defaults.psram` (default 3 and 3).
  The limits in use are set live in the dashboard (Settings, "slots") or
  with `POST /slots?api=N&ble=N`, 1..the compiled maximum
  ([`docs/web-ui.md`](docs/web-ui.md)). Lowering one keeps current clients
  and links.
- **HTTP OTA** on port 80 — `POST /update` (header `X-NBP-Confirm: yes`)
  writes the inactive OTA slot via `esp_ota_*` and reboots into it.
- **Optional clone mode** (`CONFIG_NBP_CLONE`) — mirror one BLE peripheral
  as a local GATT server so multiple centrals (HA + a vendor app) share one
  upstream link. Full spec in [`docs/clone.md`](docs/clone.md).
- **Web dashboard** on port 80 — `/` serves an embedded HTML page with two
  live charts (BLE activity, CPU + chip-temperature), a devices-seen table
  with one-click clone, a streaming log console, and tunables for CPU
  frequency, WiFi/BLE TX power, BLE scan duty, BLE advertising interval,
  WiFi power-save listen interval, device hostname, and BLE bonding
  (passkey, auto-bond list, stored bonds). Full
  spec in [`docs/web-ui.md`](docs/web-ui.md).
- **BLE-side HTTP transport** (`CONFIG_NBP_BLE_HTTPD`) — same dashboard,
  same endpoints, reachable via a GATT request/response service when WiFi
  isn't built in.

**Out of scope** (by design): sensors, switches, lights, voice assistant,
Noise encryption, password auth (deprecated in ESPHome 2026.1), bonding
replication across clones. HA never asks for these because the feature
flags don't advertise them.

## Bonding

Some BLE peripherals refuse to serve GATT on an unauthenticated link.
The proxy can bond with them, using NimBLE's Security Manager
(`CONFIG_NBP_SMP`, default on) and a static passkey held on the device.
There are two ways in, because they solve different failure modes:

**On request, from Home Assistant.** With the `PAIRING` feature flag
advertised, `bleak-esphome` lets `BleakClient.pair()` through as a
`BLUETOOTH_DEVICE_REQUEST_TYPE_PAIR`; the proxy runs SMP on the live link
and answers with `BluetoothDevicePairingResponse`. `UNPAIR` deletes the
stored keys. The ESPHome protocol carries no passkey, so a peer that asks
for one gets whatever `POST /bond?passkey=NNNNNN` last stored (default
`123456`) — set it before pairing.

**Automatically, on connect.** The PAIR request above can only arrive
after HA has connected *and* discovered services. Peers that drop the
link during discovery unless bonded — Felicity / SolarB packs are the
known case — never get that far. For those, put the address on the
**auto-bond list**: the proxy then runs SMP as soon as the GAP connect
completes and only reports the link to HA once pairing has resolved, so
discovery happens over an already-encrypted link.

    curl -X POST -H 'X-Bond-Confirm: yes' 'http://nimble-proxy.local/bond?passkey=123456'
    curl -X POST -H 'X-Bond-Confirm: yes' 'http://nimble-proxy.local/bond?add=A4:05:FD:13:98:6E'
    curl 'http://nimble-proxy.local/bond'
    # {"passkey":123456,"max":4,"auto":["a4:05:fd:13:98:6e"],"bonded":[...]}

The dashboard exposes the same thing: a **BLE bonding** panel (passkey,
auto-bond list, stored bonds) plus a `bond` button on each connectable
row of the devices table. Both lists are capped at
`CONFIG_BT_NIMBLE_MAX_BONDS` (4) — the size of NimBLE's NVS bond store.
`POST /bond?unbond=MAC` (or `unbond=all`) forgets stored keys, which is
the fix when a peer has been factory-reset and starts rejecting the
proxy's encrypted reconnects.

## WiFi setup over BLE (Improv)

With `CONFIG_NBP_IMPROV` (default on), the provisioning mode of
`CONFIG_NBP_AP_FALLBACK` also advertises the
[Improv Wi-Fi](https://www.improv-wifi.com/ble/) BLE service. Provisioning
mode starts when no credentials are stored, or when the saved network gives
no IP within `CONFIG_NBP_AP_FALLBACK_SECS` at boot. Then either:

- open https://www.improv-wifi.com/ in Chrome (desktop or Android), start
  the BLE setup and pick the device by its hostname, or
- let Home Assistant find it: the `improv_ble` integration offers it under
  **Settings → Devices & services → Discovered**.

The phone sends SSID and password, the device joins while the phone stays
connected, reports success with `http://<ip>/` as the next page, stores the
credentials where the setup form does (NVS namespace `wifi`) and reboots
into normal mode. A wrong password ends in "unable to connect" and the
device stays in provisioning mode.

Improv is unauthenticated and the credentials cross the air unencrypted,
the same exposure as the open setup AP: anyone in range while the device is
offline can point it at a network. Once the device is online, or after a
reboot into normal mode, the service and its advertisement are gone. To
test from a Mac: `scripts/improv_provision.py` (uses py-improv-ble-client,
the library behind Home Assistant's integration).

## Architecture

```
main/                      app_main; orders bring-up of every component
components/
├── api_proto/             nanopb-generated bindings for the api.proto subset
├── api_server/            plaintext frame codec, handshake, BT request handlers,
│                          dashboard endpoints (stats / log / level / txpower /
│                          cpufreq / scan / hostname / wifips / slots / advitvl / trace
│                          / reboot / devices / bond), embedded web/index.html
├── ble_backend/           NimBLE wrappers — scanner, connection slots, GATT
│                          discovery, adv interval state, SMP passkey holder,
│                          bonding worker + auto-bond list
├── ble_clone/             optional (CONFIG_NBP_CLONE) — supervisor task +
│                          upstream client + local GATT mirror + /clone endpoint
├── ble_httpd/             optional (CONFIG_NBP_BLE_HTTPD) — GATT request/
│                          response service that routes the same dashboard
│                          endpoints over Web Bluetooth
├── improv_ble/            optional (CONFIG_NBP_IMPROV) — Improv Wi-Fi BLE
│                          service, only during SoftAP provisioning
├── mdns_announce/         _esphomelib._tcp registration
├── ota/                   HTTP POST /update via esp_ota_*; owns the shared
│                          httpd that the dashboard piggybacks on
└── wifi_sta/              STA bring-up from include/wifi_creds.h; reads
                           listen_interval from NVS for power save
include/
├── proxy_config.h         tunables (max_conn, scan timing, feature flags,
│                          runtime hostname accessor)
└── wifi_creds.h.example   SSID/PSK template — real file is gitignored
web/
└── index.html             dashboard single-source: HTTP fetch OR Web
                           Bluetooth transport, auto-detected at boot
```

The `api_server` and `ble_backend` components are decoupled — `ble_backend`
publishes via a function-pointer seam (`publish::install`) so it doesn't
depend on the API server. `ble_clone` and `ble_httpd` plug into the same
NimBLE singleton without a circular dep on `api_server`.

## Build profiles

These Kconfig switches under `nimble-ble-proxy` choose what gets compiled in:

| Kconfig                    | Default | What it adds                                                                                                                                                                                                                                                                                                                                                                    |
|----------------------------|---------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `CONFIG_NBP_WIFI`          | `y`     | STA + mDNS + dashboard httpd + aioesphomeapi server + embedded dashboard HTML                                                                                                                                                                                                                                                                                                   |
| `CONFIG_NBP_OTA`           | `y`     | `POST /update` HTTP OTA endpoint. Turn off for a lockdown build where firmware updates require serial.                                                                                                                                                                                                                                                                          |
| `CONFIG_NBP_AP_FALLBACK`   | `n`     | When STA can't associate within `CONFIG_NBP_AP_FALLBACK_SECS`, fall back to a SoftAP at `<hostname>-setup` (192.168.4.1) with a one-page form that POSTs credentials to NVS and reboots. Replaces edit-`wifi_creds.h`-and-reflash for first-time setup.                                                                                                                         |
| `CONFIG_NBP_IMPROV`        | `y`     | Needs `NBP_AP_FALLBACK` and `NBP_BLE`. While the setup AP is up, also offer [Improv Wi-Fi over BLE](https://www.improv-wifi.com/ble/), so a phone can send credentials without joining the AP; see [WiFi setup over BLE](#wifi-setup-over-ble-improv). Inactive outside provisioning; costs 12 KB flash (16.5 KB on C3) and under 100 B static RAM.                             |
| `CONFIG_NBP_NAT_ROUTER`    | `n`     | SoftAP + NAPT out the STA uplink, with `/nat` (status + AP creds) and `/portmap` (inbound forwards). `/nat` also lists connected clients — MAC, leased IP, RSSI, and DHCP hostname (captured via a custom lwIP hook; see `components/dhcps_hostname`). Shown in the dashboard NAT panel.                                                                                        |
| `CONFIG_NBP_MDNS_REFLECTOR` | `y` with NAT | One-way mDNS reflector: SoftAP clients' queries for allowlisted service types (default `_home-assistant._tcp.local`) go to the LAN, the LAN's answers come back to the SoftAP. `GET/POST /mdns`; see CLAUDE.md "mDNS reflector". |
| `CONFIG_NBP_BLE_HTTPD`     | `n`     | GATT request/response service (Web Bluetooth dashboard)                                                                                                                                                                                                                                                                                                                         |
| `CONFIG_NBP_CLONE`         | `n`     | Clone supervisor, upstream client, local GATT mirror, `/clone` endpoint                                                                                                                                                                                                                                                                                                         |
| `CONFIG_NBP_SMP`           | `n`     | Static-passkey pairing as central (paired upstream peripherals). Passkey is set via `POST /clone?passkey=N`                                                                                                                                                                                                                                                                     |
| `CONFIG_NBP_DEVICES_PANEL` | `y`     | 64-entry devices-seen table + `/devices` + dashboard table                                                                                                                                                                                                                                                                                                                      |
| `CONFIG_NBP_WEB_CONSOLE`   | `y`     | 64 KiB log ring + `/log` + on-page console                                                                                                                                                                                                                                                                                                                                      |
| `CONFIG_NBP_BLE_AUTO_OFF`  | `n`     | Supervisor task that quiesces the BLE radio when idle: pauses the central scan when no API client / GATT link / clone needs it, and suspends advertising when WiFi is up and no central/clone needs the peripheral (kept on when WiFi is down so the BLE dashboard stays reachable). Idle grace `CONFIG_NBP_BLE_AUTO_OFF_IDLE_SECS` (default 30 s); re-activation is immediate. |

Two common profiles:

- **WiFi build** (default `sdkconfig.defaults`) — full dashboard via HTTP,
  HA proxy active. ~1.18 MB.
- **BLE-only build** (`sdkconfig.defaults.bletest`) — `CONFIG_NBP_WIFI=n`,
  `CONFIG_NBP_BLE_HTTPD=y`. Same dashboard over Web Bluetooth. ~0.62 MB.

## Build

Build with ESP-IDF 6.0.3, the version CI uses (`v6.0.3` in
`.github/workflows/build.yml`). The IDF 6 compile fix in the root
`CMakeLists.txt` is gated on `IDF_VERSION_MAJOR >= 6`, so the IDF 5.5
path is still there but untested. The nanopb generator needs `protobuf` and
`grpcio-tools` in the IDF Python env. Component manager pulls
[`h2zero/esp-nimble-cpp ^2.5.0`](https://github.com/h2zero/esp-nimble-cpp)
and `nanopb`. A small patch is auto-applied to the managed NimBLE-CPP
header by `components/api_server/CMakeLists.txt` (adds `setNotifyCallback`
so notify registration can skip the CCCD write — see clone pitfall 13.x).

```sh
cp include/wifi_creds.h.example include/wifi_creds.h
# edit SSID / PSK
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

After the first serial flash, subsequent updates can go over WiFi:

```sh
curl -H 'X-NBP-Confirm: yes' --data-binary @build/nimble_ble_proxy.bin http://<device-ip>/update
```

Every state-changing `POST` (`/update`, `/reboot`, `/level`, `/txpower`,
`/cpufreq`, `/wifips`, `/clone`, …) needs `X-NBP-Confirm: yes`; `/nat`,
`/portmap`, `/bond` and `/crash` keep their own `X-*-Confirm` headers. A
web page on another origin cannot send a custom header, so it cannot fire
these routes; see [`docs/web-ui.md`](docs/web-ui.md#endpoints). The
`ws://<device>/api` bridge refuses a browser handshake from a foreign
origin the same way.

Or, for a BLE-only build (no WiFi):

```sh
idf.py -DSDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.defaults.bletest' fullclean build
```

Partitions: dual-OTA on 8 MB flash (`ota_0` + `ota_1`, no factory slot). If
both slots get bricked, re-flash via serial. A boot-guard
(`CONFIG_NBP_CLONE_BOOT_GUARD`) disables clone on the next boot if the
previous one panicked early, so a misconfigured clone target can't lock
the device into a reboot loop.

## Verify

Run [`scripts/test_proxy_connect.py`](scripts/test_proxy_connect.py) to drive
the device with `aioesphomeapi` directly — it logs in, fetches `device_info`,
subscribes to adverts, and prints the stream.

In HA, the proxy shows up under **Settings → Devices & services → Discovered**
as an ESPHome device. Confirm, and it starts serving as a Bluetooth scanner
allocation (visible via the `bluetooth/subscribe_connection_allocations`
WebSocket call).

## State

End-to-end-verified against live Home Assistant:

- mDNS discovery + handshake + DeviceInfo
- 220–240 raw adverts/s from 10+ unique peripherals
- Multi-client API server (HA + smoke test simultaneously)
- 9-slot scanner allocation registered in HA's bluetooth registry
- Routing wins against another Bluedroid proxy on the same LAN
- HTTP OTA round-trip
- Dashboard live in a phone browser (HTTP) and via a Web Bluetooth Chrome
  page (BLE transport) against the same firmware
- Clone-mode: ANT-BLE20PHUB BMS mirrored to batmon-ha (1:1 NOTIFY fan-out),
  Victron SmartShunt under SMP static-passkey pairing

Bring-up notes, bugs hit, and resolutions are in [`FINDINGS.md`](FINDINGS.md).
Deeper specs:

- [`docs/web-ui.md`](docs/web-ui.md) — dashboard, every HTTP/BLE endpoint,
  the boot order, and per-component cost breakdown.
- [`docs/clone.md`](docs/clone.md) — clone-mode architecture, NimBLE
  constraints discovered during bring-up, verification recipe.

## License

MIT.
