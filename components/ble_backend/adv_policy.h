// When to (re)start the device's own peripheral advertising. NimBLE stops a
// legacy connectable advert when a central connects, so something must start
// it again; ble_backend::readvertise() asks this. Pure, host-testable
// (host_test/test_adv_policy.cpp).

#pragma once

#include <cstdint>

namespace ble_backend::adv_policy {

struct State {
  bool allowed;      // user switch on AND not auto-suspended
  bool ready;        // a GATT server is started and its payload is set
  bool quiesced;     // OTA quiesce or BLE powered off
  bool advertising;  // controller is advertising now
  uint8_t conns;     // open connections, every role
  uint8_t max_conns; // BT_NIMBLE_MAX_CONNECTIONS
};

// Connectable advertising needs a free connection (NimBLE refuses it with
// BLE_HS_ENOMEM otherwise).
constexpr bool should_start(const State &s) {
  return s.allowed && s.ready && !s.quiesced && !s.advertising &&
         s.conns < s.max_conns;
}

}  // namespace ble_backend::adv_policy
