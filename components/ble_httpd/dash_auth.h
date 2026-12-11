// Passkey pairing for the BLE dashboard transport (ble_httpd).
//
// REQUEST/RESPONSE need an encrypted link with an authenticated (MITM)
// key. A central gets one by LE Secure Connections passkey entry: the
// device "displays" a static 6-digit passkey, the user types it on the
// central. Only that method is accepted on peripheral-role links (Just
// Works, legacy pairing and OOB are refused before NimBLE answers), failed
// attempts back off, and a failed attempt never deletes or adds a bond.
// Central-side pairing (NBP_SMP: proxied peers, the clone upstream) keeps
// its own settings. Details: CLAUDE.md "BLE dashboard passkey pairing".
#pragma once

#include "sdkconfig.h"

#ifdef CONFIG_NBP_BLE_HTTPD

#include <cstdint>

namespace dash_auth {

// Loads the passkey (NVS, else CONFIG_NBP_BLE_HTTPD_PASSKEY, 0 = random
// per device, generated once and stored), installs the bond-store policy
// and the pairing listener, and arms the gate. After
// ble_backend::start(). Idempotent.
void start();

// Current passkey (0..999999).
uint32_t passkey();

// GET/POST /dashauth on the WiFi httpd. Never routed over BLE.
void register_endpoints(void *httpd_handle);

}  // namespace dash_auth

#endif  // CONFIG_NBP_BLE_HTTPD
