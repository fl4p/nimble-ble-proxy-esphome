// Host test for the BLE dashboard pairing gate policy (dash_auth_policy.h).
//
//   c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
//       -I components/ble_httpd \
//       components/ble_httpd/host_test/test_dash_auth_policy.cpp -o /tmp/t && /tmp/t

#include "dash_auth_policy.h"

#include <cstdio>

using namespace dash_auth;

static int g_fail = 0;

static void check(const char *what, bool ok) {
  if (!ok) ++g_fail;
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

// Core spec Vol 3 Part H Table 2.8, Secure Connections column, responder
// DisplayOnly: is the pairing method authenticated (passkey entry)?
static bool spec_sc_passkey_vs_display_only(uint8_t initiator_io) {
  switch (initiator_io) {
    case kIoKeyboardOnly:
    case kIoKeyboardDisplay:
      return true;  // responder displays, initiator inputs
    default:
      return false;  // DisplayOnly, DisplayYesNo, NoInputNoOutput: Just Works
  }
}

static PairReq req(uint8_t io, uint8_t auth, uint8_t oob = 0,
                   uint8_t key = 16) {
  return PairReq{io, oob, auth, key};
}

int main() {
  // Parser.
  {
    const uint8_t pdu[7] = {0x01, 0x04, 0x00, 0x2d, 0x10, 0x0b, 0x0b};
    PairReq r{};
    check("parse pair req", parse_pair_req(pdu, 7, &r) && r.io_cap == 4 &&
                                r.oob == 0 && r.authreq == 0x2d &&
                                r.max_key == 16);
    check("parse rejects short", !parse_pair_req(pdu, 6, &r));
    const uint8_t rsp[7] = {0x02, 0x04, 0x00, 0x2d, 0x10, 0x0b, 0x0b};
    check("parse rejects other opcode", !parse_pair_req(rsp, 7, &r));
    check("parse rejects null", !parse_pair_req(nullptr, 7, &r));
  }

  // Every IO capability (incl. reserved values) with SC + MITM: allowed
  // exactly where the spec selects passkey entry.
  {
    bool ok = true;
    for (int io = 0; io < 256; ++io) {
      Verdict v = judge(req(static_cast<uint8_t>(io),
                            kAuthSc | kAuthMitm | kAuthBond),
                        false, false);
      bool want = io <= 4 && spec_sc_passkey_vs_display_only(
                                 static_cast<uint8_t>(io));
      if ((v == Verdict::Allow) != want) ok = false;
      if (!want && v != Verdict::IoCap) ok = false;
    }
    check("io cap table matches spec (SC, responder DisplayOnly)", ok);
  }
  // The peer's MITM bit does not matter: ours selects the method.
  check("allow without peer MITM bit",
        judge(req(kIoKeyboardDisplay, kAuthSc | kAuthBond), false, false) ==
            Verdict::Allow);
  check("allow without peer bond bit",
        judge(req(kIoKeyboardOnly, kAuthSc), false, false) == Verdict::Allow);

  // Legacy pairing is refused whatever the IO capabilities.
  {
    bool ok = true;
    for (int io = 0; io <= 4; ++io) {
      if (judge(req(static_cast<uint8_t>(io), kAuthMitm | kAuthBond), false,
                false) != Verdict::Legacy) {
        ok = false;
      }
    }
    check("legacy refused for every io cap", ok);
  }
  check("oob refused",
        judge(req(kIoKeyboardDisplay, kAuthSc | kAuthMitm, 1), false,
              false) == Verdict::Oob);
  check("short key refused",
        judge(req(kIoKeyboardDisplay, kAuthSc | kAuthMitm, 0, 7), false,
              false) == Verdict::KeySize &&
            judge(req(kIoKeyboardDisplay, kAuthSc | kAuthMitm, 0, 15), false,
                  false) == Verdict::KeySize);
  // Lock and busy win over an otherwise valid request.
  const PairReq good = req(kIoKeyboardDisplay, kAuthSc | kAuthMitm | kAuthBond);
  check("locked refused", judge(good, false, true) == Verdict::Locked);
  check("busy refused", judge(good, true, false) == Verdict::Busy);
  check("locked beats busy", judge(good, true, true) == Verdict::Locked);
  check("good allowed", judge(good, false, false) == Verdict::Allow);

  // Lockout schedule.
  check("free attempts", lockout_secs(0) == 0 && lockout_secs(1) == 0 &&
                             lockout_secs(kFreeFails) == 0);
  check("first step", lockout_secs(kFreeFails + 1) == kLockoutBaseS);
  check("doubles", lockout_secs(kFreeFails + 2) == 2 * kLockoutBaseS &&
                       lockout_secs(kFreeFails + 3) == 4 * kLockoutBaseS);
  {
    bool mono = true;
    uint32_t prev = 0;
    for (uint32_t f = 0; f < 100000; ++f) {
      uint32_t s = lockout_secs(f);
      if (s < prev || s > kLockoutMaxS) mono = false;
      prev = s;
    }
    check("monotonic and capped", mono);
  }
  check("far tail capped", lockout_secs(0xFFFFFFFFu) == kLockoutMaxS &&
                               lockout_secs(1000000) == kLockoutMaxS);
  check("left counts down",
        lockout_left(kFreeFails + 1, 100, 100) == kLockoutBaseS &&
            lockout_left(kFreeFails + 1, 100, 110) == kLockoutBaseS - 10 &&
            lockout_left(kFreeFails + 1, 100, 100 + kLockoutBaseS) == 0 &&
            lockout_left(kFreeFails + 1, 100, 100000) == 0);
  check("left with clock behind last fail stays locked",
        lockout_left(kFreeFails + 1, 100, 50) == kLockoutBaseS);
  check("left zero while free", lockout_left(kFreeFails, 100, 100) == 0);

  // Bond store overflow.
  check("dashboard bond never evicts",
        on_overflow(ObjClass::Sec, true) == StoreAction::Refuse);
  check("central bond keeps round robin",
        on_overflow(ObjClass::Sec, false) == StoreAction::EvictOldest);
  check("cccd never evicts", on_overflow(ObjClass::Cccd, true) ==
                                     StoreAction::Refuse &&
                                 on_overflow(ObjClass::Cccd, false) ==
                                     StoreAction::Refuse);

  // Passkey parser.
  {
    uint32_t v = 7;
    check("passkey 6 digits", parse_passkey("123456", &v) && v == 123456);
    check("passkey leading zeros", parse_passkey("000042", &v) && v == 42);
    check("passkey all zeros", parse_passkey("000000", &v) && v == 0);
    check("passkey max", parse_passkey("999999", &v) && v == 999999);
    check("passkey query terminator", parse_passkey("654321&x=1", &v) &&
                                          v == 654321);
    v = 7;
    check("passkey rejects 5 digits", !parse_passkey("12345", &v) && v == 7);
    check("passkey rejects 7 digits", !parse_passkey("1234567", &v) && v == 7);
    check("passkey rejects sign", !parse_passkey("-12345", &v) && v == 7);
    check("passkey rejects space", !parse_passkey("12 456", &v) && v == 7);
    check("passkey rejects empty", !parse_passkey("", &v) && v == 7);
    check("passkey rejects null", !parse_passkey(nullptr, &v) && v == 7);
  }

  std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "ALL PASS", g_fail);
  return g_fail ? 1 : 0;
}
