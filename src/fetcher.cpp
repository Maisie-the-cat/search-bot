// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <ctime>
#ifdef SEARCHBOT_HAVE_CURL
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#endif

namespace searchbot {
bool haveCurl() {
#ifdef SEARCHBOT_HAVE_CURL
  return true;
#else
  return false;
#endif
}
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
namespace {
// Retry-After values are returned at (nearly) face value, however large:
// the crawler compares against its configured max wait and gives up rather
// than retrying early. Capping here at e.g. 7 days -- or worse, returning
// -1 for a longer wait -- would make the crawler retry far sooner than the
// server instructed. The cap below (~31 years) only guards against absurd
// digit strings overflowing the return type.
constexpr long kRetryAfterCapSeconds = 1000000000L;

bool parseUintToken(const std::string& tok, long& out) {
  if (tok.empty() || tok.size() > 9) return false;
  long v = 0;
  for (char c : tok) {
    if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    v = v * 10 + (c - '0');
  }
  out = v;
  return true;
}
// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm);
// avoids any dependence on the local timezone or mktime.
std::int64_t daysFromCivil(long y, unsigned m, unsigned d) {
  y -= m <= 2;
  std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = static_cast<unsigned>(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}
bool isLeap(long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
// Strict HTTP-date (RFC 9110): IMF-fixdate, RFC 850 and asctime formats.
// Returns epoch seconds, or -1 when the value is not a valid HTTP-date.
std::int64_t parseHttpDate(const std::string& value) {
  // Tokenise on spaces, commas and hyphens:
  //   Wed, 01 Jan 2031 00:00:00 GMT      -> Wed 01 Jan 2031 00:00:00 GMT
  //   Wednesday, 01-Jan-31 00:00:00 GMT  -> Wednesday 01 Jan 31 00:00:00 GMT
  //   Wed Jan  1 00:00:00 2031           -> Wed Jan 1 00:00:00 2031
  std::vector<std::string> tok;
  std::string cur;
  for (char c : value) {
    if (c == ' ' || c == '\t' || c == ',' || c == '-') {
      if (!cur.empty()) { tok.push_back(cur); cur.clear(); }
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) tok.push_back(cur);
  if (tok.size() < 5 || tok.size() > 6) return -1;
  static const char* kWeekdays[] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun",
                                    "monday", "tuesday", "wednesday", "thursday",
                                    "friday", "saturday", "sunday"};
  std::string weekday = lower(tok[0]);
  bool weekdayOk = false;
  for (const char* w : kWeekdays) weekdayOk = weekdayOk || weekday == w;
  if (!weekdayOk) return -1;
  static const char* kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                  "jul", "aug", "sep", "oct", "nov", "dec"};
  auto monthOf = [&](const std::string& t) {
    std::string m = lower(t);
    for (int i = 0; i < 12; ++i)
      if (m == kMonths[i]) return i + 1;
    return 0;
  };
  long day = 0, year = 0;
  int month = 0;
  std::string timeTok, tzTok;
  if (monthOf(tok[1])) {  // asctime: Wed Jan 1 00:00:00 2031
    if (tok.size() != 5) return -1;
    month = monthOf(tok[1]);
    if (!parseUintToken(tok[2], day) || !parseUintToken(tok[4], year)) return -1;
    timeTok = tok[3];
  } else {  // IMF-fixdate / RFC 850
    month = monthOf(tok[2]);
    if (!month || !parseUintToken(tok[1], day) || !parseUintToken(tok[3], year))
      return -1;
    timeTok = tok[4];
    if (tok.size() == 6) tzTok = lower(tok[5]);
    if (!tzTok.empty() && tzTok != "gmt" && tzTok != "utc" && tzTok != "ut" &&
        tzTok != "z" && tzTok != "+0000" && tzTok != "0000")
      return -1;
  }
  if (tok[3].size() == 2 && !monthOf(tok[1])) {
    // RFC 850 two-digit year: the most recent year with those digits that
    // is not more than 50 years in the future (RFC 9110 section 5.6.7).
    long nowYear = 1970 + static_cast<long>(std::time(nullptr) / 31557600);
    year += 2000;
    if (year > nowYear + 50) year -= 100;
  }
  if (year < 1900 || year > 9999) return -1;
  static const int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  long dim = kDaysInMonth[month - 1] + (month == 2 && isLeap(year) ? 1 : 0);
  if (day < 1 || day > dim) return -1;
  // HH:MM:SS, exactly.
  if (timeTok.size() != 8 || timeTok[2] != ':' || timeTok[5] != ':') return -1;
  long hh = 0, mm = 0, ss = 0;
  if (!parseUintToken(timeTok.substr(0, 2), hh) ||
      !parseUintToken(timeTok.substr(3, 2), mm) ||
      !parseUintToken(timeTok.substr(6, 2), ss))
    return -1;
  if (hh > 23 || mm > 59 || ss > 60) return -1;  // ss=60: leap second
  if (ss == 60) ss = 59;
  return daysFromCivil(year, static_cast<unsigned>(month),
                       static_cast<unsigned>(day)) * 86400 +
         hh * 3600 + mm * 60 + ss;
}
}  // namespace
// Retry-After: delta-seconds or HTTP-date (RFC 9110). -1 when unparseable.
long parseRetryAfter(const std::string& value) {
  std::string v = trim(value);
  if (v.empty()) return -1;
  if (std::all_of(v.begin(), v.end(),
                  [](unsigned char c) { return std::isdigit(c); })) {
    long n = 0;
    for (char c : v) {
      n = n * 10 + (c - '0');
      if (n >= kRetryAfterCapSeconds) return kRetryAfterCapSeconds;  // saturate
    }
    return n;
  }
  std::int64_t when = parseHttpDate(v);
  if (when < 0) return -1;
  std::int64_t diff = when - static_cast<std::int64_t>(std::time(nullptr));
  if (diff < 0) return 0;
  return diff > kRetryAfterCapSeconds ? kRetryAfterCapSeconds : long(diff);
}
#ifdef SEARCHBOT_HAVE_CURL
namespace {
// curl_global_init is not thread-safe and must happen exactly once before
// any other libcurl call, however many crawler workers race to fetch first.
bool ensureCurlGlobalInit() {
  static std::once_flag flag;
  static CURLcode result = CURLE_FAILED_INIT;
  std::call_once(flag, [] { result = curl_global_init(CURL_GLOBAL_DEFAULT); });
  return result == CURLE_OK;
}
// RAII for curl_slist so every early return frees the list, and a failed
// append (out of memory) is reported instead of silently losing the list
// built so far -- losing the CURLOPT_RESOLVE list would unpin DNS and
// reopen the rebinding hole the pin exists to close.
struct Slist {
  curl_slist* p = nullptr;
  Slist() = default;
  Slist(const Slist&) = delete;
  Slist& operator=(const Slist&) = delete;
  ~Slist() { if (p) curl_slist_free_all(p); }
  bool append(const std::string& s) {
    curl_slist* next = curl_slist_append(p, s.c_str());
    if (!next) return false;
    p = next;
    return true;
  }
};
struct Sink {
  std::string body;
  std::size_t maxBytes;
  bool overflow = false;
  bool truncate = false;
};
std::size_t writeCb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
  auto* sink = static_cast<Sink*>(ud);
  if (nmemb && size > SIZE_MAX / nmemb) { sink->overflow = true; return 0; }
  std::size_t n = size * nmemb;
  if (sink->body.size() + n > sink->maxBytes) {
    sink->overflow = true;
    if (sink->truncate) {
      std::size_t room = sink->maxBytes - sink->body.size();
      sink->body.append(ptr, room);
    }
    // Abort the transfer: either the body is rejected outright, or the
    // truncated prefix is all we keep, so downloading the rest only wastes
    // bandwidth and time. fetchUrl recognises the truncate case.
    return 0;
  }
  sink->body.append(ptr, n);
  return n;
}
struct HeaderState {
  FetchResult* res;
  std::size_t total = 0;
  bool overflow = false;
  bool tooLarge = false;
  std::size_t maxBytes = 0;
  bool truncate = false;
};
std::size_t headerCb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
  auto* st = static_cast<HeaderState*>(ud);
  if (nmemb && size > SIZE_MAX / nmemb) { st->overflow = true; return 0; }
  std::size_t n = size * nmemb;
  st->total += n;
  if (st->total > 64u << 10) { st->overflow = true; return 0; }
  std::string line(ptr, n);
  auto colon = line.find(':');
  if (colon != std::string::npos) {
    std::string name = lower(trim(line.substr(0, colon)));
    std::string value = trim(line.substr(colon + 1));
    FetchResult* res = st->res;
    if (name == "etag") res->etag = value;
    else if (name == "last-modified") res->lastModified = value;
    else if (name == "location") res->location = value;
    else if (name == "x-robots-tag") {
      if (!res->xRobotsTag.empty()) res->xRobotsTag += ",";
      res->xRobotsTag += lower(value);
    } else if (name == "content-type") {
      res->contentType = value;
      auto cs = lower(value).find("charset=");
      if (cs != std::string::npos) {
        std::string rest = value.substr(cs + 8);
        auto end = rest.find_first_of("; \t\"'");
        res->charset = trim(rest.substr(0, end));
      }
    } else if (name == "retry-after") {
      res->retryAfterSeconds = parseRetryAfter(value);
    } else if (name == "content-length" && !st->truncate) {
      long len = 0;
      if (parseLongStrict(value, 0, 1L << 30, len) &&
          std::size_t(len) > st->maxBytes) {
        st->tooLarge = true;
        return 0;  // reject before downloading the body
      }
    }
  }
  return n;
}
bool isCanonicalIpv4(const std::string& host) {
  int parts = 0;
  std::size_t i = 0;
  while (i < host.size()) {
    std::size_t start = i;
    long v = 0;
    int digits = 0;
    while (i < host.size() && std::isdigit(static_cast<unsigned char>(host[i]))) {
      v = v * 10 + (host[i++] - '0');
      if (++digits > 3 || v > 255) return false;
    }
    if (!digits || (digits > 1 && host[start] == '0')) return false;
    ++parts;
    if (i < host.size()) {
      if (host[i] != '.') return false;
      ++i;
      if (i == host.size()) return false;
    }
  }
  return parts == 4;
}
// Hosts some resolver may read as an inet_aton IPv4 literal: final label
// decimal or 0x-hex (127.1, 0x7f000001, 0177.0.0.1, 2130706433).
bool endsInNumber(const std::string& host) {
  auto dot = host.rfind('.');
  std::string last = dot == std::string::npos ? host : host.substr(dot + 1);
  if (last.empty()) return false;
  if (last.size() > 2 && last[0] == '0' && (last[1] == 'x' || last[1] == 'X')) {
    return std::all_of(last.begin() + 2, last.end(), [](unsigned char c) {
      return std::isxdigit(c);
    });
  }
  return std::all_of(last.begin(), last.end(),
                     [](unsigned char c) { return std::isdigit(c); });
}
bool validHostnameChars(const std::string& host) {
  if (host.empty() || host.size() > 253) return false;
  for (unsigned char c : host)
    if (!std::isalnum(c) && c != '-' && c != '.') return false;
  return host.front() != '.' && host.find("..") == std::string::npos;
}

// --- DNS: short-TTL cache of resolved addresses + bounded, timed lookup ---
// Addresses are re-validated against the SSRF policy on every use, cached
// or not; the cache only avoids repeating the lookup within the TTL.
struct DnsCache {
  struct Entry {
    std::vector<std::string> addresses;
    std::chrono::steady_clock::time_point expiry;
  };
  std::mutex mutex;
  std::unordered_map<std::string, Entry> entries;
};
DnsCache& dnsCache() {
  static DnsCache* cache = new DnsCache();  // leaked: outlives worker threads
  return *cache;
}
constexpr auto kDnsCacheTtl = std::chrono::seconds(30);
constexpr std::size_t kDnsCacheMaxEntries = 1024;
bool dnsCacheLookup(const std::string& host, std::vector<std::string>& out) {
  DnsCache& cache = dnsCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  auto it = cache.entries.find(host);
  if (it == cache.entries.end()) return false;
  if (std::chrono::steady_clock::now() >= it->second.expiry) {
    cache.entries.erase(it);
    return false;
  }
  out = it->second.addresses;
  return true;
}
void dnsCacheStore(const std::string& host, const std::vector<std::string>& addrs) {
  DnsCache& cache = dnsCache();
  std::lock_guard<std::mutex> lock(cache.mutex);
  if (cache.entries.size() >= kDnsCacheMaxEntries) {
    auto now = std::chrono::steady_clock::now();
    for (auto it = cache.entries.begin(); it != cache.entries.end();) {
      if (now >= it->second.expiry) it = cache.entries.erase(it);
      else ++it;
    }
    if (cache.entries.size() >= kDnsCacheMaxEntries) cache.entries.clear();
  }
  cache.entries[host] = {addrs, std::chrono::steady_clock::now() + kDnsCacheTtl};
}
// getaddrinfo has no timeout parameter and can block for minutes on a sick
// resolver/NSS module, so it runs on a detached worker thread and the
// caller waits with a deadline. An abandoned worker owns copies of its
// inputs and writes only into its shared state, so timing out is safe; the
// in-flight counter bounds how many such threads can accumulate (further
// lookups then fail closed instead of spawning unbounded threads).
std::atomic<int>& resolverInFlight() {
  static std::atomic<int>* counter = new std::atomic<int>(0);
  return *counter;
}
constexpr int kMaxResolverThreads = 128;
struct ResolveState {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  int gaiError = 0;
  bool tooMany = false;
  std::vector<std::string> addresses;
};
bool resolveHost(const std::string& host, int port, long budgetMs,
                 std::vector<std::string>& addresses, std::string& error) {
  if (dnsCacheLookup(host, addresses)) return true;
  if (resolverInFlight().fetch_add(1) >= kMaxResolverThreads) {
    resolverInFlight().fetch_sub(1);
    error = "DNS resolver busy (too many lookups in flight) for " + host;
    return false;
  }
  auto state = std::make_shared<ResolveState>();
  std::string portStr = std::to_string(port);
  try {
    std::thread([state, host, portStr] {
      struct SlotGuard {
        ~SlotGuard() { resolverInFlight().fetch_sub(1); }
      } slot;
      addrinfo hints{};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      hints.ai_protocol = IPPROTO_TCP;
      addrinfo* infos = nullptr;
      int rc = getaddrinfo(host.c_str(), portStr.c_str(), &hints, &infos);
      std::set<std::string> found;
      bool tooMany = false;
      if (rc == 0) {
        for (addrinfo* ai = infos; ai; ai = ai->ai_next) {
          if (!ai->ai_addr) continue;
          const void* addr =
              ai->ai_family == AF_INET
                  ? static_cast<const void*>(
                        &reinterpret_cast<sockaddr_in*>(ai->ai_addr)->sin_addr)
                  : ai->ai_family == AF_INET6
                        ? static_cast<const void*>(
                              &reinterpret_cast<sockaddr_in6*>(ai->ai_addr)->sin6_addr)
                        : nullptr;
          if (!addr) continue;
          char buf[INET6_ADDRSTRLEN] = {0};
          if (!inet_ntop(ai->ai_family, addr, buf, sizeof buf)) continue;
          found.insert(buf);
          if (found.size() > 1024) { tooMany = true; break; }
        }
        freeaddrinfo(infos);
      }
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->gaiError = rc;
        state->tooMany = tooMany;
        state->addresses.assign(found.begin(), found.end());
        state->done = true;
      }
      state->cv.notify_all();
    }).detach();
  } catch (const std::exception&) {
    resolverInFlight().fetch_sub(1);
    error = "could not start DNS resolver thread for " + host;
    return false;
  }
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, std::chrono::milliseconds(std::max<long>(budgetMs, 0)),
                            [&] { return state->done; })) {
      error = "DNS resolution timed out for " + host;
      return false;  // worker finishes (or not) on its own; state is shared
    }
    if (state->gaiError != 0) {
      error = "DNS resolution failed for " + host + ": " +
              gai_strerror(state->gaiError);
      return false;
    }
    if (state->tooMany) {
      error = "DNS resolution returned too many addresses for " + host;
      return false;
    }
    addresses = state->addresses;
  }
  if (addresses.empty()) {
    error = "DNS resolution returned no addresses for " + host;
    return false;
  }
  dnsCacheStore(host, addresses);
  return true;
}
// Resolve the host, validate every address against the SSRF policy, and
// return CURLOPT_RESOLVE entries pinning the connection to the validated
// addresses (so DNS cannot change between check and connect).
bool resolveAndPin(const FetchRequest& req, long dnsBudgetMs, Slist& resolveList,
                   std::string& error) {
  const std::string& host = req.url.host;
  int port = req.url.effectivePort();
  // Classify with any trailing dot removed ("0x7f000001." is still a
  // non-canonical literal, not a hostname).
  std::string hostCheck = host;
  if (hostCheck.size() > 1 && hostCheck.back() == '.') hostCheck.pop_back();
  if (host.find(':') != std::string::npos) {  // IPv6 literal
    if (host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string::npos) {
      error = "refusing invalid IPv6 literal " + host;
      return false;
    }
    if (!req.allowPrivateAddresses && isPrivateOrReservedIp(host)) {
      error = "refusing private/reserved address " + host;
      return false;
    }
    return true;  // literal: nothing to pin
  }
  if (endsInNumber(hostCheck)) {
    if (!isCanonicalIpv4(hostCheck)) {
      // parseUrl rejects these; refuse here too in case the Url was built
      // by hand, rather than let getaddrinfo/libcurl reinterpret
      // 0x7f000001 or 0177.0.0.1 as loopback.
      error = "refusing non-canonical IPv4 literal " + host;
      return false;
    }
    if (!req.allowPrivateAddresses && isPrivateOrReservedIp(hostCheck)) {
      error = "refusing private/reserved address " + host;
      return false;
    }
    return true;
  }
  if (!validHostnameChars(host)) {
    error = "refusing invalid host " + host;
    return false;
  }
  std::vector<std::string> addresses;
  if (!resolveHost(host, port, dnsBudgetMs, addresses, error)) return false;
  // Validate all addresses before appending any pin entry, so a refusal
  // leaves no partial resolve list behind.
  for (const auto& addr : addresses) {
    if (!req.allowPrivateAddresses && isPrivateOrReservedIp(addr)) {
      error = "refusing " + host + ": resolves to private/reserved address " + addr;
      return false;
    }
  }
  std::string portStr = std::to_string(port);
  for (const auto& addr : addresses) {
    if (!resolveList.append(host + ":" + portStr + ":" + addr)) {
      error = "out of memory building DNS pin list for " + host;
      return false;
    }
  }
  return true;
}
bool hasControlOrCrlf(const std::string& s) {
  for (unsigned char c : s)
    if (c < 0x20 || c == 0x7f) return true;
  return false;
}
}  // namespace
FetchResult fetchUrl(const FetchRequest& req) {
  FetchResult res;
  if (req.url.scheme != "http" && req.url.scheme != "https") {
    res.error = "refusing non-http(s) URL scheme";
    return res;
  }
  if (req.url.host.empty() || hasControlOrCrlf(req.url.str()) ||
      req.url.str().find_first_of(" \\#") != std::string::npos) {
    res.error = "refusing malformed URL";
    return res;
  }
  int port = req.url.effectivePort();
  if (port < 1 || port > 65535) {
    res.error = "refusing invalid port " + std::to_string(port);
    return res;
  }
  bool standardPort = port == 80 || port == 443;
  if (!standardPort && !req.allowNonStandardPorts && !req.allowedPorts.count(port)) {
    res.error = "refusing non-standard port " + std::to_string(port) +
                " (set allow_nonstandard_ports or allowed_ports)";
    return res;
  }
  if (hasControlOrCrlf(req.userAgent) || hasControlOrCrlf(req.etag) ||
      hasControlOrCrlf(req.lastModified)) {
    res.error = "refusing header value containing control characters";
    return res;
  }
  for (const auto& h : req.extraHeaders) {
    auto colon = h.find(':');
    bool nameOk = colon != std::string::npos && colon > 0 &&
                  h.substr(0, colon).find_first_not_of(
                      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                      "0123456789!#$%&'*+-.^_`|~") == std::string::npos;
    if (!nameOk || hasControlOrCrlf(h)) {
      res.error = "refusing malformed extra header";
      return res;
    }
  }
  // Clamp the timeout: 0 would mean "no timeout" to libcurl, and an
  // unbounded fetch must never be reachable through this API.
  long timeoutSeconds = std::clamp<long>(req.timeoutSeconds, 1, 600);
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::seconds(timeoutSeconds);
  if (!ensureCurlGlobalInit()) {
    res.error = "curl global init failed";
    return res;
  }
  // One easy handle per thread, reset between requests: connection reuse
  // and TLS session resumption survive across fetches.
  struct Handle {
    CURL* curl = nullptr;
    Handle() { curl = curl_easy_init(); }
    ~Handle() { if (curl) curl_easy_cleanup(curl); }
  };
  thread_local Handle handle;
  CURL* curl = handle.curl;
  if (!curl) { res.error = "curl init failed"; return res; }
  curl_easy_reset(curl);
  Slist resolveList, reqHeaders;
  long dnsBudgetMs = std::min<long>(10000, timeoutSeconds * 750);
  std::string pinError;
  if (!resolveAndPin(req, dnsBudgetMs, resolveList, pinError)) {
    res.error = pinError;
    return res;
  }
  std::string inm, ims;
  if (!req.etag.empty()) {
    inm = "If-None-Match: " + req.etag;
    if (!reqHeaders.append(inm)) { res.error = "out of memory building headers"; return res; }
  }
  if (!req.lastModified.empty()) {
    ims = "If-Modified-Since: " + req.lastModified;
    if (!reqHeaders.append(ims)) { res.error = "out of memory building headers"; return res; }
  }
  for (const auto& h : req.extraHeaders)
    if (!reqHeaders.append(h)) { res.error = "out of memory building headers"; return res; }
  auto remainingMs = [&] {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  deadline - std::chrono::steady_clock::now())
                  .count();
    return static_cast<long>(std::max<long long>(ms, 0));
  };
  if (remainingMs() <= 0) {
    res.error = "timed out before connecting to " + req.url.host;
    return res;
  }
  Sink sink{"", req.maxBytes, false, req.truncateAtCap};
  HeaderState headers{&res, 0, false, false, req.maxBytes, req.truncateAtCap};
  std::string url = req.url.str();
  bool optOk = true;
  auto setOpt = [&](CURLoption opt, auto value) {
    if (optOk && curl_easy_setopt(curl, opt, value) != CURLE_OK) optOk = false;
  };
  setOpt(CURLOPT_URL, url.c_str());
  // Pin entries replace any cached entry for the same host:port, and
  // every hostname fetch re-validates before pinning, so a stale entry is
  // never used unvalidated. (Explicit "-host:port" removal entries are
  // deliberately not used: they segfault libcurl 8.5 on the next
  // IP-literal fetch, verified against a local fixture.)
  if (resolveList.p) setOpt(CURLOPT_RESOLVE, resolveList.p);
  // Never honour proxy environment variables (http_proxy and friends): a
  // proxy would resolve the host itself and bypass the validated-address
  // pinning entirely. An explicit empty string disables proxying.
  setOpt(CURLOPT_PROXY, "");
#if LIBCURL_VERSION_NUM >= 0x073400
  setOpt(CURLOPT_PRE_PROXY, "");
#endif
  setOpt(CURLOPT_USERAGENT, req.userAgent.c_str());
  setOpt(CURLOPT_WRITEFUNCTION, writeCb);
  setOpt(CURLOPT_WRITEDATA, &sink);
  setOpt(CURLOPT_HEADERFUNCTION, headerCb);
  setOpt(CURLOPT_HEADERDATA, &headers);
  setOpt(CURLOPT_TIMEOUT_MS, remainingMs());
  setOpt(CURLOPT_CONNECTTIMEOUT_MS, std::min<long>(remainingMs(), 10000));
  setOpt(CURLOPT_LOW_SPEED_LIMIT, 1024L);
  setOpt(CURLOPT_LOW_SPEED_TIME, std::min<long>(timeoutSeconds, 30L));
  setOpt(CURLOPT_DNS_CACHE_TIMEOUT, 30L);
  setOpt(CURLOPT_FOLLOWLOCATION, 0L);  // crawler checks each hop
  setOpt(CURLOPT_MAXREDIRS, 0L);
  setOpt(CURLOPT_SSL_VERIFYPEER, 1L);
  setOpt(CURLOPT_SSL_VERIFYHOST, 2L);
  setOpt(CURLOPT_PROTOCOLS_STR, "http,https");
  setOpt(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
  setOpt(CURLOPT_ACCEPT_ENCODING, "");
  setOpt(CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_2TLS));
  setOpt(CURLOPT_NOSIGNAL, 1L);
  if (reqHeaders.p) setOpt(CURLOPT_HTTPHEADER, reqHeaders.p);
  if (!optOk) {
    res.error = "failed to configure curl handle";
    return res;
  }
  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.status);
  res.truncated = sink.overflow && req.truncateAtCap;
  if (headers.overflow) { res.error = "response headers exceeded 64 KiB"; return res; }
  if (headers.tooLarge) { res.error = "response exceeded max_bytes"; return res; }
  if (sink.overflow && !req.truncateAtCap) {
    res.error = "response exceeded max_bytes";
    return res;
  }
  if (rc == CURLE_WRITE_ERROR && res.truncated) rc = CURLE_OK;  // deliberate abort
  if (rc != CURLE_OK) { res.error = curl_easy_strerror(rc); return res; }
  res.body = std::move(sink.body);
  return res;
}
#else
FetchResult fetchUrl(const FetchRequest&) {
  FetchResult res;
  res.error = "built without libcurl: install libcurl4-openssl-dev and rebuild";
  return res;
}
#endif
}  // namespace searchbot
