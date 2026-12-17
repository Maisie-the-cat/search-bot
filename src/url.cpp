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
      // supplied in punycode (xn--...) form; raw UTF-8 hosts are rejected
      // rather than guessed at.
      if (!std::isalnum(c) && c != '-') return false;
    }
  }
  return true;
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
    if (host.find(':') == std::string::npos) return std::nullopt;
    for (unsigned char c : host)
      if (!std::isxdigit(c) && c != ':' && c != '.') return std::nullopt;
    std::string after = authority.substr(close + 1);
    if (!after.empty()) {
      if (after[0] != ':' || !parsePort(after.substr(1), u.port)) return std::nullopt;
    }
  } else {
    auto colon = authority.rfind(':');
    if (colon != std::string::npos) {
      if (authority.find(':') != colon) return std::nullopt;  // bare IPv6
      if (!parsePort(authority.substr(colon + 1), u.port)) return std::nullopt;
      authority.resize(colon);
    }
    host = lower(authority);
    if (!host.empty() && host.back() == '.') host.pop_back();  // trailing dot
    if (!validHostname(host)) return std::nullopt;
  }
  u.host = host;
  if ((u.scheme == "http" && u.port == 80) || (u.scheme == "https" && u.port == 443))
    u.port = 0;
  auto q = tail.find('?');
  bool ok = true;
  std::string rawPath = q == std::string::npos ? tail : tail.substr(0, q);
  u.path = normalisePath(normalisePercentChecked(rawPath, ok));
  if (!ok) return std::nullopt;
  if (q != std::string::npos) {
    u.query = normalisePercentChecked(tail.substr(q + 1), ok);
    if (!ok) return std::nullopt;
  }
  return u;
}
std::optional<Url> resolveUrl(const Url& base, const std::string& refIn) {
  std::string ref = refIn;
  // Trim surrounding whitespace (common in href attributes); embedded
  // whitespace/control/backslash is rejected by parseUrl/badChars below.
  auto a = ref.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return std::nullopt;
  auto b = ref.find_last_not_of(" \t\r\n");
  ref = ref.substr(a, b - a + 1);
  if (ref.empty() || ref[0] == '#') return std::nullopt;
  if (badChars(ref)) return std::nullopt;
  // Any explicit scheme: only http/https are followed.
  auto colon = ref.find(':');
  auto slash = ref.find('/');
  if (colon != std::string::npos && (slash == std::string::npos || colon < slash)) {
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
  u.query = q == std::string::npos ? "" : normalisePercentChecked(r.substr(q + 1), ok);
  if (!ok) return std::nullopt;
  if (path.empty()) { /* same path, new query */ }
  else if (path[0] == '/') u.path = normalisePath(path);
  else {
    std::string dir = base.path.substr(0, base.path.rfind('/') + 1);
    u.path = normalisePath(dir + path);
  }
  return u;
}
bool hostApproved(const std::string& host, const std::set<std::string>& approved,
                  bool allowSubdomains) {
  if (approved.count(host)) return true;
  if (!allowSubdomains) return false;
  for (const auto& d : approved)
    if (host.size() > d.size() && host.compare(host.size() - d.size(), d.size(), d) == 0 &&
        host[host.size() - d.size() - 1] == '.')
      return true;
  return false;
}
std::string normaliseDomain(const std::string& input) {
  std::string s = input;
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  s = lower(s.substr(a, b - a + 1));
  auto scheme = s.find("://");
  if (scheme != std::string::npos) s = s.substr(scheme + 3);
  auto slash = s.find_first_of("/?#");
  if (slash != std::string::npos) s.resize(slash);
  if (s.find('@') != std::string::npos) return "";
  if (!s.empty() && s[0] == '[') {  // IPv6 literal, brackets optional in config
    auto close = s.find(']');
    if (close == std::string::npos) return "";
    s = s.substr(1, close - 1);
    return s.find(':') == std::string::npos ? "" : s;
  }
  auto colon = s.rfind(':');
  if (colon != std::string::npos) {
    int port = 0;
    if (!parsePort(s.substr(colon + 1), port)) return "";
    s.resize(colon);
  }
  if (!s.empty() && s.back() == '.') s.pop_back();
  return validHostname(s) ? s : "";
}

// ---- IP classification (SSRF guard) ----
static bool parseIpv4(const std::string& s, unsigned char out[4]) {
  std::size_t i = 0;
  for (int part = 0; part < 4; ++part) {
    if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    long v = 0;
    int digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
      v = v * 10 + (s[i++] - '0');
      if (++digits > 3 || v > 255) return false;
    }
    out[part] = static_cast<unsigned char>(v);
    if (part < 3) {
      if (i >= s.size() || s[i] != '.') return false;
      ++i;
    }
  }
  return i == s.size();
}
static bool ipv4Private(const unsigned char o[4]) {
  if (o[0] == 0 || o[0] == 10 || o[0] == 127) return true;             // this-net, private, loopback
  if (o[0] == 172 && o[1] >= 16 && o[1] <= 31) return true;            // private
  if (o[0] == 192 && o[1] == 168) return true;                         // private
  if (o[0] == 169 && o[1] == 254) return true;                         // link-local / metadata
  if (o[0] == 100 && o[1] >= 64 && o[1] <= 127) return true;           // CGNAT shared
  if (o[0] == 192 && o[1] == 0 && o[2] == 0) return true;              // IETF special
  if (o[0] == 192 && o[1] == 0 && o[2] == 2) return true;              // TEST-NET-1
  if (o[0] == 198 && o[1] == 51 && o[2] == 100) return true;           // TEST-NET-2
  if (o[0] == 203 && o[1] == 0 && o[2] == 113) return true;            // TEST-NET-3
  if (o[0] == 198 && (o[1] == 18 || o[1] == 19)) return true;          // benchmarking
  if (o[0] >= 224) return true;                                        // multicast + reserved
  return false;
}
bool isPrivateOrReservedIp(const std::string& ip) {
  unsigned char v4[4];
  if (parseIpv4(ip, v4)) return ipv4Private(v4);
  std::string s = lower(ip);
  if (s.find(':') == std::string::npos) return true;  // unparseable: fail closed
  // Expand to 8 groups (handles "::" and a trailing embedded IPv4).
  unsigned short g[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  auto parseSide = [](const std::string& side, std::vector<unsigned short>& out) {
    if (side.empty()) return true;
    std::size_t i = 0;
    while (i < side.size()) {
      auto colon = side.find(':', i);
      std::string tok = side.substr(i, colon == std::string::npos ? colon : colon - i);
      if (tok.find('.') != std::string::npos) {
        unsigned char o[4];
        if (!parseIpv4(tok, o)) return false;
        out.push_back(static_cast<unsigned short>((o[0] << 8) | o[1]));
        out.push_back(static_cast<unsigned short>((o[2] << 8) | o[3]));
      } else {
        if (tok.empty() || tok.size() > 4) return false;
        long v = 0;
        for (char c : tok) {
          int h = hexVal(c);
          if (h < 0) return false;
          v = v * 16 + h;
        }
        out.push_back(static_cast<unsigned short>(v));
      }
      if (colon == std::string::npos) break;
      i = colon + 1;
      if (i >= side.size()) return false;
    }
    return true;
  };
  std::vector<unsigned short> head, tail;
  auto dc = s.find("::");
  if (dc == std::string::npos) {
    if (!parseSide(s, head) || head.size() != 8) return true;
    for (int i = 0; i < 8; ++i) g[i] = head[i];
  } else {
    if (!parseSide(s.substr(0, dc), head) || !parseSide(s.substr(dc + 2), tail)) return true;
    if (head.size() + tail.size() > 7) return true;
    std::size_t idx = 0;
    for (auto v : head) g[idx++] = v;
    idx = 8 - tail.size();
    for (auto v : tail) g[idx++] = v;
  }
  bool allZero = true;
  for (auto v : g) allZero = allZero && v == 0;
  if (allZero) return true;                                            // :: unspecified
  if (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 && g[4] == 0 &&
      g[5] == 0 && g[6] == 0 && g[7] == 1) return true;               // ::1 loopback
  if ((g[0] & 0xffc0) == 0xfe80) return true;                          // fe80::/10 link-local
  if ((g[0] & 0xfe00) == 0xfc00) return true;                          // fc00::/7 unique-local
  if ((g[0] & 0xff00) == 0xff00) return true;                          // multicast
  if (g[0] == 0x2001 && g[1] == 0x0db8) return true;                   // documentation
  if (g[0] == 0x0100 && g[1] == 0 && g[2] == 0 && g[3] == 0) return true;  // discard-only /64
  // IPv4-mapped / compatible: classify by the embedded IPv4 address.
  if (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 && g[4] == 0 &&
      (g[5] == 0xffff || g[5] == 0)) {
    unsigned char o[4] = {static_cast<unsigned char>(g[6] >> 8),
                          static_cast<unsigned char>(g[6] & 0xff),
                          static_cast<unsigned char>(g[7] >> 8),
                          static_cast<unsigned char>(g[7] & 0xff)};
    if (!(o[0] == 0 && o[1] == 0 && o[2] == 0 && (o[3] == 0 || o[3] == 1)))
      return ipv4Private(o);
    return true;
  }
  return false;
}
}  // namespace searchbot
