#include "stats.h"
#include "http_guard.h"
#include "api_server.h"

#include "ble_backend.h"
#include "bthome.h"
#include "connection.h"
#include "esp_heap_caps.h"
#include "soc/soc_caps.h"
#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h"
#endif
#if CONFIG_NBP_BLE
#include "esp_bt.h"  // esp_ble_tx_power_set / esp_power_level_t (BT stack)
#endif
#include "esp_attr.h"      // __NOINIT_ATTR for the retained log ring
#include "esp_chip_info.h"
#include "esp_efuse.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "esp_efuse_table.h"
#endif
#include "esp_app_desc.h"  // esp_app_get_description (project/version/build)

#ifndef NBP_VARIANT  // set by the root CMakeLists.txt; never undefined in a real build
#define NBP_VARIANT "custom"
#endif
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#if CONFIG_NBP_WIFI
#include "esp_wifi.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "http_confirm.h"
#include "oom_guard.h"
#include "proxy_config.h"
#include "scanner.h"
#include "slot_limit.h"

#if CONFIG_NBP_LIVENESS_WDT
#include "liveness_wdt.h"
#include "tx_boost.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace api_server::stats {

namespace {

constexpr const char *TAG = "stats";

std::atomic<uint32_t> g_reads{0};
std::atomic<uint32_t> g_writes{0};
std::atomic<uint32_t> g_notifies{0};
std::atomic<uint32_t> g_notify_unowned{0};

// Optional clone-side counter source. Set once at boot from main when
// CONFIG_NBP_CLONE is on; never touched otherwise. Plain pointer rather
// than std::atomic: a torn write against a read can't happen on a
// 32-bit aligned pointer for our targets, and the only meaningful read
// is "non-null → invoke".
CloneStatsProvider g_clone_stats_provider = nullptr;
NatThroughputProvider g_nat_throughput_provider = nullptr;
StatsAppender g_wifi_disc_provider = nullptr;
StatsAppender g_ws_stats_provider = nullptr;
StatsAppender g_modbus_stats_provider = nullptr;
StatsAppender g_env_stats_provider = nullptr;
StatsAppender g_switch_stats_provider = nullptr;

#if CONFIG_NBP_WEB_CONSOLE
// ---- log ring buffer ----
//
// esp_log_set_vprintf installs a process-wide hook called from any
// task that does ESP_LOGx. We mirror each formatted line into a flat
// ring buffer indexed by a monotonic `g_log_seq` (total bytes ever
// written). `/log?since=N` returns the slice [N, g_log_seq). When the
// client falls behind by more than RING_SIZE, we resync from the
// oldest byte still resident.
//
// The hook keeps calling the original vprintf so UART/JTAG output is
// preserved — this is purely a tee.

// Bigger ring when NimBLE is compiled at DEBUG — DEBUG output during
// connect/discovery rolls a small ring in well under a second.
#if defined(CONFIG_BT_NIMBLE_LOG_LEVEL_DEBUG) || defined(CONFIG_NIMBLE_CPP_LOG_LEVEL_DEBUG)
constexpr size_t LOG_RING_SIZE = 65536;
#else
// Kconfig NBP_WEB_CONSOLE_RING_SIZE (4 KiB; 8 KiB before 2026-11).
constexpr size_t LOG_RING_SIZE = CONFIG_NBP_WEB_CONSOLE_RING_SIZE;
#endif
// The ring lives in .noinit DRAM: not zeroed at boot, so it survives a
// panic, a watchdog reset or esp_restart() (e.g. the liveness WDT). The next
// boot re-logs its tail (replay_previous_boot) to show what happened
// right before an unexplained reboot (issue #2). g_log_magic marks the
// contents as ours; after power-on the RAM is garbage and is ignored.
__NOINIT_ATTR char g_log_ring[LOG_RING_SIZE];
__NOINIT_ATTR uint32_t g_log_seq;
__NOINIT_ATTR uint32_t g_log_magic;
// "NBPL" mixed with the ring size: after an OTA that changes the size the
// old ring is not ours (the .noinit layout moved), so it is not replayed.
constexpr uint32_t LOG_MAGIC = 0x4E42504Cu ^ static_cast<uint32_t>(LOG_RING_SIZE);
// How much of the previous boot's log to replay (most recent bytes).
constexpr size_t PREV_TAIL_BYTES = 1536;
SemaphoreHandle_t g_log_mutex = nullptr;
vprintf_like_t g_old_vprintf = nullptr;

void log_ring_append(const char *data, size_t len) {
  if (len == 0 || g_log_mutex == nullptr) return;
  // If a single line is bigger than the whole ring, keep only the tail.
  if (len > LOG_RING_SIZE) {
    data += len - LOG_RING_SIZE;
    len = LOG_RING_SIZE;
  }
  xSemaphoreTake(g_log_mutex, portMAX_DELAY);
  size_t pos = g_log_seq % LOG_RING_SIZE;
  size_t first = std::min(len, LOG_RING_SIZE - pos);
  std::memcpy(g_log_ring + pos, data, first);
  if (len > first) {
    std::memcpy(g_log_ring, data + first, len - first);
  }
  g_log_seq += len;
  xSemaphoreGive(g_log_mutex);
}

// Rate limit for NimBLE-cpp's "NimBLEClient: unknown handle: N". It logs one
// WARN per notification whose handle is not in the link's attribute cache,
// on the NimBLE host task. A JK BMS notifies right after connect, before
// discovery has filled the cache, ~6-10 per second (issue #2: 1158 by the
// evening, mostly in runs right after each reconnect), and those lines crowd
// the 4 KiB /log ring and the console. Every one is still counted
// (/stats.json notify_unknown, ble_backend's GAP listener); the log keeps
// the first line of each UNKNOWN_HANDLE_LOG_US window and says how many were
// left out.
constexpr int64_t UNKNOWN_HANDLE_LOG_US = 5 * 1000 * 1000;
std::atomic<int64_t> g_unknown_log_us{0};
std::atomic<uint32_t> g_unknown_suppressed{0};

int old_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  const int r = g_old_vprintf ? g_old_vprintf(fmt, ap) : std::vprintf(fmt, ap);
  va_end(ap);
  return r;
}

// One extra line to both the console and the /log ring, from inside the
// hook (an ESP_LOGx here would re-enter it).
void log_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_emit(const char *fmt, ...) {
  char buf[128];
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  log_ring_append(buf, std::min(static_cast<size_t>(n), sizeof(buf) - 1));
  old_printf("%s", buf);
}

// True: drop this line (an "unknown handle" line inside the window).
bool unknown_handle_suppressed(const char *fmt) {
  if (std::strstr(fmt, "unknown handle: ") == nullptr) return false;
  const int64_t now = esp_timer_get_time();
  const int64_t last = g_unknown_log_us.load(std::memory_order_relaxed);
  if (last != 0 && now - last < UNKNOWN_HANDLE_LOG_US) {
    g_unknown_suppressed.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  g_unknown_log_us.store(now, std::memory_order_relaxed);
  return false;
}

int log_vprintf(const char *fmt, va_list argptr) {
  if (unknown_handle_suppressed(fmt)) return 0;
  const uint32_t skipped =
      std::strstr(fmt, "unknown handle: ") != nullptr
          ? g_unknown_suppressed.exchange(0, std::memory_order_relaxed)
          : 0;
  if (skipped > 0) {
    log_emit("(%lu more 'unknown handle' lines not logged, at most one per "
             "%d s; notify_unknown counts all)\n",
             static_cast<unsigned long>(skipped),
             static_cast<int>(UNKNOWN_HANDLE_LOG_US / 1000000));
  }
  // va_copy before consuming argptr in old_vprintf; vsnprintf into a
  // stack scratch — accept truncation for lines >sizeof(buf), no malloc
  // in a logging path.
  char buf[256];
  va_list ap;
  va_copy(ap, argptr);
  int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n > 0) {
    size_t copy = (n >= static_cast<int>(sizeof(buf))) ? sizeof(buf) - 1
                                                       : static_cast<size_t>(n);
    log_ring_append(buf, copy);
  }
  return g_old_vprintf ? g_old_vprintf(fmt, argptr) : std::vprintf(fmt, argptr);
}

esp_err_t log_get(httpd_req_t *req) {
  uint32_t since = 0;
  char query[64];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char val[32];
    if (httpd_query_key_value(query, "since", val, sizeof(val)) == ESP_OK) {
      since = static_cast<uint32_t>(std::strtoul(val, nullptr, 10));
    }
  }

  constexpr size_t CHUNK = 1024;
  static char bounce[CHUNK];

  // First slice snapshots g_log_seq. The header advertises that snapshot
  // so the client's next poll resumes from a deterministic boundary; new
  // bytes arriving during the drain loop are picked up on the next poll.
  uint32_t target_seq = 0;
  size_t n = build_log_slice(&since, bounce, sizeof(bounce), &target_seq);

  char hdr[32];
  std::snprintf(hdr, sizeof(hdr), "%lu",
                static_cast<unsigned long>(target_seq));
  httpd_resp_set_hdr(req, "X-Log-Seq", hdr);
  httpd_resp_set_type(req, "text/plain; charset=utf-8");

  if (n == 0) {
    return httpd_resp_send(req, "", 0);
  }

  esp_err_t r = httpd_resp_send_chunk(req, bounce, n);
  since += n;
  while (r == ESP_OK && since < target_seq) {
    uint32_t ignore;
    n = build_log_slice(&since, bounce, sizeof(bounce), &ignore);
    if (n == 0) break;
    r = httpd_resp_send_chunk(req, bounce, n);
    since += n;
  }
  if (r == ESP_OK) {
    r = httpd_resp_send_chunk(req, nullptr, 0);  // terminator
  }
  return r;
}
#endif  // CONFIG_NBP_WEB_CONSOLE

// ---- NimBLE log-level override (NVS-persisted) ----
//
// One slot, one knob: a single esp_log_level applied to all the
// NimBLE-Cpp tags we know about. Stored in NVS namespace "stats" as
// key "nimble_lvl" (int8). Default = WARN, which is what we had
// hard-coded for NimBLEScan before.

constexpr const char *NVS_NS = "stats";
constexpr const char *NVS_LEVEL_KEY = "nimble_lvl";
constexpr const char *NVS_HOSTNAME_KEY = "hostname";
constexpr esp_log_level_t DEFAULT_NIMBLE_LEVEL = ESP_LOG_WARN;
#ifdef CONFIG_NBP_SMP
constexpr const char *NVS_PASSKEY_KEY = "ble_passkey";
constexpr uint32_t DEFAULT_PASSKEY = 123456;
#endif

// Every NimBLE-Cpp log tag we've observed. Adding more is harmless;
// esp_log_level_set just stores the mapping. Split into "scan" and
// "core" so /trace can silence scanner noise while keeping host/client
// debug output flowing to the log ring.
constexpr const char *NIMBLE_SCAN_TAGS[] = {
    "NimBLEScan", "NimBLEAdvertisedDevice",
};
// Per-read/write INFO from NimBLERemoteValueAttribute ('Write complete;
// status=0' / 'Read complete; status=0') floods the log when clone is
// proxying traffic. Capped at WARN regardless of the user-picked
// level — real errors still surface as NIMBLE_LOGE on the same tag.
constexpr const char *NIMBLE_NOISY_TAGS[] = {
    "NimBLERemoteValueAttribute",
};
constexpr const char *NIMBLE_CORE_TAGS[] = {
    "NimBLE", "NimBLEDevice", "NimBLEClient",
    "NimBLERemoteCharacteristic",
};

esp_log_level_t g_current_nimble_level = DEFAULT_NIMBLE_LEVEL;

void apply_level(esp_log_level_t lvl) {
  for (const char *tag : NIMBLE_CORE_TAGS) esp_log_level_set(tag, lvl);
  // NimBLE-Cpp's scanner logs "New advertiser: <mac>" at INFO on every
  // advert with wantDuplicates=true — instantly floods the console at
  // INFO+. Cap scan + per-op tags at WARN regardless of the user-picked
  // level; they only become more verbose via /trace ON's explicit
  // override.
  esp_log_level_t capped = (lvl < ESP_LOG_WARN) ? lvl : ESP_LOG_WARN;
  for (const char *tag : NIMBLE_SCAN_TAGS) esp_log_level_set(tag, capped);
  for (const char *tag : NIMBLE_NOISY_TAGS) esp_log_level_set(tag, capped);
  g_current_nimble_level = lvl;
}

#if CONFIG_NBP_WEB_CONSOLE
void log_ring_reset() {
  if (g_log_mutex == nullptr) return;
  xSemaphoreTake(g_log_mutex, portMAX_DELAY);
  g_log_seq = 0;
  xSemaphoreGive(g_log_mutex);
}
#endif

esp_err_t nvs_read_level(esp_log_level_t *out) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
  if (err != ESP_OK) return err;
  int8_t v = 0;
  err = nvs_get_i8(h, NVS_LEVEL_KEY, &v);
  nvs_close(h);
  if (err != ESP_OK) return err;
  *out = static_cast<esp_log_level_t>(v);
  return ESP_OK;
}

esp_err_t nvs_write_level(esp_log_level_t lvl) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  err = nvs_set_i8(h, NVS_LEVEL_KEY, static_cast<int8_t>(lvl));
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

esp_err_t level_get(httpd_req_t *req) {
  char buf[32];
  size_t n = build_level_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t level_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[64];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_level_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

#ifdef CONFIG_NBP_SMP
// SMP passkey (NVS-persisted). Default 123456 — covers most Victron
// SmartShunts. Runtime-settable via POST /clone?passkey=NNNNNN, or
// POST /passkey?val=NNNNNN in builds without clone; the boot-time
// replay in apply_log_overrides_from_nvs() loads it before any
// upstream GATT pairing can be triggered.

esp_err_t nvs_read_passkey(uint32_t *out) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
  if (err != ESP_OK) return err;
  err = nvs_get_u32(h, NVS_PASSKEY_KEY, out);
  nvs_close(h);
  return err;
}

esp_err_t nvs_write_passkey(uint32_t pin) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  err = nvs_set_u32(h, NVS_PASSKEY_KEY, pin);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

// ---- auto-bond list (NVS-persisted) ----
//
// The addresses the proxy pairs with right after connecting, stored as a
// packed blob of MSB-first uint64 MACs. See the rationale in
// ble_backend/connection.h: the ESPHome PAIR request can only arrive
// after a successful connect+discover, which is exactly what peers that
// demand an authenticated link refuse to give.

constexpr const char *NVS_AUTOBOND_KEY = "auto_bond";

// "AA:BB:CC:DD:EE:FF" → MSB-first packed uint64.
bool parse_mac(const char *s, uint64_t *out) {
  if (s == nullptr) return false;
  uint64_t acc = 0;
  int hex_seen = 0;
  for (const char *p = s; *p; ++p) {
    char c = *p;
    if (c == ':' || c == '-') continue;
    if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    int v = (c >= '0' && c <= '9') ? c - '0'
            : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                                     : c - 'A' + 10;
    acc = (acc << 4) | static_cast<uint64_t>(v);
    ++hex_seen;
  }
  if (hex_seen != 12) return false;
  *out = acc;
  return true;
}

void fmt_mac(uint64_t addr, char *out, size_t cap) {
  std::snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
                static_cast<unsigned>((addr >> 40) & 0xff),
                static_cast<unsigned>((addr >> 32) & 0xff),
                static_cast<unsigned>((addr >> 24) & 0xff),
                static_cast<unsigned>((addr >> 16) & 0xff),
                static_cast<unsigned>((addr >> 8) & 0xff),
                static_cast<unsigned>(addr & 0xff));
}

esp_err_t nvs_write_auto_bond(const uint64_t *addrs, uint8_t n) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  if (n == 0) {
    err = nvs_erase_key(h, NVS_AUTOBOND_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
  } else {
    err = nvs_set_blob(h, NVS_AUTOBOND_KEY, addrs, n * sizeof(uint64_t));
  }
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

// Append a MAC to a JSON array being built in `buf`, with the leading
// comma when it isn't the first element. Returns the new length.
size_t append_mac(char *buf, size_t cap, size_t len, uint64_t addr,
                  bool first) {
  char mac_s[20];
  fmt_mac(addr, mac_s, sizeof(mac_s));
  int n = std::snprintf(buf + len, cap - len, "%s\"%s\"", first ? "" : ",",
                        mac_s);
  if (n < 0) return len;
  len += static_cast<size_t>(n);
  return len < cap ? len : cap - 1;
}

esp_err_t bond_get(httpd_req_t *req) {
  char buf[384];
  size_t n = build_bond_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

// POST /bond changes the passkey every outbound pairing uses and deletes
// bond keys, so it needs `X-Bond-Confirm: yes` (same idea as
// X-Nat-Confirm / X-Crash-Confirm). A custom header is not CORS-
// safelisted and httpd answers no preflight, so a page on another origin
// cannot fire it from a browser. Not authentication: anyone on the LAN can
// still send the header. The BLE dashboard transport (ble_httpd) carries
// no headers and is not reachable from a web page without a user-picked
// Web Bluetooth device, so it is not gated.
bool bond_confirmed(httpd_req_t *req) {
  char v[8];
  return httpd_req_get_hdr_value_str(req, "X-Bond-Confirm", v, sizeof(v)) ==
             ESP_OK &&
         std::strcmp(v, "yes") == 0;
}

esp_err_t bond_post(httpd_req_t *req) {
  if (!bond_confirmed(req)) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "needs header X-Bond-Confirm: yes");
  }
  char query[128];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_bond_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  char buf[384];
  size_t n = build_bond_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

#endif  // CONFIG_NBP_SMP

// ---- TX power (NVS-persisted) ----
//
// WiFi: esp_wifi_set_max_tx_power takes int8 in 0.25 dBm units. Dropdown
// values are dBm, converted on apply. Setting too low risks dropping
// the LAN connection — see wifi_tx_revert_check for the safety net.
//
// BLE: esp_ble_tx_power_set with ESP_BLE_PWR_TYPE_DEFAULT maps to the
// nearest 3 dBm step the controller supports. No connectivity safety
// needed (LAN is unaffected).

constexpr const char *NVS_WIFI_TX_KEY = "wifi_tx";
constexpr const char *NVS_BLE_TX_KEY = "ble_tx";
constexpr const char *NVS_CPU_FREQ_KEY = "cpu_freq";
// WiFi power-save listen_interval (DTIM beacons between RX wakeups).
// 0 = WIFI_PS_NONE (no sleep), 1..10 = WIFI_PS_MAX_MODEM with that
// many DTIM beacons between wake-ups. wifi_sta.cpp reads the same NVS
// key on boot via a private mirror (no cross-component dependency).
constexpr const char *NVS_WIFI_LI_KEY = "wifi_li";
constexpr int8_t DEFAULT_WIFI_TX_DBM = 20;
constexpr int8_t DEFAULT_BLE_TX_DBM = 9;
// Highest CPU clock esp_pm accepts on this target. ESP32/S2/S3/C5 run at
// 240; C3 and C6 top out at 160, and a 240 request there fails
// esp_pm_configure with ESP_ERR_INVALID_ARG (issue #2). C2 tops out at 120,
// which is not one of the 80/160/240 steps the API offers, so it is held to 80.
#if CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2 || \
    CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C5
constexpr int MAX_CPU_FREQ_MHZ = 240;
#elif CONFIG_IDF_TARGET_ESP32C2
constexpr int MAX_CPU_FREQ_MHZ = 80;
#else
constexpr int MAX_CPU_FREQ_MHZ = 160;
#endif
constexpr int DEFAULT_CPU_FREQ_MHZ = MAX_CPU_FREQ_MHZ;
constexpr bool valid_cpu_freq_mhz(int mhz) {
  return mhz == 80 || (mhz == 160 && MAX_CPU_FREQ_MHZ >= 160) ||
         (mhz == 240 && MAX_CPU_FREQ_MHZ >= 240);
}
// 0 = WIFI_PS_NONE (power-save OFF) by default — WIFI_PS_MAX_MODEM made
// the device unstable/unreachable and killed serial in steady state.
// Keep in sync with DEFAULT_WIFI_LI in wifi_sta.cpp.
constexpr int DEFAULT_WIFI_LI = 0;

int8_t g_wifi_tx_dbm = DEFAULT_WIFI_TX_DBM;
int8_t g_ble_tx_dbm = DEFAULT_BLE_TX_DBM;
int g_cpu_freq_mhz = DEFAULT_CPU_FREQ_MHZ;
int g_wifi_listen_interval = DEFAULT_WIFI_LI;

// Default OFF: CPU light-sleep (esp_pm + PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP)
// made the device hang for minutes until a watchdog reboot — HTTP,
// api_server and serial all went dark. WiFi PS_NONE (li=0) did NOT prevent
// it; only ls=false did (stability poll: ~3/36 reachable before, 48/48
// after). NVS "cpu_ls" still overrides, so flipping this default only
// affects fresh / NVS-erased devices. Re-enable for thermal savings via
// POST /cpufreq?ls=1 (accepting the hang risk).
bool g_light_sleep = false;

// Whether the CPU is powered down during light sleep (only relevant when
// g_light_sleep is true). Default false = keep the CPU powered and merely
// clock-gate/coast — the PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP path is what hung
// the device, so this lets light sleep be re-enabled for thermal savings
// without the hang. Mapped to esp_sleep_pd_config(ESP_PD_DOMAIN_CPU).
// NVS key "cpu_pd".
bool g_cpu_pd = false;

// Runtime-only: set by handle_txpower_set when wifi=0 (BLE_HTTPD builds
// only). Not persisted, and a timer reboots NBP_WIFI_OFF_REBOOT_SECS later,
// so WiFi always comes back at the NVS-stored dBm.
bool g_wifi_off = false;
// wifi=0 is accepted only where another control path (BLE transport) exists.
#define NBP_WIFI_OFF_OK (CONFIG_NBP_BLE_HTTPD && CONFIG_NBP_WIFI)
#if NBP_WIFI_OFF_OK
int64_t g_wifi_off_reboot_us = 0;  // esp_timer time of the pending reboot
esp_timer_handle_t g_wifi_off_timer = nullptr;
#endif

// Self-reverting WiFi TX boost (tx_boost.h). RAM-only: g_wifi_tx_dbm stays
// the persisted level, the boost overrides the radio until g_boost_until_us,
// then g_boost_timer restores g_wifi_tx_dbm. g_txp_mtx serialises the HTTP
// handler, the BLE dashboard handler and the esp_timer callback; it and the
// timer are created at boot in apply_tx_power_from_nvs().
int8_t g_boost_dbm = 0;  // 0 = no boost
int64_t g_boost_until_us = 0;
esp_timer_handle_t g_boost_timer = nullptr;
SemaphoreHandle_t g_txp_mtx = nullptr;

esp_err_t apply_cpu_freq_mhz(int mhz, bool light_sleep) {
  // Pin min=max so the CPU is clamped exactly. light_sleep lets the
  // SoC coast between bursts of work — measurable temp drop on the
  // scanner workload, no behavioural change since any peripheral
  // interrupt wakes the cores.
  esp_pm_config_t cfg = {
      .max_freq_mhz = mhz,
      .min_freq_mhz = mhz,
      .light_sleep_enable = light_sleep,
  };
  esp_err_t err = esp_pm_configure(&cfg);
  if (err == ESP_OK) g_light_sleep = light_sleep;
  // Independently gate CPU power-down during light sleep. ESP_PD_OPTION_ON
  // keeps the CPU powered (coast/clock-gate only); AUTO restores the default
  // PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP behaviour. Harmless when light sleep is
  // off (the SoC never sleeps, so the option is never consulted).
#if SOC_PM_SUPPORT_CPU_PD
  esp_sleep_pd_config(ESP_PD_DOMAIN_CPU,
                      g_cpu_pd ? ESP_PD_OPTION_AUTO : ESP_PD_OPTION_ON);
#endif
  return err;
}

#if CONFIG_NBP_BLE
esp_power_level_t dbm_to_ble_lvl(int dbm) {
  if (dbm <= -12) return ESP_PWR_LVL_N12;
  if (dbm <= -9) return ESP_PWR_LVL_N9;
  if (dbm <= -6) return ESP_PWR_LVL_N6;
  if (dbm <= -3) return ESP_PWR_LVL_N3;
  if (dbm <= 0) return ESP_PWR_LVL_N0;
  if (dbm <= 3) return ESP_PWR_LVL_P3;
  if (dbm <= 6) return ESP_PWR_LVL_P6;
  return ESP_PWR_LVL_P9;
}

esp_err_t apply_ble_tx_dbm(int dbm) {
  return esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, dbm_to_ble_lvl(dbm));
}
#endif  // CONFIG_NBP_BLE

esp_err_t apply_wifi_tx_dbm(int dbm) {
#if CONFIG_NBP_WIFI
  return esp_wifi_set_max_tx_power(static_cast<int8_t>(dbm * 4));
#else
  (void)dbm;
  return ESP_OK;
#endif
}

#if NBP_WIFI_OFF_OK
// Stop the WiFi radio entirely. Tears down the STA connection and turns
// the PHY off — the dashboard becomes unreachable over HTTP, but a BLE
// client (ble_httpd) keeps working. Idempotent.
esp_err_t apply_wifi_off() {
#if CONFIG_NBP_WIFI
  esp_err_t err = esp_wifi_stop();
  if (err == ESP_ERR_WIFI_NOT_INIT || err == ESP_ERR_WIFI_NOT_STARTED) {
    return ESP_OK;
  }
  return err;
#else
  return ESP_OK;
#endif
}

// Arm the reboot that ends a wifi=0. Never longer than the liveness STA-down
// limit while that watchdog is enabled.
bool arm_wifi_off_reboot() {
  esp_timer_handle_t &timer = g_wifi_off_timer;
  if (timer == nullptr) {
    esp_timer_create_args_t args = {
        .callback = [](void *) {
          ESP_LOGW(TAG, "wifi was turned off; rebooting to bring it back");
          esp_restart();
        },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_off",
        .skip_unhandled_events = false,
    };
    if (esp_timer_create(&args, &timer) != ESP_OK) return false;
  }
  uint32_t secs = CONFIG_NBP_WIFI_OFF_REBOOT_SECS;
#if CONFIG_NBP_LIVENESS_WDT
  const liveness_wdt::State ls = liveness_wdt::get_state();
  if (ls.enabled && ls.sta_down_limit_s < secs) secs = ls.sta_down_limit_s;
#endif
  esp_timer_stop(timer);  // not running: harmless
  if (esp_timer_start_once(timer, static_cast<uint64_t>(secs) * 1000000) != ESP_OK) return false;
  g_wifi_off_reboot_us = esp_timer_get_time() + static_cast<int64_t>(secs) * 1000000;
  return true;
}
#endif  // NBP_WIFI_OFF_OK

// esp_timer task. The timer may already have fired for an older boost when a
// request restarts it, so act only if the CURRENT boost is due; a newer one
// has its own pending expiry.
void boost_revert_cb(void *) {
  if (g_txp_mtx == nullptr) return;
  xSemaphoreTake(g_txp_mtx, portMAX_DELAY);
  if (g_boost_dbm != 0 && esp_timer_get_time() + 50000 >= g_boost_until_us) {
    const int was = g_boost_dbm;
    g_boost_dbm = 0;
    g_boost_until_us = 0;
    if (!g_wifi_off) apply_wifi_tx_dbm(g_wifi_tx_dbm);
    ESP_LOGI(TAG, "wifi tx boost %d dBm expired -> %d dBm (persisted level)", was,
             static_cast<int>(g_wifi_tx_dbm));
  }
  xSemaphoreGive(g_txp_mtx);
}

// Caller holds g_txp_mtx. Does not touch the radio.
void boost_clear_locked() {
  if (g_boost_timer != nullptr) esp_timer_stop(g_boost_timer);  // not running: harmless
  g_boost_dbm = 0;
  g_boost_until_us = 0;
}

esp_err_t nvs_read_i8(const char *key, int8_t *out) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
  if (err != ESP_OK) return err;
  err = nvs_get_i8(h, key, out);
  nvs_close(h);
  return err;
}

esp_err_t nvs_write_i8(const char *key, int8_t v) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  err = nvs_set_i8(h, key, v);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

esp_err_t txpower_get(httpd_req_t *req) {
  // {"wifi":20,"wifi_cfg":11,"revert_s":900,"ble":-12,"ble_off":false,
  // "wifi_off_ok":false,"wifi_off_reboot_s":86400} is ~117 chars.
  char buf[144];
  size_t n = build_txpower_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t cpufreq_get(httpd_req_t *req) {
  // {"mhz":160,"ls":false,"pdcpu":false} is 36 chars — 32 truncated it,
  // producing invalid JSON the dashboard couldn't parse (looked like the
  // ls/pdcpu settings weren't persisting).
  char buf[64];
  size_t n = build_cpufreq_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t cpufreq_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[32];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_cpufreq_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

esp_err_t wifips_get(httpd_req_t *req) {
  char buf[32];
  size_t n = build_wifips_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t wifips_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[32];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_wifips_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

#if CONFIG_NBP_BLE
esp_err_t advitvl_get(httpd_req_t *req) {
  char buf[32];
  size_t n = build_advitvl_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t advitvl_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[32];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_advitvl_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}
#endif  // CONFIG_NBP_BLE

esp_err_t hostname_get(httpd_req_t *req) {
  // 2 * (HOSTNAME_MAX+1) + JSON scaffolding fits comfortably in 96 B.
  char buf[96];
  size_t n = build_hostname_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t appinfo_get(httpd_req_t *req) {
  char buf[384];
  size_t n = build_appinfo_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

#if CONFIG_NBP_LIVENESS_WDT
esp_err_t liveness_get(httpd_req_t *req) {
  liveness_wdt::State s = liveness_wdt::get_state();
  char buf[272];
  char age[16];
  if (s.last_ok_age_s == UINT32_MAX)
    std::strcpy(age, "null");
  else
    snprintf(age, sizeof(age), "%u", static_cast<unsigned>(s.last_ok_age_s));
  // failures = bad cycles among the last `window` (not a consecutive count).
  int n = snprintf(buf, sizeof(buf),
                   "{\"enabled\":%s,\"interval\":%u,\"threshold\":%u,"
                   "\"failures\":%u,\"window\":%u,\"reconnects\":%u,\"slow_ms\":%u,"
                   "\"armed\":%s,\"last_ok_s\":%s,\"sta_down_s\":%u,\"sta_down\":%u}",
                   s.enabled ? "true" : "false", static_cast<unsigned>(s.interval_s),
                   static_cast<unsigned>(s.threshold), static_cast<unsigned>(s.failures),
                   static_cast<unsigned>(s.window), static_cast<unsigned>(s.reconnects),
                   static_cast<unsigned>(s.slow_ms), s.armed ? "true" : "false", age,
                   static_cast<unsigned>(s.sta_down_s), static_cast<unsigned>(s.sta_down_limit_s));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t liveness_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[96];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  char val[12];
  if (httpd_query_key_value(query, "test", val, sizeof(val)) == ESP_OK && atoi(val) != 0) {
    liveness_wdt::force_fail_test();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true,\"test\":true}", 23);
  }
  int en = -1, intv = -1, thr = -1, sdown = -1;
  if (httpd_query_key_value(query, "enabled", val, sizeof(val)) == ESP_OK) en = atoi(val) ? 1 : 0;
  if (httpd_query_key_value(query, "interval", val, sizeof(val)) == ESP_OK) intv = atoi(val);
  if (httpd_query_key_value(query, "threshold", val, sizeof(val)) == ESP_OK) thr = atoi(val);
  if (httpd_query_key_value(query, "sta_down", val, sizeof(val)) == ESP_OK) sdown = atoi(val);
  const char *err = liveness_wdt::set_params(en, intv, thr, sdown);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

// One WiFi-quality field across all samples, emitted as a JSON array. Chunked
// so we never need a multi-KB buffer; `null` marks an unknown/lost value.
enum WifiField { WF_RSSI, WF_AP, WF_RTT, WF_STA };
void wifihist_emit(httpd_req_t *req, const char *name, WifiField f,
                   const liveness_wdt::WifiSample *s, size_t n, bool comma_after) {
  char b[768];
  int p = snprintf(b, sizeof(b), "\"%s\":[", name);
  for (size_t i = 0; i < n; ++i) {
    if (p > static_cast<int>(sizeof(b)) - 16) {
      httpd_resp_send_chunk(req, b, p);
      p = 0;
    }
    if (i) b[p++] = ',';
    bool isnull = false;
    int v = 0;
    switch (f) {
      case WF_RSSI: v = s[i].sta_rssi;  isnull = (s[i].sta_rssi == 0); break;
      case WF_AP:   v = s[i].ap_rssi;   isnull = (s[i].ap_rssi == 0); break;
      case WF_RTT:  v = s[i].rtt_ms;    isnull = (s[i].rtt_ms == 0xFFFF); break;
      case WF_STA:  v = s[i].sta_count; break;
    }
    if (isnull) {
      std::memcpy(b + p, "null", 4);
      p += 4;
    } else {
      p += snprintf(b + p, sizeof(b) - p, "%d", v);
    }
  }
  b[p++] = ']';
  if (comma_after) b[p++] = ',';
  httpd_resp_send_chunk(req, b, p);
}

esp_err_t wifihist_get(httpd_req_t *req) {
  // static: keeps ~720 B off the httpd task stack; httpd serializes requests.
  static liveness_wdt::WifiSample buf[120];
  uint32_t interval = 30;
  size_t n = liveness_wdt::get_history(buf, 120, &interval);
  httpd_resp_set_type(req, "application/json");
  char head[64];
  int hn = snprintf(head, sizeof(head), "{\"interval\":%u,\"count\":%u,",
                    static_cast<unsigned>(interval), static_cast<unsigned>(n));
  httpd_resp_send_chunk(req, head, hn);
  wifihist_emit(req, "rssi", WF_RSSI, buf, n, true);
  wifihist_emit(req, "ap", WF_AP, buf, n, true);
  wifihist_emit(req, "rtt", WF_RTT, buf, n, true);
  wifihist_emit(req, "sta", WF_STA, buf, n, false);
  httpd_resp_send_chunk(req, "}", 1);
  httpd_resp_send_chunk(req, nullptr, 0);
  return ESP_OK;
}
#endif  // CONFIG_NBP_LIVENESS_WDT

esp_err_t hostname_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  // Query buffer sized for "val=" + max hostname.
  char query[proxy::HOSTNAME_MAX + 8];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_hostname_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

#if defined(CONFIG_NBP_SMP) && !defined(CONFIG_NBP_CLONE)
// POST /passkey?val=N: set the static SMP passkey for paired peers that
// HA proxies through us (e.g. a SmartShunt with a non-default PIN). Clone
// builds take this via /clone?passkey= instead. This route exists so a
// build without clone (the ESP32-C3 profile, issue #2) can still change it.
esp_err_t passkey_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[24];
  char val[12];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "val", val, sizeof(val)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need val=");
  }
  char *end = nullptr;
  long pin = std::strtol(val, &end, 10);
  if (end == val || *end != '\0' || pin < 0 || pin > 999999) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "passkey must be 0..999999");
  }
  const char *err = set_passkey(static_cast<uint32_t>(pin));
  if (err) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}
#endif

esp_err_t txpower_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[64];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_txpower_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

esp_err_t trace_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[32];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    query[0] = '\0';
  }
  bool on = handle_trace_set(query);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, on ? "{\"trace\":true}" : "{\"trace\":false}",
                         HTTPD_RESP_USE_STRLEN);
}

esp_err_t reboot_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, "rebooting\n", HTTPD_RESP_USE_STRLEN);
  schedule_reboot();
  return ESP_OK;
}

// ---- CPU + chip temperature ----
//
// CPU% is computed from per-core IDLE-task run-time counters between
// /stats.json polls. httpd serializes requests, so the static "last
// sample" state is safe. The result is the busy fraction since the
// previous call — clients polling at 1 Hz get a 1 s window; multiple
// clients see slightly jittered windows but each measurement is still
// internally consistent.
//
// Temperature uses the ESP32-S3 internal silicon-temperature sensor
// (±1-2 °C absolute, fine for trend visibility).

// QEMU (heap self-test) has no temperature sensor: the read never returns.
#if SOC_TEMP_SENSOR_SUPPORTED && !NBP_HEAP_SELFTEST
temperature_sensor_handle_t g_temp_handle = nullptr;
bool g_temp_init_done = false;

void ensure_temp_sensor() {
  if (g_temp_init_done) return;
  g_temp_init_done = true;
  temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
  if (temperature_sensor_install(&cfg, &g_temp_handle) != ESP_OK ||
      temperature_sensor_enable(g_temp_handle) != ESP_OK) {
    ESP_LOGW(TAG, "temp sensor unavailable");
    g_temp_handle = nullptr;
  }
}

float read_temp_c() {
  ensure_temp_sensor();
  if (g_temp_handle == nullptr) return 0.0f;
  float c = 0.0f;
  if (temperature_sensor_get_celsius(g_temp_handle, &c) != ESP_OK) return 0.0f;
  return c;
}
#else
// No internal temperature sensor on this chip (e.g. classic ESP32);
// /stats.json reports temp_c=0.0.
float read_temp_c() { return 0.0f; }
#endif

void sample_cpu_pct(int *cpu0, int *cpu1) {
  // Persisted across calls; safe because httpd serializes requests.
  static uint64_t prev_us = 0;       // wall-clock anchor
  static uint32_t prev_idle[2] = {0, 0};

  TaskStatus_t tasks[40];
  uint32_t total_unused = 0;
  UBaseType_t n = uxTaskGetSystemState(tasks, 40, &total_unused);
  if (n == 0) {
    *cpu0 = *cpu1 = 0;
    return;
  }

  // Identify idle tasks by name ("IDLE0" / "IDLE1" on the SMP port).
  // The handle returned by xTaskGetIdleTaskHandleForCore isn't always
  // matchable against TaskStatus_t.xHandle on every IDF revision; name
  // matching is more robust.
  uint32_t idle_now[2] = {0, 0};
  for (UBaseType_t i = 0; i < n; ++i) {
    const char *nm = tasks[i].pcTaskName ? tasks[i].pcTaskName : "";
    if (nm[0] == 'I' && nm[1] == 'D' && nm[2] == 'L' && nm[3] == 'E') {
      if (nm[4] == '0' || nm[4] == '\0') idle_now[0] = tasks[i].ulRunTimeCounter;
      else if (nm[4] == '1') idle_now[1] = tasks[i].ulRunTimeCounter;
    }
  }

  // Use esp_timer as the wall-clock denominator (1 µs resolution). The
  // runtime-stats counter wraps every ~71 min on its own u32 base, but
  // taking deltas via subtraction makes wrap a non-issue. esp_timer is
  // 64-bit so no wrap during a session.
  uint64_t now_us = static_cast<uint64_t>(esp_timer_get_time());
  uint64_t elapsed_us = (prev_us == 0) ? 0 : (now_us - prev_us);

  int out[2] = {0, 0};
  if (elapsed_us > 0) {
    for (int k = 0; k < 2; ++k) {
      uint32_t idle_delta = idle_now[k] - prev_idle[k];  // wraps fine
      uint64_t idle_us = idle_delta;
      if (idle_us > elapsed_us) idle_us = elapsed_us;
      uint64_t busy_us = elapsed_us - idle_us;
      out[k] = static_cast<int>((100ULL * busy_us) / elapsed_us);
    }
  }
  prev_us = now_us;
  prev_idle[0] = idle_now[0];
  prev_idle[1] = idle_now[1];
  *cpu0 = out[0];
  *cpu1 = out[1];
}

esp_err_t stats_get(httpd_req_t *req) {
  // The base object is ~330 chars worst case (with heap_largest/heap_min,
  // psram_free/psram_min and the capability flags); the optional ap_rx/ap_tx
  // 64-bit byte counters (NAT builds) add ~60 more, the oom counters ~70, the notify
  // breakdown ~75, the BLE disconnect fields ~250, the WiFi disconnect
  // fields ~170, chip ids ~90, the API transmit figures ~290 + ~70 per
  // client, the modbus bridge ~150, the env sensors ~100, the switch ~35: ~1.98 KB with two
  // clients on a NAT build and long uptime. Static: httpd runs one handler at a time, and that much
  // is too much for its task stack.
  // 2560: four API clients on a PSRAM build plus the slot fields.
  static char buf[2560];
  size_t n = build_stats_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

#if CONFIG_NBP_BLE
esp_err_t scan_get(httpd_req_t *req) {
  char buf[48];
  size_t n = build_scan_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

esp_err_t scan_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[64];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_scan_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

// GET /links: every in-use GATT client slot with its live link values.
// HTTP carries no API-client identity, so all links are listed with the
// owning client's id and IP; a consumer picks its own by IP. Values the
// stack could not read are null.
size_t build_links_json(char *buf, size_t cap) {
  using ble_backend::connection::LinkInfo;
  LinkInfo links[proxy::MAX_CONNECTIONS];
  const uint8_t n =
      ble_backend::connection::link_info(links, proxy::MAX_CONNECTIONS);
  const int64_t now = esp_timer_get_time();
  size_t off = 0;
  auto put = [&](const char *fmt, auto... args) {
    if (off >= cap) return;
    int w = std::snprintf(buf + off, cap - off, fmt, args...);
    if (w > 0) off += static_cast<size_t>(w);
  };
  put("{\"slots\":%u,\"slots_max\":%u,\"ble_off\":%s,\"links\":[",
      static_cast<unsigned>(ble_backend::connection::link_limit()),
      static_cast<unsigned>(proxy::MAX_CONNECTIONS),
      ble_backend::powered_off() ? "true" : "false");
  for (uint8_t i = 0; i < n; ++i) {
    const LinkInfo &l = links[i];
    const uint64_t a = l.address;
    put("%s{\"address\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"state\":\"%s\"",
        i ? "," : "", static_cast<unsigned>((a >> 40) & 0xFF),
        static_cast<unsigned>((a >> 32) & 0xFF),
        static_cast<unsigned>((a >> 24) & 0xFF),
        static_cast<unsigned>((a >> 16) & 0xFF),
        static_cast<unsigned>((a >> 8) & 0xFF),
        static_cast<unsigned>(a & 0xFF), l.state);
    uint32_t ip = 0;
    if (l.owner != ble_backend::connection::kNoOwner &&
        api_server::client_peer_ip(l.owner, &ip)) {
      put(",\"owner\":%lu,\"owner_ip\":\"%u.%u.%u.%u\"",
          static_cast<unsigned long>(l.owner), ip & 0xFF, (ip >> 8) & 0xFF,
          (ip >> 16) & 0xFF, (ip >> 24) & 0xFF);
    } else {
      put(",\"owner\":null,\"owner_ip\":null");
    }
    if (l.connected_us > 0) {
      put(",\"mtu\":%u,\"age_s\":%lu", static_cast<unsigned>(l.mtu),
          static_cast<unsigned long>((now - l.connected_us) / 1000000));
    } else {
      put(",\"mtu\":null,\"age_s\":null");
    }
    if (l.has_rssi) {
      put(",\"rssi\":%d", static_cast<int>(l.rssi));
    } else {
      put(",\"rssi\":null");
    }
    if (l.has_tx_power) {
      put(",\"tx_power\":%d", static_cast<int>(l.tx_power));
    } else {
      put(",\"tx_power\":null");
    }
    if (l.has_params) {
      // interval: 1.25 ms units; supervision timeout: 10 ms units.
      const unsigned itvl_x100 = static_cast<unsigned>(l.interval) * 125u;
      put(",\"interval_ms\":%u.%02u,\"latency\":%u,"
          "\"supervision_timeout_ms\":%u,\"encrypted\":%s,\"bonded\":%s}",
          itvl_x100 / 100, itvl_x100 % 100, static_cast<unsigned>(l.latency),
          static_cast<unsigned>(l.supervision_timeout) * 10u,
          l.encrypted ? "true" : "false", l.bonded ? "true" : "false");
    } else {
      put(",\"interval_ms\":null,\"latency\":null,"
          "\"supervision_timeout_ms\":null,\"encrypted\":null,"
          "\"bonded\":null}");
    }
  }
  put("]}");
  // Truncated: send nothing rather than broken JSON.
  return off < cap ? off : 0;
}

esp_err_t links_get(httpd_req_t *req) {
  // ~300 B per link at most. On the httpd stack (8 KiB), not static:
  // this device is DRAM-bound and the buffer is only needed per request.
  char buf[96 + 320 * proxy::MAX_CONNECTIONS];
  size_t n = build_links_json(buf, sizeof(buf));
  if (n == 0) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "links overflow");
  }
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}
#endif  // CONFIG_NBP_BLE

#if CONFIG_NBP_DEVICES_PANEL
esp_err_t devices_get(httpd_req_t *req) {
  // httpd serializes requests on a single worker, so a static buffer
  // is safe and avoids putting 6 KiB on the worker stack.
  static char out[6144];
  if (!http_guard::bulk_ok(req)) return ESP_OK;
  size_t n = build_devices_json(out, sizeof(out));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, out, n);
}
#endif  // CONFIG_NBP_DEVICES_PANEL

#if CONFIG_NBP_WIFI
// Dashboard HTML lives in web/index.html — embedded via EMBED_FILES in
// this component's CMakeLists.txt (also gated on CONFIG_NBP_WIFI so we
// don't carry the bytes in BLE-only builds). The same file is served
// to an off-device Web Bluetooth client; the page auto-detects which
// transport to use. It is embedded gzip-compressed (the CMakeLists
// compresses it at build time) and sent as Content-Encoding: gzip; every
// browser accepts that. A client that does not announce gzip (plain curl,
// urllib) gets 406 with a hint instead of bytes it cannot read.
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");
extern const uint8_t favicon_svg_start[] asm("_binary_favicon_svg_start");
extern const uint8_t favicon_svg_end[]   asm("_binary_favicon_svg_end");

bool accepts_gzip(httpd_req_t *req) {
  char ae[128];
  // A value longer than the buffer comes back truncated (strlcpy), still
  // terminated; browsers list gzip first, so search what fits.
  const esp_err_t err = httpd_req_get_hdr_value_str(req, "Accept-Encoding", ae, sizeof ae);
  if (err != ESP_OK && err != ESP_ERR_HTTPD_RESULT_TRUNC) return false;
  return strstr(ae, "gzip") != nullptr;
}

esp_err_t root_get(httpd_req_t *req) {
  if (!http_guard::bulk_ok(req)) return ESP_OK;
  httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
  if (!accepts_gzip(req)) {
    httpd_resp_set_status(req, "406 Not Acceptable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(
        req, "The dashboard is served gzip-compressed only; "
             "send Accept-Encoding: gzip (curl --compressed).\n");
  }
  const size_t n = static_cast<size_t>(index_html_gz_end - index_html_gz_start);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  return httpd_resp_send(
      req, reinterpret_cast<const char *>(index_html_gz_start), n);
}

esp_err_t favicon_get(httpd_req_t *req) {
  const size_t n = static_cast<size_t>(favicon_svg_end - favicon_svg_start);
  httpd_resp_set_type(req, "image/svg+xml");
  httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
  return httpd_resp_send(
      req, reinterpret_cast<const char *>(favicon_svg_start), n);
}
#endif  // CONFIG_NBP_WIFI

}  // namespace

void record_read() { g_reads.fetch_add(1, std::memory_order_relaxed); }
void record_write() { g_writes.fetch_add(1, std::memory_order_relaxed); }
void record_notify() { g_notifies.fetch_add(1, std::memory_order_relaxed); }
void record_notify_unowned() {
  g_notify_unowned.fetch_add(1, std::memory_order_relaxed);
}
void set_clone_stats_provider(CloneStatsProvider fn) {
  g_clone_stats_provider = fn;
}

void set_nat_throughput_provider(NatThroughputProvider fn) {
  g_nat_throughput_provider = fn;
}

void set_wifi_disc_provider(StatsAppender fn) { g_wifi_disc_provider = fn; }
void set_ws_stats_provider(StatsAppender fn) { g_ws_stats_provider = fn; }
void set_modbus_stats_provider(StatsAppender fn) { g_modbus_stats_provider = fn; }
void set_env_stats_provider(StatsAppender fn) { g_env_stats_provider = fn; }
void set_switch_stats_provider(StatsAppender fn) { g_switch_stats_provider = fn; }

size_t build_stats_json(char *buf, size_t bufsz) {
  if (bufsz < 2) return 0;
  const size_t cap = bufsz - 1;  // one byte kept for the closing brace
  constexpr uint32_t kInternal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  // BLE-sourced counters. When NBP_BLE is off the backend (scanner +
  // GATT pool) isn't compiled, so these read as zero — the dashboard
  // chart just shows flat BLE lines.
#if CONFIG_NBP_BLE
  unsigned in_use = ble_backend::connection::used_slots();
  unsigned long adverts = ble_backend::scanner::adv_count();
  unsigned long notify_rx = ble_backend::notify_rx_total();
  unsigned long notify_unknown = ble_backend::notify_unknown_total();
  unsigned notify_handle = ble_backend::last_notify_handle();
#else
  unsigned in_use = 0;
  unsigned long adverts = 0, notify_rx = 0, notify_unknown = 0;
  unsigned notify_handle = 0;
#endif
  // Where the proxy's notify_rx went (issue #2): forwarded (the proxy-link
  // part of `notifies`, without the clone image), unknown handle, no owning
  // API client, and the rest: a known characteristic with no notify
  // callback (not subscribed yet, or a clone upstream link). Read without a
  // common lock, so one event in flight can skew the rest by one.
  const unsigned long fwd = g_notifies.load(std::memory_order_relaxed);
  const unsigned long unowned = g_notify_unowned.load(std::memory_order_relaxed);
  const long no_cb = static_cast<long>(notify_rx) -
                     static_cast<long>(fwd + notify_unknown + unowned);
  // Fold the clone GATT image's activity into the same counters so the
  // dashboard chart reflects both transports. Provider is null until
  // main installs one (under CONFIG_NBP_CLONE).
  CloneCounters cc{};
  if (g_clone_stats_provider) g_clone_stats_provider(&cc);
  in_use += cc.connected_centrals;
  int cpu0 = 0, cpu1 = 0;
  sample_cpu_pct(&cpu0, &cpu1);
  // Single-core chips (C3, C6, ...) have no second idle task, so cpu1
  // would read a fake 100 %. Report null; the dashboard draws a gap.
  char cpu1_s[8];
#if configNUMBER_OF_CORES == 1
  (void)cpu1;
  std::snprintf(cpu1_s, sizeof(cpu1_s), "null");
#else
  std::snprintf(cpu1_s, sizeof(cpu1_s), "%d", cpu1);
#endif
  float temp_c = read_temp_c();
  // Compile-time capability flag: the dashboard hides the BLE-only
  // sections (device table, scan duty, adv interval, BLE TX) when false,
  // since their endpoints (/scan, /advitvl, /devices) aren't registered.
#if CONFIG_NBP_BLE
  const char *ble_cap = "true";
#else
  const char *ble_cap = "false";
#endif
  // Compile-time feature flags, so the dashboard can skip polling routes
  // that aren't registered (each 404 logs a httpd warning into /log).
#if CONFIG_NBP_CLONE
  const char *clone_cap = "true";
#else
  const char *clone_cap = "false";
#endif
#if CONFIG_NBP_NAT_ROUTER
  const char *nat_cap = "true";
#else
  const char *nat_cap = "false";
#endif
#if CONFIG_NBP_SMP
  const char *smp_cap = "true";
#else
  const char *smp_cap = "false";
#endif
  int n = std::snprintf(
      buf, cap,
      "{\"reads\":%lu,\"writes\":%lu,\"notifies\":%lu,\"adverts\":%lu,"
      "\"connections\":%u,\"heap\":%lu,\"heap_largest\":%lu,"
      "\"heap_min\":%lu,\"psram_free\":%lu,\"psram_min\":%lu,"
      "\"notify_rx\":%lu,\"last_notify_handle\":%u,"
      "\"notify_unknown\":%lu,\"notify_unowned\":%lu,"
      "\"notify_no_callback\":%ld,"
      "\"cpu0\":%d,\"cpu1\":%s,\"temp_c\":%.1f,\"ble\":%s,"
      "\"clone\":%s,\"nat\":%s,\"smp\":%s",
      static_cast<unsigned long>(
          g_reads.load(std::memory_order_relaxed) + cc.reads),
      static_cast<unsigned long>(
          g_writes.load(std::memory_order_relaxed) + cc.writes),
      static_cast<unsigned long>(
          g_notifies.load(std::memory_order_relaxed) + cc.notifies),
      adverts,
      in_use,
      // heap*: internal RAM only. With PSRAM in the heap, MALLOC_CAP_DEFAULT
      // and esp_get_free_heap_size() would count it too; without PSRAM both
      // are the same set of heaps.
      static_cast<unsigned long>(heap_caps_get_free_size(kInternal)),
      // Largest single block: what an 8 KB api_server connection stack or
      // the NAPT table actually needs (issue #2: 16 KB free, 7.5 KB largest).
      static_cast<unsigned long>(heap_caps_get_largest_free_block(kInternal)),
      // Low-water mark since boot.
      static_cast<unsigned long>(heap_caps_get_minimum_free_size(kInternal)),
      // 0 without PSRAM.
      static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
      static_cast<unsigned long>(
          heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)),
      notify_rx,
      notify_handle,
      notify_unknown, unowned, no_cb,
      cpu0, cpu1_s, static_cast<double>(temp_c), ble_cap, clone_cap, nat_cap,
      smp_cap);
  if (n < 0) return 0;
  // Chip identification (eFuse, read once). psram_cap: 0 none, 1 8M, 2 2M,
  // 3 16M, 4 4M (esp32s3/esp_efuse_table.csv).
  if (static_cast<size_t>(n) < cap) {
    static int16_t chip_rev = -1;
    static uint8_t pkg_ver;
#if CONFIG_IDF_TARGET_ESP32S3
    static uint8_t psram_cap, psram_vendor, flash_cap;
#endif
    if (chip_rev < 0) {
      esp_chip_info_t ci;
      esp_chip_info(&ci);
      pkg_ver = static_cast<uint8_t>(esp_efuse_get_pkg_ver());
#if CONFIG_IDF_TARGET_ESP32S3
      esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_CAP, &psram_cap, 3);
      esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_VENDOR, &psram_vendor, 2);
      esp_efuse_read_field_blob(ESP_EFUSE_FLASH_CAP, &flash_cap, 3);
#endif
      chip_rev = static_cast<int16_t>(ci.revision);
    }
    int m = std::snprintf(buf + n, cap - n, ",\"chip_rev\":%d,\"pkg_ver\":%u",
                          chip_rev, pkg_ver);
    if (m > 0) n += m;
#if CONFIG_IDF_TARGET_ESP32S3
    static const int8_t kPsramMb[] = {0, 8, 2, 16, 4};
    if (static_cast<size_t>(n) < cap) {
      char mb[5] = "null";
      if (psram_cap < sizeof(kPsramMb))
        std::snprintf(mb, sizeof(mb), "%d", kPsramMb[psram_cap]);
      m = std::snprintf(buf + n, cap - n,
                        ",\"psram_cap\":%u,\"psram_mb\":%s,"
                        "\"psram_vendor\":%u,\"flash_cap\":%u",
                        psram_cap, mb, psram_vendor, flash_cap);
      if (m > 0) n += m;
    }
#endif
  }
  // NAT-router SoftAP throughput, only when a provider is installed (i.e.
  // NBP_NAT_ROUTER builds). Cumulative byte counters; the dashboard turns
  // them into a KB/s rate. Omitted entirely on non-router builds so the
  // throughput chart self-hides. (No '}' yet — close after this.)
  if (g_nat_throughput_provider && static_cast<size_t>(n) < cap) {
    NatThroughput nt{};
    g_nat_throughput_provider(&nt);
    int m = std::snprintf(
        buf + n, cap - n, ",\"ap_rx\":%llu,\"ap_tx\":%llu",
        static_cast<unsigned long long>(nt.ap_rx_bytes),
        static_cast<unsigned long long>(nt.ap_tx_bytes));
    if (m > 0) n += m;
  }
  // Failed heap allocations since boot, every caller (oom_guard's heap
  // hook), and the throwing-new calls that waited for heap and recovered.
  // Near-misses: nonzero means something ran out, handled or not.
  if (static_cast<size_t>(n) < cap) {
    int m = std::snprintf(
        buf + n, cap - n, ",\"oom\":%lu,\"oom_last_size\":%lu,\"oom_new_waits\":%lu",
        static_cast<unsigned long>(oom_guard::count()),
        static_cast<unsigned long>(oom_guard::last_size()),
        static_cast<unsigned long>(oom_guard::new_recovered()));
    if (m > 0) n += m;
  }
#if CONFIG_NBP_BLE
  // BLE link losses by reason (connection.cpp). ble_disc_timeout is the
  // supervision timeout (0x208, peer went silent: range, interference,
  // coex airtime); ble_disc_up_ms is how long the last lost link had been
  // up. Reasons are NimBLE codes, 0x200 + HCI, in decimal (520 = 0x208).
  if (static_cast<size_t>(n) < cap) {
    const auto d = ble_backend::connection::disc_stats();
    int m = std::snprintf(
        buf + n, cap - n,
        ",\"ble_disc\":%lu,\"ble_disc_timeout\":%lu,\"ble_disc_remote\":%lu,"
        "\"ble_disc_local\":%lu,\"ble_disc_fail_est\":%lu,"
        "\"ble_disc_other\":%lu,\"ble_disc_reason\":%ld,"
        "\"ble_disc_up_ms\":%lu,\"ble_conn_fail\":%lu,"
        "\"ble_conn_fail_reason\":%ld",
        static_cast<unsigned long>(d.total),
        static_cast<unsigned long>(d.timeout),
        static_cast<unsigned long>(d.remote),
        static_cast<unsigned long>(d.local),
        static_cast<unsigned long>(d.fail_est),
        static_cast<unsigned long>(d.other),
        static_cast<long>(d.last_reason),
        static_cast<unsigned long>(d.last_up_ms),
        static_cast<unsigned long>(d.conn_fail),
        static_cast<long>(d.conn_fail_reason));
    if (m > 0) n += m;
  }
#endif
  // WiFi disconnect counters and the last reasons (wifi_sta).
  if (g_wifi_disc_provider && static_cast<size_t>(n) < cap) {
    int m = g_wifi_disc_provider(buf + n, cap - n);
    if (m > 0) n += m;
  }
  // WebSocket bridge: live sessions and handshakes refused on Origin.
  if (g_ws_stats_provider && static_cast<size_t>(n) < cap) {
    int m = g_ws_stats_provider(buf + n, cap - n);
    if (m > 0) n += m;
  }
  // RS485 bridge: client connected, frames/bytes each way, timeouts, refusals.
  if (g_modbus_stats_provider && static_cast<size_t>(n) < cap) {
    int m = g_modbus_stats_provider(buf + n, cap - n);
    if (m > 0) n += m;
  }
  // Env sensors: cycles, error totals, task stack high-water (readings: /sensors).
  if (g_env_stats_provider && static_cast<size_t>(n) < cap) {
    int m = g_env_stats_provider(buf + n, cap - n);
    if (m > 0) n += m;
  }
  // Switch output: level and changes since boot.
  if (g_switch_stats_provider && static_cast<size_t>(n) < cap) {
    int m = g_switch_stats_provider(buf + n, cap - n);
    if (m > 0) n += m;
  }
  // API clients and their transmit path. api_txq: [id, lwIP queue heap at
  // the last look, its high-water] per connected client
  // (NBP_API_CLIENT_TXQ_CAP); api_ring: [id, bytes waiting in the client's
  // TX ring, ring high-water] (NBP_API_CLIENT_TX_RING). Reaps by reason:
  // api_txq_reaps = nothing sent for 20 s, api_ring_reaps = a frame that
  // must not be lost did not fit. api_txq_drops = advert batches dropped
  // (ring half full, or the client's send queue full); api_notify_drops =
  // GATT notifications dropped (ring at its notify limit; the client is
  // kept). api_tx_mss = send MSS
  // of API sockets (0 = lwIP's). api_tx_frames / api_tx_sends = frames per send() (the
  // coalescing); api_enq_us_max = longest send call that did not wait;
  // api_tx_stack_free = the api_tx task's stack high-water (bytes unused).
  if (static_cast<size_t>(n) < cap) {
    const api_server::TxqStats t = api_server::txq_stats();
    int m = std::snprintf(
        buf + n, cap - n,
        ",\"api_clients\":%u,\"api_max_clients\":%u,\"api_clients_max\":%u,"
        "\"ble_slots\":%u,\"ble_slots_max\":%u,\"api_refused\":%lu,"
        "\"api_txq_cap\":%lu,\"api_txq_max\":%lu,\"api_txq_drops\":%lu,"
        "\"api_notify_drops\":%lu,\"api_txq_reaps\":%lu,\"api_txq_busy\":%s,"
        "\"api_ring_size\":%lu,\"api_ring_reaps\":%lu,\"api_tx_frames\":%lu,"
        "\"api_tx_sends\":%lu,\"api_enq_us_max\":%lu,\"api_tx_stack_free\":%lu,"
        "\"api_tx_mss\":%u,\"api_txq\":[",
        t.n_clients, api_server::client_limit(), proxy::MAX_API_CLIENTS,
#if CONFIG_NBP_BLE
        ble_backend::connection::link_limit(), proxy::MAX_CONNECTIONS,
#else
        0u, 0u,
#endif
        static_cast<unsigned long>(t.refused),
        static_cast<unsigned long>(t.cap), static_cast<unsigned long>(t.max_all),
        static_cast<unsigned long>(t.drops),
        static_cast<unsigned long>(t.notify_drops),
        static_cast<unsigned long>(t.reaps),
        t.busy ? "true" : "false", static_cast<unsigned long>(t.ring_size),
        static_cast<unsigned long>(t.ring_reaps),
        static_cast<unsigned long>(t.frames), static_cast<unsigned long>(t.sends),
        static_cast<unsigned long>(t.enq_us_max),
        static_cast<unsigned long>(t.tx_stack_free),
        static_cast<unsigned>(proxy::API_CLIENT_TX_MSS));
    if (m > 0) n += m;
    for (uint8_t i = 0; i < t.n_clients && static_cast<size_t>(n) < cap; ++i) {
      m = std::snprintf(buf + n, cap - n, "%s[%lu,%lu,%lu]", i ? "," : "",
                        static_cast<unsigned long>(t.clients[i].id),
                        static_cast<unsigned long>(t.clients[i].last),
                        static_cast<unsigned long>(t.clients[i].max));
      if (m > 0) n += m;
    }
    if (static_cast<size_t>(n) < cap) {
      m = std::snprintf(buf + n, cap - n, "],\"api_ring\":[");
      if (m > 0) n += m;
    }
    for (uint8_t i = 0; i < t.n_clients && static_cast<size_t>(n) < cap; ++i) {
      m = std::snprintf(buf + n, cap - n, "%s[%lu,%lu,%lu]", i ? "," : "",
                        static_cast<unsigned long>(t.clients[i].id),
                        static_cast<unsigned long>(t.clients[i].ring),
                        static_cast<unsigned long>(t.clients[i].ring_max));
      if (m > 0) n += m;
    }
    if (static_cast<size_t>(n) < cap) {
      m = std::snprintf(buf + n, cap - n, "]");
      if (m > 0) n += m;
    }
  }
  size_t len = n < 0 ? 0 : static_cast<size_t>(n);
  if (len >= cap) len = cap - 1;  // truncated: snprintf stopped at cap - 1
  buf[len++] = '}';
  buf[len] = '\0';
  return len;
}

#if CONFIG_NBP_WEB_CONSOLE
size_t build_log_slice(uint32_t *since_inout, char *buf, size_t cap,
                       uint32_t *out_seq) {
  if (g_log_mutex == nullptr) {
    if (out_seq) *out_seq = 0;
    return 0;
  }
  xSemaphoreTake(g_log_mutex, portMAX_DELAY);
  uint32_t seq = g_log_seq;
  uint32_t since = *since_inout;
  if (since > seq) {
    since = seq;  // client reboot or counter ahead — reset to current.
  } else if (seq - since > LOG_RING_SIZE) {
    since = seq - LOG_RING_SIZE;  // client too far behind; drop older.
  }
  *since_inout = since;

  uint32_t backlog = seq - since;
  if (backlog == 0 || cap == 0) {
    xSemaphoreGive(g_log_mutex);
    if (out_seq) *out_seq = seq;
    return 0;
  }
  size_t start = since % LOG_RING_SIZE;
  size_t contig = std::min(static_cast<size_t>(backlog),
                           LOG_RING_SIZE - start);
  size_t take = std::min(contig, cap);
  std::memcpy(buf, g_log_ring + start, take);
  xSemaphoreGive(g_log_mutex);
  if (out_seq) *out_seq = seq;
  return take;
}
#endif

// ---- Per-endpoint helpers (shared by httpd + BLE transports) ----

size_t build_level_json(char *buf, size_t cap) {
  int n = std::snprintf(buf, cap, "{\"nimble\":%d}",
                        static_cast<int>(g_current_nimble_level));
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_level_set(const char *query) {
  char val[8];
  if (httpd_query_key_value(query, "nimble", val, sizeof(val)) != ESP_OK) {
    return "missing nimble=";
  }
  int parsed = std::atoi(val);
  if (parsed < ESP_LOG_NONE || parsed > ESP_LOG_VERBOSE) {
    return "level out of range";
  }
  auto lvl = static_cast<esp_log_level_t>(parsed);
  if (nvs_write_level(lvl) != ESP_OK) return "nvs write failed";
  apply_level(lvl);
  ESP_LOGI(TAG, "NimBLE log level set to %d (persisted)",
           static_cast<int>(lvl));
  return nullptr;
}

size_t build_txpower_json(char *buf, size_t cap) {
  // wifi==0 in the wire format means "WiFi not active" — either runtime
  // off (via handle_txpower_set) or compile-time absent. Either way the
  // dashboard disables the TX-power dropdown on seeing 0.
  // "wifi" is what the radio runs at now (the boost while one is active),
  // "wifi_cfg" the persisted level it reverts to, "revert_s" the seconds
  // until an active boost reverts (0 = none).
#if CONFIG_NBP_WIFI
  int wifi_cfg = static_cast<int>(g_wifi_tx_dbm);
  int boost = 0;
  int64_t until = 0;
  if (g_txp_mtx != nullptr) xSemaphoreTake(g_txp_mtx, portMAX_DELAY);
  boost = g_boost_dbm;
  until = g_boost_until_us;
  if (g_txp_mtx != nullptr) xSemaphoreGive(g_txp_mtx);
  uint32_t revert_s = boost != 0 ? tx_boost::remaining_s(until, esp_timer_get_time()) : 0;
  int wifi = g_wifi_off ? 0 : (boost != 0 && revert_s > 0 ? boost : wifi_cfg);
  if (wifi != boost) revert_s = 0;
#else
  int wifi = 0, wifi_cfg = 0;
  uint32_t revert_s = 0;
#endif
  // wifi_off_ok: wifi=0 would be accepted (another control path exists).
  // wifi_off_reboot_s: seconds until the reboot that ends a wifi=0 (0 = none).
  bool wifi_off_ok = false;
  uint32_t off_reboot_s = 0;
#if NBP_WIFI_OFF_OK
  wifi_off_ok = !g_wifi_off;
#if CONFIG_NBP_BLE
  wifi_off_ok = wifi_off_ok && !ble_backend::powered_off();
#endif
  if (g_wifi_off) off_reboot_s = tx_boost::remaining_s(g_wifi_off_reboot_us, esp_timer_get_time());
#endif
  // ble_off true ⇒ BLE was fully shut down at runtime (NimBLEDevice::deinit);
  // the dashboard renders the BLE-TX dropdown as "off" and reboot re-enables.
  // "ble" still carries the last configured dBm so the prior value is restored
  // in the UI. (No BLE compiled in ⇒ false; the BLE UI is hidden either way.)
#if CONFIG_NBP_BLE
  bool ble_off = ble_backend::powered_off();
#else
  bool ble_off = false;
#endif
  int n = std::snprintf(buf, cap,
                        "{\"wifi\":%d,\"wifi_cfg\":%d,\"revert_s\":%u,\"ble\":%d,"
                        "\"ble_off\":%s,\"wifi_off_ok\":%s,\"wifi_off_reboot_s\":%u}",
                        wifi, wifi_cfg, static_cast<unsigned>(revert_s),
                        static_cast<int>(g_ble_tx_dbm), ble_off ? "true" : "false",
                        wifi_off_ok ? "true" : "false", static_cast<unsigned>(off_reboot_s));
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_txpower_set(const char *query) {
  char val[8];
  bool changed = false;
  // `for` present but unreadable (too long) must fail, not fall through to
  // a persisted set: only ESP_ERR_NOT_FOUND means "absent".
  char forv[12];
  const esp_err_t for_rc = httpd_query_key_value(query, "for", forv, sizeof(forv));
  const bool has_for = for_rc != ESP_ERR_NOT_FOUND;
  if (has_for && for_rc != ESP_OK) return "for: 1..900 seconds";
  if (httpd_query_key_value(query, "wifi", val, sizeof(val)) == ESP_OK) {
    int dbm = std::atoi(val);
    if (dbm == 0) {
      if (has_for) return "for needs wifi 2..21";
#if !NBP_WIFI_OFF_OK
      // Without the BLE transport, HTTP over WiFi is the only control path:
      // wifi=0 would leave the device dark (2026-12-08).
      return "wifi off refused: no BLE control path in this build";
#else
#if CONFIG_NBP_BLE
      if (ble_backend::powered_off()) return "wifi off refused: ble is off";
#endif
      if (!g_wifi_off) {
        // Arm the way back before the radio goes.
        if (!arm_wifi_off_reboot()) return "wifi off refused: reboot timer failed";
        if (g_txp_mtx != nullptr) xSemaphoreTake(g_txp_mtx, portMAX_DELAY);
        boost_clear_locked();
        if (g_txp_mtx != nullptr) xSemaphoreGive(g_txp_mtx);
        if (apply_wifi_off() != ESP_OK) {
          esp_timer_stop(g_wifi_off_timer);
          return "wifi stop failed";
        }
        g_wifi_off = true;
        ESP_LOGW(TAG, "wifi off (runtime; reboot in %us)",
                 static_cast<unsigned>(tx_boost::remaining_s(g_wifi_off_reboot_us, esp_timer_get_time())));
        changed = true;
      }
#endif
    } else if (has_for) {
      // Temporary boost: RAM-only, reverts on its own (tx_boost.h).
      if (dbm < 2 || dbm > 21) return "wifi 0 or 2..21";
      if (g_wifi_off) return "wifi off; reboot to re-enable";
      uint32_t for_s = 0;
      if (const char *e = tx_boost::parse_for(forv, &for_s)) return e;
      if (g_txp_mtx == nullptr || g_boost_timer == nullptr) return "boost unavailable";
      xSemaphoreTake(g_txp_mtx, portMAX_DELAY);
      if (apply_wifi_tx_dbm(dbm) != ESP_OK) {
        xSemaphoreGive(g_txp_mtx);
        return "wifi tx apply failed";
      }
      esp_timer_stop(g_boost_timer);
      g_boost_dbm = static_cast<int8_t>(dbm);
      g_boost_until_us = esp_timer_get_time() + static_cast<int64_t>(for_s) * 1000000;
      const esp_err_t terr = esp_timer_start_once(g_boost_timer, static_cast<uint64_t>(for_s) * 1000000);
      if (terr != ESP_OK) {
        // No expiry would be armed: undo rather than leave an unbounded boost.
        boost_clear_locked();
        apply_wifi_tx_dbm(g_wifi_tx_dbm);
        xSemaphoreGive(g_txp_mtx);
        return "boost timer failed";
      }
      xSemaphoreGive(g_txp_mtx);
      ESP_LOGI(TAG, "wifi tx boost -> %d dBm for %u s (then %d dBm; not persisted)", dbm,
               static_cast<unsigned>(for_s), static_cast<int>(g_wifi_tx_dbm));
      changed = true;
    } else {
      if (dbm < 2 || dbm > 21) return "wifi 0 or 2..21";
      if (g_wifi_off) return "wifi off; reboot to re-enable";
      // A plain set cancels any boost and is persisted as before.
      if (g_txp_mtx != nullptr) xSemaphoreTake(g_txp_mtx, portMAX_DELAY);
      const bool was_boosted = g_boost_dbm != 0;
      boost_clear_locked();
      const char *err = nullptr;
      if (dbm != g_wifi_tx_dbm) {
        int8_t new_dbm = static_cast<int8_t>(dbm);
        if (apply_wifi_tx_dbm(new_dbm) != ESP_OK) {
          err = "wifi tx apply failed";
        } else {
          g_wifi_tx_dbm = new_dbm;
          nvs_write_i8(NVS_WIFI_TX_KEY, g_wifi_tx_dbm);
          ESP_LOGI(TAG, "wifi tx -> %d dBm (persisted)",
                   static_cast<int>(g_wifi_tx_dbm));
          changed = true;
        }
      } else if (was_boosted) {
        if (apply_wifi_tx_dbm(g_wifi_tx_dbm) != ESP_OK) {
          err = "wifi tx apply failed";
        } else {
          ESP_LOGI(TAG, "wifi tx boost cancelled -> %d dBm", static_cast<int>(g_wifi_tx_dbm));
          changed = true;
        }
      }
      if (g_txp_mtx != nullptr) xSemaphoreGive(g_txp_mtx);
      if (err) return err;
    }
  } else if (has_for) {
    return "for needs wifi 2..21";
  }
#if CONFIG_NBP_BLE
  if (httpd_query_key_value(query, "ble", val, sizeof(val)) == ESP_OK) {
    if (std::strcmp(val, "off") == 0) {
      if (g_wifi_off) return "ble off refused: wifi is off";
      // Full BLE shutdown — deinit the NimBLE stack. Runtime-only and not
      // persisted: a reboot brings BLE back at the stored dBm, so the device
      // can't be locked out of BLE the way it can't be bricked over WiFi-off.
      if (!ble_backend::powered_off()) {
        if (!ble_backend::power_off()) return "ble off failed";
        ESP_LOGI(TAG, "ble off (runtime full deinit; reboot to re-enable)");
        changed = true;
      }
    } else {
      int dbm = std::atoi(val);
      if (dbm < -12 || dbm > 9) return "ble -12..9 or off";
      if (ble_backend::powered_off()) return "ble off; reboot to re-enable";
      if (dbm != g_ble_tx_dbm) {
        if (apply_ble_tx_dbm(dbm) != ESP_OK) return "ble tx apply failed";
        g_ble_tx_dbm = static_cast<int8_t>(dbm);
        nvs_write_i8(NVS_BLE_TX_KEY, g_ble_tx_dbm);
        ESP_LOGI(TAG, "ble tx -> %d dBm (persisted)",
                 static_cast<int>(g_ble_tx_dbm));
        changed = true;
      }
    }
  }
#endif  // CONFIG_NBP_BLE
  if (!changed) return "no params or no change";
  return nullptr;
}

size_t build_cpufreq_json(char *buf, size_t cap) {
  int n = std::snprintf(buf, cap, "{\"mhz\":%d,\"ls\":%s,\"pdcpu\":%s}",
                        g_cpu_freq_mhz, g_light_sleep ? "true" : "false",
                        g_cpu_pd ? "true" : "false");
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

// Subset of RFC 1123 hostname grammar: letter/digit/hyphen/underscore/
// dot, length 1..HOSTNAME_MAX, no leading/trailing '-' or '.'. We're
// strict here because the same value drives mDNS (`<name>.local`), the
// netif hostname, and the BLE GAP name — vendor stacks vary in what
// they tolerate, so reject anything that could surprise them.
bool is_valid_hostname(const char *s, size_t len) {
  if (len == 0 || len > proxy::HOSTNAME_MAX) return false;
  if (s[0] == '-' || s[0] == '.') return false;
  if (s[len - 1] == '-' || s[len - 1] == '.') return false;
  for (size_t i = 0; i < len; ++i) {
    char c = s[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

size_t build_hostname_json(char *buf, size_t cap) {
  // The hostname can in principle contain a backslash via NVS tampering
  // (handle_hostname_set rejects backslashes), but be defensive and
  // escape anyway so the response is always valid JSON.
  int n = std::snprintf(buf, cap, "{\"hostname\":\"%s\",\"default\":\"%s\"}",
                        proxy::hostname(), proxy::DEFAULT_HOSTNAME);
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

size_t build_appinfo_json(char *buf, size_t cap) {
  // Firmware identity straight from the running image's app descriptor —
  // the same project/version/compile-time the boot log prints. Surfacing
  // it in the browser is the "am I on the right board / is this a stale
  // build?" check without a serial console (see CLAUDE.md multi-board note).
  const esp_app_desc_t *d = esp_app_get_description();
  // First 8 bytes of the ELF SHA256, matching the boot-log identifier —
  // enough to tell two builds apart at a glance.
  char sha[17];
  for (int i = 0; i < 8; ++i)
    std::snprintf(sha + i * 2, 3, "%02x", d->app_elf_sha256[i]);
  // "variant" names the release asset this image was built as
  // (nimble_ble_proxy-<variant>-ota.bin), or "custom" for any other build;
  // the dashboard's update check offers only an image of the same variant.
  // Set and validated in the root CMakeLists.txt.
  int n = std::snprintf(
      buf, cap,
      "{\"project\":\"%s\",\"version\":\"%s\",\"date\":\"%s\",\"time\":\"%s\","
      "\"idf\":\"%s\",\"secure\":%lu,\"elf_sha256\":\"%s\","
      "\"target\":\"%s\",\"variant\":\"%s\"}",
      d->project_name, d->version, d->date, d->time, d->idf_ver,
      static_cast<unsigned long>(d->secure_version), sha, CONFIG_IDF_TARGET,
      NBP_VARIANT);
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_hostname_set(const char *query) {
  char val[proxy::HOSTNAME_MAX + 1];
  if (httpd_query_key_value(query, "val", val, sizeof(val)) != ESP_OK) {
    return "missing val=";
  }
  size_t len = std::strlen(val);
  if (!is_valid_hostname(val, len)) {
    return "invalid hostname (1..32 chars: A-Za-z0-9._-)";
  }
  // No-op fast path: don't churn NVS if the user resubmits the current
  // value (the UI does this on focus-out as a "save" gesture).
  if (std::strcmp(val, proxy::g_hostname) == 0) return nullptr;
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return "nvs open failed";
  err = nvs_set_str(h, NVS_HOSTNAME_KEY, val);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  if (err != ESP_OK) return "nvs write failed";
  ESP_LOGI(TAG,
           "hostname set to '%s' (persisted; reboot to apply to mDNS/BLE)",
           val);
  return nullptr;
}

const char *handle_cpufreq_set(const char *query) {
  char val[8];
  int mhz = g_cpu_freq_mhz;
  bool light_sleep = g_light_sleep;
  bool any = false;
  if (httpd_query_key_value(query, "mhz", val, sizeof(val)) == ESP_OK) {
    mhz = std::atoi(val);
    if (!valid_cpu_freq_mhz(mhz)) {
      return MAX_CPU_FREQ_MHZ >= 240   ? "mhz must be 80, 160, or 240"
             : MAX_CPU_FREQ_MHZ >= 160 ? "mhz must be 80 or 160"
                                       : "mhz must be 80";
    }
    any = true;
  }
  if (httpd_query_key_value(query, "ls", val, sizeof(val)) == ESP_OK) {
    light_sleep = (std::atoi(val) != 0);
    any = true;
  }
  if (httpd_query_key_value(query, "pdcpu", val, sizeof(val)) == ESP_OK) {
    g_cpu_pd = (std::atoi(val) != 0);
    any = true;
  }
  if (!any) return "missing mhz=, ls= or pdcpu=";
  if (apply_cpu_freq_mhz(mhz, light_sleep) != ESP_OK) {
    return "cpu freq apply failed";
  }
  g_cpu_freq_mhz = mhz;
  nvs_write_i8(NVS_CPU_FREQ_KEY, static_cast<int8_t>(mhz / 10));
  nvs_write_i8("cpu_ls", light_sleep ? 1 : 0);
  nvs_write_i8("cpu_pd", g_cpu_pd ? 1 : 0);
  ESP_LOGI(TAG, "cpu -> %d MHz ls=%d pdcpu=%d (persisted)", mhz,
           light_sleep ? 1 : 0, g_cpu_pd ? 1 : 0);
  return nullptr;
}

#if CONFIG_NBP_BLE
// Peripheral advertising interval (ms). Stored as uint16 under NVS key
// "adv_itvl". 0 means "use NimBLE host default" (~30..60 ms range for
// connectable undirected adv); any other value clamps to the BLE-spec
// bounds 20..10240 ms in ble_backend::set_adv_interval_ms. The sentinel
// 0xFFFF means "advertising off" — the broadcaster is disabled entirely
// (ble_backend::set_advertising_enabled(false)) rather than slowed down.
// The reported rate field is informational — at the controller layer the
// actual rate depends on the random 0..10 ms delay the spec mandates per
// adv event.
constexpr const char *NVS_ADV_ITVL_KEY = "adv_itvl";

// Sentinel stored in the u16 NVS slot to mean "advertising disabled".
// Out of the valid ms range (0 or 20..10240), so it can't collide.
constexpr uint16_t ADV_ITVL_OFF = 0xFFFF;

size_t build_advitvl_json(char *buf, size_t cap) {
  // -1 = advertising off (broadcaster disabled). Otherwise reconstruct ms
  // from the cached 0.625 ms units in ble_backend: 0 units → 0 ms
  // (= "default"); else round to the nearest ms.
  int ms;
  if (!ble_backend::advertising_enabled()) {
    ms = -1;
  } else {
    uint16_t units = ble_backend::adv_interval_units();
    ms = (units == 0) ? 0 : static_cast<int>(
        (static_cast<uint32_t>(units) * 625u + 500u) / 1000u);
  }
  int n = std::snprintf(buf, cap, "{\"ms\":%d}", ms);
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_advitvl_set(const char *query) {
  char val[8];
  if (httpd_query_key_value(query, "ms", val, sizeof(val)) != ESP_OK) {
    return "missing ms=";
  }
  long parsed = std::strtol(val, nullptr, 10);
  // -1 = off (disable the broadcaster); 0 = NimBLE host default;
  // 20..10240 = explicit interval.
  if (parsed < -1 || parsed > 10240) return "ms must be -1, 0, or 20..10240";
  if (parsed > 0 && parsed < 20) return "ms must be -1, 0, or 20..10240";
  const bool off = (parsed == -1);

  // Persist 0xFFFF for off; otherwise the ms value itself.
  uint16_t stored = off ? ADV_ITVL_OFF : static_cast<uint16_t>(parsed);
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return "nvs open failed";
  err = nvs_set_u16(h, NVS_ADV_ITVL_KEY, stored);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  if (err != ESP_OK) return "nvs write failed";

  if (off) {
    ble_backend::set_advertising_enabled(false);
    ESP_LOGI(TAG, "advertising -> off (persisted, hot-applied)");
  } else {
    uint16_t ms = static_cast<uint16_t>(parsed);
    // Set the interval first so re-enabling starts with the new params.
    ble_backend::set_adv_interval_ms(ms);
    ble_backend::set_advertising_enabled(true);
    ESP_LOGI(TAG, "adv interval -> %u ms, advertising on (persisted)",
             static_cast<unsigned>(ms));
  }
  return nullptr;
}
#endif  // CONFIG_NBP_BLE

// WiFi power-save listen interval. Stored as int8 0..10 (0 = PS_NONE,
// >0 = PS_MAX_MODEM with that many DTIM beacons between wake-ups).
// Reported as {"li":N} so the dashboard dropdown can show the saved
// value. POST writes NVS and flips PS mode live; the listen_interval
// field itself only takes effect on the next association, so the JS
// pulses the reboot button as an apply hint (same UX as /hostname).
size_t build_wifips_json(char *buf, size_t cap) {
  int n = std::snprintf(buf, cap, "{\"li\":%d}", g_wifi_listen_interval);
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_wifips_set(const char *query) {
  char val[8];
  if (httpd_query_key_value(query, "li", val, sizeof(val)) != ESP_OK) {
    return "missing li=";
  }
  int li = std::atoi(val);
  if (li < 0 || li > 10) return "li 0..10";
  if (li == g_wifi_listen_interval) return nullptr;
  if (nvs_write_i8(NVS_WIFI_LI_KEY, static_cast<int8_t>(li)) != ESP_OK) {
    return "nvs write failed";
  }
  g_wifi_listen_interval = li;
#if CONFIG_NBP_WIFI
  // PS-mode flip is safe to apply live; listen_interval inside the
  // wifi_config_t needs a reconnect to take effect on the AP — caller
  // should reboot for the full change.
  esp_wifi_set_ps(li > 0 ? WIFI_PS_MAX_MODEM : WIFI_PS_NONE);
#endif
  ESP_LOGI(TAG, "wifi li -> %d (persisted; listen_interval applies on reboot)",
           li);
  return nullptr;
}

// Runtime slot limits (API clients, BLE proxy links), NVS u8 "api_lim" /
// "ble_lim", clamped to 1..compiled max on load. Both apply at once:
// raising admits the next client/connect; lowering keeps every current
// holder and refuses new ones until use falls under the limit.
constexpr const char *NVS_API_LIMIT_KEY = "api_lim";
constexpr const char *NVS_BLE_LIMIT_KEY = "ble_lim";

static esp_err_t nvs_write_u8(const char *key, uint8_t v) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  err = nvs_set_u8(h, key, v);
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

size_t build_slots_json(char *buf, size_t cap) {
  int n = std::snprintf(
      buf, cap,
      "{\"api\":{\"limit\":%u,\"max\":%u,\"default\":%u,\"used\":%u},",
      api_server::client_limit(), proxy::MAX_API_CLIENTS,
      proxy::DEFAULT_API_CLIENT_LIMIT, api_server::client_count());
#if CONFIG_NBP_BLE
  if (n > 0 && static_cast<size_t>(n) < cap) {
    n += std::snprintf(
        buf + n, cap - n,
        "\"ble\":{\"limit\":%u,\"max\":%u,\"default\":%u,\"used\":%u},",
        ble_backend::connection::link_limit(), proxy::MAX_CONNECTIONS,
        proxy::DEFAULT_LINK_LIMIT, ble_backend::connection::used_slots());
  }
#else
  if (n > 0 && static_cast<size_t>(n) < cap) {
    n += std::snprintf(buf + n, cap - n, "\"ble\":null,");
  }
#endif
  if (n > 0 && static_cast<size_t>(n) < cap) {
    n += std::snprintf(buf + n, cap - n, "\"live\":true}");
  }
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : 0;
}

const char *handle_slots_set(const char *query) {
  char val[8];
  uint8_t api = 0, ble = 0;
  bool have_api = false, have_ble = false;
  if (httpd_query_key_value(query, "api", val, sizeof(val)) == ESP_OK) {
    if (proxy::slot_limit::parse(val, proxy::MAX_API_CLIENTS, &api) != nullptr) {
      return "api out of range (1..max)";
    }
    have_api = true;
  }
  if (httpd_query_key_value(query, "ble", val, sizeof(val)) == ESP_OK) {
#if CONFIG_NBP_BLE
    if (proxy::slot_limit::parse(val, proxy::MAX_CONNECTIONS, &ble) != nullptr) {
      return "ble out of range (1..max)";
    }
    have_ble = true;
#else
    return "no BLE in this build";
#endif
  }
  if (!have_api && !have_ble) return "missing api= or ble=";
  if (have_api) {
    if (nvs_write_u8(NVS_API_LIMIT_KEY, api) != ESP_OK) return "nvs write failed";
    api_server::set_client_limit(api);
  }
#if CONFIG_NBP_BLE
  if (have_ble) {
    if (nvs_write_u8(NVS_BLE_LIMIT_KEY, ble) != ESP_OK) return "nvs write failed";
    ble_backend::connection::set_link_limit(ble);
  }
#endif
  (void)ble;
  return nullptr;
}

void apply_slot_limits_from_nvs() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
  uint8_t v = 0;
  if (nvs_get_u8(h, NVS_API_LIMIT_KEY, &v) == ESP_OK) {
    v = api_server::set_client_limit(v);
    ESP_LOGI(TAG, "API client limit %u of %u (NVS)", v, proxy::MAX_API_CLIENTS);
  }
#if CONFIG_NBP_BLE
  if (nvs_get_u8(h, NVS_BLE_LIMIT_KEY, &v) == ESP_OK) {
    v = ble_backend::connection::set_link_limit(v);
    ESP_LOGI(TAG, "BLE link limit %u of %u (NVS)", v, proxy::MAX_CONNECTIONS);
  }
#endif
  nvs_close(h);
}

static esp_err_t slots_get(httpd_req_t *req) {
  char buf[192];
  size_t n = build_slots_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

static esp_err_t slots_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char query[32];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
  }
  const char *err = handle_slots_set(query);
  if (err) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
  char buf[192];
  size_t n = build_slots_json(buf, sizeof(buf));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

#ifdef CONFIG_NBP_SMP
// Persist + apply the static SMP passkey used when the proxy is the
// initiator and the peer (BMS, cloned upstream, …) requests pairing.
// Single source of truth — callers from /clone, future endpoints, or
// boot-time NVS replay all funnel through here.
const char *set_passkey(uint32_t pin) {
  if (pin > 999999) return "passkey must be 0..999999";
  if (nvs_write_passkey(pin) != ESP_OK) return "nvs write failed";
  ble_backend::connection::set_passkey(pin);
  ESP_LOGI(TAG, "BLE passkey set to %06lu (persisted)",
           static_cast<unsigned long>(pin));
  return nullptr;
}

size_t build_bond_json(char *buf, size_t cap) {
  namespace conn = ble_backend::connection;
  uint64_t autol[conn::AUTO_BOND_MAX];
  uint8_t an = conn::get_auto_bond_list(autol, conn::AUTO_BOND_MAX);
  uint64_t bonds[CONFIG_BT_NIMBLE_MAX_BONDS];
  uint8_t bn = conn::bonded_addresses(bonds, CONFIG_BT_NIMBLE_MAX_BONDS);

  // After POST /txpower?ble=off the host is deinited, so the bond store
  // can't be read and `bonded` comes back empty. Say why rather than
  // letting the panel imply the keys are gone.
  bool ble_off = ble_backend::powered_off();

  // %lu, not %06lu: a zero-padded number ("000042") is not valid JSON.
  // The dashboard pads for display instead.
  int n = std::snprintf(buf, cap,
                        "{\"passkey\":%lu,\"max\":%u,\"ble_off\":%s,\"auto\":[",
                        static_cast<unsigned long>(conn::get_passkey()),
                        static_cast<unsigned>(conn::AUTO_BOND_MAX),
                        ble_off ? "true" : "false");
  if (n < 0) return 0;
  size_t len = static_cast<size_t>(n);
  if (len >= cap) return cap - 1;
  for (uint8_t i = 0; i < an; ++i) {
    len = append_mac(buf, cap, len, autol[i], i == 0);
  }
  n = std::snprintf(buf + len, cap - len, "],\"bonded\":[");
  if (n < 0) return len;
  len += static_cast<size_t>(n);
  if (len >= cap) return cap - 1;
  for (uint8_t i = 0; i < bn; ++i) {
    len = append_mac(buf, cap, len, bonds[i], i == 0);
  }
  n = std::snprintf(buf + len, cap - len, "]}");
  if (n < 0) return len;
  len += static_cast<size_t>(n);
  return len < cap ? len : cap - 1;
}

const char *handle_bond_set(const char *query) {
  namespace conn = ble_backend::connection;
  if (query == nullptr) return "missing query";

  // Two passes on purpose. Every parameter is parsed and validated first,
  // and nothing is applied until all of them are known good — otherwise a
  // request that ends in a 400 could still have changed the stored passkey
  // used by every outbound pairing, or half-applied a list edit.
  char buf[32];
  bool touched = false;

  bool set_pin = false;
  uint32_t pin = 0;
  bool unbond_all = false;
  bool unbond_one = false;
  uint64_t unbond_mac = 0;
  bool do_add = false;
  uint64_t add_mac = 0;
  bool do_remove = false;
  uint64_t remove_mac = 0;

  if (httpd_query_key_value(query, "passkey", buf, sizeof(buf)) == ESP_OK) {
    char *end = nullptr;
    long v = std::strtol(buf, &end, 10);
    // strtol alone would turn "abc" into a silent 0 — reject anything that
    // isn't a complete decimal number.
    if (end == buf || *end != '\0' || v < 0 || v > 999999) {
      return "passkey must be 0..999999";
    }
    pin = static_cast<uint32_t>(v);
    set_pin = true;
    touched = true;
  }

  if (httpd_query_key_value(query, "unbond", buf, sizeof(buf)) == ESP_OK) {
    if (ble_backend::powered_off()) return "ble off; reboot to re-enable";
    if (std::strcmp(buf, "all") == 0) {
      unbond_all = true;
    } else {
      if (!parse_mac(buf, &unbond_mac)) {
        return "unbond must be AA:BB:CC:DD:EE:FF";
      }
      if (!conn::has_bond(unbond_mac)) {
        return "no bond stored for that address";
      }
      unbond_one = true;
    }
    touched = true;
  }

  if (httpd_query_key_value(query, "add", buf, sizeof(buf)) == ESP_OK) {
    if (!parse_mac(buf, &add_mac)) return "add must be AA:BB:CC:DD:EE:FF";
    do_add = true;
    touched = true;
  }

  if (httpd_query_key_value(query, "remove", buf, sizeof(buf)) == ESP_OK) {
    if (!parse_mac(buf, &remove_mac)) {
      return "remove must be AA:BB:CC:DD:EE:FF";
    }
    do_remove = true;
    touched = true;
  }

  if (!touched) return "nothing to do";

  // Compute the new auto-bond list without publishing it, so a "full"
  // rejection also happens before anything is applied.
  uint64_t list[conn::AUTO_BOND_MAX];
  uint8_t n = conn::get_auto_bond_list(list, conn::AUTO_BOND_MAX);
  bool list_changed = false;

  if (do_add) {
    bool present = false;
    for (uint8_t i = 0; i < n; ++i) {
      if (list[i] == add_mac) present = true;
    }
    if (!present) {
      if (n >= conn::AUTO_BOND_MAX) return "auto-bond list is full";
      list[n++] = add_mac;
      list_changed = true;
    }
  }

  if (do_remove) {
    uint8_t out = 0;
    for (uint8_t i = 0; i < n; ++i) {
      if (list[i] != remove_mac) list[out++] = list[i];
    }
    if (out != n) {
      n = out;
      list_changed = true;
    }
  }

  // ---- everything validated; apply ----
  if (set_pin) {
    const char *err = set_passkey(pin);
    if (err != nullptr) return err;
  }

  // `unbond=all` is the escape hatch when a peer has been factory-reset and
  // starts rejecting our encrypted reconnects with stale keys.
  if (unbond_all) {
    uint64_t bonds[CONFIG_BT_NIMBLE_MAX_BONDS];
    uint8_t bn = conn::bonded_addresses(bonds, CONFIG_BT_NIMBLE_MAX_BONDS);
    for (uint8_t i = 0; i < bn; ++i) conn::unpair(bonds[i]);
  } else if (unbond_one) {
    conn::unpair(unbond_mac);
  }

  if (list_changed) {
    if (nvs_write_auto_bond(list, n) != ESP_OK) return "nvs write failed";
    conn::set_auto_bond_list(list, n);
    ESP_LOGI(TAG, "auto-bond list now holds %u address(es)",
             static_cast<unsigned>(n));
  }

  return nullptr;
}

void apply_auto_bond_from_nvs() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
  uint64_t list[ble_backend::connection::AUTO_BOND_MAX];
  size_t len = sizeof(list);
  esp_err_t err = nvs_get_blob(h, NVS_AUTOBOND_KEY, list, &len);
  nvs_close(h);
  if (err != ESP_OK) return;
  uint8_t n = static_cast<uint8_t>(len / sizeof(uint64_t));
  ble_backend::connection::set_auto_bond_list(list, n);
  ESP_LOGI(TAG, "auto-bond list from NVS: %u address(es)",
           static_cast<unsigned>(n));
}
#endif  // CONFIG_NBP_SMP

#if CONFIG_NBP_DEVICES_PANEL
size_t build_devices_json(char *buf, size_t cap) {
  static ble_backend::scanner::DeviceRow snap[64];
  size_t n = ble_backend::scanner::snapshot_devices(snap, 64);
  uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
#if CONFIG_NBP_BTHOME
  // Joined per-row below; snapshotting once outside the loop avoids
  // re-locking the BTHome cache for every device row.
  static ble_backend::bthome::Reading bsnap[32];
  size_t bn = ble_backend::bthome::snapshot(bsnap, 32);
#endif

  char *p = buf;
  char *const end = buf + cap;
  auto rem = [&]() -> size_t { return end > p ? size_t(end - p) : 0; };
  // snprintf writes a NUL terminator at position size-1 when the input
  // is longer than `size`. Advancing p by rem() in that case would
  // land us on the NUL — and we'd return it to the caller. Cap the
  // advance at rem()-1 on truncation so the NUL never gets counted.
  auto bump = [&](int w) {
    if (w <= 0) return;
    size_t r = rem();
    if (r == 0) return;
    p += static_cast<size_t>(w) < r ? static_cast<size_t>(w) : r - 1;
  };

  bump(std::snprintf(p, rem(), "{\"devices\":["));
  for (size_t i = 0; i < n; ++i) {
    const auto &r = snap[i];
    uint8_t b[6];
    for (int k = 0; k < 6; ++k) b[k] = (r.addr >> ((5 - k) * 8)) & 0xff;
    bump(std::snprintf(
        p, rem(),
        "%s{\"addr\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
        "\"type\":%u,\"rssi\":%d,\"count\":%lu,\"age\":%lu,\"name\":\"",
        i ? "," : "", b[0], b[1], b[2], b[3], b[4], b[5],
        static_cast<unsigned>(r.addr_type), static_cast<int>(r.rssi),
        static_cast<unsigned long>(r.adv_count),
        static_cast<unsigned long>(now_ms - r.last_ms)));
    for (const char *q = r.name; *q && rem() > 8; ++q) {
      char c = *q;
      if (c == '"' || c == '\\') {
        *p++ = '\\'; *p++ = c;
      } else if (static_cast<unsigned char>(c) < 0x20) {
        bump(std::snprintf(p, rem(), "\\u%04x",
                           static_cast<unsigned>(static_cast<unsigned char>(c))));
      } else {
        *p++ = c;
      }
    }
    if (rem() >= 1) *p++ = '"';
#if CONFIG_NBP_DEV_DETAILS
    if (r.appearance != 0) {
      bump(std::snprintf(p, rem(), ",\"app\":%u",
                         static_cast<unsigned>(r.appearance)));
    }
    if (r.connectable) bump(std::snprintf(p, rem(), ",\"conn\":1"));
    if (r.tag) bump(std::snprintf(p, rem(), ",\"tag\":\"%s\"", r.tag));
#endif
#if CONFIG_NBP_BTHOME
    const ble_backend::bthome::Reading *br = nullptr;
    for (size_t j = 0; j < bn; ++j) {
      if (bsnap[j].addr == r.addr) { br = &bsnap[j]; break; }
    }
    if (br) {
      bump(std::snprintf(p, rem(), ",\"bthome\":{"));
      bool first = true;
      auto kv = [&](const char *k, unsigned long v) {
        bump(std::snprintf(p, rem(), "%s\"%s\":%lu", first ? "" : ",", k, v));
        first = false;
      };
      auto kv_i = [&](const char *k, long v) {
        bump(std::snprintf(p, rem(), "%s\"%s\":%ld", first ? "" : ",", k, v));
        first = false;
      };
      if (br->encrypted) kv("enc", 1);
      if (br->have_temperature) kv_i("t", static_cast<long>(br->temperature_c100));
      if (br->have_humidity)    kv("h",   br->humidity_pct100);
      if (br->have_battery)     kv("b",   br->battery_pct);
      if (br->have_voltage)     kv("v",   br->voltage_mv);
      if (br->have_illuminance) kv("l",   static_cast<unsigned long>(br->illuminance_lx100));
      if (br->have_motion)      kv("m",   br->motion);
      if (br->have_button)      kv("btn", br->button_event);
      if (br->have_power)       kv("w",   static_cast<unsigned long>(br->power_w100));
      if (br->have_co2)         kv("co2", br->co2_ppm);
      if (br->have_packet_id)   kv("p",   br->packet_id);
      if (rem() >= 1) *p++ = '}';
    }
#endif
    if (rem() >= 1) *p++ = '}';
  }
  if (rem() >= 2) { *p++ = ']'; *p++ = '}'; }
  return static_cast<size_t>(p - buf);
}
#endif

bool handle_trace_set(const char *query) {
  char val[8];
  bool on = true;
  if (httpd_query_key_value(query, "on", val, sizeof(val)) == ESP_OK) {
    on = (std::atoi(val) != 0);
  }
  if (on) {
    for (const char *tag : NIMBLE_SCAN_TAGS) esp_log_level_set(tag, ESP_LOG_ERROR);
    for (const char *tag : NIMBLE_NOISY_TAGS) esp_log_level_set(tag, ESP_LOG_DEBUG);
    for (const char *tag : NIMBLE_CORE_TAGS) esp_log_level_set(tag, ESP_LOG_DEBUG);
#if CONFIG_NBP_BLE
    ble_backend::scanner::pause();
#endif
#if CONFIG_NBP_WEB_CONSOLE
    log_ring_reset();
#endif
    ESP_LOGI(TAG, "trace ON: scan paused, core=DEBUG, scan-tags=ERROR");
  } else {
    apply_level(g_current_nimble_level);
#if CONFIG_NBP_BLE
    ble_backend::scanner::resume();
#endif
    ESP_LOGI(TAG, "trace OFF: scan resumed, levels restored to %d",
             static_cast<int>(g_current_nimble_level));
  }
  return on;
}

#if CONFIG_NBP_BLE
size_t build_scan_json(char *buf, size_t cap) {
  uint16_t window = 0, interval = 0;
  ble_backend::scanner::get_duty(&window, &interval);
  int n = std::snprintf(
      buf, cap, "{\"window\":%u,\"interval\":%u,\"active\":%s}",
      static_cast<unsigned>(window), static_cast<unsigned>(interval),
      ble_backend::scanner::get_active() ? "true" : "false");
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

const char *handle_scan_set(const char *query) {
  char val[8];
  uint16_t cur_win = 0, cur_int = 0;
  ble_backend::scanner::get_duty(&cur_win, &cur_int);
  long window = cur_win, interval = cur_int;
  bool duty_changed = false;
  bool active_changed = false;
  bool active = ble_backend::scanner::get_active();
  if (httpd_query_key_value(query, "window", val, sizeof(val)) == ESP_OK) {
    window = std::strtol(val, nullptr, 10);
    duty_changed = true;
  }
  if (httpd_query_key_value(query, "interval", val, sizeof(val)) == ESP_OK) {
    interval = std::strtol(val, nullptr, 10);
    duty_changed = true;
  }
  if (httpd_query_key_value(query, "active", val, sizeof(val)) == ESP_OK) {
    active = (std::atoi(val) != 0);
    active_changed = true;
  }
  if (!duty_changed && !active_changed) {
    return "missing window= / interval= / active=";
  }
  if (duty_changed) {
    if (window < 20 || window > 10000) return "window 20..10000 ms";
    if (interval < 20 || interval > 10000) return "interval 20..10000 ms";
    if (window > interval) return "window must be <= interval";
  }

  // NVS persist BEFORE applying so a bad apply doesn't leave stale
  // state behind.
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    if (duty_changed) {
      nvs_set_u16(h, "scan_win", static_cast<uint16_t>(window));
      nvs_set_u16(h, "scan_int", static_cast<uint16_t>(interval));
    }
    if (active_changed) {
      nvs_set_i8(h, "scan_act", active ? 1 : 0);
    }
    nvs_commit(h);
    nvs_close(h);
  }
  if (duty_changed) {
    ble_backend::scanner::set_duty(static_cast<uint16_t>(window),
                                   static_cast<uint16_t>(interval));
  }
  if (active_changed) {
    ble_backend::scanner::set_active(active);
  }
  return nullptr;
}

void apply_scan_from_nvs() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
  uint16_t window = 0, interval = 0;
  bool have_w = (nvs_get_u16(h, "scan_win", &window) == ESP_OK);
  bool have_i = (nvs_get_u16(h, "scan_int", &interval) == ESP_OK);
  int8_t active_v = -1;
  bool have_a = (nvs_get_i8(h, "scan_act", &active_v) == ESP_OK);
  nvs_close(h);
  if (have_w && have_i && window >= 20 && window <= interval &&
      interval <= 10000) {
    ble_backend::scanner::set_duty(window, interval);
    ESP_LOGI(TAG, "scan duty from NVS: window=%u interval=%u", window,
             interval);
  }
  if (have_a) {
    ble_backend::scanner::set_active(active_v != 0);
  }
}
#endif  // CONFIG_NBP_BLE

void schedule_reboot() {
  // One-shot esp_timer so the caller can finish sending its response
  // (HTTP TCP FIN / BLE notify drain) before the radio goes down.
  static esp_timer_handle_t timer = nullptr;
  if (timer == nullptr) {
    esp_timer_create_args_t args = {
        .callback = [](void *) { esp_restart(); },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "reboot",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&args, &timer);
  }
  ESP_LOGI(TAG, "reboot scheduled in 500 ms");
  esp_timer_start_once(timer, 500000);
}

#if CONFIG_NBP_BLE
void apply_adv_interval_from_nvs() {
  uint16_t stored = 0;
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    if (nvs_get_u16(h, NVS_ADV_ITVL_KEY, &stored) != ESP_OK) stored = 0;
    nvs_close(h);
  }
  if (stored == ADV_ITVL_OFF) {
    // Disable the broadcaster; leave the interval at host default for
    // whenever the user re-enables via POST /advitvl?ms=0.
    ble_backend::set_adv_interval_ms(0);
    ble_backend::set_advertising_enabled(false);
    ESP_LOGI(TAG, "advertising: disabled (persisted off)");
    return;
  }
  ble_backend::set_adv_interval_ms(stored);
  if (stored == 0) {
    ESP_LOGI(TAG, "adv interval: host default (~30..60 ms)");
  } else {
    ESP_LOGI(TAG, "adv interval from NVS: %u ms",
             static_cast<unsigned>(stored));
  }
}
#endif  // CONFIG_NBP_BLE

void apply_hostname_from_nvs() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
  char buf[proxy::HOSTNAME_MAX + 1];
  size_t sz = sizeof(buf);
  esp_err_t err = nvs_get_str(h, NVS_HOSTNAME_KEY, buf, &sz);
  nvs_close(h);
  if (err != ESP_OK) return;  // keep static default
  // nvs_get_str writes including NUL; sz includes it.
  size_t len = (sz == 0) ? 0 : sz - 1;
  if (!is_valid_hostname(buf, len)) {
    ESP_LOGW(TAG, "stored hostname '%s' fails validation; using default '%s'",
             buf, proxy::DEFAULT_HOSTNAME);
    return;
  }
  std::memcpy(proxy::g_hostname, buf, len + 1);
  ESP_LOGI(TAG, "hostname from NVS: '%s'", proxy::g_hostname);
}

void apply_log_overrides_from_nvs() {
  esp_log_level_t lvl;
  if (nvs_read_level(&lvl) == ESP_OK) {
    apply_level(lvl);
    ESP_LOGI(TAG, "NimBLE log level from NVS: %d", static_cast<int>(lvl));
  } else {
    apply_level(DEFAULT_NIMBLE_LEVEL);
    ESP_LOGI(TAG, "NimBLE log level default: %d",
             static_cast<int>(DEFAULT_NIMBLE_LEVEL));
  }
#ifdef CONFIG_NBP_SMP
  uint32_t pin = DEFAULT_PASSKEY;
  if (nvs_read_passkey(&pin) == ESP_OK) {
    ESP_LOGI(TAG, "BLE passkey from NVS: %06lu",
             static_cast<unsigned long>(pin));
  } else {
    ESP_LOGI(TAG, "BLE passkey default: %06lu",
             static_cast<unsigned long>(pin));
  }
  ble_backend::connection::set_passkey(pin);
#endif
}

void apply_tx_power_from_nvs() {
  if (g_txp_mtx == nullptr) g_txp_mtx = xSemaphoreCreateMutex();
  if (g_boost_timer == nullptr) {
    const esp_timer_create_args_t a = {.callback = &boost_revert_cb, .arg = nullptr,
                                       .dispatch_method = ESP_TIMER_TASK,
                                       .name = "txboost", .skip_unhandled_events = false};
    if (esp_timer_create(&a, &g_boost_timer) != ESP_OK) {
      g_boost_timer = nullptr;
      ESP_LOGW(TAG, "txboost timer not created; /txpower for= disabled");
    }
  }
  int8_t v;
  if (nvs_read_i8(NVS_WIFI_TX_KEY, &v) == ESP_OK) g_wifi_tx_dbm = v;
  if (nvs_read_i8(NVS_BLE_TX_KEY, &v) == ESP_OK) g_ble_tx_dbm = v;
  apply_wifi_tx_dbm(g_wifi_tx_dbm);
#if CONFIG_NBP_BLE
  apply_ble_tx_dbm(g_ble_tx_dbm);
#endif
  ESP_LOGI(TAG, "TX power applied: wifi=%d dBm, ble=%d dBm",
           static_cast<int>(g_wifi_tx_dbm),
           static_cast<int>(g_ble_tx_dbm));
}

void apply_cpu_freq_from_nvs() {
  int8_t stored = 0;
  // Stored as MHz/10 so it fits in int8 (24 -> 240 MHz, 16 -> 160 MHz, etc.).
  if (nvs_read_i8(NVS_CPU_FREQ_KEY, &stored) == ESP_OK) {
    int mhz = static_cast<int>(stored) * 10;
    if (valid_cpu_freq_mhz(mhz)) g_cpu_freq_mhz = mhz;
  }
  int8_t ls = 0;
  if (nvs_read_i8("cpu_ls", &ls) == ESP_OK) g_light_sleep = (ls != 0);
  int8_t pd = 0;
  if (nvs_read_i8("cpu_pd", &pd) == ESP_OK) g_cpu_pd = (pd != 0);
  esp_err_t err = apply_cpu_freq_mhz(g_cpu_freq_mhz, g_light_sleep);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "esp_pm_configure(%d MHz ls=%d) failed: %s",
             g_cpu_freq_mhz, g_light_sleep ? 1 : 0, esp_err_to_name(err));
    return;
  }
  ESP_LOGI(TAG, "CPU applied: %d MHz, light sleep=%d, pdcpu=%d",
           g_cpu_freq_mhz, g_light_sleep ? 1 : 0, g_cpu_pd ? 1 : 0);
}

void apply_wifi_ps_from_nvs() {
  int8_t v;
  if (nvs_read_i8(NVS_WIFI_LI_KEY, &v) == ESP_OK && v >= 0 && v <= 10) {
    g_wifi_listen_interval = v;
  }
  ESP_LOGI(TAG, "wifi listen_interval (NVS): %d", g_wifi_listen_interval);
}

#if CONFIG_NBP_WEB_CONSOLE
namespace {
const char *reset_reason_name(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software (esp_restart)";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default: return "unknown";
  }
}

// Copy the most recent PREV_TAIL_BYTES of the previous boot's ring into a
// malloc'd, NUL-terminated buffer (caller frees), then reset the ring for
// this boot. Returns nullptr if there is nothing trustworthy to replay.
// Must run before the vprintf hook is installed (nothing appends yet).
char *take_previous_boot_tail(esp_reset_reason_t reason) {
  // Any reset but power-on may have kept DRAM (incl. UNKNOWN, CPU_LOCKUP
  // on RISC-V, PWR_GLITCH, USB, EXT). The magic word, not this list, is
  // what rejects garbage, so be inclusive.
  const bool retained = reason != ESP_RST_POWERON;
  char *tail = nullptr;
  if (retained && g_log_magic == LOG_MAGIC && g_log_seq != 0) {
    const size_t avail = std::min<size_t>(g_log_seq, LOG_RING_SIZE);
    const size_t take = std::min(avail, PREV_TAIL_BYTES);
    tail = static_cast<char *>(std::malloc(take + 1));
    if (tail != nullptr) {
      const uint32_t from = g_log_seq - static_cast<uint32_t>(take);
      for (size_t i = 0; i < take; ++i) {
        tail[i] = g_log_ring[(from + i) % LOG_RING_SIZE];
      }
      tail[take] = '\0';
    }
  }
  g_log_seq = 0;
  g_log_magic = LOG_MAGIC;
  return tail;
}

// Re-log the previous boot's tail line by line, ANSI colour codes stripped,
// so it lands in serial AND this boot's /log ring. The first (probably
// partial) line is skipped. Panic/WDT backtraces are printed with
// esp_rom_printf, not through the vprintf hook, so they are NOT in the
// ring: this shows the app log leading up to the reset.
void replay_previous_boot(char *tail, esp_reset_reason_t reason) {
  ESP_LOGW(TAG, "---- last %u bytes of the previous boot (reset: %s) ----",
           static_cast<unsigned>(std::strlen(tail)), reset_reason_name(reason));
  char *line = std::strchr(tail, '\n');
  line = (line != nullptr) ? line + 1 : tail;
  while (line != nullptr && *line != '\0') {
    char *nl = std::strchr(line, '\n');
    if (nl != nullptr) *nl = '\0';
    // Strip ESC[...m sequences in place.
    char *w = line;
    for (const char *r = line; *r != '\0'; ++r) {
      if (*r == '\x1b' && r[1] == '[') {
        r += 2;
        while (*r != '\0' && *r != 'm') ++r;
        if (*r == '\0') break;
        continue;
      }
      if (*r != '\r') *w++ = *r;
    }
    *w = '\0';
    // Skip lines that were themselves a replay (and its markers), so a
    // second reset does not nest the boot before last into this one.
    const bool replayed = std::strstr(line, ") prevboot: ") != nullptr ||
                          std::strstr(line, "of the previous boot (reset:") != nullptr ||
                          std::strstr(line, "---- end of previous boot ----") != nullptr;
    if (*line != '\0' && !replayed) ESP_LOGW("prevboot", "%s", line);
    line = (nl != nullptr) ? nl + 1 : nullptr;
  }
  ESP_LOGW(TAG, "---- end of previous boot ----");
}
}  // namespace

void install_log_hook() {
  if (g_log_mutex != nullptr) return;  // already installed
  const esp_reset_reason_t reason = esp_reset_reason();
  char *prev_tail = take_previous_boot_tail(reason);
  g_log_mutex = xSemaphoreCreateMutex();
  g_old_vprintf = esp_log_set_vprintf(&log_vprintf);
  if (g_old_vprintf == nullptr) g_old_vprintf = &std::vprintf;
  ESP_LOGI(TAG, "log hook installed, %u-byte ring",
           static_cast<unsigned>(LOG_RING_SIZE));
  ESP_LOGI(TAG, "reset reason: %s (%d)", reset_reason_name(reason),
           static_cast<int>(reason));
  if (prev_tail != nullptr) {
    replay_previous_boot(prev_tail, reason);
    std::free(prev_tail);
  }
}
#endif

#if CONFIG_NBP_WIFI
void register_endpoints(httpd_handle_t srv) {
  if (srv == nullptr) {
    ESP_LOGW(TAG, "no httpd handle, stats UI disabled");
    return;
  }
  httpd_uri_t root = {.uri = "/",
                      .method = HTTP_GET,
                      .handler = &root_get,
                      .user_ctx = nullptr};
  httpd_uri_t favicon = {.uri = "/favicon.svg",
                         .method = HTTP_GET,
                         .handler = &favicon_get,
                         .user_ctx = nullptr};
  httpd_uri_t stats = {.uri = "/stats.json",
                       .method = HTTP_GET,
                       .handler = &stats_get,
                       .user_ctx = nullptr};
#if CONFIG_NBP_WEB_CONSOLE
  httpd_uri_t log = {.uri = "/log",
                     .method = HTTP_GET,
                     .handler = &log_get,
                     .user_ctx = nullptr};
#endif
  httpd_uri_t level_g = {.uri = "/level",
                         .method = HTTP_GET,
                         .handler = &level_get,
                         .user_ctx = nullptr};
  httpd_uri_t level_p = {.uri = "/level",
                         .method = HTTP_POST,
                         .handler = &level_post,
                         .user_ctx = nullptr};
  httpd_uri_t reboot = {.uri = "/reboot",
                        .method = HTTP_POST,
                        .handler = &reboot_post,
                        .user_ctx = nullptr};
  httpd_uri_t trace = {.uri = "/trace",
                       .method = HTTP_POST,
                       .handler = &trace_post,
                       .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &root);
  httpd_register_uri_handler(srv, &favicon);
  httpd_register_uri_handler(srv, &stats);
#if CONFIG_NBP_WEB_CONSOLE
  httpd_register_uri_handler(srv, &log);
#endif
  httpd_register_uri_handler(srv, &level_g);
  httpd_register_uri_handler(srv, &level_p);
  httpd_register_uri_handler(srv, &reboot);
  httpd_register_uri_handler(srv, &trace);
  httpd_uri_t txpower_g = {.uri = "/txpower",
                           .method = HTTP_GET,
                           .handler = &txpower_get,
                           .user_ctx = nullptr};
  httpd_uri_t txpower_p = {.uri = "/txpower",
                           .method = HTTP_POST,
                           .handler = &txpower_post,
                           .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &txpower_g);
  httpd_register_uri_handler(srv, &txpower_p);
  httpd_uri_t cpufreq_g = {.uri = "/cpufreq",
                           .method = HTTP_GET,
                           .handler = &cpufreq_get,
                           .user_ctx = nullptr};
  httpd_uri_t cpufreq_p = {.uri = "/cpufreq",
                           .method = HTTP_POST,
                           .handler = &cpufreq_post,
                           .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &cpufreq_g);
  httpd_register_uri_handler(srv, &cpufreq_p);
#if CONFIG_NBP_BLE
  httpd_uri_t advitvl_g = {.uri = "/advitvl",
                           .method = HTTP_GET,
                           .handler = &advitvl_get,
                           .user_ctx = nullptr};
  httpd_uri_t advitvl_p = {.uri = "/advitvl",
                           .method = HTTP_POST,
                           .handler = &advitvl_post,
                           .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &advitvl_g);
  httpd_register_uri_handler(srv, &advitvl_p);
#endif  // CONFIG_NBP_BLE
  httpd_uri_t wifips_g = {.uri = "/wifips",
                          .method = HTTP_GET,
                          .handler = &wifips_get,
                          .user_ctx = nullptr};
  httpd_uri_t wifips_p = {.uri = "/wifips",
                          .method = HTTP_POST,
                          .handler = &wifips_post,
                          .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &wifips_g);
  httpd_register_uri_handler(srv, &wifips_p);
  httpd_uri_t slots_g = {.uri = "/slots",
                         .method = HTTP_GET,
                         .handler = &slots_get,
                         .user_ctx = nullptr};
  httpd_uri_t slots_p = {.uri = "/slots",
                         .method = HTTP_POST,
                         .handler = &slots_post,
                         .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &slots_g);
  httpd_register_uri_handler(srv, &slots_p);
  httpd_uri_t hostname_g = {.uri = "/hostname",
                            .method = HTTP_GET,
                            .handler = &hostname_get,
                            .user_ctx = nullptr};
  httpd_uri_t hostname_p = {.uri = "/hostname",
                            .method = HTTP_POST,
                            .handler = &hostname_post,
                            .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &hostname_g);
  httpd_register_uri_handler(srv, &hostname_p);
#if defined(CONFIG_NBP_SMP) && !defined(CONFIG_NBP_CLONE)
  httpd_uri_t passkey_p = {.uri = "/passkey",
                           .method = HTTP_POST,
                           .handler = &passkey_post,
                           .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &passkey_p);
#endif
  httpd_uri_t appinfo_g = {.uri = "/appinfo",
                           .method = HTTP_GET,
                           .handler = &appinfo_get,
                           .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &appinfo_g);
#if CONFIG_NBP_LIVENESS_WDT
  httpd_uri_t liveness_g = {.uri = "/liveness",
                            .method = HTTP_GET,
                            .handler = &liveness_get,
                            .user_ctx = nullptr};
  httpd_uri_t liveness_p = {.uri = "/liveness",
                            .method = HTTP_POST,
                            .handler = &liveness_post,
                            .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &liveness_g);
  httpd_register_uri_handler(srv, &liveness_p);
  httpd_uri_t wifihist_g = {.uri = "/wifihist",
                            .method = HTTP_GET,
                            .handler = &wifihist_get,
                            .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &wifihist_g);
#endif
#if CONFIG_NBP_BLE
  httpd_uri_t scan_g = {.uri = "/scan",
                        .method = HTTP_GET,
                        .handler = &scan_get,
                        .user_ctx = nullptr};
  httpd_uri_t scan_p = {.uri = "/scan",
                        .method = HTTP_POST,
                        .handler = &scan_post,
                        .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &scan_g);
  httpd_register_uri_handler(srv, &scan_p);
  httpd_uri_t links_g = {.uri = "/links",
                         .method = HTTP_GET,
                         .handler = &links_get,
                         .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &links_g);
#endif  // CONFIG_NBP_BLE
#if CONFIG_NBP_DEVICES_PANEL
  httpd_uri_t devices = {.uri = "/devices",
                         .method = HTTP_GET,
                         .handler = &devices_get,
                         .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &devices);
#endif
#ifdef CONFIG_NBP_SMP
  httpd_uri_t bond_g = {.uri = "/bond",
                        .method = HTTP_GET,
                        .handler = &bond_get,
                        .user_ctx = nullptr};
  httpd_uri_t bond_p = {.uri = "/bond",
                        .method = HTTP_POST,
                        .handler = &bond_post,
                        .user_ctx = nullptr};
  httpd_register_uri_handler(srv, &bond_g);
  httpd_register_uri_handler(srv, &bond_p);
#endif
  ESP_LOGI(TAG, "stats UI at /");
}
#endif  // CONFIG_NBP_WIFI

}  // namespace api_server::stats
