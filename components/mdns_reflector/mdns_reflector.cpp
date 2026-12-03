#include "mdns_reflector.h"

#if CONFIG_NBP_MDNS_REFLECTOR

#include "mdnsr_core.h"

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "http_confirm.h"
#include "lwip/igmp.h"
#include "lwip/ip.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcpip_priv.h"
#include "lwip/udp.h"
#include "mdns.h"
#include "nvs.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !CONFIG_MDNS_NETWORKING_SOCKET || !CONFIG_LWIP_SO_REUSE || \
    !CONFIG_LWIP_SO_REUSE_RXTOALL
#error "mdns reflector needs MDNS_NETWORKING_SOCKET, LWIP_SO_REUSE(_RXTOALL)"
#endif

namespace mdns_reflector {

namespace {

using mdnsr::Dir;
using mdnsr::Reason;

constexpr const char *TAG = "mdnsr";
constexpr const char *NVS_NS = "mdnsr";
constexpr uint16_t kPort = 5353;
constexpr size_t kRxMax = 1472;  // 1500 MTU - IPv4 - UDP header
constexpr size_t kAllowTextMax = mdnsr::kAllowMax * (mdnsr::kAllowNameMax + 1);

// Owned by the tcpip thread once start() has run; other tasks reach them
// through tcpip_api_call only.
mdnsr::Filter g_filter;
uint8_t g_rx[kRxMax];
uint32_t g_cnt[mdnsr::kReasonCount];
uint32_t g_rx_n[2];
udp_pcb *g_pcb[2];  // [Dir]
uint8_t g_idx[2];   // lwIP netif index per Dir
bool g_joined[2];

// Written by the calling tasks (httpd, main), under g_cfg_mux; read by
// apply_fn on the tcpip thread, so the last apply sees the latest state.
portMUX_TYPE g_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
bool g_enabled = true;
bool g_ap_up = false;
esp_netif_t *g_ap = nullptr;
esp_netif_t *g_sta = nullptr;  // set once in start()

ip4_addr_t group() {
  ip4_addr_t g;
  IP4_ADDR(&g, 224, 0, 0, 251);
  return g;
}

int dix(Dir d) { return d == Dir::kSta ? 1 : 0; }

bool own_addr(const ip_addr_t *a) {
  if (!IP_IS_V4(a)) return false;
  netif *n;
  NETIF_FOREACH(n) {
    if (ip4_addr_eq(netif_ip4_addr(n), ip_2_ip4(a))) return true;
  }
  return false;
}

// kReasonCount when sent, else the drop reason.
Reason send_out(Dir out, size_t len) {
  netif *n = netif_get_by_index(g_idx[dix(out)]);
  if (n == nullptr || !netif_is_up(n) || !netif_is_link_up(n) ||
      ip4_addr_isany_val(*netif_ip4_addr(n))) {
    return mdnsr::kDropOutDown;
  }
  pbuf *q = pbuf_alloc(PBUF_TRANSPORT, static_cast<u16_t>(len), PBUF_RAM);
  if (q == nullptr) return mdnsr::kDropSendFail;
  pbuf_take(q, g_rx, static_cast<u16_t>(len));
  ip_addr_t dst;
  ip_addr_copy_from_ip4(dst, group());
  const err_t e = udp_sendto_if(g_pcb[dix(out)], q, &dst, kPort, n);
  pbuf_free(q);
  return e == ERR_OK ? mdnsr::kReasonCount : mdnsr::kDropSendFail;
}

// tcpip thread.
void on_recv(void *arg, udp_pcb *, pbuf *p, const ip_addr_t *src, u16_t port) {
  const Dir d = arg ? Dir::kSta : Dir::kAp;
  ++g_rx_n[dix(d)];
  Reason r;
  const ip_addr_t *dst = ip_current_dest_addr();
  const ip4_addr_t g = group();
  if (!IP_IS_V4(dst) || !ip4_addr_eq(ip_2_ip4(dst), &g)) {
    r = mdnsr::kDropNotMcast;
  } else if (port != kPort) {
    r = mdnsr::kDropSrcPort;
  } else if (own_addr(src)) {
    r = mdnsr::kDropOwn;
  } else if (p->tot_len > kRxMax) {
    r = mdnsr::kDropOversize;
  } else {
    const size_t len = p->tot_len;
    // Header first: most LAN traffic is queries, dropped without a copy.
    uint8_t hdr[mdnsr::kHdrLen];
    const size_t hl = len < sizeof(hdr) ? len : sizeof(hdr);
    pbuf_copy_partial(p, hdr, static_cast<u16_t>(hl), 0);
    r = mdnsr::Filter::precheck(d, hdr, len);
    if (r == mdnsr::kFwdQuery || r == mdnsr::kFwdResp) {
      pbuf_copy_partial(p, g_rx, static_cast<u16_t>(len), 0);
      const uint64_t now_ms = esp_timer_get_time() / 1000;
      r = g_filter.process(d, g_rx, len, now_ms);
      if (r == mdnsr::kFwdQuery || r == mdnsr::kFwdResp) {
        const Reason s = send_out(d == Dir::kAp ? Dir::kSta : Dir::kAp, len);
        if (s != mdnsr::kReasonCount) r = s;
      }
    }
  }
  pbuf_free(p);
  ++g_cnt[r];
}

void close_pcbs() {
  const ip4_addr_t g = group();
  for (int i = 0; i < 2; ++i) {
    if (g_pcb[i] != nullptr) {
      udp_remove(g_pcb[i]);
      g_pcb[i] = nullptr;
    }
    if (g_joined[i]) {
      netif *n = netif_get_by_index(g_idx[i]);
      if (n != nullptr) igmp_leavegroup_netif(n, &g);
      g_joined[i] = false;
    }
  }
}

// Returns nullptr or what failed.
const char *open_pcbs(uint8_t ap_idx, uint8_t sta_idx) {
  g_idx[0] = ap_idx;
  g_idx[1] = sta_idx;
  const ip4_addr_t g = group();
  for (int i = 0; i < 2; ++i) {
    netif *n = netif_get_by_index(g_idx[i]);
    if (n == nullptr) return "no netif";
    udp_pcb *pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb == nullptr) return "udp_new";
    ip_set_option(pcb, SOF_REUSEADDR);
    udp_bind_netif(pcb, n);
    // Bound to the group, not ANY: lwIP hands a unicast datagram to one pcb
    // only (the first catch-all match), and that must stay the mdns socket.
    ip_addr_t ga;
    ip_addr_copy_from_ip4(ga, g);
    if (udp_bind(pcb, &ga, kPort) != ERR_OK) {
      udp_remove(pcb);
      return "bind 5353";
    }
    pcb->ttl = 255;  // RFC 6762 11
    udp_set_multicast_ttl(pcb, 255);
    udp_recv(pcb, &on_recv, i ? reinterpret_cast<void *>(1) : nullptr);
    g_pcb[i] = pcb;
    // The mdns sockets join too; lwIP counts the users per group.
    g_joined[i] = igmp_joingroup_netif(n, &g) == ERR_OK;
  }
  return nullptr;
}

struct ApplyCall {
  tcpip_api_call_data base;  // must be first: lwIP passes &base back
  bool changed;
  bool active;
  const char *err;
};

err_t apply_fn(tcpip_api_call_data *c) {
  auto *a = reinterpret_cast<ApplyCall *>(c);
  portENTER_CRITICAL(&g_cfg_mux);
  bool want = g_enabled && g_ap_up && g_ap != nullptr && g_sta != nullptr;
  esp_netif_t *ap = g_ap;
  portEXIT_CRITICAL(&g_cfg_mux);
  int ai = 0;
  int si = 0;
  if (want) {  // plain field reads, no esp_netif IPC
    ai = esp_netif_get_netif_impl_index(ap);
    si = esp_netif_get_netif_impl_index(g_sta);
    if (ai <= 0 || si <= 0 || ai > 255 || si > 255) {
      want = false;
      a->err = "no netif index";
    }
  }
  const bool on = g_pcb[0] != nullptr;
  if (on && (!want || ai != g_idx[0] || si != g_idx[1])) {
    close_pcbs();
    a->changed = true;
  }
  if (want && g_pcb[0] == nullptr) {
    a->err = open_pcbs(static_cast<uint8_t>(ai), static_cast<uint8_t>(si));
    if (a->err != nullptr) close_pcbs();
    a->changed = true;
  }
  a->active = g_pcb[0] != nullptr;
  return ERR_OK;
}

// Opens or closes the pcbs to match enabled && SoftAP up.
void apply() {
  ApplyCall a{};
  tcpip_api_call(&apply_fn, &a.base);
  if (a.err != nullptr) {
    ESP_LOGE(TAG, "reflector not started: %s", a.err);
  } else if (a.changed) {
    ESP_LOGI(TAG, "reflector %s", a.active ? "on (SoftAP <-> STA, 5353)" : "off");
  }
}

struct AllowCall {
  tcpip_api_call_data base;
  const char *list;
  const char *err;
};

err_t allow_fn(tcpip_api_call_data *c) {
  auto *a = reinterpret_cast<AllowCall *>(c);
  a->err = g_filter.set_allow(a->list);
  return ERR_OK;
}

struct TextCall {
  tcpip_api_call_data base;
  char *out;
  size_t cap;
};

err_t text_fn(tcpip_api_call_data *c) {
  auto *t = reinterpret_cast<TextCall *>(c);
  size_t o = 0;
  t->out[0] = 0;
  for (size_t i = 0; i < g_filter.allow_count() && o + 2 < t->cap; ++i) {
    size_t l = 0;
    const uint8_t *w = g_filter.allow_name(i, &l);
    if (i) t->out[o++] = ',';
    o += mdnsr::wire_to_json(w, l, t->out + o, t->cap - o);
  }
  return ERR_OK;
}

struct Snap {
  tcpip_api_call_data base;
  uint32_t cnt[mdnsr::kReasonCount];
  uint32_t rx[2];
  uint8_t allow[mdnsr::kAllowMax][mdnsr::kAllowNameMax];
  uint8_t allow_len[mdnsr::kAllowMax];
  uint8_t n_allow;
  mdnsr::Host hosts[mdnsr::kHostMax];
  uint8_t n_hosts;
  uint32_t learned;
  uint32_t learn_full;
  uint32_t learn_skip;
  uint32_t now_s;
  bool active;
};

err_t snap_fn(tcpip_api_call_data *c) {
  auto *s = reinterpret_cast<Snap *>(c);
  std::memcpy(s->cnt, g_cnt, sizeof(g_cnt));
  std::memcpy(s->rx, g_rx_n, sizeof(g_rx_n));
  s->n_allow = static_cast<uint8_t>(g_filter.allow_count());
  for (size_t i = 0; i < s->n_allow; ++i) {
    size_t l = 0;
    const uint8_t *w = g_filter.allow_name(i, &l);
    std::memcpy(s->allow[i], w, l);
    s->allow_len[i] = static_cast<uint8_t>(l);
  }
  const uint64_t now_ms = esp_timer_get_time() / 1000;
  const mdnsr::Host *h[mdnsr::kHostMax];
  s->n_hosts = static_cast<uint8_t>(g_filter.hosts(now_ms, h, mdnsr::kHostMax));
  for (size_t i = 0; i < s->n_hosts; ++i) s->hosts[i] = *h[i];
  s->learned = g_filter.learned();
  s->learn_full = g_filter.learn_full();
  s->learn_skip = g_filter.learn_skip();
  s->now_s = static_cast<uint32_t>(now_ms / 1000);
  s->active = g_pcb[0] != nullptr;
  return ERR_OK;
}

bool save_cfg(bool en, const char *allow) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
  esp_err_t e = ESP_OK;
  uint8_t old_en = 2;
  if (nvs_get_u8(h, "en", &old_en) != ESP_OK || old_en != (en ? 1 : 0))
    e = nvs_set_u8(h, "en", en ? 1 : 0);
  char old[kAllowTextMax];
  size_t n = sizeof(old);
  if (e == ESP_OK &&
      (nvs_get_str(h, "allow", old, &n) != ESP_OK || std::strcmp(old, allow) != 0))
    e = nvs_set_str(h, "allow", allow);
  if (e == ESP_OK) e = nvs_commit(h);
  nvs_close(h);
  return e == ESP_OK;
}

// Small chunked-JSON writer: appends, flushes when full.
struct Out {
  explicit Out(httpd_req_t *r) : req(r) {}
  httpd_req_t *req;
  char buf[384];
  size_t n = 0;
  bool ok = true;
  void flush() {
    if (n && ok) ok = httpd_resp_send_chunk(req, buf, n) == ESP_OK;
    n = 0;
  }
  void put(const char *s, size_t l) {
    while (l) {
      if (n == sizeof(buf)) flush();
      const size_t k = l < sizeof(buf) - n ? l : sizeof(buf) - n;
      std::memcpy(buf + n, s, k);
      n += k;
      s += k;
      l -= k;
    }
  }
  void str(const char *s) { put(s, std::strlen(s)); }
  void fmt(const char *f, unsigned long v) {
    char t[24];
    const int l = std::snprintf(t, sizeof(t), f, v);
    if (l > 0) put(t, static_cast<size_t>(l));
  }
  // JSON string. Bytes >= 0x80 pass through when the whole string is valid
  // UTF-8, else each is written as \u00XX (TXT values may be binary).
  void jstr(const char *s, size_t l) {
    const bool utf8 = mdnsr::valid_utf8(reinterpret_cast<const uint8_t *>(s), l);
    put("\"", 1);
    for (size_t i = 0; i < l; ++i) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      if (c == '"' || c == '\\') {
        const char e[2] = {'\\', static_cast<char>(c)};
        put(e, 2);
      } else if (c < 0x20 || c == 0x7f || (c >= 0x80 && !utf8)) {
        fmt("\\u%04lx", c);
      } else {
        put(s + i, 1);
      }
    }
    put("\"", 1);
  }
  esp_err_t end() {
    flush();
    if (ok) ok = httpd_resp_send_chunk(req, nullptr, 0) == ESP_OK;
    return ok ? ESP_OK : ESP_FAIL;
  }
};

esp_err_t send_state(httpd_req_t *req) {
  Snap s{};
  tcpip_api_call(&snap_fn, &s.base);
  bool en;
  portENTER_CRITICAL(&g_cfg_mux);
  en = g_enabled;
  portEXIT_CRITICAL(&g_cfg_mux);
  httpd_resp_set_type(req, "application/json");
  Out o(req);
  o.str(en ? "{\"enabled\":true" : "{\"enabled\":false");
  o.str(s.active ? ",\"active\":true" : ",\"active\":false");
  o.fmt(",\"rate\":%lu,\"allow\":[", CONFIG_NBP_MDNS_REFLECTOR_RATE);
  char t[200];
  for (size_t i = 0; i < s.n_allow; ++i) {
    const size_t l = mdnsr::wire_to_json(s.allow[i], s.allow_len[i], t, sizeof(t));
    o.str(i ? ",\"" : "\"");
    o.put(t, l);
    o.str("\"");
  }
  o.str("],\"hosts\":[");
  for (size_t i = 0; i < s.n_hosts; ++i) {
    const size_t l = mdnsr::wire_to_json(s.hosts[i].name, s.hosts[i].len, t, sizeof(t));
    o.str(i ? ",{\"name\":\"" : "{\"name\":\"");
    o.put(t, l);
    o.fmt("\",\"ttl\":%lu}", s.hosts[i].expires_s - s.now_s);
  }
  o.fmt("],\"learned\":%lu", s.learned);
  o.fmt(",\"learn_full\":%lu", s.learn_full);
  o.fmt(",\"learn_skip\":%lu", s.learn_skip);
  o.fmt(",\"rx_ap\":%lu", s.rx[0]);
  o.fmt(",\"rx_sta\":%lu", s.rx[1]);
  for (int r = 0; r < mdnsr::kReasonCount; ++r) {
    o.str(",\"");
    o.str(mdnsr::reason_name(static_cast<Reason>(r)));
    o.fmt("\":%lu", s.cnt[r]);
  }
  o.str("}");
  return o.end();
}

// GET /mdns?query=_svc._tcp[.local][&ms=N]: blocks this httpd task for ms.
esp_err_t send_query(httpd_req_t *req, char *svc, const char *query) {
  if (!mdnsr::url_decode(svc)) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad query");
  }
  size_t l = std::strlen(svc);
  if (l > 6 && std::strcmp(svc + l - 6, ".local") == 0) svc[l -= 6] = 0;
  char *dot = std::strchr(svc, '.');
  if (dot == nullptr || svc[0] != '_' || dot - svc < 2 ||
      (std::strcmp(dot + 1, "_tcp") != 0 && std::strcmp(dot + 1, "_udp") != 0)) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "query must be _service._tcp|_udp");
  }
  *dot = 0;
  char v[8];
  long ms = 3000;
  if (httpd_query_key_value(query, "ms", v, sizeof(v)) == ESP_OK) ms = std::atol(v);
  if (ms < 100) ms = 100;
  if (ms > 5000) ms = 5000;
  mdns_result_t *res = nullptr;
  const int64_t t0 = esp_timer_get_time();
  const esp_err_t e = mdns_query_ptr(svc, dot + 1, static_cast<uint32_t>(ms), 8, &res);
  const unsigned long took = static_cast<unsigned long>((esp_timer_get_time() - t0) / 1000);
  if (e != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               esp_err_to_name(e));
  }
  httpd_resp_set_type(req, "application/json");
  Out o(req);
  o.str("{\"service\":");
  o.jstr(svc, std::strlen(svc));
  o.str(",\"proto\":");
  o.jstr(dot + 1, std::strlen(dot + 1));
  o.fmt(",\"ms\":%lu", static_cast<unsigned long>(ms));
  o.fmt(",\"took_ms\":%lu,\"results\":[", took);
  bool first = true;
  for (const mdns_result_t *r = res; r != nullptr; r = r->next) {
    o.str(first ? "{\"if\":" : ",{\"if\":");
    first = false;
    const char *desc = r->esp_netif ? esp_netif_get_desc(r->esp_netif) : nullptr;
    o.jstr(desc ? desc : "?", std::strlen(desc ? desc : "?"));
    o.str(",\"instance\":");
    if (r->instance_name) o.jstr(r->instance_name, std::strlen(r->instance_name));
    else o.str("null");
    o.str(",\"hostname\":");
    if (r->hostname) o.jstr(r->hostname, std::strlen(r->hostname));
    else o.str("null");
    o.fmt(",\"port\":%lu", r->port);
    o.fmt(",\"ttl\":%lu,\"ipv4\":[", r->ttl);
    bool f4 = true;
    for (const mdns_ip_addr_t *a = r->addr; a != nullptr; a = a->next) {
      if (a->addr.type != ESP_IPADDR_TYPE_V4) continue;
      char ip[16];
      esp_ip4addr_ntoa(&a->addr.u_addr.ip4, ip, sizeof(ip));
      o.str(f4 ? "" : ",");
      f4 = false;
      o.jstr(ip, std::strlen(ip));
    }
    o.str("],\"txt\":{");
    for (size_t i = 0; i < r->txt_count; ++i) {
      const char *k = r->txt[i].key ? r->txt[i].key : "";
      o.str(i ? "," : "");
      o.jstr(k, std::strlen(k));
      o.str(":");
      if (r->txt[i].value) {
        const size_t vl = r->txt_value_len ? r->txt_value_len[i] : std::strlen(r->txt[i].value);
        o.jstr(r->txt[i].value, vl);
      } else {
        o.str("null");
      }
    }
    o.str("}}");
  }
  o.str("]}");
  mdns_query_results_free(res);
  return o.end();
}

esp_err_t mdns_get(httpd_req_t *req) {
  char q[160];
  char svc[96];
  const esp_err_t eq = httpd_req_get_url_query_str(req, q, sizeof(q));
  if (eq == ESP_ERR_NOT_FOUND) return send_state(req);
  if (eq != ESP_OK) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "query too long");
  const esp_err_t e = httpd_query_key_value(q, "query", svc, sizeof(svc));
  if (e == ESP_ERR_NOT_FOUND) return send_state(req);
  if (e != ESP_OK) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad query");
  return send_query(req, svc, q);
}

esp_err_t mdns_post(httpd_req_t *req) {
  if (!nbp_http::confirmed(req)) return nbp_http::send_unconfirmed(req);
  char q[320];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "missing or too long query");
  }
  char en[4] = {0};
  char allow[kAllowTextMax + 64];
  const esp_err_t ee = httpd_query_key_value(q, "enabled", en, sizeof(en));
  const esp_err_t ea = httpd_query_key_value(q, "allow", allow, sizeof(allow));
  const bool have_en = ee != ESP_ERR_NOT_FOUND;
  const bool have_allow = ea != ESP_ERR_NOT_FOUND;
  if (!have_en && !have_allow) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "need enabled= or allow=");
  }
  if (have_en && (ee != ESP_OK || (std::strcmp(en, "0") != 0 &&
                                   std::strcmp(en, "1") != 0))) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "enabled=0|1");
  }
  if (have_allow && ea != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "allow too long");
  }
  if (have_allow) {
    if (!mdnsr::url_decode(allow)) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad allow encoding");
    }
    AllowCall a{};
    a.list = allow;
    tcpip_api_call(&allow_fn, &a.base);
    if (a.err != nullptr) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, a.err);
  }
  if (have_en) {
    portENTER_CRITICAL(&g_cfg_mux);
    g_enabled = en[0] == '1';
    portEXIT_CRITICAL(&g_cfg_mux);
    apply();
  }
  char text[kAllowTextMax];
  TextCall tc{};
  tc.out = text;
  tc.cap = sizeof(text);
  tcpip_api_call(&text_fn, &tc.base);
  bool cur_en;
  portENTER_CRITICAL(&g_cfg_mux);
  cur_en = g_enabled;
  portEXIT_CRITICAL(&g_cfg_mux);
  if (!save_cfg(cur_en, text)) {
    ESP_LOGE(TAG, "config applied but not saved to NVS");
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "applied, NVS write failed");
  }
  ESP_LOGI(TAG, "config: enabled=%d allow=%s", cur_en, text);
  return send_state(req);
}

}  // namespace

void start() {
  bool en = true;
  char allow[kAllowTextMax] = {0};
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
    uint8_t v = 1;
    if (nvs_get_u8(h, "en", &v) == ESP_OK) en = v != 0;
    size_t n = sizeof(allow);
    if (nvs_get_str(h, "allow", allow, &n) != ESP_OK) allow[0] = 0;
    nvs_close(h);
  }
  // No pcb is open yet, so nothing runs on the tcpip thread side.
  g_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  g_filter.set_rate(CONFIG_NBP_MDNS_REFLECTOR_RATE);
  if (allow[0] == 0 || g_filter.set_allow(allow) != nullptr) {
    if (allow[0] != 0) ESP_LOGW(TAG, "stored allowlist '%s' invalid; default", allow);
    if (const char *e = g_filter.set_allow(CONFIG_NBP_MDNS_REFLECTOR_ALLOW)) {
      ESP_LOGE(TAG, "default allowlist invalid: %s", e);
    }
  }
  portENTER_CRITICAL(&g_cfg_mux);
  g_enabled = en;
  portEXIT_CRITICAL(&g_cfg_mux);
  ESP_LOGI(TAG, "reflector %s, %u allowlisted service(s)",
           en ? "enabled" : "disabled",
           static_cast<unsigned>(g_filter.allow_count()));
}

void set_ap(void *ap_netif, bool up) {
  portENTER_CRITICAL(&g_cfg_mux);
  g_ap = static_cast<esp_netif_t *>(ap_netif);
  g_ap_up = up;
  portEXIT_CRITICAL(&g_cfg_mux);
  apply();
}

void register_endpoints(void *httpd_handle) {
  if (httpd_handle == nullptr) return;
  auto srv = static_cast<httpd_handle_t>(httpd_handle);
  httpd_uri_t u = {};
  u.uri = "/mdns";
  u.method = HTTP_GET;
  u.handler = &mdns_get;
  httpd_register_uri_handler(srv, &u);
  u.method = HTTP_POST;
  u.handler = &mdns_post;
  httpd_register_uri_handler(srv, &u);
}

}  // namespace mdns_reflector

#endif  // CONFIG_NBP_MDNS_REFLECTOR
