#include "mdnsr_core.h"

#include <cstring>

namespace mdnsr {

namespace {

constexpr uint16_t kTypeSrv = 33;

uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 |
         static_cast<uint32_t>(p[2]) << 8 | p[3];
}

uint8_t lower(uint8_t c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

// Wire names only: length bytes are < 64 and never in 'A'..'Z'.
bool ieq(const uint8_t *a, const uint8_t *b, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (lower(a[i]) != lower(b[i])) return false;
  return true;
}

bool svc_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_';
}

const char *const kReasonNames[kReasonCount] = {
    "fwd_query", "fwd_resp", "malformed", "direction", "opcode",
    "nomatch",   "rate_drop", "own",      "not_mcast", "src_port",
    "oversize",  "out_down", "send_fail"};

// Names inside rdata (RFC 6762 18.14 lets them be compressed): each must
// end inside rdata, the last exactly at its end unless fixed data follows.
bool rdata_ok(const uint8_t *pkt, size_t off, size_t rdl, uint16_t type) {
  const size_t lim = off + rdl;
  size_t nl = 0;
  size_t end = 0;
  auto name_at = [&](size_t at) {
    return at < lim && read_name(pkt, lim, at, nullptr, &nl, &end);
  };
  switch (type) {
    case 2:   // NS
    case 5:   // CNAME
    case 12:  // PTR
    case 39:  // DNAME
      return name_at(off) && end == lim;
    case 15:  // MX
      return rdl >= 3 && name_at(off + 2) && end == lim;
    case kTypeSrv:
      return rdl >= 7 && name_at(off + 6) && end == lim;
    case 47:  // NSEC: next domain name, then the type bitmaps
      return name_at(off) && end <= lim;
    case 6:   // SOA: mname, rname, 5 x 32 bit
      return name_at(off) && name_at(end) && end + 20 == lim;
    case 17:  // RP: two names
      return name_at(off) && name_at(end) && end == lim;
    default:
      return true;
  }
}

// "<label>.local", label not a service label ('_'): the only SRV targets
// learned, so a LAN host cannot widen the allowlist through them.
bool host_name(const uint8_t *w, size_t wl) {
  const size_t l = w[0];
  return l >= 1 && w[1] != '_' && wl == l + 8 && w[l + 1] == 5 &&
         ieq(w + l + 2, reinterpret_cast<const uint8_t *>("local"), 5) &&
         w[l + 7] == 0;
}

}  // namespace

const char *reason_name(Reason r) {
  return r < kReasonCount ? kReasonNames[r] : "?";
}

bool RateLimit::take(uint64_t now_ms) {
  const uint32_t cap = rate_ * 1000u;
  if (!started_) {
    started_ = true;
    tokens_ = cap;
  } else {
    const uint64_t el = now_ms > last_ms_ ? now_ms - last_ms_ : 0;
    tokens_ = el >= 1000 ? cap : tokens_ + static_cast<uint32_t>(el) * rate_;
    if (tokens_ > cap) tokens_ = cap;
  }
  last_ms_ = now_ms;
  if (tokens_ < 1000) return false;
  tokens_ -= 1000;
  return true;
}

bool read_name(const uint8_t *pkt, size_t len, size_t off, uint8_t *out,
               size_t *out_len, size_t *next) {
  size_t o = off;
  size_t w = 0;
  size_t seg = off;  // start of the current segment; pointers go below it
  unsigned jumps = 0;
  bool jumped = false;
  for (;;) {
    if (o >= len) return false;
    const uint8_t c = pkt[o];
    if ((c & 0xC0) == 0xC0) {
      if (o + 1 >= len) return false;
      const size_t t = static_cast<size_t>(c & 0x3F) << 8 | pkt[o + 1];
      if (t < kHdrLen || t >= seg || ++jumps > kMaxPtrJumps) return false;
      if (!jumped) *next = o + 2;
      jumped = true;
      seg = o = t;
      continue;
    }
    if (c & 0xC0) return false;  // 0x40/0x80 label types
    if (c == 0) {
      if (w + 1 > kMaxWireName) return false;
      if (out) out[w] = 0;
      ++w;
      if (!jumped) *next = o + 1;
      *out_len = w;
      return true;
    }
    if (o + 1 + c > len || w + 1 + c + 1 > kMaxWireName) return false;
    if (out) std::memcpy(out + w, pkt + o, 1 + c);
    w += 1 + c;
    o += 1 + c;
  }
}

bool text_to_wire(const char *s, size_t n, uint8_t *out, size_t cap,
                  size_t *out_len) {
  if (n > 0 && s[n - 1] == '.') --n;  // trailing root dot
  size_t w = 0;
  size_t i = 0;
  while (i < n) {
    size_t j = i;
    while (j < n && s[j] != '.') ++j;
    const size_t l = j - i;
    if (l == 0 || l > 63 || w + 1 + l + 1 > cap) return false;
    out[w++] = static_cast<uint8_t>(l);
    std::memcpy(out + w, s + i, l);
    w += l;
    i = j + 1;
    if (j < n && i == n) return false;  // "a..": empty last label
  }
  if (w + 1 > cap) return false;
  out[w++] = 0;
  *out_len = w;
  return true;
}

size_t wire_to_json(const uint8_t *w, size_t wl, char *out, size_t cap) {
  size_t o = 0;
  size_t i = 0;
  auto put = [&](const char *s, size_t n) {
    if (o + n >= cap) return false;
    std::memcpy(out + o, s, n);
    o += n;
    return true;
  };
  bool ok = true;
  while (ok && i < wl && w[i] != 0) {
    const size_t l = w[i];
    if (i + 1 + l > wl) break;
    if (i != 0) ok = put(".", 1);
    for (size_t k = 0; ok && k < l; ++k) {
      const uint8_t c = w[i + 1 + k];
      char e[7];
      if (c == '"' || c == '\\') {
        e[0] = '\\';
        e[1] = static_cast<char>(c);
        ok = put(e, 2);
      } else if (c < 0x20 || c > 0x7e) {
        static const char hx[] = "0123456789abcdef";
        std::memcpy(e, "\\u00", 4);
        e[4] = hx[c >> 4];
        e[5] = hx[c & 15];
        ok = put(e, 6);
      } else {
        e[0] = static_cast<char>(c);
        ok = put(e, 1);
      }
    }
    i += 1 + l;
  }
  if (cap) out[o < cap ? o : cap - 1] = '\0';
  return o;
}

bool valid_utf8(const uint8_t *s, size_t l) {
  for (size_t i = 0; i < l;) {
    const uint8_t c = s[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t n;
    uint32_t cp;
    if (c >= 0xC2 && c <= 0xDF) {
      n = 1;
      cp = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
      n = 2;
      cp = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      n = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + n >= l) return false;
    for (size_t k = 1; k <= n; ++k) {
      if ((s[i + k] & 0xC0) != 0x80) return false;
      cp = cp << 6 | (s[i + k] & 0x3F);
    }
    if ((n == 2 && cp < 0x800) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF))
      return false;
    i += n + 1;
  }
  return true;
}

bool url_decode(char *s) {
  auto hex = [](char h) {
    return h >= '0' && h <= '9'   ? h - '0'
           : h >= 'a' && h <= 'f' ? h - 'a' + 10
           : h >= 'A' && h <= 'F' ? h - 'A' + 10
                                  : -1;
  };
  char *o = s;
  for (const char *c = s; *c; ++c) {
    char ch = *c;
    if (ch == '+') {
      ch = ' ';
    } else if (ch == '%') {
      if (hex(c[1]) < 0 || hex(c[2]) < 0) return false;
      ch = static_cast<char>(hex(c[1]) * 16 + hex(c[2]));
      if (ch == 0) return false;
      c += 2;
    }
    *o++ = ch;
  }
  *o = 0;
  return true;
}

void JsonOut::put(const char *s, size_t l) {
  while (l) {
    if (n_ == sizeof(buf_)) flush();
    const size_t k = l < sizeof(buf_) - n_ ? l : sizeof(buf_) - n_;
    std::memcpy(buf_ + n_, s, k);
    n_ += k;
    s += k;
    l -= k;
  }
}

void JsonOut::str(const char *s) { put(s, std::strlen(s)); }

void JsonOut::num(unsigned long v) {
  char t[20];
  size_t i = sizeof(t);
  do {
    t[--i] = static_cast<char>('0' + v % 10);
    v /= 10;
  } while (v);
  put(t + i, sizeof(t) - i);
}

void JsonOut::jstr(const char *s, size_t l) {
  static const char hx[] = "0123456789abcdef";
  const bool utf8 = valid_utf8(reinterpret_cast<const uint8_t *>(s), l);
  put("\"", 1);
  for (size_t i = 0; i < l; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == '"' || c == '\\') {
      const char e[2] = {'\\', static_cast<char>(c)};
      put(e, 2);
    } else if (c < 0x20 || c == 0x7f || (c >= 0x80 && !utf8)) {
      const char e[6] = {'\\', 'u', '0', '0', hx[c >> 4], hx[c & 15]};
      put(e, 6);
    } else {
      put(s + i, 1);
    }
  }
  put("\"", 1);
}

bool JsonOut::flush() {
  if (n_ && ok_) ok_ = sink_(ctx_, buf_, n_);
  n_ = 0;
  return ok_;
}

Filter::Filter() {
  std::memset(allow_len_, 0, sizeof(allow_len_));
  std::memset(hosts_, 0, sizeof(hosts_));
}

void Filter::set_rate(uint16_t per_s) {
  rl_[0].set_rate(per_s);
  rl_[1].set_rate(per_s);
}

const char *Filter::set_allow(const char *list) {
  uint8_t tmp[kAllowMax][kAllowNameMax];
  uint8_t tl[kAllowMax];
  size_t n = 0;
  const char *p = list;
  for (;;) {
    while (*p == ' ') ++p;
    const char *e = p;
    while (*e != '\0' && *e != ',') ++e;
    const char *t = e;
    while (t > p && t[-1] == ' ') --t;
    const size_t l = static_cast<size_t>(t - p);
    if (l > 0) {
      char buf[kAllowNameMax + 8];
      if (l >= kAllowNameMax) return "allow entry too long";
      for (size_t i = 0; i < l; ++i)
        if (!svc_char(p[i]) && p[i] != '.') return "allow entry: bad character";
      std::memcpy(buf, p, l);
      size_t bl = l;
      if (buf[bl - 1] == '.') --bl;
      if (bl < 6 || !ieq(reinterpret_cast<const uint8_t *>(buf + bl - 6),
                         reinterpret_cast<const uint8_t *>(".local"), 6)) {
        std::memcpy(buf + bl, ".local", 6);
        bl += 6;
      }
      uint8_t w[kAllowNameMax];
      size_t wl = 0;
      if (!text_to_wire(buf, bl, w, sizeof(w), &wl))
        return "allow entry: bad name";
      // Exactly <_svc>.<_tcp|_udp>.local
      const size_t l1 = w[0];
      const size_t o2 = 1 + l1;
      const size_t l2 = w[o2];
      const size_t o3 = o2 + 1 + l2;
      if (l1 < 2 || w[1] != '_' || l2 != 4 ||
          !(ieq(w + o2 + 1, reinterpret_cast<const uint8_t *>("_tcp"), 4) ||
            ieq(w + o2 + 1, reinterpret_cast<const uint8_t *>("_udp"), 4)) ||
          o3 + 7 != wl) {
        return "allow entry must be _service._tcp|_udp[.local]";
      }
      bool dup = false;
      for (size_t i = 0; i < n; ++i)
        if (tl[i] == wl && ieq(tmp[i], w, wl)) dup = true;
      if (!dup) {
        if (n == kAllowMax) return "too many allow entries";
        std::memcpy(tmp[n], w, wl);
        tl[n++] = static_cast<uint8_t>(wl);
      }
    }
    if (*e == '\0') break;
    p = e + 1;
  }
  if (n == 0) return "empty allowlist";
  std::memcpy(allow_, tmp, sizeof(tmp));
  std::memset(allow_len_, 0, sizeof(allow_len_));
  std::memcpy(allow_len_, tl, n);
  n_allow_ = static_cast<uint8_t>(n);
  std::memset(hosts_, 0, sizeof(hosts_));
  return nullptr;
}

bool Filter::name_allowed(const uint8_t *w, size_t wl, bool *instance) const {
  for (size_t i = 0; i < n_allow_; ++i) {
    const size_t al = allow_len_[i];
    if (wl == al && ieq(w, allow_[i], al)) {
      *instance = false;
      return true;
    }
    if (wl > al && w[0] != 0 && 1u + w[0] + al == wl &&
        ieq(w + 1 + w[0], allow_[i], al)) {
      *instance = true;
      return true;
    }
  }
  return false;
}

bool Filter::host_known(const uint8_t *w, size_t wl, uint32_t now_s) const {
  for (const Host &h : hosts_)
    if (h.len == wl && h.expires_s > now_s && ieq(h.name, w, wl)) return true;
  return false;
}

void Filter::expire(uint32_t now_s) {
  for (Host &h : hosts_)
    if (h.len && h.expires_s <= now_s) h.len = 0;
}

void Filter::learn(const uint8_t *w, size_t wl, uint32_t ttl, uint32_t now_s) {
  expire(now_s);
  Host *slot = nullptr;
  for (Host &h : hosts_)
    if (h.len == wl && ieq(h.name, w, wl)) slot = &h;
  if (ttl == 0) {  // goodbye
    if (slot) slot->len = 0;
    return;
  }
  if (!slot) {
    for (Host &h : hosts_)
      if (!h.len && !slot) slot = &h;
    if (!slot) {
      ++learn_full_;
      slot = &hosts_[0];
      for (Host &h : hosts_)
        if (h.expires_s < slot->expires_s) slot = &h;
    }
    std::memcpy(slot->name, w, wl);
    slot->len = static_cast<uint8_t>(wl);
    ++learned_;
  }
  slot->expires_s = now_s + (ttl < kHostTtlCapS ? ttl : kHostTtlCapS);
}

size_t Filter::hosts(uint64_t now_ms, const Host **out, size_t max) {
  expire(static_cast<uint32_t>(now_ms / 1000));
  size_t n = 0;
  for (const Host &h : hosts_)
    if (h.len && n < max) out[n++] = &h;
  return n;
}

Reason Filter::precheck(Dir dir, const uint8_t *hdr, size_t len) {
  if (len < kHdrLen) return kDropMalformed;
  const uint16_t fl = rd16(hdr + 2);
  const bool qr = fl & 0x8000;
  if (qr != (dir == Dir::kSta)) return kDropDirection;
  if ((fl >> 11 & 0xF) != 0 || (fl & 0xF) != 0) return kDropOpcode;
  return qr ? kFwdResp : kFwdQuery;
}

Reason Filter::process(Dir dir, uint8_t *pkt, size_t len, uint64_t now_ms) {
  const Reason pre = precheck(dir, pkt, len);
  if (pre != kFwdQuery && pre != kFwdResp) return pre;
  const uint32_t now_s = static_cast<uint32_t>(now_ms / 1000);
  const size_t qd = rd16(pkt + 4);
  const size_t an = rd16(pkt + 6);
  const size_t ns = rd16(pkt + 8);
  const size_t ar = rd16(pkt + 10);
  uint8_t *const name = name_;
  size_t nl = 0;
  size_t off = kHdrLen;
  bool match = false;
  bool inst = false;

  for (size_t i = 0; i < qd; ++i) {
    if (!read_name(pkt, len, off, name, &nl, &off) || off + 4 > len)
      return kDropMalformed;
    off += 4;
    if (dir == Dir::kAp &&
        (name_allowed(name, nl, &inst) || host_known(name, nl, now_s)))
      match = true;
  }
  const size_t nrec = an + ns + ar;
  const size_t rec_start = off;
  for (size_t i = 0; i < nrec; ++i) {
    if (!read_name(pkt, len, off, name, &nl, &off) || off + 10 > len)
      return kDropMalformed;
    const uint16_t type = rd16(pkt + off);
    const size_t rdl = rd16(pkt + off + 8);
    off += 10;
    if (off + rdl > len) return kDropMalformed;
    if (!rdata_ok(pkt, off, rdl, type)) return kDropMalformed;
    off += rdl;
    const bool in_ns = i >= an && i < an + ns;
    if (dir == Dir::kSta && !in_ns &&
        (name_allowed(name, nl, &inst) || host_known(name, nl, now_s)))
      match = true;
  }
  if (off != len) return kDropMalformed;
  if (!match) return kDropNoMatch;
  if (!rl_[dir == Dir::kSta].take(now_ms)) return kDropRate;

  // Validated above; walk again to change or learn.
  off = kHdrLen;
  for (size_t i = 0; i < qd; ++i) {
    read_name(pkt, len, off, name, &nl, &off);
    if (dir == Dir::kAp) pkt[off + 2] &= 0x7F;  // QU -> QM
    off += 4;
  }
  if (dir == Dir::kSta) {
    off = rec_start;
    for (size_t i = 0; i < nrec; ++i) {
      read_name(pkt, len, off, name, &nl, &off);
      const uint16_t type = rd16(pkt + off);
      const uint32_t ttl = rd32(pkt + off + 4);
      const size_t rdl = rd16(pkt + off + 8);
      off += 10;
      const bool in_ns = i >= an && i < an + ns;
      size_t tl = 0;
      size_t end = 0;
      if (type == kTypeSrv && !in_ns && name_allowed(name, nl, &inst) && inst &&
          read_name(pkt, off + rdl, off + 6, name, &tl, &end)) {  // owner done
        if (host_name(name, tl)) {
          learn(name, tl, ttl, now_s);
        } else {
          ++learn_skip_;
        }
      }
      off += rdl;
    }
  }
  return pre;
}

}  // namespace mdnsr
