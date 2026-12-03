// Host test for the mDNS reflector core (mdnsr_core.h).
//
//   c++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
//       -I components/mdns_reflector components/mdns_reflector/mdnsr_core.cpp \
//       components/mdns_reflector/host_test/test_mdnsr_core.cpp -o /tmp/t && /tmp/t

#include "mdnsr_core.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mdnsr;

static int g_fail = 0;
static int g_pass = 0;

static void check(const char *what, bool ok) {
  if (!ok) {
    ++g_fail;
    std::printf("FAIL %s\n", what);
  } else {
    ++g_pass;
    std::printf("PASS %s\n", what);
  }
}

// ── packet builder ─────────────────────────────────────────────────────

struct Pkt {
  std::vector<uint8_t> b;
  size_t pos() const { return b.size(); }
  Pkt &u8(uint8_t v) { b.push_back(v); return *this; }
  Pkt &u16(uint16_t v) { u8(v >> 8); return u8(v & 0xff); }
  Pkt &u32(uint32_t v) { u16(v >> 16); return u16(v & 0xffff); }
  Pkt &hdr(uint16_t flags, uint16_t qd, uint16_t an, uint16_t ns, uint16_t ar) {
    return u16(0).u16(flags).u16(qd).u16(an).u16(ns).u16(ar);
  }
  // Labels, then a pointer to `ptr` (>= 0) or the root byte.
  Pkt &name(std::initializer_list<const char *> labels, int ptr = -1) {
    for (const char *l : labels) {
      u8(static_cast<uint8_t>(std::strlen(l)));
      for (const char *c = l; *c; ++c) u8(static_cast<uint8_t>(*c));
    }
    if (ptr >= 0) return u16(static_cast<uint16_t>(0xC000 | ptr));
    return u8(0);
  }
  // Fixed part of an RR; returns the offset of rdlength for patching.
  size_t rr(uint16_t type, uint16_t cls, uint32_t ttl) {
    u16(type).u16(cls).u32(ttl);
    const size_t at = pos();
    u16(0);
    return at;
  }
  void set_rdlen(size_t at) {
    const size_t l = pos() - at - 2;
    b[at] = static_cast<uint8_t>(l >> 8);
    b[at + 1] = static_cast<uint8_t>(l & 0xff);
  }
};

constexpr uint16_t A = 1, PTR = 12, TXT = 16, AAAA = 28, SRV = 33, ANY = 255;
const char *kUuid = "1b2c3d4e5f60718293a4b5c6d7e8f901";

// What the lab HA announces: PTR in the answer section; SRV, TXT, A, AAAA
// as additionals (python-zeroconf layout), names compressed.
static Pkt ha_response(uint32_t srv_ttl = 120, uint16_t flags = 0x8400) {
  Pkt p;
  p.hdr(flags, 0, 1, 0, 4);
  const int svc = static_cast<int>(p.pos());
  p.name({"_home-assistant", "_tcp", "local"});
  const int local = svc + 1 + 15 + 1 + 4;
  size_t rl = p.rr(PTR, 1, 4500);
  const int inst = static_cast<int>(p.pos());
  p.name({"caravan"}, svc);
  p.set_rdlen(rl);
  p.name({}, inst);
  rl = p.rr(SRV, 0x8001, srv_ttl);
  p.u16(0).u16(0).u16(80);
  const int host = static_cast<int>(p.pos());
  p.name({kUuid}, local);
  p.set_rdlen(rl);
  p.name({}, inst);
  rl = p.rr(TXT, 0x8001, 4500);
  for (const char *kv : {"location_name=Caravan", "uuid=1b2c3d4e",
                         "version=2026.11.3",
                         "internal_url=http://192.168.1.200:80",
                         "base_url=http://192.168.1.200:80"}) {
    p.u8(static_cast<uint8_t>(std::strlen(kv)));
    for (const char *c = kv; *c; ++c) p.u8(static_cast<uint8_t>(*c));
  }
  p.set_rdlen(rl);
  p.name({}, host);
  rl = p.rr(A, 0x8001, 120);
  p.u8(192).u8(168).u8(1).u8(200);
  p.set_rdlen(rl);
  p.name({}, host);
  rl = p.rr(AAAA, 0x8001, 120);
  for (int i = 0; i < 16; ++i) p.u8(i == 0 ? 0xfe : (i == 1 ? 0x80 : i));
  p.set_rdlen(rl);
  return p;
}

// mdns_query_ptr("_home-assistant", "_tcp") from IDF mdns 1.11.1: id 0,
// flags 0, one PTR question, class IN without QU (PTR queries are
// MDNS_QUERY_MULTICAST, mdns_querier.c:865).
static Pkt idf_query_ptr(uint16_t cls = 0x0001) {
  Pkt p;
  p.hdr(0, 1, 0, 0, 0);
  p.name({"_home-assistant", "_tcp", "local"});
  p.u16(PTR).u16(cls);
  return p;
}

static Pkt query(std::initializer_list<const char *> labels, uint16_t type,
                 uint16_t cls = 0x8001) {
  Pkt p;
  p.hdr(0, 1, 0, 0, 0);
  p.name(labels);
  p.u16(type).u16(cls);
  return p;
}

static Pkt a_response(const char *host, uint32_t ttl = 120) {
  Pkt p;
  p.hdr(0x8400, 0, 1, 0, 0);
  p.name({host, "local"});
  size_t rl = p.rr(A, 0x8001, ttl);
  p.u8(192).u8(168).u8(1).u8(200);
  p.set_rdlen(rl);
  return p;
}

static Filter make_filter() {
  Filter f;
  f.set_allow("_home-assistant._tcp.local");
  f.set_rate(20);
  return f;
}

static Reason run(Filter &f, Dir d, Pkt p, uint64_t now_ms = 1000) {
  return f.process(d, p.b.data(), p.b.size(), now_ms);
}

// ── read_name ──────────────────────────────────────────────────────────

static void test_read_name() {
  uint8_t out[kMaxWireName];
  size_t ol = 0, next = 0;
  {
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.name({"a", "local"});
    const size_t second = p.pos();
    p.name({"b"}, 12);
    bool ok = read_name(p.b.data(), p.b.size(), second, out, &ol, &next);
    size_t vl = 0, vn = 0;
    check("validate-only (null out) gives length and next",
          read_name(p.b.data(), p.b.size(), second, nullptr, &vl, &vn) &&
              vl == 11 && vn == p.b.size());
    check("compressed name decodes",
          ok && ol == 11 && std::memcmp(out, "\1b\1a\5local", 11) == 0 &&
              next == p.b.size());
  }
  {
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.u16(0xC000 | 12);  // points at itself
    check("pointer to itself rejected",
          !read_name(p.b.data(), p.b.size(), 12, out, &ol, &next));
  }
  {
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.name({"x"}, 16);  // 12: \1x then ptr->16 (forward)
    p.name({"y"}, 12);  // 16: \1y then ptr->12
    check("forward pointer rejected",
          !read_name(p.b.data(), p.b.size(), 12, out, &ol, &next));
    check("two-pointer loop rejected (16->12->16)",
          !read_name(p.b.data(), p.b.size(), 16, out, &ol, &next));
  }
  {
    // Backward pointer whose segment runs into the pointer again:
    // 12: \1a  14: ptr->12. Strictly backward, still a loop.
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.u8(1).u8('a').u16(0xC000 | 12);
    check("backward self-reaching loop rejected",
          !read_name(p.b.data(), p.b.size(), 14, out, &ol, &next));
    check("label then pointer into own label rejected",
          !read_name(p.b.data(), p.b.size(), 12, out, &ol, &next));
  }
  for (int depth : {16, 17}) {
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.name({"x"});
    size_t prev = 12;
    for (int i = 0; i < depth; ++i) {
      const size_t at = p.pos();
      p.u16(static_cast<uint16_t>(0xC000 | prev));
      prev = at;
    }
    const bool ok = read_name(p.b.data(), p.b.size(), prev, out, &ol, &next);
    check(depth == 16 ? "16-pointer chain accepted" : "17-pointer chain rejected",
          depth == 16 ? ok : !ok);
  }
  {
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.name({"local"});
    const std::vector<uint8_t> full = p.b;
    bool all = true;
    for (size_t n = 12; n < full.size(); ++n)
      all &= !read_name(full.data(), n, 12, out, &ol, &next);
    check("every truncated name rejected", all);
    uint8_t half[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xC0};
    check("half pointer rejected",
          !read_name(half, sizeof(half), 12, out, &ol, &next));
  }
  {
    std::string lab63(63, 'a'), lab64(64, 'a');
    Pkt p;
    p.hdr(0, 0, 0, 0, 0);
    p.name({lab63.c_str()});
    check("63-byte label accepted",
          read_name(p.b.data(), p.b.size(), 12, out, &ol, &next) && ol == 65);
    Pkt q;
    q.hdr(0, 0, 0, 0, 0);
    q.u8(64);
    for (int i = 0; i < 64; ++i) q.u8('a');
    q.u8(0);
    check("64-byte label (0x40 type) rejected",
          !read_name(q.b.data(), q.b.size(), 12, out, &ol, &next));
    Pkt r;
    r.hdr(0, 0, 0, 0, 0);
    r.u8(0x80).u8(0);
    check("0x80 label type rejected",
          !read_name(r.b.data(), r.b.size(), 12, out, &ol, &next));
  }
  {
    std::string l63(63, 'a'), l61(61, 'b'), l62(62, 'b');
    Pkt ok255;
    ok255.hdr(0, 0, 0, 0, 0);
    ok255.name({l63.c_str(), l63.c_str(), l63.c_str(), l61.c_str()});
    check("255-byte name accepted",
          read_name(ok255.b.data(), ok255.b.size(), 12, out, &ol, &next) &&
              ol == 255);
    Pkt bad;
    bad.hdr(0, 0, 0, 0, 0);
    bad.name({l63.c_str(), l63.c_str(), l63.c_str(), l62.c_str()});
    check("256-byte name rejected",
          !read_name(bad.b.data(), bad.b.size(), 12, out, &ol, &next));
    // Same overlong name assembled through pointers.
    Pkt viaptr;
    viaptr.hdr(0, 0, 0, 0, 0);
    viaptr.name({l63.c_str(), l63.c_str()});
    const size_t s2 = viaptr.pos();
    viaptr.name({l63.c_str(), l62.c_str()}, 12);
    check("overlong name via pointer rejected",
          !read_name(viaptr.b.data(), viaptr.b.size(), s2, out, &ol, &next));
  }
}

// ── text_to_wire / wire_to_json ────────────────────────────────────────

static void test_text() {
  uint8_t w[64];
  size_t wl = 0;
  check("text_to_wire basic",
        text_to_wire("_a._tcp.local", 13, w, sizeof(w), &wl) && wl == 15 &&
            std::memcmp(w, "\2_a\4_tcp\5local", 15) == 0);
  check("text_to_wire empty label rejected",
        !text_to_wire("a..b", 4, w, sizeof(w), &wl));
  check("text_to_wire trailing dot ok",
        text_to_wire("a.b.", 4, w, sizeof(w), &wl) && wl == 5);
  check("text_to_wire over cap rejected",
        !text_to_wire("abcdef.ghijkl", 13, w, 8, &wl));
  char j[64];
  const uint8_t n[] = {3, 'a', '"', 'b', 2, 0x01, '\\', 5, 'l', 'o', 'c', 'a', 'l', 0};
  wire_to_json(n, sizeof(n), j, sizeof(j));
  check("wire_to_json escapes", std::strcmp(j, "a\\\"b.\\u0001\\\\.local") == 0);
  char u1[] = "_a._tcp%2C+_b._udp", u2[] = "x%2", u3[] = "a%00b", u4[] = "%zz";
  check("url_decode", url_decode(u1) && std::strcmp(u1, "_a._tcp, _b._udp") == 0);
  check("url_decode rejects bad escapes and NUL",
        !url_decode(u2) && !url_decode(u3) && !url_decode(u4));
  char small[6];
  const size_t sl = wire_to_json(n, sizeof(n), small, sizeof(small));
  check("wire_to_json truncates inside cap", sl < sizeof(small) &&
                                                 std::strlen(small) == sl);
}

// ── allowlist ──────────────────────────────────────────────────────────

static void test_allow() {
  Filter f;
  check("allow: plain", f.set_allow("_home-assistant._tcp.local") == nullptr &&
                            f.allow_count() == 1);
  check("allow: .local appended, spaces, dup, trailing comma",
        f.set_allow(" _home-assistant._tcp , _HOME-ASSISTANT._tcp.local., "
                    "_mqtt._tcp,") == nullptr &&
            f.allow_count() == 2);
  size_t l = 0;
  const uint8_t *n = f.allow_name(1, &l);
  check("allow: second entry wire", l == 18 &&
                                        std::memcmp(n, "\5_mqtt\4_tcp\5local", 18) == 0);
  const char *bad[] = {"",
                       " , ",
                       "local",
                       "_x._foo.local",
                       "x._tcp.local",
                       "_x._tcp.y.local",
                       "_a._tcp,_b._tcp,_c._tcp,_d._tcp,_e._tcp",
                       "_a\"._tcp",
                       "_a._tcp.local.local",
                       "_.._tcp"};
  for (const char *b : bad) {
    char what[96];
    std::snprintf(what, sizeof(what), "allow rejects \"%s\", list unchanged", b);
    check(what, f.set_allow(b) != nullptr && f.allow_count() == 2);
  }
  std::string longest = "_" + std::string(62, 'a') + "._tcp";
  check("allow: entry over 64 wire bytes rejected",
        f.set_allow(longest.c_str()) != nullptr);
}

// ── filter ─────────────────────────────────────────────────────────────

static void test_filter() {
  {
    Filter f = make_filter();
    Pkt r = ha_response();
    const std::vector<uint8_t> orig = r.b;
    check("HA response on STA forwarded",
          f.process(Dir::kSta, r.b.data(), r.b.size(), 1000) == kFwdResp);
    check("forwarded response unchanged", r.b == orig);
    const Host *h[kHostMax];
    const size_t nh = f.hosts(1000, h, kHostMax);
    char j[128];
    if (nh) wire_to_json(h[0]->name, h[0]->len, j, sizeof(j));
    check("SRV target learned",
          nh == 1 && std::string(j) == std::string(kUuid) + ".local" &&
              h[0]->expires_s == 1 + 120 && f.learned() == 1);
    check("HA response on AP dropped (direction)",
          run(f, Dir::kAp, ha_response()) == kDropDirection);
    check("A query for learned host forwarded",
          run(f, Dir::kAp, query({kUuid, "local"}, A)) == kFwdQuery);
    check("A response for learned host forwarded",
          run(f, Dir::kSta, a_response(kUuid)) == kFwdResp);
    check("A response for unknown host dropped",
          run(f, Dir::kSta, a_response("printer")) == kDropNoMatch);
    check("A query for unknown host dropped",
          run(f, Dir::kAp, query({"printer", "local"}, A)) == kDropNoMatch);
    check("learned host expires after SRV TTL",
          run(f, Dir::kAp, query({kUuid, "local"}, A), 121000) == kDropNoMatch &&
              run(f, Dir::kAp, query({kUuid, "local"}, A), 120999) == kFwdQuery);
    check("goodbye SRV (ttl 0) forwarded",
          run(f, Dir::kSta, ha_response(0), 2000) == kFwdResp);
    check("goodbye SRV forgets host",
          run(f, Dir::kAp, query({kUuid, "local"}, A), 2000) == kDropNoMatch);
    run(f, Dir::kSta, ha_response(100000), 3000);
    f.hosts(3000, h, kHostMax);
    check("SRV TTL capped", h[0]->expires_s == 3 + kHostTtlCapS);
    f.set_allow("_mqtt._tcp");
    check("allowlist change forgets learned hosts",
          f.hosts(3000, h, kHostMax) == 0 &&
              run(f, Dir::kSta, ha_response()) == kDropNoMatch);
  }
  {
    Filter f = make_filter();
    Pkt learn = ha_response();
    run(f, Dir::kSta, learn);
    Pkt auth;
    auth.hdr(0x8400, 0, 0, 1, 0);
    auth.name({kUuid, "local"});
    size_t rl = auth.rr(A, 1, 120);
    auth.u32(0xC0A801C8);
    auth.set_rdlen(rl);
    check("match only in authority section dropped",
          run(f, Dir::kSta, auth) == kDropNoMatch);
  }
  {
    Filter f = make_filter();
    Pkt q = idf_query_ptr();
    const std::vector<uint8_t> orig = q.b;
    check("IDF mdns_query_ptr query on AP forwarded",
          f.process(Dir::kAp, q.b.data(), q.b.size(), 1000) == kFwdQuery);
    check("QM query forwarded verbatim", q.b == orig);
    check("same query on STA dropped (direction)",
          run(f, Dir::kSta, idf_query_ptr()) == kDropDirection);
    Pkt qu;
    qu.hdr(0, 2, 0, 0, 0);
    qu.name({"_home-assistant", "_tcp", "local"});
    qu.u16(PTR).u16(0x8001);
    qu.name({"caravan"}, 12);
    qu.u16(SRV).u16(0x80FF);
    std::vector<uint8_t> want = qu.b;
    want[12 + 28 + 2] = 0x00;
    want[want.size() - 2] = 0x00;
    check("QU query forwarded",
          f.process(Dir::kAp, qu.b.data(), qu.b.size(), 1000) == kFwdQuery);
    check("QU cleared in every question, rest verbatim", qu.b == want);
    check("instance SRV query forwarded",
          run(f, Dir::kAp, query({"caravan", "_home-assistant", "_tcp", "local"},
                                 SRV)) == kFwdQuery);
    check("case-insensitive match",
          run(f, Dir::kAp, query({"_Home-Assistant", "_TCP", "LOCAL"}, PTR)) ==
              kFwdQuery);
    check("two labels before the service dropped",
          run(f, Dir::kAp, query({"a", "b", "_home-assistant", "_tcp", "local"},
                                 ANY)) == kDropNoMatch);
    check("other service dropped",
          run(f, Dir::kAp, query({"_esphomelib", "_tcp", "local"}, PTR)) ==
              kDropNoMatch);
    check("bare suffix of the service dropped",
          run(f, Dir::kAp, query({"_tcp", "local"}, PTR)) == kDropNoMatch);
    Pkt nomatch = query({"_esphomelib", "_tcp", "local"}, PTR, 0x8001);
    const std::vector<uint8_t> nm = nomatch.b;
    run(f, Dir::kAp, nomatch);
    check("dropped query not modified", nomatch.b == nm);
  }
  {
    Filter f = make_filter();
    check("opcode != 0 dropped",
          run(f, Dir::kAp, [] { Pkt p = idf_query_ptr(); p.b[2] = 0x28; return p; }()) ==
              kDropOpcode);
    check("rcode != 0 dropped",
          run(f, Dir::kSta, ha_response(120, 0x8403)) == kDropOpcode);
    uint8_t shorth[11] = {};
    check("short header malformed",
          f.process(Dir::kAp, shorth, sizeof(shorth), 0) == kDropMalformed &&
              Filter::precheck(Dir::kAp, shorth, sizeof(shorth)) == kDropMalformed);
    Pkt trail = ha_response();
    trail.u8(0);
    check("trailing byte malformed", run(f, Dir::kSta, trail) == kDropMalformed);
    Pkt more = ha_response();
    more.b[11] = 5;  // ARCOUNT one higher than present
    check("record count beyond data malformed",
          run(f, Dir::kSta, more) == kDropMalformed);
    Pkt fewer = ha_response();
    fewer.b[11] = 3;
    check("record count below data malformed (trailing)",
          run(f, Dir::kSta, fewer) == kDropMalformed);
  }
  {
    // Matching PTR first, then a record whose owner loops: whole packet out.
    Filter f = make_filter();
    Pkt p;
    p.hdr(0x8400, 0, 2, 0, 0);
    p.name({"_home-assistant", "_tcp", "local"});
    size_t rl = p.rr(PTR, 1, 4500);
    p.name({"caravan"}, 12);
    p.set_rdlen(rl);
    const size_t loop = p.pos();
    p.u16(static_cast<uint16_t>(0xC000 | loop));
    rl = p.rr(A, 1, 120);
    p.u32(0);
    p.set_rdlen(rl);
    check("pointer loop after a matching record malformed",
          run(f, Dir::kSta, p) == kDropMalformed);
  }
  {
    Filter f = make_filter();
    Pkt p;
    p.hdr(0x8400, 0, 1, 0, 0);
    p.name({"_home-assistant", "_tcp", "local"});
    size_t rl = p.rr(PTR, 1, 4500);
    p.name({"caravan"}, 12);
    p.set_rdlen(rl);
    p.b[rl + 1] = static_cast<uint8_t>(p.b[rl + 1] - 1);  // rdlen 1 short
    p.u8(0);
    check("PTR rdata name past rdlength malformed",
          run(f, Dir::kSta, p) == kDropMalformed);
    Pkt s;
    s.hdr(0x8400, 0, 1, 0, 0);
    s.name({"caravan", "_home-assistant", "_tcp", "local"});
    rl = s.rr(SRV, 1, 120);
    s.u16(0).u16(0);
    s.set_rdlen(rl);
    check("SRV rdata shorter than 7 malformed",
          run(f, Dir::kSta, s) == kDropMalformed);
    // Counts and lengths consistent, but the rdata name overruns rdlength.
    Pkt pr;
    pr.hdr(0x8400, 0, 1, 0, 0);
    pr.name({"_home-assistant", "_tcp", "local"});
    rl = pr.rr(PTR, 1, 4500);
    pr.u8(5).u8('x');
    pr.set_rdlen(rl);
    check("PTR rdata label beyond rdlength malformed",
          run(f, Dir::kSta, pr) == kDropMalformed);
    Pkt sr;
    sr.hdr(0x8400, 0, 1, 0, 0);
    sr.name({"caravan", "_home-assistant", "_tcp", "local"});
    rl = sr.rr(SRV, 1, 120);
    sr.u16(0).u16(0).u16(80).u8(9).u8('h');
    sr.set_rdlen(rl);
    check("SRV target beyond rdlength malformed",
          run(f, Dir::kSta, sr) == kDropMalformed);
  }
  {
    // Every prefix of a forwardable response is dropped.
    Filter f = make_filter();
    f.set_rate(60000);
    const Pkt full = ha_response();
    bool none = true;
    for (size_t n = 0; n < full.b.size(); ++n) {
      std::vector<uint8_t> c(full.b.begin(), full.b.begin() + n);
      if (f.process(Dir::kSta, c.data(), c.size(), 1000) == kFwdResp) none = false;
    }
    check("every truncation of the HA response dropped", none);
    const Pkt q = idf_query_ptr();
    for (size_t n = 0; n < q.b.size(); ++n) {
      std::vector<uint8_t> c(q.b.begin(), q.b.begin() + n);
      if (f.process(Dir::kAp, c.data(), c.size(), 1000) == kFwdQuery) none = false;
    }
    check("every truncation of the IDF query dropped", none);
  }
  {
    Filter f = make_filter();
    int fwd = 0;
    for (int i = 0; i < 25; ++i)
      if (run(f, Dir::kAp, idf_query_ptr(), 5000) == kFwdQuery) ++fwd;
    check("rate: 20 of 25 in one instant", fwd == 20);
    check("rate: other direction independent",
          run(f, Dir::kSta, ha_response(), 5000) == kFwdResp);
    check("rate: 49 ms later still empty",
          run(f, Dir::kAp, idf_query_ptr(), 5049) == kDropRate);
    check("rate: one token after 50 ms",
          run(f, Dir::kAp, idf_query_ptr(), 5099) == kFwdQuery &&
              run(f, Dir::kAp, idf_query_ptr(), 5099) == kDropRate);
    fwd = 0;
    for (int i = 0; i < 25; ++i)
      if (run(f, Dir::kAp, idf_query_ptr(), 7000) == kFwdQuery) ++fwd;
    check("rate: full burst again after 1 s", fwd == 20);
    {
      Filter g = make_filter();
      g.set_rate(1);
      Pkt a = ha_response();
      const bool first = g.process(Dir::kSta, a.b.data(), a.b.size(), 0) == kFwdResp;
      g.set_allow("_home-assistant._tcp");  // forgets the learned host
      Pkt b = ha_response();
      const bool limited = g.process(Dir::kSta, b.b.data(), b.b.size(), 10) == kDropRate;
      const Host *h[kHostMax];
      check("rate-limited response not learned",
            first && limited && g.hosts(10, h, kHostMax) == 0);
    }
  }
  {
    Filter f = make_filter();
    f.set_rate(1000);
    char host[16];
    for (int i = 0; i < 9; ++i) {
      std::snprintf(host, sizeof(host), "h%d", i);
      Pkt p;
      p.hdr(0x8400, 0, 1, 0, 0);
      p.name({"i", "_home-assistant", "_tcp", "local"});
      size_t rl = p.rr(SRV, 0x8001, 100 + i);
      p.u16(0).u16(0).u16(80);
      p.name({host, "local"});
      p.set_rdlen(rl);
      run(f, Dir::kSta, p, 1000);
    }
    const Host *h[kHostMax];
    check("learn table full: 8 kept, 1 eviction counted",
          f.hosts(1000, h, kHostMax) == kHostMax && f.learn_full() == 1 &&
              f.learned() == 9);
    check("eviction took the soonest-expiring host",
          run(f, Dir::kAp, query({"h0", "local"}, A)) == kDropNoMatch &&
              run(f, Dir::kAp, query({"h8", "local"}, A)) == kFwdQuery &&
              run(f, Dir::kAp, query({"h1", "local"}, A)) == kFwdQuery);
    std::string longh(20, 'z');  // <z>.<z>.local: not <label>.local
    Pkt p;
    p.hdr(0x8400, 0, 1, 0, 0);
    p.name({"i", "_home-assistant", "_tcp", "local"});
    size_t rl = p.rr(SRV, 0x8001, 100);
    p.u16(0).u16(0).u16(80);
    p.name({longh.c_str(), longh.c_str(), "local"});
    p.set_rdlen(rl);
    check("multi-label SRV target forwarded, not learned",
          run(f, Dir::kSta, p) == kFwdResp && f.learn_full() == 1 &&
              f.learn_skip() == 1 && f.learned() == 9);
    Pkt ps;
    ps.hdr(0x8400, 0, 1, 0, 0);
    ps.name({"_home-assistant", "_tcp", "local"});
    rl = ps.rr(SRV, 0x8001, 100);
    ps.u16(0).u16(0).u16(80);
    ps.name({"svc-owned", "local"});
    ps.set_rdlen(rl);
    run(f, Dir::kSta, ps);
    check("SRV owned by the service name (not an instance) not learned",
          run(f, Dir::kAp, query({"svc-owned", "local"}, A)) == kDropNoMatch);
  }
  {
    // SRV targets that would widen the allowlist are not learned.
    Filter f = make_filter();
    auto srv_to = [](std::initializer_list<const char *> target) {
      Pkt p;
      p.hdr(0x8400, 0, 1, 0, 0);
      p.name({"x", "_home-assistant", "_tcp", "local"});
      size_t rl = p.rr(SRV, 0x8001, 120);
      p.u16(0).u16(0).u16(80);
      p.name(target);
      p.set_rdlen(rl);
      return p;
    };
    check("SRV target _airplay._tcp.local forwarded, not learned",
          run(f, Dir::kSta, srv_to({"_airplay", "_tcp", "local"})) == kFwdResp &&
              run(f, Dir::kAp, query({"_airplay", "_tcp", "local"}, PTR)) ==
                  kDropNoMatch);
    check("SRV target _x.local not learned",
          run(f, Dir::kSta, srv_to({"_x", "local"})) == kFwdResp &&
              run(f, Dir::kAp, query({"_x", "local"}, A)) == kDropNoMatch);
    check("SRV target root not learned",
          run(f, Dir::kSta, srv_to({})) == kFwdResp && f.learn_skip() == 3);
    Pkt opt;  // only an OPT record (owner root)
    opt.hdr(0x8400, 0, 0, 0, 1);
    opt.u8(0);
    opt.u16(41).u16(1440).u32(0).u16(0);
    check("OPT-only response dropped (root never learned)",
          run(f, Dir::kSta, opt) == kDropNoMatch);
    const Host *h[kHostMax];
    check("nothing learned from those", f.hosts(1000, h, kHostMax) == 0);
  }
  {
    // rdata names of other types are validated too.
    Filter f = make_filter();
    f.set_rate(60000);
    auto with_rr = [](uint16_t type, const std::vector<uint8_t> &rd) {
      Pkt p;
      p.hdr(0x8400, 0, 2, 0, 0);
      p.name({"_home-assistant", "_tcp", "local"});  // 12
      size_t rl = p.rr(PTR, 1, 4500);
      p.name({"caravan"}, 12);
      p.set_rdlen(rl);
      p.name({"h", "local"});
      rl = p.rr(type, 1, 120);
      const size_t at = p.pos();
      for (uint8_t b : rd) p.u8(b);
      // Patch self-pointer placeholders (0xC0 0xFF) to this rdata start.
      for (size_t i = at; i + 1 < p.pos(); ++i)
        if (p.b[i] == 0xC0 && p.b[i + 1] == 0xFF) {
          p.b[i] = static_cast<uint8_t>(0xC0 | at >> 8);
          p.b[i + 1] = static_cast<uint8_t>(at & 0xff);
        }
      p.set_rdlen(rl);
      return p;
    };
    const std::vector<uint8_t> ok_nsec = {0xC0, 12, 0, 5, 0x40, 0, 0, 0, 8};
    check("NSEC with a valid next name accepted",
          run(f, Dir::kSta, with_rr(47, ok_nsec)) == kFwdResp);
    check("NSEC next name pointing to itself malformed",
          run(f, Dir::kSta, with_rr(47, {0xC0, 0xFF, 0, 1, 0x40})) == kDropMalformed);
    check("NSEC next name running past rdlength malformed",
          run(f, Dir::kSta, with_rr(47, {9, 'a'})) == kDropMalformed);
    check("CNAME rdata with a trailing byte malformed",
          run(f, Dir::kSta, with_rr(5, {1, 'a', 0, 0})) == kDropMalformed);
    check("CNAME rdata exact accepted",
          run(f, Dir::kSta, with_rr(5, {1, 'a', 0})) == kFwdResp);
    check("MX rdata too short malformed",
          run(f, Dir::kSta, with_rr(15, {0, 10})) == kDropMalformed);
    std::vector<uint8_t> soa = {0xC0, 12, 0xC0, 12};
    soa.resize(soa.size() + 20, 0);
    check("SOA two names + 20 bytes accepted",
          run(f, Dir::kSta, with_rr(6, soa)) == kFwdResp);
    soa.pop_back();
    check("SOA 19 trailing bytes malformed",
          run(f, Dir::kSta, with_rr(6, soa)) == kDropMalformed);
    check("TXT rdata opaque accepted",
          run(f, Dir::kSta, with_rr(TXT, {3, 'a', '=', 'b'})) == kFwdResp);
  }
  {
    Filter f = make_filter();
    Pkt q;
    q.hdr(0, 1, 0, 0, 0);
    q.u16(0xC000);  // pointer into the header
    q.u16(PTR).u16(1);
    check("question name pointing into the header malformed",
          run(f, Dir::kAp, q) == kDropMalformed);
    uint8_t out[kMaxWireName];
    size_t ol = 0, nx = 0;
    const uint8_t hp[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 11};
    check("read_name: pointer to offset 11 rejected",
          !read_name(hp, sizeof(hp), 12, out, &ol, &nx));
  }
  {
    auto u = [](const char *s) {
      return valid_utf8(reinterpret_cast<const uint8_t *>(s), std::strlen(s));
    };
    check("utf8: ascii, 2/3/4-byte ok",
          u("abc") && u("K\xc3\xbc" "che") && u("\xe2\x82\xac") &&
              u("\xf0\x9f\x98\x80"));
    check("utf8: overlong, surrogate, >U+10FFFF, truncated, stray rejected",
          !u("\xc0\xaf") && !u("\xe0\x80\xaf") && !u("\xed\xa0\x80") &&
              !u("\xf4\x90\x80\x80") && !u("a\xc3") && !u("\x80") &&
              !u("\xe2\x82"));
  }
  {
    // Deterministic fuzz: byte flips of valid packets and random packets.
    // Never crashes (run under ASan/UBSan); random bytes never forward.
    Filter f = make_filter();
    f.set_rate(60000);
    uint32_t s = 12345;
    auto rnd = [&s] { s = s * 1103515245u + 12345u; return s >> 8; };
    int rnd_fwd = 0;
    for (int i = 0; i < 200000; ++i) {
      std::vector<uint8_t> b(rnd() % 600);
      for (auto &c : b) c = static_cast<uint8_t>(rnd());
      if (b.size() >= 4) b[2] = static_cast<uint8_t>(b[2] & 0x87);  // opcode 0
      if (b.size() >= 4) b[3] &= 0xF0;  // rcode 0
      const Dir d = (i & 1) ? Dir::kSta : Dir::kAp;
      const Reason r = f.process(d, b.data(), b.size(), 1000);
      if (r == kFwdQuery || r == kFwdResp) ++rnd_fwd;
    }
    char what[64];
    std::snprintf(what, sizeof(what), "200k random packets: %d forwarded", rnd_fwd);
    check(what, rnd_fwd == 0);
    int flips = 0;
    const Pkt base = ha_response();
    for (size_t i = 0; i < base.b.size(); ++i)
      for (int bit = 0; bit < 8; ++bit) {
        std::vector<uint8_t> b = base.b;
        b[i] = static_cast<uint8_t>(b[i] ^ (1 << bit));
        f.process(Dir::kSta, b.data(), b.size(), 1000);
        ++flips;
      }
    std::snprintf(what, sizeof(what), "%d single-bit flips of the HA response: no crash",
                  flips);
    check(what, true);
  }
}

// ── JSON writer ────────────────────────────────────────────────────────

static bool string_sink(void *ctx, const char *d, size_t l) {
  static_cast<std::string *>(ctx)->append(d, l);
  return true;
}

static void test_json() {
  {
    // The /mdns?query= header that came out as `"result \o{` on the device
    // (a 27-byte printf result in a 24-byte scratch buffer).
    std::string got;
    JsonOut o(&string_sink, &got);
    o.str("{\"service\":");
    o.jstr("_home-assistant", 15);
    o.str(",\"proto\":");
    o.jstr("_tcp", 4);
    o.str(",\"ms\":");
    o.num(3000);
    o.str(",\"took_ms\":");
    o.num(3075);
    o.str(",\"results\":[");
    o.str("]}");
    o.flush();
    check("query header exact",
          got == "{\"service\":\"_home-assistant\",\"proto\":\"_tcp\",\"ms\":3000,"
                 "\"took_ms\":3075,\"results\":[]}");
  }
  {
    // Literals longer than any scratch buffer and than the chunk buffer.
    std::string lit(600, 'x');
    for (size_t i = 0; i < lit.size(); i += 10) lit[i] = '0' + (i / 10) % 10;
    std::string got;
    JsonOut o(&string_sink, &got);
    o.str(",\"took_ms\":");
    o.str(lit.c_str());
    o.flush();
    check("long literals intact", got == ",\"took_ms\":" + lit);
  }
  {
    std::string got;
    JsonOut o(&string_sink, &got);
    o.num(0);
    o.put(",", 1);
    o.num(4294967295ul);
    o.put(",", 1);
    o.num(ULONG_MAX);
    o.flush();
    check("num 0, UINT32_MAX, ULONG_MAX",
          got == "0,4294967295," + std::to_string(ULONG_MAX));
  }
  {
    // Every length across several buffer boundaries, mixed with escapes:
    // output equals the independently built expectation.
    bool all = true;
    for (size_t n = 0; n < 700; n += 7) {
      std::string got, want = "[";
      JsonOut o(&string_sink, &got);
      o.str("[");
      for (size_t i = 0; i < n; ++i) {
        const char c = static_cast<char>("ab\"\\\x01z"[i % 6]);
        o.jstr(&c, 1);
        want += c == '"' ? "\"\\\"\"" : c == '\\' ? "\"\\\\\"" : c == 1 ? "\"\\u0001\"" :
                std::string("\"") + c + "\"";
        o.num(i);
        want += std::to_string(i);
      }
      o.str("]");
      want += "]";
      o.flush();
      all &= got == want;
    }
    check("chunked output equals expectation at every length", all);
  }
  {
    std::string got;
    JsonOut o(&string_sink, &got);
    const char bin[] = {'a', static_cast<char>(0xff), 'b'};
    o.jstr(bin, 3);
    o.jstr("K\xc3\xbc" "che", 6);
    o.flush();
    check("jstr: invalid UTF-8 escaped, valid UTF-8 raw",
          got == "\"a\\u00ffb\"\"K\xc3\xbc" "che\"");
  }
  {
    int calls = 0;
    auto fail = [](void *ctx, const char *, size_t) {
      ++*static_cast<int *>(ctx);
      return false;
    };
    JsonOut o(fail, &calls);
    for (int i = 0; i < 2000; ++i) o.str("x");
    o.flush();
    check("sink failure: no further sink calls", !o.ok() && calls == 1);
  }
  {
    // GET /mdns keys: counters must not collide with each other or with
    // the config/state keys around them.
    const char *fixed[] = {"enabled", "active", "rate", "allow", "hosts",
                           "learned", "learn_full", "learn_skip", "rx_ap",
                           "rx_sta"};
    bool uniq = true;
    for (int a = 0; a < kReasonCount; ++a) {
      const char *na = reason_name(static_cast<Reason>(a));
      for (int b = a + 1; b < kReasonCount; ++b)
        uniq &= std::strcmp(na, reason_name(static_cast<Reason>(b))) != 0;
      for (const char *f : fixed) uniq &= std::strcmp(na, f) != 0;
    }
    check("GET /mdns keys unique (counter names vs state keys)", uniq);
  }
}

int main() {
  test_read_name();
  test_text();
  test_allow();
  test_filter();
  test_json();
  std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
