#include "dash_auth.h"

#ifdef CONFIG_NBP_BLE_HTTPD

#include "NimBLEDevice.h"
#include "ble_backend.h"
#include "dash_auth_policy.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "nvs.h"
#include "scanner.h"

#if CONFIG_NBP_WIFI
#include "esp_http_server.h"
#include "http_confirm.h"
#endif

#include <atomic>
#include <cstdio>
#include <cstring>

// Public in ble_gap.c, but not declared in ble_gap.h (as in ble_backend.cpp).
extern "C" void ble_gap_conn_foreach_handle(ble_gap_conn_foreach_handle_fn *cb,
                                            void *arg);

namespace dash_auth {

namespace {

constexpr const char *TAG = "dash_auth";
constexpr const char *NVS_NS = "blehttpd";
constexpr uint16_t NONE = BLE_HS_CONN_HANDLE_NONE;
constexpr uint32_t kPairWindowMaxS = 1800;

enum class Source : uint8_t { Kconfig, Random, Set };

std::atomic<bool> g_armed{false};
std::atomic<uint32_t> g_passkey{0};
std::atomic<uint8_t> g_source{0};

// Pairing state: written on the NimBLE host task only (gate + listener);
// the HTTP handler reads it and resets the failure count.
std::atomic<uint16_t> g_pair_conn{NONE};
uint32_t g_pair_start_s = 0;
std::atomic<uint32_t> g_fails{0};
std::atomic<uint32_t> g_last_fail_s{0};
uint32_t g_last_log_ms = 0;

// Counters for GET /dashauth.
std::atomic<uint32_t> g_ok{0};
std::atomic<uint32_t> g_failed{0};
std::atomic<uint32_t> g_refused[8]{};
std::atomic<uint32_t> g_bond_refused{0};
std::atomic<uint32_t> g_restored{0};

// Repeat pairing: NimBLE-CPP's server deletes a bonded peer's keys as soon
// as it asks to pair again, before the new pairing is authenticated. A copy
// is taken first and written back if the attempt fails, so a central that
// spoofs a bonded address cannot delete the bond by failing.
struct Snapshot {
  bool valid;
  bool have_our;
  bool have_peer;
  uint16_t conn;
  ble_store_value_sec our;
  ble_store_value_sec peer;
};
Snapshot g_snap{};

// Saved ble_hs_cfg fields while a peripheral Pairing Request is answered.
struct SmCfg {
  uint8_t io_cap, mitm, sc, bonding, their_key_dist;
};
SmCfg g_saved{};

SemaphoreHandle_t sm_mutex() {
  static StaticSemaphore_t buf;
  static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutexStatic(&buf);
  return m;
}

uint32_t now_s() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000000);
}

bool log_ok() {
  uint32_t ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
  if (ms - g_last_log_ms < 2000 && g_last_log_ms != 0) return false;
  g_last_log_ms = ms;
  return true;
}

void fmt_addr(const ble_addr_t &a, char out[18]) {
  std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a.val[5], a.val[4],
                a.val[3], a.val[2], a.val[1], a.val[0]);
}

void apply_passkey(uint32_t pk, Source src) {
  g_passkey.store(pk, std::memory_order_relaxed);
  g_source.store(static_cast<uint8_t>(src), std::memory_order_relaxed);
  // NimBLE-CPP's server answers BLE_SM_IOACT_DISP with this value (the
  // server callbacks are only asked when it is 123456, and whichever
  // callbacks are installed, ours or the clone's, then return 123456 too).
  NimBLEDevice::setSecurityPasskey(pk);
}

uint32_t random_passkey() {
  uint32_t r;
  do {
    r = esp_random();
  } while (r >= 4294000000u);  // 4294 * 10^6: no modulo bias
  return r % 1000000u;
}

bool nvs_save(uint32_t pk, Source src) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
  bool ok = nvs_set_u32(h, "pk", pk) == ESP_OK &&
            nvs_set_u8(h, "pks", static_cast<uint8_t>(src)) == ESP_OK &&
            nvs_commit(h) == ESP_OK;
  nvs_close(h);
  return ok;
}

void load_passkey() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    uint32_t pk = 0;
    uint8_t src = static_cast<uint8_t>(Source::Set);
    esp_err_t e = nvs_get_u32(h, "pk", &pk);
    nvs_get_u8(h, "pks", &src);
    nvs_close(h);
    if (e == ESP_OK && pk <= 999999) {
      apply_passkey(pk, src == static_cast<uint8_t>(Source::Random)
                            ? Source::Random
                            : Source::Set);
      return;
    }
  }
  if (CONFIG_NBP_BLE_HTTPD_PASSKEY != 0) {
    apply_passkey(CONFIG_NBP_BLE_HTTPD_PASSKEY, Source::Kconfig);
    return;
  }
  uint32_t pk = random_passkey();
  if (!nvs_save(pk, Source::Random)) {
    ESP_LOGE(TAG, "could not store the generated passkey");
  }
  apply_passkey(pk, Source::Random);
  ESP_LOGW(TAG, "generated a random dashboard passkey (read it with GET "
                "/dashauth over WiFi)");
}

const char *source_name(uint8_t s) {
  switch (static_cast<Source>(s)) {
    case Source::Kconfig: return "kconfig";
    case Source::Random: return "random";
    case Source::Set: return "set";
  }
  return "?";
}

void take_snapshot(uint16_t conn, const ble_addr_t &peer) {
  if (g_snap.valid) return;
  ble_store_key_sec key{};
  key.peer_addr = peer;
  key.idx = 0;
  g_snap.have_our = ble_store_read_our_sec(&key, &g_snap.our) == 0;
  g_snap.have_peer = ble_store_read_peer_sec(&key, &g_snap.peer) == 0;
  g_snap.valid = g_snap.have_our || g_snap.have_peer;
  g_snap.conn = conn;
}

void restore_snapshot() {
  if (!g_snap.valid) return;
  int rc1 = g_snap.have_our ? ble_store_write_our_sec(&g_snap.our) : 0;
  int rc2 = g_snap.have_peer ? ble_store_write_peer_sec(&g_snap.peer) : 0;
  char a[18];
  fmt_addr(g_snap.peer.peer_addr, a);
  if (rc1 == 0 && rc2 == 0) {
    g_restored.fetch_add(1, std::memory_order_relaxed);
    ESP_LOGW(TAG, "failed re-pairing of bonded %s: previous bond restored", a);
  } else {
    ESP_LOGE(TAG, "restoring the bond of %s failed (rc %d/%d)", a, rc1, rc2);
  }
  g_snap.valid = false;
}

void pairing_failed(uint16_t conn, int status) {
  if (g_pair_conn.load(std::memory_order_relaxed) != conn) return;
  g_pair_conn.store(NONE, std::memory_order_relaxed);
  uint32_t f = g_fails.fetch_add(1, std::memory_order_relaxed) + 1;
  g_last_fail_s.store(now_s(), std::memory_order_relaxed);
  g_failed.fetch_add(1, std::memory_order_relaxed);
  if (g_snap.valid && g_snap.conn == conn) restore_snapshot();
  g_snap.valid = false;
  ESP_LOGW(TAG, "dashboard pairing failed (status %d); %lu in a row, next "
                "attempt in %lu s",
           status, static_cast<unsigned long>(f),
           static_cast<unsigned long>(lockout_secs(f)));
}

int gap_listener(struct ble_gap_event *ev, void *) {
  switch (ev->type) {
    case BLE_GAP_EVENT_PARING_COMPLETE:
      // status is the SM error code, 0 also for a Pairing Failed PDU with
      // reason 0; the outcome is decided at ENC_CHANGE.
      if (ev->pairing_complete.status != 0) {
        pairing_failed(ev->pairing_complete.conn_handle,
                       ev->pairing_complete.status);
      }
      break;
    case BLE_GAP_EVENT_ENC_CHANGE: {
      // Ends the procedure, after the keys are persisted; an SMP timeout
      // raises only this event.
      uint16_t conn = ev->enc_change.conn_handle;
      if (g_pair_conn.load(std::memory_order_relaxed) != conn) break;
      ble_gap_conn_desc d;
      if (ev->enc_change.status != 0 || ble_gap_conn_find(conn, &d) != 0 ||
          !d.sec_state.encrypted || !d.sec_state.authenticated) {
        pairing_failed(conn, ev->enc_change.status);
        break;
      }
      g_pair_conn.store(NONE, std::memory_order_relaxed);
      g_fails.store(0, std::memory_order_relaxed);
      g_ok.fetch_add(1, std::memory_order_relaxed);
      g_snap.valid = false;  // the new keys replace the old ones
      ESP_LOGI(TAG, "dashboard pairing complete (conn %u)", conn);
      // Storing a central's IRK adds it to the resolving list, which stops
      // every GAP procedure (ble_hs_pvcy_add_entry -> ble_gap_preempt) and
      // restarts none. With DEFER_CONN_EVENTS that happens at the
      // disconnect, where ble_backend's listener does the same.
      ble_backend::scanner::resume_if_preempted();
      ble_backend::readvertise();
      break;
    }
    case BLE_GAP_EVENT_DISCONNECT:
      pairing_failed(ev->disconnect.conn.conn_handle, -1);
      break;
    default:
      break;
  }
  return 0;
}
ble_gap_event_listener g_listener;

struct FindArg {
  const ble_addr_t *addr;
  bool found;
};

int match_peripheral_link(uint16_t conn, void *arg) {
  auto *fa = static_cast<FindArg *>(arg);
  ble_gap_conn_desc d;
  if (ble_gap_conn_find(conn, &d) != 0) return 0;
  if (d.role != BLE_GAP_ROLE_SLAVE) return 0;
  if (std::memcmp(d.peer_id_addr.val, fa->addr->val, 6) == 0 ||
      std::memcmp(d.peer_ota_addr.val, fa->addr->val, 6) == 0) {
    fa->found = true;
    return 1;
  }
  return 0;
}

class StoreCb : public NimBLEDeviceCallbacks {
 public:
  int onStoreStatus(ble_store_status_event *ev, void *arg) override {
    if (ev->event_code != BLE_STORE_EVENT_OVERFLOW) {
      return ble_store_util_status_rr(ev, arg);
    }
    ObjClass c = ObjClass::Other;
    bool dash = false;
    const ble_addr_t *peer = nullptr;
    switch (ev->overflow.obj_type) {
      case BLE_STORE_OBJ_TYPE_OUR_SEC:
      case BLE_STORE_OBJ_TYPE_PEER_SEC:
        c = ObjClass::Sec;
        peer = &ev->overflow.value->sec.peer_addr;
        break;
      case BLE_STORE_OBJ_TYPE_PEER_ADDR: {
        // RPA -> identity record, same table size as the bonds.
        c = ObjClass::Sec;
        peer = &ev->overflow.value->rpa_rec.peer_addr;
        FindArg fa{&ev->overflow.value->rpa_rec.peer_rpa_addr, false};
        ble_gap_conn_foreach_handle(&match_peripheral_link, &fa);
        dash = fa.found;
        break;
      }
      case BLE_STORE_OBJ_TYPE_CCCD:
      case BLE_STORE_OBJ_TYPE_CSFC:
        c = ObjClass::Cccd;
        break;
      default:
        break;
    }
    if (peer != nullptr && !dash) {
      FindArg fa{peer, false};
      ble_gap_conn_foreach_handle(&match_peripheral_link, &fa);
      dash = fa.found;
    }
    if (on_overflow(c, dash) == StoreAction::EvictOldest) {
      return ble_store_util_status_rr(ev, arg);
    }
    if (c == ObjClass::Sec) {
      g_bond_refused.fetch_add(1, std::memory_order_relaxed);
      char a[18];
      fmt_addr(*peer, a);
      ESP_LOGW(TAG, "bond store full (%d): dashboard bond of %s not stored, "
                    "existing bonds kept; delete one with POST /bond?del=",
               CONFIG_BT_NIMBLE_MAX_BONDS, a);
    }
    return BLE_HS_ESTORE_CAP;
  }
};
StoreCb g_store_cb;

}  // namespace

uint32_t passkey() { return g_passkey.load(std::memory_order_relaxed); }

void start() {
  static bool started = false;
  if (started) return;
  started = true;
  load_passkey();
  NimBLEDevice::setDeviceCallbacks(&g_store_cb);
  int rc = ble_gap_event_listener_register(&g_listener, &gap_listener,
                                           nullptr);
  if (rc != 0) ESP_LOGE(TAG, "gap listener rc=%d", rc);
  g_armed.store(true, std::memory_order_release);
  ESP_LOGI(TAG, "dashboard needs passkey pairing (passkey source: %s)",
           source_name(g_source.load(std::memory_order_relaxed)));
}

#if CONFIG_NBP_WIFI
namespace {

size_t build_json(char *out, size_t cap) {
  char pk[8];
  std::snprintf(pk, sizeof(pk), "%06lu",
                static_cast<unsigned long>(passkey()));
  uint32_t f = g_fails.load(std::memory_order_relaxed);
  uint32_t left =
      lockout_left(f, g_last_fail_s.load(std::memory_order_relaxed), now_s());
  int n = std::snprintf(
      out, cap,
      "{\"passkey\":\"%s\",\"source\":\"%s\",\"pair_window_s\":%lu,"
      "\"pairing\":%s,\"fails\":%lu,\"lockout_s\":%lu,\"ok\":%lu,"
      "\"failed\":%lu,\"refused\":{\"locked\":%lu,\"busy\":%lu,"
      "\"legacy\":%lu,\"iocap\":%lu,\"oob\":%lu,\"keysize\":%lu},"
      "\"bond_refused\":%lu,\"restored\":%lu}",
      pk, source_name(g_source.load(std::memory_order_relaxed)),
      static_cast<unsigned long>(ble_backend::advertising_hold_left()),
      g_pair_conn.load(std::memory_order_relaxed) != NONE ? "true" : "false",
      static_cast<unsigned long>(f), static_cast<unsigned long>(left),
      static_cast<unsigned long>(g_ok.load()),
      static_cast<unsigned long>(g_failed.load()),
      static_cast<unsigned long>(g_refused[1].load()),
      static_cast<unsigned long>(g_refused[2].load()),
      static_cast<unsigned long>(g_refused[3].load()),
      static_cast<unsigned long>(g_refused[4].load()),
      static_cast<unsigned long>(g_refused[5].load()),
      static_cast<unsigned long>(g_refused[6].load()),
      static_cast<unsigned long>(g_bond_refused.load()),
      static_cast<unsigned long>(g_restored.load()));
  if (n < 0) return 0;
  return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

esp_err_t send_json(httpd_req_t *req) {
  char body[448];
  size_t n = build_json(body, sizeof(body));
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body, static_cast<ssize_t>(n));
}

esp_err_t get_handler(httpd_req_t *req) { return send_json(req); }

esp_err_t post_handler(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char q[64];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "need passkey=NNNNNN|random and/or pair=SECS");
  }
  char v[12];
  bool any = false;
  if (httpd_query_key_value(q, "passkey", v, sizeof(v)) == ESP_OK) {
    uint32_t pk = 0;
    Source src = Source::Set;
    if (std::strcmp(v, "random") == 0) {
      pk = random_passkey();
      src = Source::Random;
    } else if (!parse_passkey(v, &pk)) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "passkey must be 6 digits or random");
    }
    if (!nvs_save(pk, src)) {
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                 "NVS write failed");
    }
    apply_passkey(pk, src);
    // A new passkey makes an attacker's partial knowledge worthless.
    g_fails.store(0, std::memory_order_relaxed);
    ESP_LOGI(TAG, "dashboard passkey changed (%s); existing bonds stay valid",
             source_name(static_cast<uint8_t>(src)));
    any = true;
  }
  if (httpd_query_key_value(q, "pair", v, sizeof(v)) == ESP_OK) {
    char *end = nullptr;
    unsigned long s = std::strtoul(v, &end, 10);
    if (end == v || *end != '\0' || s > kPairWindowMaxS) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "pair must be 0..1800 seconds");
    }
    ble_backend::hold_advertising(static_cast<uint32_t>(s));
    any = true;
  }
  if (!any) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "need passkey=NNNNNN|random and/or pair=SECS");
  }
  return send_json(req);
}

}  // namespace

void register_endpoints(void *httpd_handle) {
  if (httpd_handle == nullptr) return;
  auto srv = static_cast<httpd_handle_t>(httpd_handle);
  httpd_uri_t g = {};
  g.uri = "/dashauth";
  g.method = HTTP_GET;
  g.handler = &get_handler;
  httpd_uri_t p = g;
  p.method = HTTP_POST;
  p.handler = &post_handler;
  httpd_register_uri_handler(srv, &g);
  httpd_register_uri_handler(srv, &p);
}
#else
void register_endpoints(void *) {}
#endif  // CONFIG_NBP_WIFI

}  // namespace dash_auth

// Called from dash_sm_hook.c on the NimBLE host task for every SM PDU.
// 0 = pass through, 1 = pass through with the dashboard SM settings (call
// nbp_dash_sm_post() afterwards), -1 = drop (link terminated).
extern "C" int nbp_dash_sm_pre(uint16_t conn, const uint8_t *pdu, size_t len) {
  using namespace dash_auth;
  if (!g_armed.load(std::memory_order_acquire)) return 0;
  PairReq r;
  if (!parse_pair_req(pdu, len, &r)) return 0;
  ble_gap_conn_desc desc;
  if (ble_gap_conn_find(conn, &desc) != 0) return 0;
  if (desc.role != BLE_GAP_ROLE_SLAVE) return 0;

  uint32_t now = now_s();
  uint16_t cur = g_pair_conn.load(std::memory_order_relaxed);
  if (cur != NONE && cur != conn && now - g_pair_start_s > kPairStaleS) {
    pairing_failed(cur, -2);  // no outcome: treat as failed
    cur = NONE;
  }
  uint32_t f = g_fails.load(std::memory_order_relaxed);
  bool locked =
      lockout_left(f, g_last_fail_s.load(std::memory_order_relaxed), now) > 0;
  Verdict v = judge(r, cur != NONE && cur != conn, locked);
  char a[18];
  if (v != Verdict::Allow) {
    g_refused[static_cast<uint8_t>(v)].fetch_add(1, std::memory_order_relaxed);
    if (log_ok()) {
      fmt_addr(desc.peer_id_addr, a);
      ESP_LOGW(TAG, "refusing dashboard pairing from %s: %s (io=%u auth=0x%02x)",
               a, verdict_name(v), r.io_cap, r.authreq);
    }
    ble_gap_terminate(conn, BLE_ERR_AUTH_FAIL);
    return -1;
  }
  take_snapshot(conn, desc.peer_id_addr);
  g_pair_conn.store(conn, std::memory_order_relaxed);
  g_pair_start_s = now;
  fmt_addr(desc.peer_id_addr, a);
  ESP_LOGI(TAG, "dashboard pairing from %s (io=%u)", a, r.io_cap);

  xSemaphoreTakeRecursive(sm_mutex(), portMAX_DELAY);
  g_saved = {ble_hs_cfg.sm_io_cap, ble_hs_cfg.sm_mitm, ble_hs_cfg.sm_sc,
             ble_hs_cfg.sm_bonding, ble_hs_cfg.sm_their_key_dist};
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
  ble_hs_cfg.sm_mitm = 1;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_bonding = 1;
  // Take the central's IRK so a bonded central with a private address is
  // recognised on reconnect instead of pairing (and storing) again.
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                 BLE_SM_PAIR_KEY_DIST_ID;
  return 1;
}

extern "C" void nbp_dash_sm_post(void) {
  using namespace dash_auth;
  ble_hs_cfg.sm_io_cap = g_saved.io_cap;
  ble_hs_cfg.sm_mitm = g_saved.mitm;
  ble_hs_cfg.sm_sc = g_saved.sc;
  ble_hs_cfg.sm_bonding = g_saved.bonding;
  ble_hs_cfg.sm_their_key_dist = g_saved.their_key_dist;
  xSemaphoreGiveRecursive(sm_mutex());
}

extern "C" void nbp_dash_initiate_lock(void) {
  xSemaphoreTakeRecursive(dash_auth::sm_mutex(), portMAX_DELAY);
}

extern "C" void nbp_dash_initiate_unlock(void) {
  xSemaphoreGiveRecursive(dash_auth::sm_mutex());
}

#endif  // CONFIG_NBP_BLE_HTTPD
