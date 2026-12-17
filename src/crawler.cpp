// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>
#ifdef SEARCHBOT_HAVE_ZLIB
#include <zlib.h>
#endif

namespace searchbot {
namespace {
std::string lowerStr(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
std::string urlEncode(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
    else {
      char buf[4];
      std::snprintf(buf, sizeof buf, "%%%02X", c);
      out += buf;
    }
  }
  return out;
}
std::string stripTracking(const std::string& query) {
  static const std::set<std::string> kParams = {
      "utm_source", "utm_medium", "utm_campaign", "utm_term", "utm_content",
      "fbclid", "gclid", "msclkid", "mc_cid", "mc_eid"};
  std::string out;
  std::size_t i = 0;
  while (i <= query.size()) {
    auto amp = query.find('&', i);
    if (amp == std::string::npos) amp = query.size();
    std::string pair = query.substr(i, amp - i);
    std::string name = lowerStr(pair.substr(0, pair.find('=')));
    if (!pair.empty() && !kParams.count(name)) {
      if (!out.empty()) out += "&";
      out += pair;
    }
    if (amp == query.size()) break;
    i = amp + 1;
  }
  return out;
}
std::vector<std::string> sitemapLocs(const std::string& xml, std::size_t cap) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (out.size() < cap && (i = xml.find("<loc>", i)) != std::string::npos) {
    auto j = xml.find("</loc>", i);
    if (j == std::string::npos) break;
    std::string loc = decodeEntities(xml.substr(i + 5, j - i - 5));
    auto a = loc.find_first_not_of(" \t\r\n");
    auto b = loc.find_last_not_of(" \t\r\n");
    if (a != std::string::npos) out.push_back(loc.substr(a, b - a + 1));
    i = j + 6;
  }
  return out;
}
std::string gunzip(const std::string& body, std::size_t cap) {
#ifdef SEARCHBOT_HAVE_ZLIB
  z_stream zs{};
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(body.data()));
  zs.avail_in = static_cast<uInt>(body.size());
  if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return "";
  std::string out;
  char chunk[16384];
  int rc = Z_OK;
  while (rc == Z_OK && out.size() <= cap) {
    zs.next_out = reinterpret_cast<Bytef*>(chunk);
    zs.avail_out = sizeof chunk;
    rc = inflate(&zs, Z_NO_FLUSH);
    out.append(chunk, sizeof chunk - zs.avail_out);
  }
  inflateEnd(&zs);
  return out.size() > cap ? "" : out;
#else
  (void)body;
  (void)cap;
  return "";
#endif
}
// Extract result URLs from common official search-API JSON shapes:
// {"results":[{"url":...}]}, Google CSE {"items":[{"link":...}]},
// Bing {"webPages":{"value":[{"url":...}]}}. Bounded and approval-filtered
// by the caller; this never scrapes a search engine's HTML pages.
std::vector<std::string> searchApiUrls(const std::string& json, std::size_t cap) {
  std::vector<std::string> out;
  for (const char* key : {"\"url\"", "\"link\""}) {
    std::size_t i = 0;
    while (out.size() < cap && (i = json.find(key, i)) != std::string::npos) {
      auto colon = json.find(':', i + std::strlen(key));
      if (colon == std::string::npos) break;
      auto q1 = json.find('"', colon);
      if (q1 == std::string::npos) break;
      std::string value;
      std::size_t j = q1 + 1;
      for (; j < json.size() && json[j] != '"'; ++j) {
        if (json[j] == '\\' && j + 1 < json.size()) {
          char e = json[++j];
          value += e == '/' ? '/' : e;
        } else value += json[j];
      }
      if (value.rfind("http", 0) == 0) out.push_back(value);
      i = j;
    }
  }
  return out;
}

struct Item {
  Url url;
  int depth;
};

struct Shared {
  const Config& config;
  Store& store;
  CrawlStats stats;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Item> queue;
  std::unordered_set<std::string> seen;
  std::unordered_map<std::string, Robots> robotsCache;
  std::unordered_map<std::string, std::chrono::steady_clock::time_point> hostReadyAt;
  std::unordered_set<std::string> hostsInFlight;
  std::unordered_set<std::string> sitemapOriginsDone;
  std::unordered_map<std::string, std::pair<std::string, std::string>> validators;
  std::size_t reserved = 0;   // pages claimed against maxPages
  std::size_t inFlight = 0;
  std::mutex storeMutex;
  std::mutex logMutex;

  Shared(const Config& c, Store& s) : config(c), store(s) {}

  void log(const std::string& msg) {
    if (config.logLevel == "quiet") return;
    std::lock_guard<std::mutex> lock(logMutex);
    std::time_t t = std::time(nullptr);
    char buf[32];
    std::strftime(buf, sizeof buf, "%H:%M:%S", std::localtime(&t));
    std::fprintf(stderr, "[%s] %s\n", buf, msg.c_str());
  }
  FetchRequest makeRequest(const Url& url, std::size_t maxBytes) {
    FetchRequest req;
    req.url = url;
    req.userAgent = config.userAgent;
    req.timeoutSeconds = config.timeoutSeconds;
    req.maxBytes = maxBytes;
    req.allowPrivateAddresses = config.allowPrivateAddresses;
    req.allowNonStandardPorts = config.allowNonStandardPorts;
    req.allowedPorts = config.allowedPorts;
    return req;
  }
  // Completion-based politeness: the next fetch to a host may start only
  // after the previous one finished plus the delay. Per-host fetching is
  // serial (hostsInFlight), so waiting here never races another worker on
  // the same host.
  void politeWait(const std::string& host, double extraDelaySeconds) {
    double delayMs = std::max<double>(config.perHostDelayMs, extraDelaySeconds * 1000.0);
    std::chrono::steady_clock::time_point ready;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = hostReadyAt.find(host);
      ready = it == hostReadyAt.end() ? std::chrono::steady_clock::now() : it->second;
      // Claim the slot so concurrent same-host work (robots/sitemap) queues
      // behind this fetch.
      auto start = std::max(ready, std::chrono::steady_clock::now());
      hostReadyAt[host] = start + std::chrono::milliseconds(long(delayMs));
      ready = start;
    }
    auto now = std::chrono::steady_clock::now();
    if (ready > now) std::this_thread::sleep_for(ready - now);
  }
  void markHostDone(const std::string& host, double extraDelaySeconds) {
    double delayMs = std::max<double>(config.perHostDelayMs, extraDelaySeconds * 1000.0);
    std::lock_guard<std::mutex> lock(mutex);
    hostReadyAt[host] = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(long(delayMs));
  }
  // Fetch robots.txt for an origin (following same-origin redirects),
  // applying RFC 9309 status semantics. Caller must not hold mutex.
  Robots fetchRobots(const Url& url) {
    Robots robots;  // fail closed until proven otherwise
    Url current = url;
    current.path = "/robots.txt";
    current.query.clear();
    for (int hop = 0; hop <= 5; ++hop) {
      politeWait(current.host, 0);
      FetchRequest req = makeRequest(current, 1u << 20);
      req.truncateAtCap = true;  // parse the permitted prefix of a huge file
      FetchResult res = fetchUrl(req);
      markHostDone(current.host, 0);
      if (res.ok()) return Robots::parse(res.body);
      if (res.status == 401 || res.status == 403) {
        robots.fetched = true;
        robots.disallowAll = true;  // RFC 9309: complete disallowance
        return robots;
      }
      if (res.status >= 400 && res.status < 500 && res.status != 429) {
        robots.fetched = true;
        robots.allowAll = true;  // other 4xx: no restrictions
        return robots;
      }
      if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
        auto target = resolveUrl(current, res.location);
        // Only same-origin robots redirects are followed; a redirect to an
        // unapproved origin fails closed rather than fetching off-allowlist.
        if (!target || target->origin() != url.origin()) return robots;
        current = *target;
        continue;
      }
      log(current.str() + ": robots.txt unavailable (HTTP " +
          std::to_string(res.status) + " " + res.error +
          "); failing closed for this origin");
      return robots;  // 429 / 5xx / network: fail closed for this run
    }
    return robots;
  }
  Robots robotsFor(const Url& url) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = robotsCache.find(url.origin());
      if (it != robotsCache.end()) return it->second;
    }
    Robots robots = fetchRobots(url);
    std::lock_guard<std::mutex> lock(mutex);
    auto [pos, inserted] = robotsCache.emplace(url.origin(), robots);
    return pos->second;
  }
  bool enqueueLocked(const Url& uIn, int depth) {
    Url u = uIn;
    if (config.stripTrackingParams) u.query = stripTracking(u.query);
    if (u.str().size() > config.maxUrlLength) {
      ++stats.droppedQueueFull;
      return false;
    }
    if (!hostApproved(u.host, config.approvedDomains, config.allowSubdomains)) {
      ++stats.skippedDomain;
      return false;
    }
    if (seen.count(u.str())) {
      ++stats.skippedDuplicate;
      return false;
    }
    if (queue.size() >= config.maxQueue || seen.size() >= config.maxSeen) {
      ++stats.droppedQueueFull;
      return false;
    }
    seen.insert(u.str());
    queue.push_back({u, depth});
    cv.notify_all();
    return true;
  }
  void enqueue(const Url& u, int depth) {
    std::lock_guard<std::mutex> lock(mutex);
    enqueueLocked(u, depth);
  }
  void expandSitemaps(const Url& seedUrl, const Robots& robots) {
    if (!config.followSitemaps) return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!sitemapOriginsDone.insert(seedUrl.origin()).second) return;
    }
    std::deque<std::pair<Url, int>> pending;  // url, index depth
    for (const auto& sm : robots.sitemaps)
      if (auto u = parseUrl(sm)) pending.push_back({*u, 0});
    std::unordered_set<std::string> done;
    std::size_t fetchedCount = 0;
    while (!pending.empty() && fetchedCount < config.maxSitemaps) {
      auto [smUrl, indexDepth] = pending.front();
      pending.pop_front();
      if (!done.insert(smUrl.str()).second) continue;
      if (!hostApproved(smUrl.host, config.approvedDomains, config.allowSubdomains))
        continue;
      Robots smRobots = robotsFor(smUrl);
      if (!smRobots.allowed(config.userAgentToken, smUrl.pathAndQuery())) continue;
      politeWait(smUrl.host, smRobots.crawlDelay(config.userAgentToken).value_or(0));
      FetchResult res = fetchUrl(makeRequest(smUrl, 10u << 20));
      markHostDone(smUrl.host, smRobots.crawlDelay(config.userAgentToken).value_or(0));
      ++fetchedCount;
      {
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.sitemapsFetched;
      }
      if (!res.ok()) continue;
      std::string body = res.body;
      bool gzipped = body.size() >= 2 &&
                     static_cast<unsigned char>(body[0]) == 0x1f &&
                     static_cast<unsigned char>(body[1]) == 0x8b;
      if (gzipped) {
        body = gunzip(body, 50u << 20);
        if (body.empty()) {
          log("sitemap gzip could not be decompressed (zlib build?): " + smUrl.str());
          continue;
        }
      }
      bool isIndex = body.find("<sitemapindex") != std::string::npos;
      for (const auto& loc : sitemapLocs(body, config.maxQueue)) {
        auto u = parseUrl(loc);
        if (!u) continue;
        if (isIndex) {
          if (indexDepth < 2) pending.push_back({*u, indexDepth + 1});
        } else {
          enqueue(*u, 1);
        }
      }
    }
  }
  void processItem(const Item& item);
  void worker() {
    while (true) {
      Item item;
      {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
          if (reserved >= config.maxPages) return;
          // Pick the first queued item whose host is not already fetching.
          auto it = std::find_if(queue.begin(), queue.end(), [&](const Item& q) {
            return !hostsInFlight.count(q.url.host);
          });
          if (it != queue.end()) {
            item = *it;
            queue.erase(it);
            hostsInFlight.insert(item.url.host);
            ++inFlight;
            ++reserved;
            break;
          }
          if (queue.empty() && inFlight == 0) return;
          cv.wait_for(lock, std::chrono::milliseconds(50));
        }
      }
      processItem(item);
      {
        std::lock_guard<std::mutex> lock(mutex);
        hostsInFlight.erase(item.url.host);
        --inFlight;
        cv.notify_all();
      }
    }
  }
};

void Shared::processItem(const Item& item) {
  Url current = item.url;
  std::unordered_set<std::string> chain;
  for (int redirectHop = 0;; ++redirectHop) {
    Robots robots = robotsFor(current);
    if (!robots.allowed(config.userAgentToken, current.pathAndQuery())) {
      std::lock_guard<std::mutex> lock(mutex);
      ++stats.skippedRobots;
      return;
    }
    if (item.depth == 0 && redirectHop == 0) expandSitemaps(current, robots);
    double crawlDelay = robots.crawlDelay(config.userAgentToken).value_or(0);
    FetchResult res;
    for (int attempt = 0;; ++attempt) {
      politeWait(current.host, crawlDelay);
      FetchRequest req = makeRequest(current, config.maxBytes);
      {
        std::lock_guard<std::mutex> lock(mutex);
        auto vit = validators.find(current.str());
        if (vit != validators.end()) {
          req.etag = vit->second.first;
          req.lastModified = vit->second.second;
        }
      }
      res = fetchUrl(req);
      markHostDone(current.host, crawlDelay);
      bool retryable = !res.error.empty() || res.status == 429 || res.status == 500 ||
                       res.status == 502 || res.status == 503 || res.status == 504;
      // A size-cap error will not fix itself.
      if (res.error.find("max_bytes") != std::string::npos) retryable = false;
      if (!retryable || attempt >= config.maxRetries) break;
      long backoff = (1L << attempt) * 2;
      long wait = std::max(backoff, res.retryAfterSeconds);
      if (wait > config.maxRetryWaitSeconds) {
        // Never retry earlier than Retry-After instructs; if the required
        // wait exceeds the configured cap, give up on this URL instead.
        log(current.str() + ": Retry-After " + std::to_string(wait) +
            "s exceeds max_retry_wait_seconds; not retrying");
        break;
      }
      {
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.retries;
      }
      log(current.str() + ": HTTP " + std::to_string(res.status) + " " + res.error +
          ", backing off " + std::to_string(wait) + "s");
      std::this_thread::sleep_for(std::chrono::seconds(wait));
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++stats.fetched;
    }
    {
      std::lock_guard<std::mutex> lock(storeMutex);
      store.saveFetch(current.str(), res.status, res.error);
    }
    if (res.status == 304) {
      std::lock_guard<std::mutex> lock(mutex);
      ++stats.notModified;
      return;
    }
    if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
      auto target = resolveUrl(current, res.location);
      if (!target) {
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.errors;
        return;
      }
      if (redirectHop >= config.maxRedirects) {
        log(current.str() + ": redirect chain exceeds max_redirects");
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.errors;
        return;
      }
      if (current.scheme == "https" && target->scheme == "http" &&
          !config.allowHttpsDowngrade) {
        log(current.str() + ": refusing https->http downgrade redirect");
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.errors;
        return;
      }
      if (!hostApproved(target->host, config.approvedDomains, config.allowSubdomains)) {
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.skippedDomain;
        return;
      }
      if (!chain.insert(target->str()).second) {
        log(current.str() + ": redirect loop");
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.errors;
        return;
      }
      {
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.redirects;
        // The final URL is the page identity; mark it seen so a direct
        // link to it does not refetch.
        seen.insert(target->str());
      }
      current = *target;
      continue;
    }
    if (!res.ok()) {
      std::lock_guard<std::mutex> lock(mutex);
      ++stats.errors;
      log(current.str() + ": HTTP " + std::to_string(res.status) + " " + res.error);
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      validators[current.str()] = {res.etag, res.lastModified};
    }
    std::string type = lowerStr(res.contentType);
    bool htmlType = type.find("text/html") != std::string::npos ||
                    type.find("application/xhtml") != std::string::npos;
    if (!htmlType) {
      // Missing Content-Type is not assumed to be HTML.
      if (config.logLevel == "debug")
        log(current.str() + ": skipping non-HTML content type '" + res.contentType + "'");
      return;
    }
    Extracted ex = extractHtml(res.body, res.charset);
    // Page-level directives: meta robots and X-Robots-Tag.
    std::string xRobots = res.xRobotsTag;
    bool noindex = ex.noindex || xRobots.find("noindex") != std::string::npos ||
                   xRobots.find("none") != std::string::npos;
    bool nofollow = ex.nofollow || xRobots.find("nofollow") != std::string::npos ||
                    xRobots.find("none") != std::string::npos;
    // Resolve links against <base href> when present and valid.
    Url linkBase = current;
    if (!ex.baseHref.empty())
      if (auto b = resolveUrl(current, ex.baseHref)) linkBase = *b;
    std::vector<Link> resolvedLinks;
    for (const auto& link : ex.links) {
      if (resolvedLinks.size() >= config.maxLinksPerPage) break;
      if (auto target = resolveUrl(linkBase, link.href))
        resolvedLinks.push_back({target->str(), link.anchor});
    }
    std::string canonical;
    if (!ex.canonical.empty())
      if (auto c = resolveUrl(linkBase, ex.canonical)) canonical = c->str();
    if (noindex) {
      std::lock_guard<std::mutex> lock(mutex);
      ++stats.skippedNoindex;
      log(current.str() + ": noindex, not stored");
    } else {
      PageRecord page;
      page.url = item.url.str();
      page.finalUrl = current.str();
      page.canonical = canonical;
      page.title = ex.title;
      page.description = ex.description;
      page.text = ex.text;
      page.language = ex.language;
      page.simhash = simhash64(ex.text);
      page.openGraph = ex.openGraph;
      page.jsonLd = ex.jsonLd;
      page.etag = res.etag;
      page.lastModified = res.lastModified;
      page.status = res.status;
      page.links = resolvedLinks;
      // Hash covers title/description/text/links/structured data, so any
      // meaningful change is detected.
      std::string hashInput = page.title + "\n" + page.description + "\n" + page.text;
      for (const auto& l : page.links) hashInput += "\n" + l.href;
      for (const auto& [k, v] : page.openGraph) hashInput += "\n" + k + "=" + v;
      for (const auto& b : page.jsonLd) hashInput += "\n" + b;
      page.contentHash = sha256Hex(hashInput);
      std::string error;
      SaveOutcome outcome;
      {
        std::lock_guard<std::mutex> lock(storeMutex);
        outcome = store.savePage(page, error);
      }
      std::lock_guard<std::mutex> lock(mutex);
      if (outcome.ok) {
        if (outcome.unchanged) ++stats.unchanged;
        else ++stats.stored;
      } else {
        ++stats.errors;
        log("store failed for " + page.url + ": " + error);
      }
    }
    if (!nofollow && item.depth < config.maxDepth)
      for (const auto& link : resolvedLinks)
        if (auto target = parseUrl(link.href)) enqueue(*target, item.depth + 1);
    return;
  }
}
}  // namespace

CrawlStats Crawler::run() {
  Shared shared(config, store);
  for (const auto& [url, v] : store.loadValidators()) shared.validators[url] = v;
  // Official search-API discovery (never SERP scraping). Results are
  // approval-filtered like any other seed.
  if (!config.searchQueries.empty()) {
    const char* key = std::getenv("SEARCH_API_KEY");
    if (config.searchApiUrl.empty() || !key || !*key) {
      shared.log("search queries given but search_api_url / SEARCH_API_KEY missing; "
                 "skipping search discovery");
    } else {
      for (const auto& query : config.searchQueries) {
        std::string url = config.searchApiUrl;
        auto pos = url.find("{query}");
        if (pos != std::string::npos) url.replace(pos, 7, urlEncode(query));
        auto apiUrl = parseUrl(url);
        if (!apiUrl) continue;
        FetchRequest req = shared.makeRequest(*apiUrl, 2u << 20);
        req.extraHeaders.push_back(std::string("Authorization: Bearer ") + key);
        req.extraHeaders.push_back("Accept: application/json");
        FetchResult res = fetchUrl(req);
        if (!res.ok()) {
          shared.log("search API request failed: HTTP " + std::to_string(res.status) +
                     " " + res.error);
          ++shared.stats.errors;
          continue;
        }
        for (const auto& resultUrl : searchApiUrls(res.body, 100))
          if (auto u = parseUrl(resultUrl)) shared.enqueue(*u, 0);
      }
    }
  }
  for (const auto& seed : config.seeds) {
    auto u = parseUrl(seed);
    if (u) shared.enqueue(*u, 0);
    else shared.log("ignoring invalid seed: " + seed);
  }
  int workers = std::max(1, std::min(config.maxConcurrency, 64));
  std::vector<std::thread> threads;
  threads.reserve(std::size_t(workers));
  for (int i = 0; i < workers; ++i) threads.emplace_back([&] { shared.worker(); });
  for (auto& t : threads) t.join();
  return shared.stats;
}
}  // namespace searchbot
