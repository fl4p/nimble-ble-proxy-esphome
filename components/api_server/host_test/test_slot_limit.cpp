// Host test for the runtime slot-limit helpers (include/slot_limit.h).
//
//   c++ -std=c++17 -Wall -Wextra -Werror -I include \
//       components/api_server/host_test/test_slot_limit.cpp -o /tmp/t && /tmp/t

#include "slot_limit.h"

#include <cstdio>

using namespace proxy::slot_limit;

static int g_fail = 0;

static void check(const char *what, bool ok) {
  if (!ok) ++g_fail;
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

static bool parses(const char *s, uint8_t max, uint8_t want) {
  uint8_t v = 0;
  return parse(s, max, &v) == nullptr && v == want;
}

static bool rejects(const char *s, uint8_t max) {
  uint8_t v = 77;
  return parse(s, max, &v) != nullptr && v == 77;
}

int main() {
  check("clamp below 1", clamp(0, 4) == 1 && clamp(-5, 4) == 1);
  check("clamp above max", clamp(5, 4) == 4 && clamp(255, 4) == 4 &&
                               clamp(100000, 4) == 4);
  check("clamp in range", clamp(1, 4) == 1 && clamp(3, 4) == 3 &&
                              clamp(4, 4) == 4);
  // A stored limit from a build with a larger maximum lands on this max.
  check("clamp stored 8 on max 2", clamp(8, 2) == 2);

  check("free under limit", free_count(0, 3) == 3 && free_count(2, 3) == 1);
  check("free at limit", free_count(3, 3) == 0);
  // Lowered below use: nothing offered, never wraps around.
  check("free over limit", free_count(4, 2) == 0 && free_count(255, 1) == 0);

  check("admits under", admits(0, 1) && admits(2, 3));
  check("refuses at", !admits(3, 3) && !admits(1, 1));
  check("refuses over", !admits(4, 2));

  check("parse 1", parses("1", 4, 1));
  check("parse max", parses("4", 4, 4));
  check("parse leading zero", parses("03", 4, 3));
  check("reject 0", rejects("0", 4));
  check("reject max+1", rejects("5", 4));
  check("reject empty", rejects("", 4) && rejects(nullptr, 4));
  check("reject sign", rejects("-1", 4) && rejects("+2", 4));
  check("reject junk", rejects("2x", 4) && rejects(" 2", 4) && rejects("2.0", 4));
  check("reject huge", rejects("99999999999999999999", 4));

  // Monotonicity: as use grows the free count never rises, admission
  // never returns once refused.
  bool mono = true;
  for (uint8_t limit = 1; limit <= 8; ++limit) {
    uint8_t prev = 255;
    bool refused = false;
    for (unsigned used = 0; used <= 20; ++used) {
      const uint8_t f = free_count(static_cast<uint8_t>(used), limit);
      if (f > prev) mono = false;
      prev = f;
      const bool a = admits(static_cast<uint8_t>(used), limit);
      if (refused && a) mono = false;
      if (!a) refused = true;
      if (a != (f > 0)) mono = false;
    }
  }
  check("monotone in use; admits == free>0", mono);

  std::printf("%s\n", g_fail ? "FAILED" : "ALL PASS");
  return g_fail ? 1 : 0;
}
