// One-way mDNS reflector core: DNS message validation, allowlist and
// learned-host matching, QU-bit clearing, host learning and the per-direction
// rate limit. Pure C++, no IDF or lwIP dependency (host-tested in
// host_test/test_mdnsr_core.cpp). Not thread-safe: one owner (the lwIP
// tcpip thread on the device).
//
// Names are kept in uncompressed DNS wire form (length-prefixed labels, root
// 0 byte included) and compared case-insensitively.

#pragma once

#include <cstddef>
#include <cstdint>

namespace mdnsr {

constexpr size_t kHdrLen = 12;
constexpr size_t kMaxWireName = 255;  // RFC 1035 3.1, incl. the root byte
constexpr unsigned kMaxPtrJumps = 16;
constexpr size_t kAllowMax = 4;
constexpr size_t kAllowNameMax = 64;  // wire bytes per allowlist entry
constexpr size_t kHostMax = 8;
constexpr size_t kHostNameMax = 72;  // wire bytes: <63-byte label>.local
constexpr uint32_t kHostTtlCapS = 3600;

// Which side a packet arrived on.
enum class Dir : uint8_t { kAp, kSta };

// Every outcome of one received packet. The core decides kFwd* and kDrop up
// to kDropRate; the rest are transport-level drops the caller counts.
enum Reason : uint8_t {
  kFwdQuery,       // AP query sent to the STA side
  kFwdResp,        // STA response sent to the AP side
  kDropMalformed,  // bounds, label, pointer or count violation
  kDropDirection,  // response on the AP side or query on the STA side
  kDropOpcode,     // opcode or rcode not 0 (RFC 6762 18.3, 18.11)
  kDropNoMatch,    // no name on the allowlist or learned
  kDropRate,       // over the per-direction rate limit
  kDropOwn,        // source is one of the router's own addresses
  kDropNotMcast,   // destination not 224.0.0.251
  kDropSrcPort,    // source port not 5353
  kDropOversize,   // larger than the receive buffer
  kDropOutDown,    // output side has no link or address
  kDropSendFail,   // allocation or send error
  kReasonCount
};

const char *reason_name(Reason r);

// Token bucket: `rate` packets per second, burst `rate`.
class RateLimit {
 public:
  void set_rate(uint16_t per_s) { rate_ = per_s; tokens_ = per_s * 1000u; }
  bool take(uint64_t now_ms);

 private:
  uint16_t rate_ = 0;
  uint32_t tokens_ = 0;  // milli-tokens
  uint64_t last_ms_ = 0;
  bool started_ = false;
};

struct Host {
  uint8_t name[kHostNameMax];
  uint8_t len;  // 0 = free
  uint32_t expires_s;
};

// Reads the (possibly compressed) name at `off`. On success writes the
// uncompressed wire name to out (kMaxWireName bytes), its length to
// *out_len, the offset just past the name in place to *next and returns
// true. out may be null (validate only). Each pointer must point past the
// header and below the start of the segment it is in (so targets strictly
// decrease); at most kMaxPtrJumps.
bool read_name(const uint8_t *pkt, size_t len, size_t off, uint8_t *out,
               size_t *out_len, size_t *next);

// "a._b._tcp.local" -> wire. False on an empty label, a label > 63 bytes or
// a name over `cap`.
bool text_to_wire(const char *s, size_t n, uint8_t *out, size_t cap,
                  size_t *out_len);

// Wire name -> dotted text for JSON: '"' and '\' escaped, bytes outside
// 0x20..0x7e as \u00XX. Always terminates out (cap >= 1). Returns the length.
size_t wire_to_json(const uint8_t *w, size_t wl, char *out, size_t cap);

// Well-formed UTF-8: no overlong forms, surrogates or code points > U+10FFFF.
bool valid_utf8(const uint8_t *s, size_t l);

// In-place %XX and '+' decoding of a URL query value. False on a bad escape
// or a decoded NUL (s is then unspecified).
bool url_decode(char *s);

// Buffered JSON writer. Text goes through put()/str() verbatim, numbers
// through num() and strings through jstr(); there is no printf, so no
// format can outgrow a scratch buffer. A full buffer goes to `sink`, which
// returns false on error (later writes are then dropped).
class JsonOut {
 public:
  using Sink = bool (*)(void *ctx, const char *data, size_t len);
  JsonOut(Sink sink, void *ctx) : sink_(sink), ctx_(ctx) {}
  void put(const char *s, size_t l);
  void str(const char *s);
  void num(unsigned long v);
  // Quoted JSON string: '"' and '\' escaped, controls and DEL as \u00XX,
  // bytes >= 0x80 raw when s is valid UTF-8, else \u00XX.
  void jstr(const char *s, size_t l);
  bool flush();  // false once a sink call failed
  bool ok() const { return ok_; }

 private:
  Sink sink_;
  void *ctx_;
  char buf_[256];
  size_t n_ = 0;
  bool ok_ = true;
};

class Filter {
 public:
  Filter();

  // Comma list of service types ("_home-assistant._tcp[.local]"). Each entry
  // must be <_label>.<_tcp|_udp>[.local]; ".local" is appended when missing.
  // Replaces the allowlist and forgets learned hosts. Returns nullptr on
  // success, else an error text (allowlist unchanged).
  const char *set_allow(const char *list);
  void set_rate(uint16_t per_s);

  // Validates and filters one message received on `dir`. On kFwdQuery the QU
  // bit of every question is cleared in place; on kFwdResp the SRV targets of
  // allowlisted instances are learned. Nothing is modified on a drop.
  Reason process(Dir dir, uint8_t *pkt, size_t len, uint64_t now_ms);

  // Header-only pre-check (needs kHdrLen bytes): kFwdQuery/kFwdResp when the
  // header fits `dir` and deserves a full parse, else the drop reason.
  static Reason precheck(Dir dir, const uint8_t *hdr, size_t len);

  size_t allow_count() const { return n_allow_; }
  const uint8_t *allow_name(size_t i, size_t *len) const {
    *len = allow_len_[i];
    return allow_[i];
  }
  // Live learned hosts (expired ones are skipped and freed).
  size_t hosts(uint64_t now_ms, const Host **out, size_t max);
  uint32_t learned() const { return learned_; }
  uint32_t learn_full() const { return learn_full_; }  // evictions
  // SRV targets of allowlisted instances not of the form <label>.local
  // (not learned: they could name a service or the root).
  uint32_t learn_skip() const { return learn_skip_; }

 private:
  bool name_allowed(const uint8_t *w, size_t wl, bool *instance) const;
  bool host_known(const uint8_t *w, size_t wl, uint32_t now_s) const;
  void learn(const uint8_t *w, size_t wl, uint32_t ttl, uint32_t now_s);
  void expire(uint32_t now_s);

  uint8_t allow_[kAllowMax][kAllowNameMax];
  uint8_t allow_len_[kAllowMax];
  uint8_t n_allow_ = 0;
  Host hosts_[kHostMax];
  uint32_t learned_ = 0;
  uint32_t learn_full_ = 0;
  uint32_t learn_skip_ = 0;
  RateLimit rl_[2];
  // Decode scratch (kept off the 3 KiB tcpip thread stack).
  uint8_t name_[kMaxWireName];
};

}  // namespace mdnsr
