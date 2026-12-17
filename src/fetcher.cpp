// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#ifdef SEARCHBOT_HAVE_CURL
#include <curl/curl.h>
#endif

namespace searchbot {
bool haveCurl() {
#ifdef SEARCHBOT_HAVE_CURL
  return true;
#else
  return false;
#endif
}
#ifdef SEARCHBOT_HAVE_CURL
namespace {
struct Sink { std::string body; std::size_t maxBytes; bool overflow = false; };
std::size_t writeCb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
  auto* sink = static_cast<Sink*>(ud);
  std::size_t n = size * nmemb;
  if (sink->body.size() + n > sink->maxBytes) { sink->overflow = true; return 0; }
  sink->body.append(ptr, n);
  return n;
}
std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
std::size_t headerCb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
  auto* res = static_cast<FetchResult*>(ud);
  std::string line(ptr, size * nmemb);
  auto colon = line.find(':');
  if (colon != std::string::npos) {
    std::string name = lower(trim(line.substr(0, colon)));
    std::string value = trim(line.substr(colon + 1));
    if (name == "etag") res->etag = value;
    else if (name == "last-modified") res->lastModified = value;
    else if (name == "location") res->location = value;
    else if (name == "content-type") res->contentType = value;
    else if (name == "retry-after") {
      try { res->retryAfterSeconds = std::stol(value); } catch (...) {}
    }
  }
  return size * nmemb;
}
}  // namespace
FetchResult fetchUrl(const FetchRequest& req) {
  FetchResult res;
  CURL* curl = curl_easy_init();
  if (!curl) { res.error = "curl init failed"; return res; }
  Sink sink{"", req.maxBytes, false};
  std::string url = req.url.str();
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_USERAGENT, req.userAgent.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCb);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &res);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, long(req.timeoutSeconds));
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);  // crawler checks each hop
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  struct curl_slist* headers = nullptr;
  std::string inm, ims;
  if (!req.etag.empty()) {
    inm = "If-None-Match: " + req.etag;
    headers = curl_slist_append(headers, inm.c_str());
  }
  if (!req.lastModified.empty()) {
    ims = "If-Modified-Since: " + req.lastModified;
    headers = curl_slist_append(headers, ims.c_str());
  }
  if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res.status);
  if (headers) curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (sink.overflow) { res.error = "response exceeded max_bytes"; return res; }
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
