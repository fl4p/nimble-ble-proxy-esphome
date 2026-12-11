// Pure decision logic of the BLE dashboard pairing gate (dash_auth.cpp).
// No IDF or NimBLE dependency, so host_test/test_dash_auth_policy.cpp can
// exercise it. Values mirror the Bluetooth Core spec Vol 3 Part H 3.5.1.
#pragma once

#include <cstddef>
#include <cstdint>

namespace dash_auth {

constexpr uint8_t kOpPairReq = 0x01;
constexpr uint8_t kIoDisplayOnly = 0x00;
constexpr uint8_t kIoDisplayYesNo = 0x01;
constexpr uint8_t kIoKeyboardOnly = 0x02;
constexpr uint8_t kIoNoInputOutput = 0x03;
constexpr uint8_t kIoKeyboardDisplay = 0x04;
constexpr uint8_t kAuthBond = 0x01;
constexpr uint8_t kAuthMitm = 0x04;
constexpr uint8_t kAuthSc = 0x08;

// Free failed attempts before the lockout starts, its first step and cap.
constexpr uint32_t kFreeFails = 3;
constexpr uint32_t kLockoutBaseS = 30;
constexpr uint32_t kLockoutMaxS = 3600;
// A pairing with no outcome after this long counts as failed.
constexpr uint32_t kPairStaleS = 40;

struct PairReq {
  uint8_t io_cap;
  uint8_t oob;
  uint8_t authreq;
  uint8_t max_key;
};

// Pairing Request PDU (opcode + 6 bytes). False for any other PDU.
inline bool parse_pair_req(const uint8_t *pdu, size_t len, PairReq *out) {
  if (pdu == nullptr || len < 7 || pdu[0] != kOpPairReq) return false;
  out->io_cap = pdu[1];
  out->oob = pdu[2];
  out->authreq = pdu[3];
  out->max_key = pdu[4];
  return true;
}

enum class Verdict : uint8_t {
  Allow,    // SC passkey entry, the device displays, the central types
  Locked,   // too many failed attempts, backoff running
  Busy,     // another dashboard pairing is in progress
  Legacy,   // central does not offer Secure Connections
  IoCap,    // the IO capabilities would select Just Works
  Oob,      // central claims OOB data, which the device has none of
  KeySize,  // central offers less than a 128-bit key
};

inline const char *verdict_name(Verdict v) {
  switch (v) {
    case Verdict::Allow: return "allow";
    case Verdict::Locked: return "locked";
    case Verdict::Busy: return "busy";
    case Verdict::Legacy: return "legacy";
    case Verdict::IoCap: return "iocap";
    case Verdict::Oob: return "oob";
    case Verdict::KeySize: return "keysize";
  }
  return "?";
}

// The device answers as DisplayOnly with MITM, bonding and SC set. With SC
// both ways, passkey entry (device displays) is selected only for a
// KeyboardOnly or KeyboardDisplay initiator; every other IO capability
// gives Just Works, which is refused here, not left to the ATT layer, so
// an unauthenticated bond never reaches the bond store.
inline Verdict judge(const PairReq &r, bool busy, bool locked) {
  if (locked) return Verdict::Locked;
  if (busy) return Verdict::Busy;
  if (!(r.authreq & kAuthSc)) return Verdict::Legacy;
  if (r.oob != 0) return Verdict::Oob;
  if (r.io_cap != kIoKeyboardOnly && r.io_cap != kIoKeyboardDisplay) {
    return Verdict::IoCap;
  }
  if (r.max_key < 16) return Verdict::KeySize;
  return Verdict::Allow;
}

// Backoff after `fails` consecutive failed attempts: 0 for the first
// kFreeFails, then kLockoutBaseS doubling per failure up to kLockoutMaxS.
inline uint32_t lockout_secs(uint32_t fails) {
  if (fails <= kFreeFails) return 0;
  uint32_t steps = fails - kFreeFails - 1;
  if (steps >= 8) return kLockoutMaxS;
  uint32_t s = kLockoutBaseS << steps;
  return s < kLockoutMaxS ? s : kLockoutMaxS;
}

// Seconds of lockout left at `now_s` (0 = not locked).
inline uint32_t lockout_left(uint32_t fails, uint32_t last_fail_s,
                             uint32_t now_s) {
  uint32_t l = lockout_secs(fails);
  if (l == 0 || now_s < last_fail_s) return l;
  uint32_t el = now_s - last_fail_s;
  return el >= l ? 0 : l - el;
}

// What to do when the bond store is full and NimBLE wants to write a new
// entry (BLE_STORE_EVENT_OVERFLOW).
enum class ObjClass : uint8_t { Sec, Cccd, Other };
enum class StoreAction : uint8_t {
  EvictOldest,  // NimBLE's default (ble_store_util_status_rr)
  Refuse,       // write fails, nothing is deleted
};

// A dashboard central (we are the peripheral) never evicts a bond: its
// keys are just not stored. A CCCD never evicts a bond either. Central-
// side bonds keep NimBLE's round robin.
inline StoreAction on_overflow(ObjClass c, bool peer_is_dashboard) {
  if (c == ObjClass::Cccd) return StoreAction::Refuse;
  if (c == ObjClass::Sec && peer_is_dashboard) return StoreAction::Refuse;
  return StoreAction::EvictOldest;
}

// Exactly six decimal digits ("000000".."999999"), terminated by NUL or
// '&' (query-string value).
inline bool parse_passkey(const char *s, uint32_t *out) {
  if (s == nullptr) return false;
  uint32_t v = 0;
  for (int i = 0; i < 6; ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10 + static_cast<uint32_t>(s[i] - '0');
  }
  if (s[6] != '\0' && s[6] != '&') return false;
  *out = v;
  return true;
}

}  // namespace dash_auth
