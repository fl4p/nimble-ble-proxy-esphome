// Optional WiFi NAT router (gated on CONFIG_NBP_NAT_ROUTER). Brings up a
// SoftAP in APSTA mode alongside the already-connected STA and NATs AP
// client traffic out through the STA uplink. Inbound port-forwarding
// rules are runtime-configurable via the dashboard (/nat, /portmap) and
// persisted in NVS.
//
// Declarations exist only when CONFIG_NBP_NAT_ROUTER=y; callers guard
// their calls behind the same #if (see main.cpp). sdkconfig.h must be
// pulled in here so both the .cpp and main see the gate macro — IDF v5.5
// does not auto-inject it.

#pragma once

#include <cstdint>

#include "sdkconfig.h"

#ifdef CONFIG_NBP_NAT_ROUTER

namespace nat_router {

// Create the SoftAP, switch to APSTA, enable NAPT on the AP netif, and
// apply persisted port mappings. Call AFTER wifi_sta::start_and_wait_for_ip()
// so the STA is associated and has an IP + DNS to mirror to AP clients.
void start();

// Register /nat (GET status / POST AP creds) and /portmap (POST add or
// delete) on the shared dashboard httpd. Pass the httpd_handle_t from
// ota::handle(); a null handle disables the endpoints.
void register_endpoints(void *httpd_handle);

// Turn the SoftAP on/off and persist the choice in NVS. Returns nullptr on
// success, else an error string (enable failed, nothing persisted).
// Refused while an OTA has the SoftAP paused.
const char *set_enabled(bool want);
// Same, applied on a worker task (latest request wins); refuses at once
// while an OTA has the SoftAP paused. Later failures are only logged.
const char *set_enabled_async(bool want);
bool enabled();

// Drop / restore the SoftAP around an OTA download so the radio isn't split
// between APSTA forwarding and the firmware upload (see ota::set_quiesce_hooks).
// pause_for_ota() tears the AP down (the STA link stays up, so the OTA stream
// and dashboard survive); resume_after_ota() brings it back only if it had
// been up — invoked solely on OTA failure, since success reboots. Wired by main.
void pause_for_ota();
void resume_after_ota();

// Called with the SoftAP esp_netif_t* and true once the SoftAP is up with
// NAPT on, false when it goes down (toggle, OTA pause, failed bring-up).
// Set before start(). Runs on the caller's task, never the tcpip thread.
void set_ap_state_hook(void (*hook)(void *ap_netif, bool up));

#if CONFIG_NBP_NAT_THROUGHPUT
// Cumulative bytes forwarded between the SoftAP clients and the STA uplink
// since boot, tallied by the lwIP forward hook (nbp_ip4_canforward):
// *rx_bytes = bytes forwarded FROM AP clients (their uplink, NAT'd out),
// *tx_bytes = bytes forwarded TO AP clients (their downlink). Monotonic
// 64-bit; the dashboard differentiates them into a KB/s rate. Gated on
// CONFIG_NBP_NAT_THROUGHPUT.
void get_ap_throughput(uint64_t *rx_bytes, uint64_t *tx_bytes);
#endif

}  // namespace nat_router

#endif  // CONFIG_NBP_NAT_ROUTER
