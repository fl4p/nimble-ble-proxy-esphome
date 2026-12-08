// Host test for the re-advertise policy (adv_policy.h).
//
//   c++ -std=c++17 -Wall -Wextra -Werror -I components/ble_backend \
//       components/ble_backend/host_test/test_adv_policy.cpp -o /tmp/t && /tmp/t

#include "adv_policy.h"

#include <cstdio>

using namespace ble_backend::adv_policy;

static int g_fail = 0;

static void check(const char *what, bool ok) {
  if (!ok) ++g_fail;
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

int main() {
  // 2026-12-08: Wi-Fi down, advertising restored, a central connected and
  // left; the controller was no longer advertising and nothing restarted it.
  const State after_disconnect{true, true, false, false, 0, 5};
  check("restart after a central left", should_start(after_disconnect));

  State s = after_disconnect;
  s.advertising = true;
  check("no start while advertising", !should_start(s));

  s = after_disconnect;
  s.allowed = false;
  check("user switch off or auto-suspended", !should_start(s));

  s = after_disconnect;
  s.ready = false;
  check("no server/payload yet (would lock a partial GATT DB)", !should_start(s));

  s = after_disconnect;
  s.quiesced = true;
  check("OTA quiesce / powered off", !should_start(s));

  s = after_disconnect;
  s.conns = 5;
  check("no free connection", !should_start(s));
  s.conns = 9;
  check("over the limit", !should_start(s));
  s.conns = 4;
  check("one connection free", should_start(s));

  std::printf("%s\n", g_fail ? "FAILED" : "ALL PASS");
  return g_fail ? 1 : 0;
}
