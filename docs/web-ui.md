# Web UI spec

The proxy ships a small web dashboard. The HTML/JS live in
`web/index.html` — a single file that is the source of truth for both
transports:

- **HTTP mode** (default `CONFIG_NBP_WIFI=y` build): the file is
  embedded via `EMBED_FILES` and served by `stats.cpp::root_get` on
  the OTA httpd at `http://<proxy>/`. All other endpoints below
  (`/stats.json`, `/log`, …) are siblings on the same listener — no
  second HTTP socket.
- **Web Bluetooth mode** (`CONFIG_NBP_BLE_HTTPD=y`, typically with
  `CONFIG_NBP_WIFI=n`): the same file is loaded off-device (open it
  as `file://`, or host it on a static URL) and talks to the device
  over a GATT request/response service. See *BLE transport* below.

The page auto-detects which transport to use at boot: it probes
`GET /level`; if that succeeds it stays in HTTP mode, otherwise it
falls back to BLE and shows a **Connect** button. The query flag
`?ble` forces BLE explicitly when the page is hosted by a server that
happens to answer `/level` with something unrelated.

All HTTP endpoints are unauthenticated on the assumption of a trusted
LAN. The BLE transport is not: it serves requests only over a link paired
with the device passkey (see *Pairing* under *BLE transport*).

The layout is responsive: the page declares
`<meta name=viewport content="width=device-width,initial-scale=1">`, uses
`box-sizing: border-box` globally, lays out the control row with
`flex-wrap`, and sizes both uPlot canvases from each chart wrapper's live
`clientWidth` (clamped to 900). A media query at `max-width:640px` tightens
padding and font size for phones. Scrollbars and form controls are dark
to match the chart/console panels.

## Build-time gates

Six Kconfig flags shape what gets compiled in. Edit in
`idf.py menuconfig` → `nimble-ble-proxy`, or set in
`sdkconfig.defaults` / `sdkconfig.defaults.bletest`.

| Kconfig | Default | Cost when ON | What it gates |
|---|---|---|---|
| `CONFIG_NBP_WIFI` | `y` | ~500 KB flash (WiFi stack + httpd + mDNS) | STA bring-up, mDNS, aioesphomeapi server, the HTTP dashboard endpoints, embedded `web/index.html` + `web/favicon.svg` |
| `CONFIG_NBP_OTA` | `y` | code-gated; `app_update` dep always linked | `POST /update` HTTP OTA endpoint. The OTA flash code paths are `#if CONFIG_NBP_OTA` in `ota.cpp` so the linker GCs them when off; turn off for a lockdown build that requires serial flash. The shared httpd listener stays up either way for the dashboard. |
| `CONFIG_NBP_AP_FALLBACK` | `n` | ~15 KB flash, extra netif + httpd | SoftAP fallback when STA can't associate within `CONFIG_NBP_AP_FALLBACK_SECS`. Hosts a single page at `192.168.4.1/` with a form that POSTs `/wifi?ssid=…&psk=…` into NVS namespace `wifi` and reboots. Credential lookup at boot: NVS first, then `wifi_creds.h` if present, then AP fallback. Makes `wifi_creds.h` optional. |
| `CONFIG_NBP_BLE_HTTPD` | `n` | ~4 KB flash | GATT request/response service that lets Web Bluetooth talk to the same handlers |
| `CONFIG_NBP_CLONE` | `n` | ~20 KB flash, ~10-15 KB RAM when active | clone supervisor + local GATT mirror + `/clone` endpoint + dashboard clone button + synthetic clone-target row |
| `CONFIG_NBP_SMP` | `y` | ~2 KB flash + 3 KB stack while bonding | static-passkey pairing as central (paired upstream peripherals); the `PAIRING` BT-proxy feature flag and the PAIR/UNPAIR handlers; `/bond` endpoint + dashboard bonding panel + per-row bond button; `passkey` field on `/clone` |
| `CONFIG_NBP_DEVICES_PANEL` | `y` | ~12 KB BSS | scanner device table, `/devices`, dashboard table |
| `CONFIG_NBP_WEB_CONSOLE` | `y` | 64 KB BSS (NimBLE DEBUG) / 8 KB BSS | `esp_log_set_vprintf` hook, ring buffer, `/log`, on-page console |

A BLE-only build flips `NBP_WIFI=n` + `NBP_BLE_HTTPD=y` — see
`sdkconfig.defaults.bletest`. With `NBP_WIFI=n` the linker GCs the
entire HTTP handler set, so the BLE-only build is ~75 KB smaller than
the WiFi build even though both expose the same dashboard.

The rate chart, the system chart, the tunables panel and its
`/trace` / `/txpower` / `/cpufreq` / `/scan` / `/advitvl` / `/wifips`
/ `/hostname` endpoints are always compiled in — they cost <100 B BSS
combined.

## Endpoints

In HTTP mode the paths below are at `http://<proxy>/<path>` (port 80,
ESP-IDF httpd default). In Web Bluetooth mode the same `<method>
<path>?<query>` line is sent as a single GATT write (see *BLE
transport*); responses arrive on the notify characteristic. The
client-side `apiText` / `apiJson` helpers in `web/index.html` paper
over the difference.

**Every state-changing `POST` over HTTP needs a confirm header**, else
400. `/level`, `/txpower`, `/cpufreq`, `/scan`, `/advitvl`, `/wifips`,
`/slots`, `/hostname`, `/passkey`, `/liveness`, `/trace`, `/reboot`, `/clone` and
the OTA `/update` need `X-NBP-Confirm: yes` (`include/http_confirm.h`);
`/nat` and `/portmap` need `X-Nat-Confirm: yes`, `/bond` needs
`X-Bond-Confirm: yes` and `/crash`, `/crash-test` need `X-Crash-Confirm:
yes` (older, per-endpoint). It is a CSRF guard, not authentication: a page
on another origin cannot send a custom header without a CORS preflight,
which httpd never answers, so a drive-by form post or no-cors `fetch()`
from any page open on the LAN cannot reach these routes. Anyone on the LAN
can still send the header. The dashboard's `confirmHeaders()` adds them;
the BLE transport carries no headers and needs a paired link instead
(see *Pairing* under *BLE transport*). Example:
`curl -X POST -H 'X-NBP-Confirm: yes' 'http://<proxy>/wifips?li=0'`.

The one exception is `POST /wifi` on the SoftAP provisioning server
(`CONFIG_NBP_AP_FALLBACK`, 192.168.4.1 on an open AP): it is a plain HTML
form that must work in JS-less captive-portal views, and any client on
that open AP can already reconfigure the device, so it stays unguarded.

**`ws://<proxy>/api` (`CONFIG_NBP_WS_PROXY`) checks `Origin` at the
handshake**, before the 101, because browsers apply no CORS to
WebSockets. Accepted: no `Origin` (non-browser clients); an `Origin`
whose host[:port] equals the `Host` header (the on-device dashboard;
default ports and case ignored); an exact entry of
`CONFIG_NBP_WS_ORIGIN_ALLOWLIST` (space/comma separated, default empty,
since no off-device page uses the bridge). Everything else, including
`Origin: null` (file:// pages, sandboxed iframes), gets 403 and counts in
`/stats.json` `ws_origin_refused` (`ws_sessions` = live bridges). Not
covered: DNS rebinding (the attacker's name resolving to the proxy makes
its page same-origin), which also defeats the confirm headers.

### `GET /` — dashboard HTML

Single self-contained page sourced from `web/index.html`, embedded
into the WiFi build via `EMBED_FILES` in
`components/api_server/CMakeLists.txt` and served by `root_get`. The
embed is conditional on `CONFIG_NBP_WIFI` so BLE-only builds don't
carry the ~21 KB of HTML they can't serve. Pulls uPlot 1.6.31 CSS+JS
and ansi\_up v5 from jsdelivr.

Layout (top → bottom):

1. **Rate chart** — uPlot, width auto-fits up to 900 × 320, 120-sample
   rolling window (~2 min). Series: reads/s, writes/s, notifies/s,
   adverts/s, active connections, free heap (KB, right axis with explicit
   `size:52` so the labels aren't clipped, dashed). Per-second deltas
   computed client-side from cumulative counters returned by
   `/stats.json`. Negative deltas (counter reset after reboot) are clamped
   to `null` so uPlot draws a gap instead of a spike.
2. **System chart** — uPlot, width-matched to the rate chart, height 200.
   Per-core CPU% (`cpu0` red, `cpu1` orange) on a 0–100 left axis, plus a
   10-sample moving average of chip temperature (`temp °C`, cyan) on a
   separate right scale with `size:42`. The raw `s.temp_c` feeds the MA
   buffer but isn't itself drawn — the sensor jitter looks like noise.
3. **Devices table** *(if `CONFIG_NBP_DEVICES_PANEL`)* — every unique MAC
   the scanner has seen. Columns: MAC, name, RSSI, adv/s, total adverts,
   age. Sorted by total adverts descending. Rows whose `age > 10 s` get
   the `.stale` class (40 % opacity). Wrapped in `<div class=devwrap>`
   with `overflow-x:auto` so the table can scroll horizontally on phones
   without forcing the rest of the page wider.
4. **Tunables panel** — vertical stack of four labelled groups (a flex-
   column with one flex-wrap row per group, separated by hairline rules
   so the surface stays scannable as it grows):
   - **CPU** — `freq` (80 / 160 / 240 MHz), `light sleep` checkbox.
   - **WiFi** — `TX` (off / 8 / 11 / 14 / 17 / 20 / 21 dBm), `PS` (off /
     1×DTIM / 3 / 5 / 10).
   - **BLE** — `TX` (-12..+9 dBm in 3 dB steps, plus **`off`**), `adv`
     (default / 100 / 200 / 500 / 1000 / 2000 ms — annotated with the
     resulting rate), `scan` duty preset (50 % / 25 % / 10 % / 3 %),
     `active scan` checkbox, `log` (NimBLE log level 0–5). The `off`
     entry (`POST /txpower?ble=off`) **fully shuts BLE down** —
     `NimBLEDevice::deinit`, host + controller — not just a radio
     quiesce: the scanner/proxy, the BLE dashboard (`ble_httpd`) and any
     clone mirror all go away. It is runtime-only with **no live
     re-enable** (a reboot brings BLE back at the stored dBm), so the UI
     `confirm()`s first and reverts the dropdown on cancel. `/txpower`
     reports the state as `ble_off`; while off, a dBm POST is rejected
     ("reboot to re-enable").
   - **device** — `name` (hostname text field with validation and a
     blue/green/red border state), `reboot device` button (red, with a
     `confirm()` guard; turns blue and re-labels "reboot to apply" after
     a hostname or WiFi-PS save that needs an association restamp).

   WiFi TX is auto-disabled when the device reports `wifi:0` (runtime
   off via `?wifi=0`, or the BLE-only build where WiFi is compiled out).
   The `off` entry is hidden when `/txpower` reports `wifi_off_ok:false`
   (builds without the BLE transport refuse it, see below) and asks for
   confirmation otherwise.
   On first connect the page issues one GET per endpoint to preselect
   every control from the live state, then wires `onchange` handlers
   that POST single-field updates. "BLE scan" controls the central-role
   scanner (advertisement ingest + clone-upstream discovery); the proxy
   advertises as a peripheral too, but those parameters (interval) live
   on `BLE → adv`.
5. **Console pane** *(if `CONFIG_NBP_WEB_CONSOLE`)* — ~900 × 300
   monospace pane, `width:100%; max-width:920px`. ansi\_up renders
   ESP-IDF color escapes. New bytes from `/log` are appended via
   `Range.createContextualFragment` (avoids `innerHTML` to stay clear of
   the security hook). Trimmed to 3000 DOM nodes; auto-scrolls only if
   the user was already at the bottom.
6. **Footer** — OTA `curl` hint (`curl -H 'X-NBP-Confirm: yes'
   --data-binary @firmware.bin http://<host>/update`).

Both charts re-fit on viewport resize / orientation change: a `resize`
listener calls `u.setSize` / `u2.setSize` with `chartW(el)`, where
`chartW(el) = min(900, el.clientWidth - 16)` reads the wrapper's actual
inner width.

### `GET /stats.json`

Cumulative counters and instantaneous state. Always available.

```json
{
  "reads": 1234,
  "writes": 5,
  "notifies": 9876,
  "adverts": 542109,
  "connections": 2,
  "heap": 168432,
  "notify_rx": 9876,
  "last_notify_handle": 18,
  "cpu0": 7,
  "cpu1": 1,
  "temp_c": 44.4
}
```

- `reads` / `writes` / `notifies` — bumped from `bt_handlers.cpp` on
  successful GATT operations.
- `adverts` — `ble_backend::scanner::adv_count()`. Incremented at the top
  of every `onResult`, before the forwarding gate, so it reflects radio
  activity regardless of whether HA is subscribed.
- `connections` — proxy link slots in use (`connection::used_slots()`)
  plus clone centrals.
- `api_clients` / `api_max_clients` / `api_clients_max` — API clients
  connected, the runtime limit and the compiled maximum; `ble_slots` /
  `ble_slots_max` — the BLE link limit and its compiled maximum (see
  `/slots`).
- `heap` — `esp_get_free_heap_size()` (bytes). The chart label says "heap"
  but the value is free bytes.
- `notify_rx`, `last_notify_handle` — diagnostic counters from
  `ble_backend`.
- `cpu0`, `cpu1` — per-core busy% over the inter-poll window (`cpu1` is
  `null` on single-core chips such as the C3; the chart shows a gap). Computed
  from `uxTaskGetSystemState`'s `ulRunTimeCounter` for tasks named
  `IDLE` / `IDLE1`, against `esp_timer_get_time()` as the wall-clock
  denominator. Requires `CONFIG_FREERTOS_USE_TRACE_FACILITY=y` +
  `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y` (set in
  `sdkconfig.defaults`). First sample after boot reports 0/0 (no prior
  delta).
- `temp_c` — ESP32-S3 internal silicon temperature sensor, °C, one
  decimal. ±1-2 °C absolute accuracy, fine for trend visibility. Sensor
  is lazy-installed on first `/stats.json` hit.
- WiFi disconnects (WiFi builds; `wifi_sta`):
  `"sta_disc":1,"sta_disc_reason":200,"sta_disc_rssi":-71,"sta_disc_down_ms":6070,
  "ap_disc":3,"ap_disc_reason":2,"ap_disc_mac":"70:04:1d:a6:ab:30"`.
  `sta_disc` counts losses of the upstream link (failed reconnect attempts
  are not counted); reason, RSSI (as the driver reported it with the event)
  and outage length (disconnect to the next IP) are the last loss's.
  `ap_disc` counts SoftAP clients leaving, with the last one's reason and
  MAC. Reasons are `wifi_err_reason_t`; `/wifidisc` adds their names.

### `GET /wifidisc` *(WiFi builds)*

The last 8 WiFi disconnect events, newest first, kept in RAM because the
`/log` ring (4 KB) rolls over within minutes. `t_s` is uptime at the event,
`age_s` how long ago; `sta_down_ms` is non-zero while the upstream link is
down. STA events carry the upstream BSSID, RSSI and `down_ms` (0 until the
link is back); AP events carry the client's MAC.

```json
{"uptime_s":5000,"sta_down_ms":0,"total":2,"events":[
 {"if":"ap","t_s":4810,"age_s":190,"reason":2,"name":"AUTH_EXPIRE","mac":"70:04:1d:a6:ab:30"},
 {"if":"sta","t_s":3002,"age_s":1998,"reason":200,"name":"BEACON_TIMEOUT","mac":"aa:bb:cc:dd:ee:ff","rssi":-71,"down_ms":6070}]}
```

The same events are logged under tag `wifi_ev`: `STA disconnected: reason
200 (BEACON_TIMEOUT), rssi -71 dBm, bssid …; reconnecting`, then `STA back
after 6070 ms (2 failed reconnect attempts)`; failed attempts are logged
when the reason changes and every 10th time; `AP client … left: reason 2
(AUTH_EXPIRE)` and `AP client … joined (aid 1)`.

### `GET /devices` *(gated by `CONFIG_NBP_DEVICES_PANEL`)*

Snapshot of the scanner's live device table.

```json
{
  "devices": [
    {
      "addr": "20:A1:11:02:23:45",
      "type": 0,
      "rssi": -69,
      "count": 4231,
      "age": 142,
      "name": "ANT-BMS"
    }
  ]
}
```

- `addr` — MSB-first hex, matching aioesphomeapi formatting.
- `type` — NimBLE `BLE_ADDR_*` enum (0 = public, 1 = random).
- `rssi` — dBm from the most recent advert.
- `count` — cumulative adverts seen from this MAC since boot.
- `age` — ms since last sighting (FreeRTOS tick × `portTICK_PERIOD_MS`).
- `name` — last non-empty Complete/Shortened Local Name. Names found only
  in scan responses persist across plain adv packets. JSON-escaped: `"`
  and `\` get backslashed, control chars get `\u00XX`.

Internal table holds up to 64 entries; when full, the row with the oldest
`last_ms` is evicted (LRU by sighting). Response is built into a 6 KiB
static buffer; httpd serializes requests so the single buffer is safe.

#### Dashboard rendering

The dashboard fetches `/devices` and `/clone` in parallel each tick. For
each device row it builds a clone button:

- **Clone**: not currently the clone target. Click prompts for the
  upstream SMP passkey (when `CONFIG_NBP_SMP` is built), then POSTs
  `/clone?addr=…&type=…&enabled=1[&passkey=N]` in one request — the
  `/passkey` endpoint was folded into `/clone` so a paired upstream
  can be configured in one gesture.
- **Unclone**: this row IS the active clone target. The row gets a
  `.cloned` class (blue inset border, tinted background) and the
  button text/style flips. Click POSTs `/clone?enabled=0`.

If the configured clone target isn't in the `/devices` response (e.g.
the peripheral is silent during an active connection — BLE peripherals
suppress advertising while in a connection), a **synthetic row** is
prepended for it. The row's name field is derived from the upstream
supervisor state in `/clone` so a successfully-cloned peer reads as
"(connected to upstream)" rather than "(not in range)". State → label
mapping:

| `/clone state` | synthetic row label |
|---|---|
| `Ready` | (connected to upstream) |
| `Discovering` | (discovering upstream…) |
| `Connecting` | (connecting to upstream…) |
| `Reconnecting` | (reconnecting to upstream…) |
| `Scanning` | (searching for upstream…) |
| `Idle` | (clone target, idle) |
| `Disabled` | (clone target, disabled) |
| anything else | (clone target, not in range) |

The synthetic row carries a `.synthetic` class (italic, dim) so it's
visually distinct from a live-scanned row. RSSI / adv/s / age all show
`—` since the scanner isn't seeing the peripheral.

### `GET /links` *(BLE builds; HTTP only, not on the BLE transport)*

Live state of every in-use GATT client slot (the proxy's links to BLE
peripherals). The ESPHome native API has no message for this: upstream
`BluetoothDeviceConnectionResponse` carries only `connected`/`mtu`/`error`,
and `BluetoothSetConnectionParamsRequest` (145) cannot read values back.

`slots` is the runtime link limit, `slots_max` the compiled maximum (see
`/slots`).

```json
{
  "slots": 2,
  "slots_max": 2,
  "ble_off": false,
  "links": [
    {
      "address": "63:8B:3B:FA:E1:4D",
      "state": "connected",
      "owner": 3,
      "owner_ip": "192.168.1.200",
      "mtu": 23,
      "age_s": 6,
      "rssi": -65,
      "tx_power": 9,
      "interval_ms": 50.00,
      "latency": 0,
      "supervision_timeout_ms": 2560,
      "encrypted": false,
      "bonded": false
    }
  ]
}
```

- `state` — `connecting`, `connected` or `disconnecting`.
- `owner` / `owner_ip` — id and source IP of the API client that opened the
  link. HTTP has no API-client identity, so every link is listed and a
  consumer picks its own by IP. `null` once that client has left.
- `rssi` — dBm from an HCI Read RSSI on the live link, per request.
- `tx_power` — dBm the controller applies to this connection
  (`esp_ble_tx_power_get_enhanced` on C3/S3/C6, per-handle
  `esp_ble_tx_power_get` on ESP32); follows `POST /txpower?ble=`.
- `interval_ms`, `latency`, `supervision_timeout_ms`, `encrypted`, `bonded`
  — from `ble_gap_conn_find`.

A value the stack cannot supply is `null`, never `0`: everything but
`address`/`state`/`owner` while a link is still connecting, and any value
whose read fails or whose handle no longer belongs to that peer. After
`POST /txpower?ble=off`, `links` is empty and `ble_off` is `true`.

### `GET /log?since=<seq>` *(gated by `CONFIG_NBP_WEB_CONSOLE`)*

Chunked stream of the slice `[since, current_seq)` of the log ring.
Response header `X-Log-Seq: <new_seq>` tells the client what to pass next
time. If `since` is behind the oldest byte still in the ring, the response
starts from the oldest resident byte and the client's local counter is
implicitly reset on the next poll.

`Content-Type: text/plain; charset=utf-8`. Body is the raw line bytes
including ANSI escapes. Streamed in 1 KiB chunks through a static bounce
buffer with the ring mutex released across each socket send.

Ring size: 64 KiB when `CONFIG_BT_NIMBLE_LOG_LEVEL_DEBUG=y` (the default
for this project — required so `/trace` produces useful captures), 8 KiB
otherwise. Indexed by a monotonic `g_log_seq` (total bytes ever written).

The mirror is a tee: `esp_log_set_vprintf` is hooked, but the previous
vprintf (UART/JTAG) is still invoked so serial output is unaffected.

### `GET /level` &nbsp;·&nbsp; `POST /level?nimble=<0..5>`

Get / set the NimBLE log level for the NimBLE-Cpp tags
(`NimBLE`, `NimBLEDevice`, `NimBLEClient`, `NimBLERemoteCharacteristic`,
`NimBLEScan`, `NimBLEAdvertisedDevice`). Values: 0 = NONE, 1 = ERROR,
2 = WARN (default), 3 = INFO, 4 = DEBUG, 5 = VERBOSE.

GET returns `{"nimble":N}`. POST persists to NVS namespace `stats`, key
`nimble_lvl` (int8). Applied immediately, and reapplied at boot by
`apply_log_overrides_from_nvs()` before `ble_backend::start()`.

The scanner tags (`NimBLEScan` + `NimBLEAdvertisedDevice`) are
**capped at WARN** in `apply_level()` regardless of the picked value —
INFO+ would flood the console with "New advertiser: \<mac\>" on every
advert. They only become more verbose via `/trace ON`'s explicit
override.

### `GET /txpower` &nbsp;·&nbsp; `POST /txpower?wifi=<dBm|0>&ble=<dBm>`

Get / set the WiFi and BLE TX power (dBm). Either query param may be
omitted; only the supplied one is updated. Persisted to NVS namespace
`stats`, keys `wifi_tx` / `ble_tx` (int8). Applied at boot by
`apply_tx_power_from_nvs()` after both radios are up.

GET returns `{"wifi":N,"wifi_cfg":N,"revert_s":S,"ble":M,"ble_off":B,
"wifi_off_ok":B,"wifi_off_reboot_s":S}`. `wifi_off_ok` says whether
`wifi=0` would be accepted now; `wifi_off_reboot_s` counts down to the
reboot that ends a `wifi=0` (0 = none pending).

- WiFi maps to `esp_wifi_set_max_tx_power(dbm × 4)` (chip wants
  0.25 dBm units). Dashboard exposes off / 8 / 11 / 14 / 17 / 20 / 21
  dBm. Lower values (2, 5) were removed after observing that 2 dBm
  doesn't drop the AP association but kills throughput — the device
  becomes reachable-but-unusable.

  `wifi=0` is the **off** sentinel. It is accepted only in builds with
  the BLE transport (`CONFIG_NBP_BLE_HTTPD`) while BLE is on; elsewhere
  it answers 400 `wifi off refused: …`. In a build without that
  transport every caller is an HTTP client over WiFi, so turning WiFi off
  would leave no control path: on 2026-12-08 a router took `wifi=0` and
  stayed dark until a power cycle. When accepted, it first arms a
  one-shot reboot (`CONFIG_NBP_WIFI_OFF_REBOOT_SECS`, default 600 s,
  never longer than the liveness `sta_down` limit while that watchdog
  is enabled; refused if the timer cannot be armed), then calls
  `esp_wifi_stop()`. Nothing is persisted: the reboot restores WiFi at
  the stored dBm. While off, GET reports `wifi:0` and the remaining
  `wifi_off_reboot_s`, further `?wifi=<n>` POSTs return
  `"wifi off; reboot to re-enable"`, and `ble=off` is refused (and
  `wifi=0` while BLE is off), so both radios are never off together.
  When `CONFIG_NBP_WIFI` is not set, GET also reports `wifi:0`
  (compile-time absent).
- BLE maps to `esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, lvl)`,
  with `lvl` from a `dbm → ESP_PWR_LVL_*` lookup in 3 dBm steps.
  Dashboard exposes -12/-9/-6/-3/0/3/6/9 dBm.

Defaults if no NVS entry: WiFi 20 dBm, BLE +9 dBm (chip maxes).

### `GET /liveness` &nbsp;·&nbsp; `POST /liveness?enabled=&interval=&threshold=&sta_down=&test=1`

The liveness watchdog (`CONFIG_NBP_LIVENESS_WDT`). GET returns
`{"enabled","interval","threshold","failures","window","reconnects",
"slow_ms","armed","last_ok_s","sta_down_s","sta_down"}`. POST sets any
of `enabled` (0/1), `interval` (5..3600 s), `threshold` (1..60) and
`sta_down` (60..86400 s), persisted in NVS namespace `livewdt`; `test=1`
reboots through the watchdog's path.

- **Probe window** (connected STA only): see `CONFIG_NBP_LIVENESS_WDT`.
  Acts only once `armed`.
- **STA down**: `sta_down_s` is the current unbroken time the STA has
  not been connected (disassociated, no IP, or the radio stopped). At
  `sta_down` (default `CONFIG_NBP_LIVENESS_STA_DOWN_SECS` = 900 s) the
  device reboots, armed or not. Any reconnect restarts the count, even
  one shorter than the 2 s tick (wifi_sta's got-IP counter), so a weak
  AP that keeps coming back never triggers it. `enabled=0` turns it off
  too. If the network is still gone at the next boot, the STA wait
  times out (`CONFIG_NBP_AP_FALLBACK_SECS`) and the device sits in SoftAP
  provisioning, retrying the saved network every 60 s and rebooting back
  when it answers, so a lasting outage costs one reboot, not a loop.

### `GET /cpufreq` &nbsp;·&nbsp; `POST /cpufreq?mhz=<80|160|240>&ls=<0|1>`

Get / set the CPU clock and `esp_pm` light-sleep gate. Either query
param may be omitted. Pinned `max_freq = min_freq` so the clock is
clamped exactly; `ls=1` enables `light_sleep_enable` so the SoC can
coast between bursts of work — useful when scan duty is low.

Light sleep is only effective with `CONFIG_FREERTOS_USE_TICKLESS_IDLE`
on; otherwise the 1 ms FreeRTOS tick wakes both cores every ms and
the longest nap is ~1 ms. The bletest defaults turn that on plus BT
controller modem sleep (`CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1`); the
default WiFi build leaves them off because the active TCP listener
makes the wake-up overhead not worth it.

Stored in NVS namespace `stats`: `cpu_freq` (int8 = MHz/10) and
`cpu_ls` (int8 boolean). Applied at boot by
`apply_cpu_freq_from_nvs()` early in `app_main` (before WiFi/BLE
init) so the radios initialise at the chosen clock.

GET returns `{"mhz":N,"ls":bool}`. Defaults if no NVS entry:
240 MHz, light sleep off.

Requires `CONFIG_PM_ENABLE=y` (set in `sdkconfig.defaults`). Dropping
to 80 MHz visibly slows GATT discovery — fine for a quiet observer,
maybe not for fast pairing.

### `GET /scan` &nbsp;·&nbsp; `POST /scan?window=<ms>&interval=<ms>&active=<0|1>`

Get / set the NimBLE scanner duty cycle and active/passive mode.
`interval` is the epoch length (when the next scan starts); `window`
is how much of that epoch the radio is on. Both in ms, both writable.
Lowering the duty is the biggest single thermal lever: a 30 ms window
inside a 1000 ms interval drops the chip temperature by ~10 °C versus
a 30/60 (50 %) duty.

`active=1` makes the scanner send `SCAN_REQ` to each advertiser and
receive a `SCAN_RSP`, which is where many devices (e.g. Victron
SmartShunt) put their Complete Local Name. Passive scan (`active=0`)
only ingests the legacy adv packet, so names from scan-response-only
devices never appear in `/devices`. Cost: roughly doubles per-advert
radio time, mildly increases consumption, and adds congestion that
can starve a clone supervisor's connect window when many devices are
nearby.

All three params are optional on POST — at least one must be set.
Stored in NVS namespace `stats`, keys `scan_win` / `scan_int`
(uint16) and `scan_act` (int8). Applied at boot by
`apply_scan_from_nvs()` after `ble_backend::start()`
(scanner::set\_duty is a no-op before scanner::init runs). The
underlying `scanner::set_duty` / `set_active` call NimBLE's
`setInterval` / `setWindow` / `setActiveScan`, then stop+restart the
scan so the new settings take effect immediately.

GET returns `{"window":N,"interval":M,"active":true|false}`.
Defaults from `proxy_config.h`. The dashboard exposes four duty
presets (`30/60` 50 %, `30/120` 25 %, `30/300` 10 %, `30/1000` 3 %)
and an `active scan` checkbox.

### `GET /advitvl` &nbsp;·&nbsp; `POST /advitvl?ms=<N>`

Get / set the peripheral advertising interval (in ms). 0 = NimBLE host
default (~30–60 ms range for connectable undirected adv, ~17–33 adv/s);
otherwise 20..10240 ms. Persisted to NVS namespace `stats`, key
`adv_itvl` (uint16). Applied **live** via
`ble_backend::set_adv_interval_ms` — the call updates the singleton
`NimBLEAdvertising` params, and hot-restarts adv via `stop() / start()`
if it's currently running, so a dropdown change takes effect within one
HCI window.

GET returns `{"ms":N}`. Dashboard exposes 0 (default), 100, 200, 500,
1000, 2000 ms — each labelled with the resulting per-second rate.

Reapplied at boot by `apply_adv_interval_from_nvs()` right after
`ble_backend::start()` so the first `g_adv->start()` (in
`ble_httpd::activate` or `clone_mirror::start_advertising`) already uses
the configured interval. `clone_mirror::start_advertising` calls
`g_adv->reset()` before populating the adv data, so it re-reads
`ble_backend::adv_interval_units()` after reset to restore the value.

Effective rate at the controller is the configured interval plus a
spec-mandated 0..10 ms random delay per adv event; the dropdown labels
reflect the rough midpoint.

**Note — auto-suspend (`CONFIG_NBP_BLE_AUTO_OFF`):** `/advitvl` only sets
*user intent* (the master on/off + interval). When the BLE auto-off
supervisor is compiled in, advertising actually broadcasts only when the
user switch is on **AND** the supervisor hasn't auto-suspended it. The
supervisor suspends advertising while WiFi (STA) is connected and no
central/clone needs the peripheral, and restores it the moment WiFi drops
or a central connects — see the "BLE serves two independent roles" note in
`CLAUDE.md`. So the dashboard's "advertising on" state reflects intent, not
necessarily what's on air right now; `ble_backend::advertising_enabled()`
reports the *combined* state, and the supervisor flips the suspend half via
`set_advertising_auto_suspend()`. The two compose and don't fight: re-enabling
either half resumes the same payload without a clone reconnect.

**Re-advertising.** NimBLE stops a legacy connectable advert when a central
connects, and NimBLE-CPP 2.x restarts it on disconnect only for a server with
`advertiseOnDisconnect(true)` (default off). `ble_backend::readvertise()`
restarts it: from ble_backend's own GAP listener on every disconnect, from the
ble_httpd and clone connect callbacks (to stay connectable for a second
central) and, with `CONFIG_NBP_BLE_AUTO_OFF`, from the supervisor every 2 s as
a backstop (a failed start is retried after 30 s). It starts only when
advertising is allowed (user switch on, not auto-suspended), no OTA quiesce or
power-off is active, the controller is not already advertising, a connection
is free (`BT_NIMBLE_MAX_CONNECTIONS`), and an owner has called
`ble_backend::set_peripheral_ready()`: `ble_httpd::activate()` or
`clone_mirror::start_advertising()`. Before that nothing advertises, because
`NimBLEAdvertising::start()` would start the GATT server itself and lock the
one-shot DB without the clone's services. A build with neither an activated
dashboard nor a built clone mirror therefore does not advertise at all.
Policy: `components/ble_backend/adv_policy.h`, host test
`components/ble_backend/host_test/test_adv_policy.cpp` (build line inside).

### `GET /wifips` &nbsp;·&nbsp; `POST /wifips?li=<0..10>`

Get / set the WiFi STA power-save listen interval (DTIM beacons between
RX wake-ups). 0 → `WIFI_PS_NONE` (radio always on, lowest RX latency,
highest energy). N > 0 → `WIFI_PS_MAX_MODEM` with N×DTIM sleeps.

Persisted to NVS namespace `stats`, key `wifi_li` (int8). The PS-mode
flip is live (`esp_wifi_set_ps`), but the `listen_interval` field
inside `wifi_config_t.sta` is read only at association time —
`wifi_sta.cpp::start_and_wait_for_ip` reads the NVS slot **before**
`esp_wifi_start`, so the value lands in the initial association. A
runtime change therefore needs a reboot (or a disconnect/reconnect) to
fully take effect; the dashboard pulses the reboot button blue and
re-labels it "reboot to apply PS" as an apply hint.

GET returns `{"li":N}`. Dashboard exposes 0 (off), 1, 3, 5, 10.

### `GET /slots` &nbsp;·&nbsp; `POST /slots?api=<n>&ble=<n>`

Runtime limits for concurrent API clients (`:6053`) and BLE proxy links,
each 1..its compiled maximum (`NBP_API_MAX_CLIENTS`, `NBP_BLE_MAX_LINKS`;
2/2 on the base build, 4/4 with `sdkconfig.defaults.psram`). Defaults
come from `NBP_API_CLIENTS_DEFAULT` / `NBP_BLE_LINKS_DEFAULT` (base 2/2,
PSRAM 3/3). Also on the BLE transport.

```json
{"api":{"limit":3,"max":4,"default":3,"used":2},
 "ble":{"limit":3,"max":4,"default":3,"used":1},"live":true}
```

`ble` is `null` in a build without BLE. POST takes either key or both;
both are validated before either is written (400 `api out of range
(1..max)` and the like, nothing changed). Persisted to NVS namespace
`stats`, keys `api_lim` / `ble_lim` (u8), applied at boot before the API
listener starts; a stored value above a later build's maximum is clamped.
The response is the new GET body.

Changes apply live, no reboot:

- **Raising** admits the next client / connect at once. For BLE links the
  new limit and free count go out at once as a
  `BluetoothConnectionsFreeResponse` to subscribed API clients (HA reads
  `limit` from every one).
- **Lowering below current use drops nobody.** Connected API clients and
  open BLE links stay; a further API client is accepted and reset (`no
  client slot`), and `free` reads 0 (connects answer "no free slot") until
  use falls under the new limit. `used` may therefore exceed `limit`
  for a while; the dashboard says so.

The compiled maximum sizes static tables (client TX rings, slot table,
nanopb `allocated[]`) and NimBLE's connection pool, so it can only change
with a new image.

### `GET /hostname` &nbsp;·&nbsp; `POST /hostname?val=<name>`

Get / set the device hostname. Drives mDNS (`<name>.local`), the WiFi
netif hostname, the NimBLE GAP name advertised by ble_httpd, and
`aioesphomeapi DeviceInfoResponse.name`. Persisted in NVS namespace
`stats`, key `hostname` (UTF-8 string). Applied at boot by
`apply_hostname_from_nvs()` which loads into the mutable
`proxy::g_hostname[31]` buffer that all consumers read via
`proxy::hostname()`.

Validation: 1..30 chars from `[A-Za-z0-9._-]`, no leading/trailing `-`
or `.`. The 30-char cap keeps the value (+ NUL) fitting the smallest
consumer — `proxyapi_HelloResponse.name` is 31 bytes — without
tripping `-Werror=format-truncation`.

GET returns `{"hostname":"…","default":"nimble-proxy"}`. POST persists
but does **not** re-initialise mDNS / WiFi netif / NimBLE — a reboot is
required for the change to take effect across all consumers. The
dashboard reflects this: the text field gains a `.dirty` (blue) border
while editing, flips to `.ok` (green) after a successful POST, and
restyles the reboot button to "reboot to apply name".

### `GET /nat` &nbsp;·&nbsp; `POST /nat` *(gated by `CONFIG_NBP_NAT_ROUTER`)*

SoftAP/NAT router status + control. `GET` returns:

```json
{"enabled":true,"ssid":"nimble-nat","open":false,
 "ap_ip":"192.168.4.1","sta_ip":"192.168.1.50","clients":2,"max":4,
 "stations":[
   {"mac":"aa:bb:cc:dd:ee:ff","ip":"192.168.4.2","rssi":-54,"hostname":"pixel-7"},
   {"mac":"11:22:33:44:55:66","ip":"192.168.4.3","rssi":-71,"hostname":""}],
 "portmaps":[{"proto":"tcp","mport":8080,"daddr":"192.168.4.2","dport":80}]}
```

`stations` lists the currently-associated SoftAP clients. `mac` + `rssi`
come from `esp_wifi_ap_get_sta_list`; `ip` from the DHCP server's MAC↔IP
pairing (`esp_wifi_ap_get_sta_list_with_ip`); `hostname` is the client's
DHCP **option 12** (Host Name), empty when the client didn't send one;
`static` is true when the MAC has a static lease. `leases` lists the static
leases (`[{"mac":"70:04:1d:a6:ab:30","ip":"192.168.4.2"}]`).

**On/off.** `POST /nat?enabled=0|1` (with `X-Nat-Confirm: yes`) drops or
raises the SoftAP live and persists the choice in NVS, so it holds across
reboots. A failed enable (no heap for the NAT table) is not persisted. While
an OTA has the SoftAP paused, a toggle is refused.

**Over BLE.** The BLE transport serves `GET /nat` as `{"enabled":bool}` and
`POST /nat?enabled=0|1` (exactly `0` or `1`), so a SoftAP switched off over
WiFi can be switched back on without WiFi. The POST answers `{"ok":true}`
once the change is queued (one worker task applies the latest request;
`ap_up()` takes about 1 s) and an error at once during an OTA; poll
`GET /nat` for the result (a failed enable is only logged). AP credentials, leases and port maps
stay HTTP-only. Example:
`python3 scripts/ble_dashboard_probe.py "POST /nat?enabled=1" /nat`.

**Static leases.** IDF's DHCP server hands out the pool in join order, so
after a reboot a port-forward to a fixed IP reaches whichever client joined
first. A static lease pins a MAC to an IP: the server always offers that
client that IP, NAKs its requests for any other, and never gives the IP to
anyone else, even while the client is away. Configure with
`POST /nat?lease_mac=70:04:1d:a6:ab:30&lease_ip=192.168.4.2` (add or
replace) and `POST /nat?lease_mac=70:04:1d:a6:ab:30&lease_del=1` (both with
`X-Nat-Confirm: yes`); up to 8
leases, persisted in NVS (`nat`/`leases`). The IP must be in the DHCP pool
(192.168.4.2 .. .101 for the default AP address) and not reserved for
another MAC. A change deauthenticates every associated client whose current
address disagrees with the table, so it rejoins and gets the right one at
once (otherwise it would keep the old address until it renews, up to an
hour). Implementation: `components/dhcps_hostname/dhcps_static.c`.

IDF 5.5's DHCP server parses past option 12 and discards it, so we recover
it with a custom lwIP hook (`LWIP_HOOK_DHCPS_POST_STATE`, wired via
`ESP_IDF_LWIP_HOOK_FILENAME` in the root `CMakeLists.txt`): on every
incoming DHCP packet the hook reads option 12 and stores it keyed by MAC in
a small registry (`components/dhcps_hostname`), which `/nat` looks up per
station. The built-in server is left fully intact — no fork, no
`CONFIG_LWIP_DHCPS` change. The dashboard NAT panel renders the array as a
"hostname / IP / MAC / RSSI" table.

Every `POST /nat` and `POST /portmap` needs the header `X-Nat-Confirm: yes`
(400 without it), e.g. `curl -X POST -H 'X-Nat-Confirm: yes' …`. It is a
CSRF guard, not authentication: a page on another origin cannot send a
custom header without a CORS preflight, which httpd never answers. The
dashboard sends it.

`POST /nat?enabled=0|1`, `?ssid=…`, `?psk=…` toggle/reconfigure the AP,
`?lease_mac=…&lease_ip=…` / `&lease_del=1` set static leases (above);
`/portmap` (separate endpoint) adds/deletes inbound forwards.

### `POST /trace?on=<0|1>`

Diagnostic capture mode. `on=1`:

- silences `NimBLEScan` and `NimBLEAdvertisedDevice` (set to `ESP_LOG_ERROR`),
- raises `NimBLE`, `NimBLEDevice`, `NimBLEClient`, `NimBLERemoteCharacteristic`
  to `ESP_LOG_DEBUG`,
- pauses the scan via `ble_backend::scanner::pause()` so the radio stops
  delivering adv callbacks,
- resets `g_log_seq` *(when `CONFIG_NBP_WEB_CONSOLE`)* so the next
  `GET /log?since=0` returns a clean trace from the moment trace was
  enabled.

`on=0` restores the persisted NimBLE log level and resumes scanning.

Returns `{"trace":true}` or `{"trace":false}`.

### `POST /reboot`

Returns `rebooting\n`, waits 500 ms for the TCP FIN, then calls
`esp_restart()`. The page's reboot button is a thin wrapper around this
endpoint with a `confirm()` guard.

### `GET /favicon.svg`

Tiny inline SVG (Bluetooth glyph on a blue rounded square) embedded
into the WiFi build via `EMBED_FILES`. `Cache-Control: public,
max-age=86400` so browsers stop refetching it. ~300 B.

### `GET /bond` &nbsp;·&nbsp; `POST /bond?…` *(gated by `CONFIG_NBP_SMP`)*

Everything about BLE bonding in one endpoint.

```json
{"passkey":123456,"max":4,"ble_off":false,
 "auto":["a4:05:fd:13:98:6e"],
 "bonded":["a4:05:fd:13:98:6e","c0:3b:8f:11:22:33"]}
```

| Field | Meaning |
|---|---|
| `passkey` | static SMP passkey injected when a peer asks for one (`onPassKeyEntry`). Applies to *every* outbound pairing — proxied peers and the clone upstream alike. |
| `max` | capacity of the auto-bond list = `ble_backend::connection::AUTO_BOND_MAX`, itself capped at `CONFIG_BT_NIMBLE_MAX_BONDS` |
| `ble_off` | `ble_backend::powered_off()` — see the note below |
| `auto` | addresses the proxy pairs with immediately after connecting |
| `bonded` | peers whose keys are currently in NimBLE's NVS bond store |

**After `POST /txpower?ble=off` there is no host to ask.** That option
does a full `NimBLEDevice::deinit(true)`, and the bond store is a host
facility — reading it would walk a torn-down `ble_hs`. The bond-store
accessors in `connection.cpp` (`find_bond`, `bonded_addresses`, `pair`)
all check `ble_backend::powered_off()` first, so `bonded` comes back
empty and `unbond` is refused with `ble off; reboot to re-enable`. The
`ble_off` flag is what lets the panel say *why* the list is empty
instead of implying the keys were deleted. The passkey and the
auto-bond list are plain NVS/RAM state and stay editable.

`POST` needs the header `X-Bond-Confirm: yes` over HTTP (400 without it),
the same CSRF guard as `X-Nat-Confirm`; the BLE dashboard transport carries
no headers (it needs a paired link). It accepts any combination of:

| Param | Effect |
|---|---|
| `passkey=NNNNNN` | 0..999999, persisted to `stats / ble_passkey` |
| `add=MAC` | add to the auto-bond list (`"auto-bond list is full"` at `max`) |
| `remove=MAC` | drop from the auto-bond list |
| `unbond=MAC` \| `unbond=all` | delete stored bond keys |

Both `GET` and `POST` return the full JSON above, so the dashboard
re-renders from the POST response without a second round trip. A `POST`
that matches none of the parameters is a `400 nothing to do`.

`handle_bond_set()` runs in **two passes: validate everything, then
apply**. A request is all-or-nothing, so `?passkey=1&add=garbage` leaves
the stored passkey alone rather than changing the PIN used by every
outbound pairing on its way to returning a 400. The same holds for a
list edit rejected by the `max` cap, and for an `unbond` of an address
that holds no keys (pre-checked with `connection::has_bond()`).

**Why the auto-bond list exists.** Home Assistant can ask the proxy to
pair (`BLUETOOTH_DEVICE_REQUEST_TYPE_PAIR`, enabled by the `PAIRING`
feature flag) — but only *after* a connect and a successful service
discovery. Peers that refuse discovery on an unauthenticated link drop
the connection before that point, so the request never happens. For a
listed address the proxy instead runs SMP the moment the GAP connect
completes, and withholds `BluetoothDeviceConnectionResponse` until
pairing resolves; HA's discovery then runs over an encrypted link. A
failed auto-bond still reports the link (unauthenticated) rather than
inventing a connect failure — that leaves HA's retry behaviour exactly
as it is today.

Pairing blocks its caller (NimBLE's `secureConnection()` waits for
`BLE_GAP_EVENT_ENC_CHANGE`, up to the 30 s SMP timeout), so it runs on a
dedicated `ble_bond` worker task — created lazily on the first bonding
request, never on a device that doesn't bond. Neither the api_server
client task nor the NimBLE host task is ever blocked on SMP.

Persistence: the auto-bond list is a packed `uint64` blob at
`stats / auto_bond`, replayed by `apply_auto_bond_from_nvs()` — which
must run *after* `ble_backend::start()` because the list is guarded by
the connection mutex. The passkey (`stats / ble_passkey`) has no such
constraint and is replayed earlier, from
`apply_log_overrides_from_nvs()`, so it is in place before any GATT
pairing can be triggered. `api_server::stats::set_passkey()` remains the
single source of truth for persist+apply; `/clone` funnels its own
`passkey=` into it. See `docs/clone.md` §6.

#### Dashboard rendering

`loadBond()` polls `GET /bond` every 5 s and unhides `#bondpanel` on the
first success — a firmware without `CONFIG_NBP_SMP` 404s, so the panel
and the per-row bond buttons simply never appear. The devices table
grows a second button next to `clone` on every connectable row: `bond` /
`no-bond` toggles auto-bond membership, and a 🔒 prefix marks a peer
whose keys are already in the store (the two are independent).

## BLE transport (`CONFIG_NBP_BLE_HTTPD`)

A NimBLE peripheral service with three characteristics:

| UUID suffix | Property | Direction | Purpose |
|---|---|---|---|
| `…0001` | WRITE (encrypted, authenticated) | client → device | REQUEST: one `<METHOD> <PATH>?<QUERY>` line per write |
| `…0002` | NOTIFY (CCCD write encrypted; sent only to the requesting, authenticated link) | device → client | RESPONSE: fragmented body of the matching request |
| `…0003` | READ (open) | client → device | INFO: `[u8 version][u8 reserved][u16 max_frag_le]` |

Base UUID: `6e627062-7072-7879-0001-000000000000` (`'nbpb' 'prxy'` +
slot bytes).

Both REQUEST and RESPONSE are fragmented with a 2-byte header per
fragment:

```
byte 0   flags  bit0 = FIN (last fragment), bit1 = ERR
byte 1   reqId  echoed by server so the client can multiplex
bytes 2+ payload
```

The server allocates a 4 KiB response buffer reused across requests
(single-connection serialization is fine for a dashboard). Fragment
size is `MTU − 3 − 2` bytes; with the chip-wide MTU set to 247 this
is 242 payload bytes per fragment.

The httpd dispatcher inside `ble_httpd.cpp` is a thin router that
calls the same `build_*_json` / `handle_*_set` helpers used by the
HTTP handlers in `stats.cpp`. The only protocol-level transform is
`/log`: the BLE response prepends a 10-digit-decimal sequence number
plus newline so the client can reassemble across fragments without
needing a separate header channel. The HTTP path synthesizes the
same envelope on the client side (from the `X-Log-Seq` header) so
`apiText` returns identical bytes either way.

Once the GATT server is registered, `NimBLEDevice::getAdvertising()`
gets the service UUID added and `ble_backend::readvertise()` starts
advertising (see "Re-advertising" under `/advitvl`). A scan
pause/resume guards the registration to dodge a `BLE_HS_EBUSY` from
NimBLE refusing GATT mutations while the scanner is active. When
`CONFIG_NBP_CLONE` is also on and a clone target is enabled at boot,
`ble_httpd::activate()` is called by `clone_mirror::finalize_server`
instead of running independently — there must be exactly one
`NimBLEServer::start()` per session and the clone path owns the timing
(clone pitfall 13.15). Without an enabled target, `main` activates the
dashboard at boot; a target enabled later (`POST /clone`) then answers
`reboot_required:true` and the clone starts after the reboot. If the
enabled target is never reached, the dashboard stays inactive.

### Pairing

REQUEST and RESPONSE need an encrypted link with an authenticated (MITM)
key. The ATT layer answers an unpaired central "insufficient
authentication" (REQUEST write) or "insufficient encryption" (RESPONSE
subscription), which makes the central's OS start pairing. The device
accepts only LE Secure Connections **passkey entry with the device
displaying**: it answers a peripheral-role Pairing Request as DisplayOnly
with MITM, bonding and SC, and the user types the device passkey on the
central. Refused before NimBLE answers, by terminating the link:

- legacy pairing (no SC bit), OOB, keys under 128 bit;
- an IO capability that would select Just Works (DisplayOnly,
  DisplayYesNo, NoInputNoOutput centrals; BlueZ needs an agent with
  `KeyboardOnly` or `KeyboardDisplay`);
- a second pairing while one is in progress;
- any pairing during the backoff: 3 failed attempts are free, then
  30 s doubling per failure up to 1 h. A successful pairing or a new
  passkey resets the count. Bonded centrals reconnect by encryption,
  not pairing, and are never locked out. The count is per device, not per
  central, so repeated failures by anyone delay every new pairing.

Responses go only to the link that sent the request. A failed attempt
neither adds nor deletes a bond: a bonded central that pairs again has its
old keys copied before NimBLE-CPP deletes them, and written back when the
attempt fails. When the bond store (`CONFIG_BT_NIMBLE_MAX_BONDS`, shared
with central-side bonds) is full, a dashboard bond is not stored (the link
still works for that session) instead of evicting another bond; free a
slot with `POST /bond?del=MAC`. Dashboard bonds show in `GET /bond`
`bonded`. The device takes the central's IRK, so a central with a private
address is recognised on reconnect. Any authenticated bond opens the
dashboard, including one the device made as a central with MITM.

**Passkey.** `GET /dashauth` (WiFi only, never routed over BLE):

```json
{"passkey":"123456","source":"random","pair_window_s":0,"pairing":false,
 "fails":0,"lockout_s":0,"ok":1,"failed":0,
 "refused":{"locked":0,"busy":0,"legacy":0,"iocap":0,"oob":0,"keysize":0},
 "bond_refused":0,"restored":0}
```

`source`: `random` (generated on the first boot, the
`CONFIG_NBP_BLE_HTTPD_PASSKEY=0` default), `kconfig` (a fixed build value)
or `set`. The passkey is shown over WiFi because anyone who can send
`X-NBP-Confirm` there can already set it, reboot or reflash the device;
read it once and keep it for an outage. `POST /dashauth` (`X-NBP-Confirm:
yes`) takes `passkey=NNNNNN` (exactly 6 digits) or `passkey=random`
(stored in NVS `blehttpd`; existing bonds stay valid, delete them with
`/bond?del=`) and `pair=SECS` (0..1800): keep advertising that long while
WiFi is up, so a central can pair before an outage (with
`CONFIG_NBP_BLE_AUTO_OFF` the dashboard otherwise advertises only while
WiFi is down).

**What a user sees.** Web Bluetooth (Chrome/Edge): the page shows
"pairing: enter the device passkey if asked…" while it subscribes, and
the OS (macOS, Windows, Android, a Linux desktop's Bluetooth agent) asks
for the code shown on the device; type the passkey. Once paired the page
connects without a prompt. Cancelling or a wrong code ends in "pairing
failed or cancelled". `scripts/ble_dashboard_probe.py --adapter hci0
--passkey N` pairs from Linux/BlueZ with its own agent; on macOS the
system dialog asks.

### Web Bluetooth Connect button

The dashboard's `Connect` button calls `navigator.bluetooth.
requestDevice` with `acceptAllDevices: true` (not a service-UUID
filter) and adds the dashboard SVC to `optionalServices`. Reason: in
clone mode the cloned upstream's service UUIDs can fill the 31+31 B
main+scan-response budget, so `clone_mirror::start_advertising` drops
the dashboard SVC from the adv payload — a UUID-filtered picker would
then show an empty list. `acceptAllDevices` lists every nearby BLE
device; `getPrimaryService(SVC)` fails fast if the wrong one is
chosen.

Web Bluetooth requires a secure context (HTTPS or localhost) and is
not available on plain `http://<ip>/`. The button is disabled while
the HTTP transport probe is in flight at boot; if the probe fails AND
`navigator.bluetooth` is undefined, the page shows the "unsupported"
banner. Clicking Connect anyway reprobes HTTP once before erroring —
useful for the post-OTA reboot window where `/level` is transiently
unreachable.

## Boot wiring

`main/main.cpp` orders initialisation as follows. Steps marked
*(WiFi)* run only when `CONFIG_NBP_WIFI=y`; *(BLE httpd)* when
`CONFIG_NBP_BLE_HTTPD=y`; *(clone)* when `CONFIG_NBP_CLONE=y`.

1. `api_server::stats::install_log_hook()` — first, so NVS / WiFi /
   mDNS init logs are captured. (Gated on `CONFIG_NBP_WEB_CONSOLE`.)
2. `nvs_flash_init()`.
3. `esp_event_loop_create_default()`.
4. `api_server::stats::apply_hostname_from_nvs()` — must run before any
   consumer reads `proxy::hostname()` (mDNS, esp_netif, NimBLE GAP name,
   aioesphomeapi DeviceInfo).
5. `api_server::stats::apply_log_overrides_from_nvs()` — must run before
   any NimBLE component initialises. Also loads the SMP passkey into
   `ble_backend::connection`.
6. `api_server::stats::apply_cpu_freq_from_nvs()` — early so WiFi/BLE
   init runs at the chosen clock.
7. *(WiFi)* `wifi_sta::start_and_wait_for_ip()` — reads
   `stats / wifi_li` for PS listen_interval BEFORE `esp_wifi_start`.
8. *(WiFi)* `mdns_announce::start()`.
9. *(WiFi)* `ota::start()` — creates the shared httpd (URI handler cap
   bumped to 32 to fit the growing endpoint set; see clone pitfall 13.12).
10. *(WiFi)* `api_server::stats::register_endpoints(ota::handle())` —
    adds all dashboard URIs to the OTA httpd.
11. *(WiFi)* `ble_backend::publish::install(...)`.
12. `ble_backend::start()` — NimBLE host up; `getAdvertising()` valid.
13. `api_server::stats::apply_adv_interval_from_nvs()` — applies the
    persisted advertising interval to the singleton before any
    `g_adv->start()` call below.
14. *(WiFi)* `api_server::start()` — aioesphomeapi listener on port 6053.
15. *(BLE httpd)* `ble_httpd::start()` — only **creates** the dashboard
    GATT service (no `server->start()`, no `adv->start()`). See clone
    pitfall 13.15 for the one-call constraint.
16. *(clone)* `ble_clone::config::load()` + `ble_clone::init()` —
    spawns the supervisor. The supervisor eventually calls
    `clone_mirror::finalize_server()` which calls `ble_httpd::activate()`
    so the dashboard service and any cloned services start together.
17. *(BLE httpd)* `ble_httpd::activate()` — runs here when clone is
    compiled out or has no enabled target (`ble_clone::target_enabled()`).
18. `api_server::stats::apply_tx_power_from_nvs()` — both radios must be
    up before set-power calls succeed.
19. `api_server::stats::apply_scan_from_nvs()` — last; `scanner::set_duty`
    is a no-op before `scanner::init` runs.

## Concurrency

- All HTTP handlers run on the single httpd worker task; no inter-request
  contention.
- `/devices` snapshots the scanner's device table under
  `ble_backend::scanner::g_mutex`, then formats the JSON outside the
  critical section. Holding the mutex during socket IO would stall the
  NimBLE host task on every advert callback.
- `/log` copies up to 1 KiB at a time into a static bounce buffer under
  the log mutex, then releases the mutex across each `httpd_resp_send_chunk`
  call.
- `record_read/write/notify` (from `bt_handlers.cpp`) use
  `std::atomic<uint32_t>` with `memory_order_relaxed` — counters are
  monotonic; ordering between them and other state doesn't matter.
- `sample_cpu_pct()` keeps its prev-sample state in function-static vars;
  safe because httpd serializes requests.

## Costs at a glance

| Component | Flash | BSS RAM |
|---|---|---|
| Embedded `web/index.html` (charts + tunables + controls JS) | ~21 KB | 0 |
| `/stats.json` + `/level` + `/txpower` + `/cpufreq` + `/scan` + `/trace` + `/reboot` handlers | ~3 KB | <200 B |
| `CONFIG_NBP_DEVICES_PANEL` | ~3 KB | ~12 KB |
| `CONFIG_NBP_WEB_CONSOLE` | ~2 KB | 64 KB (or 8 KB without NimBLE DEBUG) |
| `CONFIG_NBP_BLE_HTTPD` (GATT service + dispatcher + passkey pairing) | ~11 KB | ~4.5 KB |

CDN payload (per page load, not on-device): uPlot ≈ 50 KB gzipped + ansi\_up
≈ 8 KB gzipped. Both cached aggressively by jsdelivr; no payload cost when
the LAN client has them cached.

Reference binary sizes on ESP32-S3 with the full WiFi build vs. the
BLE-only `sdkconfig.defaults.bletest`:

| Build | Size | Notes |
|---|---|---|
| WiFi (`CONFIG_NBP_WIFI=y`) | ~1.18 MB | WiFi stack + httpd + OTA + aioesphomeapi + embedded HTML |
| BLE-only (`CONFIG_NBP_WIFI=n`, `CONFIG_NBP_BLE_HTTPD=y`) | ~0.62 MB | GATT dashboard transport only; HTTP handlers GC'd by the linker because `register_endpoints` is `#if CONFIG_NBP_WIFI` |
