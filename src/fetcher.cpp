// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <ctime>
#ifdef SEARCHBOT_HAVE_CURL
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>
#include <sys/socket.h>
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
// Retry-After: delta-seconds or HTTP-date (RFC 9110). -1 when unparseable.
long parseRetryAfter(const std::string& value) {
  std::string v = trim(value);
  long n = 0;
  if (parseLongStrict(v, 0, 86400L * 7, n)) return n;
#ifdef SEARCHBOT_HAVE_CURL
  time_t when = curl_getdate(v.c_str(), nullptr);
  if (when != -1) {
    long diff = long(when - std::time(nullptr));
    return diff < 0 ? 0 : diff;
  }
#endif
  return -1;
}
#ifdef SEARCHBOT_HAVE_CURL
namespace {
struct Sink {
  std::string body;
  std::size_t maxBytes;
  bool overflow = false;
  bool truncate = false;
};
std::size_t writeCb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
  auto* sink = static_cast<Sink*>(ud);
  std::size_t n = size * nmemb;
  if (sink->body.size() + n > sink->maxBytes) {
    if (sink->truncate) {
      std::size_t room = sink->maxBytes - sink->body.size();
      sink->body.append(ptr, room);
      sink->overflow = true;
      return n;  // consume and discard the rest
    }
    sink->overflow = true;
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
    else if (name == "x-robots-tag") res->xRobotsTag = lower(value);
    else if (name == "content-type") {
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
bool isIpLiteral(const std::string& host) {
  return host.find(':') != std::string::npos ||
         std::all_of(host.begin(), host.end(),
                     [](unsigned char c) { return std::isdigit(c) || c == '.'; });
}
// Resolve the host, validate every address against the SSRF policy, and
// return CURLOPT_RESOLVE entries pinning the connection to the validated
// addresses (so DNS cannot change between check and connect).
bool resolveAndPin(const FetchRequest& req, struct curl_slist** resolveList,
                   std::string& error) {
  const std::string& host = req.url.host;
  int port = req.url.effectivePort();
  if (isIpLiteral(host)) {
    if (!req.allowPrivateAddresses && isPrivateOrReservedIp(host)) {
      error = "refusing private/reserved address " + host;
      return false;
    }
    return true;  // literal: nothing to pin
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* infos = nullptr;
  std::string portStr = std::to_string(port);
  if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &infos) != 0) {
    error = "DNS resolution failed for " + host;
    return false;
  }
  std::set<std::string> addresses;
  for (addrinfo* ai = infos; ai; ai = ai->ai_next) {
    char buf[INET6_ADDRSTRLEN] = {0};
    const void* addr = ai->ai_family == AF_INET
                           ? static_cast<const void*>(&reinterpret_cast<sockaddr_in*>(ai->ai_addr)->sin_addr)
                           : ai->ai_family == AF_INET6
                                 ? static_cast<const void*>(&reinterpret_cast<sockaddr_in6*>(ai->ai_addr)->sin6_addr)
                                 : nullptr;
    if (!addr) continue;
    if (!inet_ntop(ai->ai_family, addr, buf, sizeof buf)) continue;
    addresses.insert(buf);
  }
  freeaddrinfo(infos);
  if (addresses.empty()) {
    error = "DNS resolution returned no addresses for " + host;
    return false;
  }
  for (const auto& addr : addresses) {
    if (!req.allowPrivateAddresses && isPrivateOrReservedIp(addr)) {
      error = "refusing " + host + ": resolves to private/reserved address " + addr;
      return false;
    }
    std::string entry = host + ":" + portStr + ":" + addr;
    *resolveList = curl_slist_append(*resolveList, entry.c_str());
  }
  return true;
}
}  // namespace
FetchResult fetchUrl(const FetchRequest& req) {
  FetchResult res;
  int port = req.url.effectivePort();
  bool standardPort = port == 80 || port == 443;
  if (!standardPort && !req.allowNonStandardPorts && !req.allowedPorts.count(port)) {
    res.error = "refusing non-standard port " + std::to_string(port) +
                " (set allow_nonstandard_ports or allowed_ports)";
    return res;
  }
  // One easy handle per thread, reset between requests: connection reuse,
  // TLS session resumption and DNS cache survive across fetches.
  struct Handle {
    CURL* curl = nullptr;
    Handle() {
      curl_global_init(CURL_GLOBAL_DEFAULT);
      curl = curl_easy_init();
    }
    ~Handle() { if (curl) curl_easy_cleanup(curl); }
  };
  thread_local Handle handle;
  CURL* curl = handle.curl;
  if (!curl) { res.error = "curl init failed"; return res; }
  curl_easy_reset(curl);
  struct curl_slist* resolveList = nullptr;
  std::string pinError;
  if (!resolveAndPin(req, &resolveList, pinError)) {
    res.error = pinError;
    return res;
  }
  Sink sink{"", req.maxBytes, false, req.truncateAtCap};
  HeaderState headers{&res, 0, false, false, req.maxBytes, req.truncateAtCap};
  std::string url = req.url.str();
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  if (resolveList) curl_easy_setopt(curl, CURLOPT_RESOLVE, resolveList);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, req.userAgent.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headers);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, long(req.timeoutSeconds));
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                   long(std::min(req.timeoutSeconds, 10)));
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
  curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 60L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);  // crawler checks each hop
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  struct curl_slist* reqHeaders = nullptr;
  std::string inm, ims;
  if (!req.etag.empty()) {
    inm = "If-None-Match: " + req.etag;
    reqHeaders = curl_slist_append(reqHeaders, inm.c_str());
  }
  if (!req.lastModified.empty()) {
    ims = "If-Modified-Since: " + req.lastModified;
    reqHeaders = curl_slist_append(reqHeaders, ims.c_str());
  }
  for (const auto& h : req.extraHeaders) reqHeaders = curl_slist_append(reqHeaders, h.c_str());
  if (reqHeaders) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, reqHeaders);
  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.status);
  if (reqHeaders) curl_slist_free_all(reqHeaders);
  if (resolveList) curl_slist_free_all(resolveList);
  res.truncated = sink.overflow && req.truncateAtCap;
  if (headers.overflow) { res.error = "response headers exceeded 64 KiB"; return res; }
  if (headers.tooLarge) { res.error = "response exceeded max_bytes"; return res; }
  if (sink.overflow && !req.truncateAtCap) {
    res.error = "response exceeded max_bytes";
    return res;
  }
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
