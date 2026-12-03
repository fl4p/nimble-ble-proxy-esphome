// One-way mDNS reflector between the NAT SoftAP and the STA uplink (gated on
// CONFIG_NBP_MDNS_REFLECTOR). Queries from SoftAP clients for allowlisted
// service types go out on the STA side (QU bit cleared); matching responses
// from the LAN come back to the SoftAP. Responses never go AP->STA, queries
// never STA->AP. Filtering lives in mdnsr_core.h.
//
// Two UDP pcbs on port 5353 (SO_REUSEADDR, each bound to one netif) in the
// lwIP tcpip thread; the mdns component must use its socket backend
// (CONFIG_MDNS_NETWORKING_SOCKET, selected by the Kconfig gate), whose
// sockets set SO_REUSEADDR too. Open only while enabled and the NAT SoftAP
// is up.
//
// GET /mdns: state, allowlist, learned hosts, counters.
// GET /mdns?query=_svc._tcp[&ms=N]: mdns_query_ptr on this device.
// POST /mdns?enabled=0|1&allow=<comma list> (X-NBP-Confirm: yes), NVS.

#pragma once

#include "sdkconfig.h"

#if CONFIG_NBP_MDNS_REFLECTOR

namespace mdns_reflector {

// Loads enabled + allowlist from NVS. Call once before nat_router::start().
void start();

// NAT SoftAP state (nat_router's AP hook): `ap_netif` is its esp_netif_t*,
// `up` true once NAPT is on, false when the SoftAP goes down. Opens or
// closes the pcbs. Not from the tcpip thread.
void set_ap(void *ap_netif, bool up);

void register_endpoints(void *httpd_handle);

}  // namespace mdns_reflector

#endif  // CONFIG_NBP_MDNS_REFLECTOR
