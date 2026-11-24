// Project-wide configuration constants. Edit these to rebrand the device
// or tune the BLE proxy. Nothing here is runtime-configurable in v1.

#pragma once

// IDF v5.5 does not auto-inject sdkconfig.h; pull it in here so every
// translation unit that uses proxy_config.h also sees the CONFIG_NBP_*
// macros from main/Kconfig.projbuild.
#include "sdkconfig.h"

#include <cstddef>
#include <cstdint>

namespace proxy {

// The firmware version is not defined here: it comes from project(VERSION)
// in the root CMakeLists.txt via esp_app_get_description()->version, so the
// boot banner and HelloResponse can't drift from the release tag again.

// Compile-time default hostname. Runtime value is exposed via
// `hostname()` below — it may be overridden by an NVS entry loaded at
// boot by `api_server::stats::apply_hostname_from_nvs()`.
inline constexpr const char *DEFAULT_HOSTNAME = "nimble-proxy";

// Mutable hostname buffer, defined in main.cpp. All consumers (mDNS,
// netif, NimBLE GAP name, aioesphomeapi DeviceInfo) should read
// through `hostname()` rather than the compile-time default so a user
// rename via /hostname takes effect after reboot.
//
// Capped at 30 so the value (+ NUL) always fits the smallest consumer:
// proxyapi_HelloResponse.name is 31 bytes. Going higher trips
// -Werror=format-truncation in handshake.cpp.
constexpr size_t HOSTNAME_MAX = 30;
extern char g_hostname[HOSTNAME_MAX + 1];

inline const char *hostname() { return g_hostname; }

inline constexpr const char *FRIENDLY_NAME = "NimBLE Proxy";
inline constexpr const char *MODEL = "esp32-s3-devkitc";
inline constexpr const char *MANUFACTURER = "Custom";

// Reported as DeviceInfoResponse.esphome_version. HA only sanity-checks this,
// but it should look like a current release so the integration doesn't warn.
inline constexpr const char *FAKE_ESPHOME_VERSION = "2026.5.1";

// aioesphomeapi protocol version we claim to speak. 1.14 is current as of
// ESPHome 2026.x; bumping just adds optional fields, never breaks framing.
inline constexpr uint32_t API_VERSION_MAJOR = 1;
inline constexpr uint32_t API_VERSION_MINOR = 14;

// Plaintext API port — fixed by ESPHome convention.
inline constexpr uint16_t API_PORT = 6053;

// Bluetooth proxy feature flags advertised to HA.
//   bit 0 = PASSIVE_SCAN
//   bit 1 = ACTIVE_CONNECTIONS
//   bit 2 = REMOTE_CACHING  (REQUIRED by modern aioesphomeapi for any
//                            GATT connection through the proxy). With it,
//                            clients holding a service cache skip
//                            GetServices on reconnect, so the proxy must
//                            discover on its own: see ensure_discovered()
//                            in bt_handlers.cpp.
//   bit 3 = PAIRING         (BLUETOOTH_DEVICE_REQUEST_TYPE_PAIR/UNPAIR —
//                            only meaningful when NimBLE's Security
//                            Manager is compiled in, hence the NBP_SMP
//                            gate. bleak-esphome checks this bit before
//                            letting BleakClient.pair() through.)
//   bit 4 = CACHE_CLEARING  (CLEAR_CACHE — the proxy keeps no GATT cache
//                            across connects; the request is answered as
//                            a no-op success. Advertised so HA's "clear
//                            cache and retry" recovery path resolves
//                            instead of erroring out.)
//   bit 5 = RAW_ADVERTISEMENTS
// See bluetooth_proxy.h:48-57 in esphome for the full enum.
inline constexpr uint32_t BT_PROXY_FEATURE_FLAGS =
    (1u << 0) | (1u << 1) | (1u << 2) |
#ifdef CONFIG_NBP_SMP
    (1u << 3) |
#endif
    (1u << 4) | (1u << 5);

// BLE proxy tuning.
// Compiled maximum of GATT client link slots (Kconfig NBP_BLE_MAX_LINKS):
// sizes connection::g_slots and the nanopb allocated[] list. HA is offered
// a runtime limit, 1..MAX_CONNECTIONS (connection::link_limit(), POST
// /slots?ble=N), in BluetoothConnectionsFreeResponse.limit. Base builds
// stay at 2 (no-PSRAM S3: internal DRAM, see sdkconfig.defaults and
// CLAUDE.md); the PSRAM fragment raises it. Keep in sync with
// CONFIG_BT_NIMBLE_MAX_CONNECTIONS (sdkconfig.defaults*), checked below,
// and the allocated[] max_count in components/api_proto/api_subset.options
// (static_assert in bt_handlers.cpp).
//
// NimBLE's limit covers every role, so the clone (one upstream link plus one
// per local central) and a ble_httpd dashboard session take from the same
// pool. Each proxy slot also keeps its NimBLEClient once created, and
// NimBLE-cpp's client table holds only CONFIG_BT_NIMBLE_MAX_CONNECTIONS of
// them: after HA has used every slot, the clone's createClient() fails until
// a reboot (it retries with backoff). A clone build that must coexist with
// proxy links needs BT_NIMBLE_MAX_CONNECTIONS raised above MAX_CONNECTIONS.
#ifdef CONFIG_NBP_BLE_MAX_LINKS
inline constexpr uint8_t MAX_CONNECTIONS = CONFIG_NBP_BLE_MAX_LINKS;
inline constexpr uint8_t DEFAULT_LINK_LIMIT = CONFIG_NBP_BLE_LINKS_DEFAULT;
#else
inline constexpr uint8_t MAX_CONNECTIONS = 2;
inline constexpr uint8_t DEFAULT_LINK_LIMIT = 2;
#endif
#ifdef CONFIG_BT_NIMBLE_MAX_CONNECTIONS
// We advertise MAX_CONNECTIONS slots to HA and size connection::g_slots by it,
// so it must never exceed what NimBLE is actually built to handle. (Guarded
// because the macro is undefined when BLE is compiled out via NBP_BLE=n.)
static_assert(MAX_CONNECTIONS <= CONFIG_BT_NIMBLE_MAX_CONNECTIONS,
              "proxy::MAX_CONNECTIONS exceeds CONFIG_BT_NIMBLE_MAX_CONNECTIONS — "
              "raise it in sdkconfig.defaults");
#endif
// 50% duty: listening half the time still catches devices that
// advertise every 100 ms-1 s in well under a second, while halving
// scanner radio-on time vs the previous 100% duty (interval=window=30).
inline constexpr uint16_t SCAN_INTERVAL_MS = 60;
inline constexpr uint16_t SCAN_WINDOW_MS = 30;
inline constexpr uint8_t ADV_BATCH_SIZE = 16;
inline constexpr uint32_t ADV_FLUSH_INTERVAL_MS = 100;

// GATT discovery batching threshold — ESPHome chunks at ~1360 B per
// BluetoothGATTGetServicesResponse to fit comfortably in a typical MTU stream.
inline constexpr size_t GATT_DISCOVERY_CHUNK_BYTES = 1360;

// Per-connection timeouts.
inline constexpr uint32_t CONNECT_TIMEOUT_MS = 8000;
inline constexpr uint32_t DISCONNECT_TIMEOUT_MS = 10000;

// API frame limits — matches ESPHome's MAX_MESSAGE_SIZE for plaintext.
inline constexpr size_t MAX_MESSAGE_SIZE = 2048;

// Concurrent API clients (Kconfig NBP_API_MAX_CLIENTS, default 2: HA plus
// one more). A further client is accepted and reset at once. Each slot costs
// an 8 KiB task stack, a socket, a static NBP_API_CLIENT_TX_RING and up to
// NBP_API_CLIENT_TXQ_CAP of lwIP send queue.
// This is the compiled maximum; the number served is a runtime limit,
// 1..MAX_API_CLIENTS (api_server::client_limit(), POST /slots?api=N).
#ifdef CONFIG_NBP_API_MAX_CLIENTS
inline constexpr uint8_t MAX_API_CLIENTS = CONFIG_NBP_API_MAX_CLIENTS;
inline constexpr uint8_t DEFAULT_API_CLIENT_LIMIT = CONFIG_NBP_API_CLIENTS_DEFAULT;
#else
inline constexpr uint8_t MAX_API_CLIENTS = 2;
inline constexpr uint8_t DEFAULT_API_CLIENT_LIMIT = 2;
#endif

// Heap one client's TCP send queue may hold before api_tx stops moving its
// ring into lwIP. 0 = no cap.
#ifdef CONFIG_NBP_API_CLIENT_TXQ_CAP
inline constexpr size_t API_CLIENT_TXQ_CAP = CONFIG_NBP_API_CLIENT_TXQ_CAP;
#else
inline constexpr size_t API_CLIENT_TXQ_CAP = 0;
#endif

// Send MSS of API sockets, set after accept() (0 = lwIP's TCP_MSS). Every
// segment is one MSS-sized heap pbuf, so this sets the heap a small frame
// pins until it is ACKed.
#ifdef CONFIG_NBP_API_CLIENT_TX_MSS
inline constexpr size_t API_CLIENT_TX_MSS = CONFIG_NBP_API_CLIENT_TX_MSS;
#else
inline constexpr size_t API_CLIENT_TX_MSS = 0;
#endif

// Per-client TX ring (static). Producers copy whole frames in; one sender
// task drains it into the socket.
#ifdef CONFIG_NBP_API_CLIENT_TX_RING
inline constexpr size_t API_CLIENT_TX_RING = CONFIG_NBP_API_CLIENT_TX_RING;
#else
inline constexpr size_t API_CLIENT_TX_RING = 4096;
#endif

}  // namespace proxy
