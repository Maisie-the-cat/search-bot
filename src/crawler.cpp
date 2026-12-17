// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cstdio>
#include <queue>
#include <thread>

namespace searchbot {
void Crawler::politeWait(const std::string& host, double extraDelaySeconds) {
  double delayMs = std::max<double>(config.perHostDelayMs, extraDelaySeconds * 1000.0);
  auto it = lastFetch_.find(host);
  if (it != lastFetch_.end()) {
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - it->second)
                       .count();
    if (elapsed < delayMs)
      std::this_thread::sleep_for(std::chrono::milliseconds(long(delayMs - elapsed)));
  }
  lastFetch_[host] = std::chrono::steady_clock::now();
}
const Robots& Crawler::robotsFor(const Url& url) {
  auto it = robotsCache_.find(url.origin());
  if (it != robotsCache_.end()) return it->second;
  Robots robots;  // fetched=false => disallow all until proven otherwise
  Url robotsUrl = url;
  robotsUrl.path = "/robots.txt";
  robotsUrl.query.clear();
  politeWait(url.host, 0);
  FetchRequest req{robotsUrl, config.userAgent, config.timeoutSeconds, 512u << 10, "", ""};
  FetchResult res = fetchUrl(req);
  if (res.ok()) robots = Robots::parse(res.body);
  else if (res.status >= 400 && res.status < 500) {
    robots.fetched = true;
    robots.allowAll = true;  // RFC 9309: 4xx => no restrictions
  }
  // 5xx / network error: keep fail-closed for this run.
  auto [pos, _] = robotsCache_.emplace(url.origin(), std::move(robots));
  return pos->second;
}
static std::vector<std::string> sitemapLocs(const std::string& xml) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while ((i = xml.find("<loc>", i)) != std::string::npos) {
    auto j = xml.find("</loc>", i);
    if (j == std::string::npos) break;
    out.push_back(decodeEntities(xml.substr(i + 5, j - i - 5)));
    i = j + 6;
  }
  return out;
}
CrawlStats Crawler::run() {
  CrawlStats stats;
  struct Item { Url url; int depth; };
  std::queue<Item> queue;
  std::set<std::string> seen;
  auto enqueue = [&](const Url& u, int depth) {
    if (!hostApproved(u.host, config.approvedDomains, config.allowSubdomains)) {
      ++stats.skippedDomain;
      return;
    }
    if (!seen.insert(u.str()).second) { ++stats.skippedDuplicate; return; }
    queue.push({u, depth});
  };
  for (const auto& seed : config.seeds) {
    auto u = parseUrl(seed);
    if (u) enqueue(*u, 0);
    else std::fprintf(stderr, "ignoring invalid seed: %s\n", seed.c_str());
  }
  std::set<std::string> sitemapsDone;
  while (!queue.empty() && stats.fetched < config.maxPages) {
    Item item = queue.front();
    queue.pop();
    const Robots& robots = robotsFor(item.url);
    if (!robots.allowed(config.userAgentToken, item.url.pathAndQuery())) {
      ++stats.skippedRobots;
      continue;
    }
    if (config.followSitemaps && item.depth == 0) {
      for (const auto& sm : robots.sitemaps) {
        auto smUrl = parseUrl(sm);
        if (!smUrl || !sitemapsDone.insert(smUrl->str()).second) continue;
        if (!hostApproved(smUrl->host, config.approvedDomains, config.allowSubdomains))
          continue;
        politeWait(smUrl->host, robots.crawlDelay(config.userAgentToken).value_or(0));
        FetchRequest req{*smUrl, config.userAgent, config.timeoutSeconds,
                         10u << 20, "", ""};
        FetchResult res = fetchUrl(req);
        if (res.ok())
          for (const auto& loc : sitemapLocs(res.body))
            if (auto u = parseUrl(loc)) enqueue(*u, 1);
      }
    }
    FetchResult res;
    for (int attempt = 0;; ++attempt) {
      politeWait(item.url.host, robots.crawlDelay(config.userAgentToken).value_or(0));
      FetchRequest req{item.url, config.userAgent, config.timeoutSeconds,
                       config.maxBytes, "", ""};
      auto vit = validators_.find(item.url.str());
      if (vit != validators_.end()) {
        req.etag = vit->second.first;
        req.lastModified = vit->second.second;
      }
      res = fetchUrl(req);
      bool retryable = res.status == 429 || res.status == 503;
      if (!retryable || attempt >= config.maxRetries) break;
      long wait = res.retryAfterSeconds >= 0
                      ? std::min<long>(res.retryAfterSeconds, 300)
                      : (1L << attempt) * 2;
      std::fprintf(stderr, "%s: HTTP %ld, backing off %lds\n",
                   item.url.str().c_str(), res.status, wait);
      std::this_thread::sleep_for(std::chrono::seconds(wait));
    }
    ++stats.fetched;
    store.saveFetch(item.url.str(), res.status, res.error);
    if (res.status == 304) { ++stats.notModified; continue; }
    if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
      if (auto target = resolveUrl(item.url, res.location)) enqueue(*target, item.depth);
      continue;
    }
    if (!res.ok()) {
      ++stats.errors;
      std::fprintf(stderr, "%s: HTTP %ld %s\n", item.url.str().c_str(), res.status,
                   res.error.c_str());
      continue;
    }
    validators_[item.url.str()] = {res.etag, res.lastModified};
    std::string type = res.contentType;
    std::transform(type.begin(), type.end(), type.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (!type.empty() && type.find("text/html") == std::string::npos &&
        type.find("application/xhtml") == std::string::npos)
      continue;  // only HTML pages are extracted
    Extracted ex = extractHtml(res.body);
    PageRecord page;
    page.url = item.url.str();
    page.finalUrl = item.url.str();
    page.title = ex.title;
    page.description = ex.description;
    page.text = ex.text;
    page.contentHash = sha256Hex(ex.text);
    page.status = res.status;
    for (const auto& link : ex.links)
      if (auto target = resolveUrl(item.url, link.href))
        page.links.push_back({target->str(), link.anchor});
    std::string error;
    if (store.savePage(page, error)) ++stats.stored;
    else {
      ++stats.errors;
      std::fprintf(stderr, "store failed for %s: %s\n", page.url.c_str(), error.c_str());
    }
    if (item.depth < config.maxDepth)
      for (const auto& link : page.links)
        if (auto target = parseUrl(link.href)) enqueue(*target, item.depth + 1);
  }
  return stats;
}
}  // namespace searchbot
