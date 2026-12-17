// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace searchbot {
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static bool isUnreserved(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// Decode percent-encoded unreserved characters, uppercase remaining hex.
// Returns "" sentinel via ok=false on an invalid % escape.
static std::string normalisePercentChecked(const std::string& s, bool& ok) {
  ok = true;
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] == '%') {
      if (i + 2 >= s.size() || hexVal(s[i + 1]) < 0 || hexVal(s[i + 2]) < 0) {
        ok = false;
        return "";
      }
      unsigned char byte = static_cast<unsigned char>(hexVal(s[i + 1]) * 16 + hexVal(s[i + 2]));
      if (isUnreserved(byte)) {
        out += char(byte);
      } else {
        char buf[4];
        std::snprintf(buf, sizeof buf, "%%%02X", byte);
        out += buf;
      }
      i += 3;
    } else {
      out += s[i++];
    }
  }
  return out;
}
std::string normalisePercent(const std::string& s) {
  bool ok;
  std::string out = normalisePercentChecked(s, ok);
  return ok ? out : s;
}
// Percent-encode raw non-ASCII bytes (e.g. literal UTF-8 in a path or query)
// so the canonical URL form is pure ASCII and byte-for-byte comparable with
// the percent-encoded form of the same resource.
static std::string encodeNonAscii(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c >= 0x80) {
      char buf[4];
      std::snprintf(buf, sizeof buf, "%%%02X", c);
      out += buf;
    } else {
      out += char(c);
    }
  }
  return out;
}
// RFC 3986 remove_dot_segments, preserving empty segments ("//" stays "//"
// because collapsing it changes the resource on some servers). "%2e" forms
// are recognised because percent normalisation decodes them to '.' first.
std::string normalisePath(const std::string& path) {
  if (path.empty()) return "/";
  std::string p = normalisePercent(path);
  std::string out;
  std::size_t i = 0;
  auto popLastSegment = [&] {
    auto slash = out.rfind('/');
    out = (slash == std::string::npos) ? "" : out.substr(0, slash);
  };
  while (i < p.size()) {
    if (p.compare(i, 3, "../") == 0 || p.compare(i, 2, "./") == 0)
      i += p[i] == '.' && p[i + 1] == '.' ? 3 : 2;
    else if (p.compare(i, 3, "/./") == 0) i += 2;
    else if (p.size() - i == 2 && p.compare(i, 2, "/.") == 0) { out += "/"; break; }
    else if (p.compare(i, 4, "/../") == 0) { i += 3; popLastSegment(); }
    else if (p.size() - i == 3 && p.compare(i, 3, "/..") == 0) {
      popLastSegment();
      out += "/";
      break;
    } else if ((p.size() - i == 1 && p[i] == '.') ||
               (p.size() - i == 2 && p.compare(i, 2, "..") == 0)) break;
    else {
      // Move the first path segment (including its leading '/') to output.
      std::size_t start = i;
      if (p[i] == '/') ++i;
      while (i < p.size() && p[i] != '/') ++i;
      out += p.substr(start, i - start);
    }
  }
  if (out.empty()) out = "/";
  return out;
}
std::string Url::origin() const {
  std::string o = scheme + "://";
  if (isIpv6()) o += "[" + host + "]";
  else o += host;
  if (port) o += ":" + std::to_string(port);
  return o;
}
std::string Url::pathAndQuery() const {
  return query.empty() ? path : path + "?" + query;
}
std::string Url::str() const { return origin() + pathAndQuery(); }

// ---- IP literal parsing ----
// Canonical dotted-quad only: four decimal parts, no leading zeros (a
// leading zero makes inet_aton-style parsers read the part as octal, so
// 0177.0.0.1 is loopback to them but 177.0.0.1 read as decimal).
static bool parseCanonicalIpv4(const std::string& s, unsigned char out[4]) {
  std::size_t i = 0;
  for (int part = 0; part < 4; ++part) {
    if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    std::size_t start = i;
    long v = 0;
    int digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
      v = v * 10 + (s[i++] - '0');
      if (++digits > 3 || v > 255) return false;
    }
    if (digits > 1 && s[start] == '0') return false;  // leading zero: octal trap
    out[part] = static_cast<unsigned char>(v);
    if (part < 3) {
      if (i >= s.size() || s[i] != '.') return false;
      ++i;
    }
  }
  return i == s.size();
}
// Full inet_aton grammar, for classification only: a.b.c.d, a.b.c (c is
// 16 bits), a.b (b is 24 bits) and single-integer a, where each part may be
// decimal, octal (leading 0) or hex (0x). URL hosts in these non-canonical
// forms are rejected by parseUrl, but isPrivateOrReservedIp must still
// classify them correctly if one reaches it, because resolvers and libcurl
// historically accept them (0x7f000001 and 2130706433 are both 127.0.0.1).
static bool parseInetAtonIpv4(const std::string& sIn, unsigned char out[4]) {
  std::string s = sIn;
  if (s.size() > 1 && s.back() == '.') s.pop_back();  // inet_aton allows it
  if (s.empty()) return false;
  std::vector<unsigned long long> parts;
  std::size_t i = 0;
  while (true) {
    auto dot = s.find('.', i);
    std::string tok = s.substr(i, dot == std::string::npos ? dot : dot - i);
    if (tok.empty()) return false;
    unsigned long long v = 0;
    if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
      for (std::size_t k = 2; k < tok.size(); ++k) {
        int h = hexVal(tok[k]);
        if (h < 0) return false;
        v = v * 16 + static_cast<unsigned long long>(h);
        if (v > 0xffffffffULL) return false;
      }
    } else if (tok.size() > 1 && tok[0] == '0') {
      for (char c : tok) {
        if (c < '0' || c > '7') return false;  // 08/09 are not valid octal
        v = v * 8 + static_cast<unsigned long long>(c - '0');
        if (v > 0xffffffffULL) return false;
      }
    } else {
      for (char c : tok) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        v = v * 10 + static_cast<unsigned long long>(c - '0');
        if (v > 0xffffffffULL) return false;
      }
    }
    parts.push_back(v);
    if (parts.size() > 4) return false;
    if (dot == std::string::npos) break;
    i = dot + 1;
    if (i >= s.size()) return false;
  }
  unsigned long long addr = 0;
  switch (parts.size()) {
    case 1:
      addr = parts[0];
      break;
    case 2:
      if (parts[0] > 255 || parts[1] > 0xffffffULL) return false;
      addr = (parts[0] << 24) | parts[1];
      break;
    case 3:
      if (parts[0] > 255 || parts[1] > 255 || parts[2] > 0xffffULL) return false;
      addr = (parts[0] << 24) | (parts[1] << 16) | parts[2];
      break;
    case 4:
      for (auto p : parts)
        if (p > 255) return false;
      addr = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
      break;
    default:
      return false;
  }
  out[0] = static_cast<unsigned char>(addr >> 24);
  out[1] = static_cast<unsigned char>(addr >> 16);
  out[2] = static_cast<unsigned char>(addr >> 8);
  out[3] = static_cast<unsigned char>(addr);
  return true;
}
// Strict IPv6 literal: 8 groups or one "::" compression, optional canonical
// dotted-quad as the final component. Rejects zone ids, multiple "::",
// over-long groups and non-canonical embedded IPv4 (e.g. ::ffff:0177.0.0.1).
static bool parseIpv6Groups(const std::string& sIn, unsigned short g[8]) {
  std::string s = lower(sIn);
  if (s.empty() || s.find('%') != std::string::npos) return false;
  for (int i = 0; i < 8; ++i) g[i] = 0;
  auto parseSide = [](const std::string& side, bool embeddedMayEnd,
                      std::vector<unsigned short>& out) {
    if (side.empty()) return true;
    std::size_t i = 0;
    while (true) {
      auto colon = side.find(':', i);
      bool last = colon == std::string::npos;
      std::string tok = side.substr(i, last ? colon : colon - i);
      if (tok.empty()) return false;
      if (tok.find('.') != std::string::npos) {
        if (!last || !embeddedMayEnd) return false;
        unsigned char o[4];
        if (!parseCanonicalIpv4(tok, o)) return false;
        out.push_back(static_cast<unsigned short>((o[0] << 8) | o[1]));
        out.push_back(static_cast<unsigned short>((o[2] << 8) | o[3]));
      } else {
        if (tok.size() > 4) return false;
        long v = 0;
        for (char c : tok) {
          int h = hexVal(c);
          if (h < 0) return false;
          v = v * 16 + h;
        }
        out.push_back(static_cast<unsigned short>(v));
      }
      if (last) break;
      i = colon + 1;
      if (i >= side.size()) return false;
    }
    return true;
  };
  std::vector<unsigned short> head, tail;
  auto dc = s.find("::");
  if (dc == std::string::npos) {
    if (!parseSide(s, true, head) || head.size() != 8) return false;
    for (int i = 0; i < 8; ++i) g[i] = head[static_cast<std::size_t>(i)];
    return true;
  }
  if (s.find("::", dc + 2) != std::string::npos) return false;  // second "::"
  if (!parseSide(s.substr(0, dc), false, head) ||
      !parseSide(s.substr(dc + 2), true, tail))
    return false;
  if (head.size() + tail.size() > 7) return false;  // "::" is at least one group
  std::size_t idx = 0;
  for (auto v : head) g[idx++] = v;
  idx = 8 - tail.size();
  for (auto v : tail) g[idx++] = v;
  return true;
}

static bool validHostname(const std::string& host) {
  if (host.empty() || host.size() > 253) return false;
  if (host.front() == '.' || host.front() == '-') return false;
  std::size_t labelStart = 0;
  for (std::size_t i = 0; i <= host.size(); ++i) {
    if (i == host.size() || host[i] == '.') {
      std::size_t len = i - labelStart;
      if (len == 0 || len > 63) return false;
      if (host[labelStart] == '-' || host[i - 1] == '-') return false;
      labelStart = i + 1;
    } else {
      unsigned char c = static_cast<unsigned char>(host[i]);
      // ASCII letters/digits/hyphen only. Internationalised names must be
      // supplied in punycode (xn--...) form; raw UTF-8 and percent-encoded
      // hosts are rejected rather than guessed at.
      if (!std::isalnum(c) && c != '-') return false;
    }
  }
  return true;
}
// WHATWG "ends in a number" check: if the final label is decimal or 0x-hex,
// some resolver in the chain may read the whole host as an inet_aton IPv4
// literal (127.1, 0x7f000001, 0177.0.0.1, 2130706433). Such hosts are only
// accepted in canonical dotted-quad form; everything else is rejected
// outright instead of being left for curl/getaddrinfo to reinterpret.
static bool hostEndsInNumber(const std::string& host) {
  auto dot = host.rfind('.');
  std::string last = dot == std::string::npos ? host : host.substr(dot + 1);
  if (last.empty()) return false;
  if (last.size() > 2 && last[0] == '0' && (last[1] == 'x' || last[1] == 'X')) {
    for (std::size_t k = 2; k < last.size(); ++k)
      if (hexVal(last[k]) < 0) return false;
    return true;
  }
  return std::all_of(last.begin(), last.end(),
                     [](unsigned char c) { return std::isdigit(c); });
}
static bool validHost(const std::string& host) {
  if (hostEndsInNumber(host)) {
    unsigned char o[4];
    return parseCanonicalIpv4(host, o);
  }
  return validHostname(host);
}
static bool parsePort(const std::string& s, int& port) {
  if (s.empty() || s.size() > 5) return false;
  long v = 0;
  for (char c : s) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    v = v * 10 + (c - '0');
  }
  if (v < 1 || v > 65535) return false;
  port = int(v);
  return true;
}
static bool badChars(const std::string& s) {
  for (unsigned char c : s)
    if (c <= 0x20 || c == 0x7f || c == '\\' || c == '"' || c == '<' || c == '>' ||
        c == '^' || c == '`' || c == '{' || c == '|' || c == '}')
      return true;
  return false;
}
std::optional<Url> parseUrl(const std::string& input) {
  if (input.empty() || input.size() > 8192 || badChars(input)) return std::nullopt;
  auto p = input.find("://");
  if (p == std::string::npos) return std::nullopt;
  Url u;
  u.scheme = lower(input.substr(0, p));
  if (u.scheme != "http" && u.scheme != "https") return std::nullopt;
  std::string rest = input.substr(p + 3);
  auto hash = rest.find('#');
  if (hash != std::string::npos) rest.resize(hash);
  // Authority ends at the first '/', '?' (query with no path) .
  std::size_t authEnd = rest.find_first_of("/?");
  std::string authority = authEnd == std::string::npos ? rest : rest.substr(0, authEnd);
  std::string tail = authEnd == std::string::npos ? "/" : rest.substr(authEnd);
  if (tail[0] == '?') tail = "/" + tail;
  if (authority.empty() || authority.find('@') != std::string::npos)
    return std::nullopt;  // no embedded credentials
  std::string host;
  if (authority[0] == '[') {  // IPv6 literal
    auto close = authority.find(']');
    if (close == std::string::npos) return std::nullopt;
    host = lower(authority.substr(1, close - 1));
    unsigned short groups[8];
    if (!parseIpv6Groups(host, groups)) return std::nullopt;
    std::string after = authority.substr(close + 1);
    if (!after.empty()) {
      if (after[0] != ':' || !parsePort(after.substr(1), u.port)) return std::nullopt;
    }
  } else {
    if (authority.find_first_of("[]") != std::string::npos) return std::nullopt;
    auto colon = authority.rfind(':');
    if (colon != std::string::npos) {
      if (authority.find(':') != colon) return std::nullopt;  // bare IPv6
      if (!parsePort(authority.substr(colon + 1), u.port)) return std::nullopt;
      authority.resize(colon);
    }
    host = lower(authority);
    if (!host.empty() && host.back() == '.') host.pop_back();  // trailing dot
    if (!validHost(host)) return std::nullopt;
  }
  u.host = host;
  if ((u.scheme == "http" && u.port == 80) || (u.scheme == "https" && u.port == 443))
    u.port = 0;
  auto q = tail.find('?');
  bool ok = true;
  std::string rawPath = q == std::string::npos ? tail : tail.substr(0, q);
  std::string normPath = normalisePercentChecked(rawPath, ok);
  if (!ok) return std::nullopt;
  u.path = normalisePath(encodeNonAscii(normPath));
  if (q != std::string::npos) {
    std::string normQuery = normalisePercentChecked(tail.substr(q + 1), ok);
    if (!ok) return std::nullopt;
    u.query = encodeNonAscii(normQuery);
  }
  return u;
}
std::optional<Url> resolveUrl(const Url& base, const std::string& refIn) {
  if (refIn.size() > 8192) return std::nullopt;
  std::string ref = refIn;
  // Trim surrounding whitespace (common in href attributes); embedded
  // whitespace/control/backslash is rejected by parseUrl/badChars below.
  auto a = ref.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return std::nullopt;
  auto b = ref.find_last_not_of(" \t\r\n");
  ref = ref.substr(a, b - a + 1);
  if (ref.empty() || ref[0] == '#') return std::nullopt;
  if (badChars(ref)) return std::nullopt;
  // Any explicit scheme: only http/https are followed. A ':' in the first
  // path segment is a scheme per RFC 3986, so "a:b" is not a relative path.
  auto colon = ref.find(':');
  auto slash = ref.find('/');
  auto question = ref.find('?');
  if (colon != std::string::npos && (slash == std::string::npos || colon < slash) &&
      (question == std::string::npos || colon < question)) {
    std::string scheme = lower(ref.substr(0, colon));
    bool schemeLike = !scheme.empty() && std::isalpha(static_cast<unsigned char>(scheme[0]));
    for (char c : scheme)
      if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.')
        schemeLike = false;
    if (schemeLike) {
      if (scheme == "http" || scheme == "https") return parseUrl(ref);
      return std::nullopt;  // mailto:, javascript:, data:, tel:, ...
    }
  }
  if (ref.rfind("//", 0) == 0) return parseUrl(base.scheme + ":" + ref);
  Url u = base;
  auto hash = ref.find('#');
  std::string r = hash == std::string::npos ? ref : ref.substr(0, hash);
  auto q = r.find('?');
  std::string path = q == std::string::npos ? r : r.substr(0, q);
  bool ok = true;
  // Percent escapes are validated in the relative path exactly as in an
  // absolute URL; previously normalisePath silently passed "%zz" through.
  std::string normPath = normalisePercentChecked(path, ok);
  if (!ok) return std::nullopt;
  normPath = encodeNonAscii(normPath);
  std::string normQuery;
  if (q != std::string::npos) {
    normQuery = normalisePercentChecked(r.substr(q + 1), ok);
    if (!ok) return std::nullopt;
    u.query = encodeNonAscii(normQuery);
  } else {
    u.query.clear();
  }
  if (path.empty()) { /* same path, new query */ }
  else if (path[0] == '/') u.path = normalisePath(normPath);
  else {
    std::string dir = base.path.substr(0, base.path.rfind('/') + 1);
    u.path = normalisePath(dir + normPath);
  }
  if (u.str().size() > 8192) return std::nullopt;
  return u;
}
bool hostApproved(const std::string& hostIn, const std::set<std::string>& approved,
                  bool allowSubdomains) {
  std::string host = lower(hostIn);
  if (!host.empty() && host.back() == '.') host.pop_back();
  for (const auto& entry : approved) {
    std::string d = lower(entry);
    if (!d.empty() && d.back() == '.') d.pop_back();
    if (d.empty()) continue;
    if (host == d) return true;
    if (!allowSubdomains) continue;
    // An approved IP literal approves that address only, never a hostname
    // that merely ends with it.
    unsigned char o[4];
    if (d.find(':') != std::string::npos || parseCanonicalIpv4(d, o)) continue;
    if (host.size() > d.size() && host.compare(host.size() - d.size(), d.size(), d) == 0 &&
        host[host.size() - d.size() - 1] == '.')
      return true;
  }
  return false;
}
std::string normaliseDomain(const std::string& input) {
  std::string s = input;
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  s = lower(s.substr(a, b - a + 1));
  auto scheme = s.find("://");
  if (scheme != std::string::npos) {
    std::string sch = s.substr(0, scheme);
    if (sch != "http" && sch != "https") return "";
    s = s.substr(scheme + 3);
  }
  auto slash = s.find_first_of("/?#");
  if (slash != std::string::npos) s.resize(slash);
  if (s.empty() || s.find('@') != std::string::npos) return "";
  if (s[0] == '[') {  // bracketed IPv6 literal, optional :port
    auto close = s.find(']');
    if (close == std::string::npos) return "";
    std::string host = s.substr(1, close - 1);
    std::string after = s.substr(close + 1);
    if (!after.empty()) {
      int port = 0;
      if (after[0] != ':' || !parsePort(after.substr(1), port)) return "";
    }
    unsigned short groups[8];
    return parseIpv6Groups(host, groups) ? host : "";
  }
  if (s.find_first_of("[]") != std::string::npos) return "";
  if (std::count(s.begin(), s.end(), ':') > 1) {  // bare IPv6 literal
    unsigned short groups[8];
    return parseIpv6Groups(s, groups) ? s : "";
  }
  auto colon = s.rfind(':');
  if (colon != std::string::npos) {
    int port = 0;
    if (!parsePort(s.substr(colon + 1), port)) return "";
    s.resize(colon);
  }
  if (!s.empty() && s.back() == '.') s.pop_back();
  return validHost(s) ? s : "";
}

// ---- IP classification (SSRF guard) ----
static bool ipv4Private(const unsigned char o[4]) {
  if (o[0] == 0 || o[0] == 10 || o[0] == 127) return true;             // this-net, private, loopback
  if (o[0] == 172 && o[1] >= 16 && o[1] <= 31) return true;            // private
  if (o[0] == 192 && o[1] == 168) return true;                         // private
  if (o[0] == 169 && o[1] == 254) return true;                         // link-local / metadata
  if (o[0] == 100 && o[1] >= 64 && o[1] <= 127) return true;           // CGNAT shared
  if (o[0] == 192 && o[1] == 0 && o[2] == 0) return true;              // IETF special /24
  if (o[0] == 192 && o[1] == 0 && o[2] == 2) return true;              // TEST-NET-1
  if (o[0] == 198 && o[1] == 51 && o[2] == 100) return true;           // TEST-NET-2
  if (o[0] == 203 && o[1] == 0 && o[2] == 113) return true;            // TEST-NET-3
  if (o[0] == 198 && (o[1] == 18 || o[1] == 19)) return true;          // benchmarking
  if (o[0] == 192 && o[1] == 31 && o[2] == 196) return true;           // AS112 anycast
  if (o[0] == 192 && o[1] == 52 && o[2] == 193) return true;           // AMT anycast
  if (o[0] == 192 && o[1] == 88 && o[2] == 99) return true;            // 6to4 relay (deprecated)
  if (o[0] == 192 && o[1] == 175 && o[2] == 48) return true;           // direct-delegation AS112
  if (o[0] >= 224) return true;                                        // multicast + reserved
  return false;
}
bool isPrivateOrReservedIp(const std::string& ip) {
  unsigned char v4[4] = {0,0,0,0};
  // inet_aton forms included: 0177.0.0.1, 0x7f000001, 127.1 and 2130706433
  // must classify as the loopback address they actually denote.
  if (parseInetAtonIpv4(ip, v4)) return ipv4Private(v4);
  unsigned short g[8];
  if (!parseIpv6Groups(ip, g)) return true;  // unparseable: fail closed
  unsigned char embedded[4] = {static_cast<unsigned char>(g[6] >> 8),
                               static_cast<unsigned char>(g[6] & 0xff),
                               static_cast<unsigned char>(g[7] >> 8),
                               static_cast<unsigned char>(g[7] & 0xff)};
  // IPv4-mapped / compatible and well-known NAT64: classify by the
  // embedded IPv4 address (64:ff9b::a9fe:a9fe is the metadata address
  // through a NAT64 translator).
  bool mappedOrCompatible = g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 &&
                            g[4] == 0 && (g[5] == 0xffff || g[5] == 0);
  bool nat64 = g[0] == 0x0064 && g[1] == 0xff9b && g[2] == 0 && g[3] == 0 &&
               g[4] == 0 && g[5] == 0;
  if (mappedOrCompatible || nat64) {
    if (embedded[0] == 0 && embedded[1] == 0 && embedded[2] == 0 &&
        (embedded[3] == 0 || embedded[3] == 1))
      return true;  // :: and ::1
    return ipv4Private(embedded);
  }
  if (g[0] == 0x0064 && g[1] == 0xff9b && g[2] == 0x0001) return true;  // local-use NAT64 /48
  if (g[0] == 0x2002) {  // 6to4: embedded IPv4 in groups 1-2
    unsigned char o[4] = {static_cast<unsigned char>(g[1] >> 8),
                          static_cast<unsigned char>(g[1] & 0xff),
                          static_cast<unsigned char>(g[2] >> 8),
                          static_cast<unsigned char>(g[2] & 0xff)};
    return ipv4Private(o);
  }
  // Only 2000::/3 is global unicast; everything else (loopback, ULA,
  // link-local, site-local, multicast, discard, unspecified, reserved)
  // is non-public by construction.
  if ((g[0] & 0xe000) != 0x2000) return true;
  if (g[0] == 0x2001 && g[1] < 0x0200) return true;   // IETF special /23 (Teredo, ORCHID, benchmarking, AMT, AS112...)
  if (g[0] == 0x2001 && g[1] == 0x0db8) return true;  // documentation
  if (g[0] == 0x3fff && (g[1] & 0xf000) == 0) return true;  // documentation 3fff::/20
  return false;
}
}  // namespace searchbot
