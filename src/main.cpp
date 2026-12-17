// SPDX-License-Identifier: GPL-3.0-only
// search-bot: a polite crawler for normal websites, within legal limits.
// Default-deny domain allowlist, robots.txt compliance (RFC 9309), per-host
// rate limiting, no login/paywall/CAPTCHA bypass, search via official APIs
// only. See README.md for the full policy and its limits.
#include "searchbot/searchbot.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>

using namespace searchbot;
static void usage() {
  std::fprintf(stderr,
      "usage: search-bot --config FILE [--seed URL]... [--approve DOMAIN]...\n"
      "                  [--max-pages N] [--max-depth N] [--concurrency N]\n"
      "                  [--search QUERY]... [--recrawl] [--dry-run]\n"
      "                  [--report-json] [--query TEXT]\n"
      "Environment: SEARCHBOT_DB_HOST/PORT/USER/PASSWORD/NAME for store=mysql,\n"
      "             SEARCH_API_KEY for the official search API adapter.\n"
      "Exit status: 0 = clean, 1 = crawl/store errors occurred, 2 = usage/config.\n");
}
int main(int argc, char** argv) {
  Config cli;
  std::string configPath;
  bool dryRun = false, reportJson = false;
  std::optional<long> cliMaxPages, cliMaxDepth, cliConcurrency;
  std::optional<std::string> query;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    auto needValue = [&](const char*& v) {
      v = next();
      if (!v) usage();
      return v != nullptr;
    };
    const char* v = nullptr;
    long n = 0;
    if (a == "--config") { if (!needValue(v)) return 2; configPath = v; }
    else if (a == "--seed") { if (!needValue(v)) return 2; cli.seeds.push_back(v); }
    else if (a == "--approve") {
      if (!needValue(v)) return 2;
      std::string dom = normaliseDomain(v);
      if (dom.empty()) {
        std::fprintf(stderr, "invalid --approve domain: %s\n", v);
        return 2;
      }
      cli.approvedDomains.insert(dom);
    }
    else if (a == "--max-pages") {
      if (!needValue(v)) return 2;
      if (!parseLongStrict(v, 1, 1000000, n)) {
        std::fprintf(stderr, "invalid --max-pages: %s\n", v);
        return 2;
      }
      cliMaxPages = n;
    }
    else if (a == "--max-depth") {
      if (!needValue(v)) return 2;
      if (!parseLongStrict(v, 0, 20, n)) {
        std::fprintf(stderr, "invalid --max-depth: %s\n", v);
        return 2;
      }
      cliMaxDepth = n;
    }
    else if (a == "--concurrency") {
      if (!needValue(v)) return 2;
      if (!parseLongStrict(v, 1, 64, n)) {
        std::fprintf(stderr, "invalid --concurrency: %s\n", v);
        return 2;
      }
      cliConcurrency = n;
    }
    else if (a == "--search") { if (!needValue(v)) return 2; cli.searchQueries.push_back(v); }
    else if (a == "--query") { if (!needValue(v)) return 2; query = v; }
    else if (a == "--recrawl") cli.recrawl = true;
    else if (a == "--dry-run") dryRun = true;
    else if (a == "--report-json") reportJson = true;
    else if (a == "--help" || a == "-h") { usage(); return 0; }
    else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); usage(); return 2; }
  }
  Config config;
  if (!configPath.empty()) {
    std::string error;
    if (!config.loadFile(configPath, error)) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return 2;
    }
  }
  // CLI overrides win over the file; seeds/approvals/queries extend it.
  config.seeds.insert(config.seeds.end(), cli.seeds.begin(), cli.seeds.end());
  config.approvedDomains.insert(cli.approvedDomains.begin(), cli.approvedDomains.end());
  config.searchQueries.insert(config.searchQueries.end(), cli.searchQueries.begin(),
                              cli.searchQueries.end());
  if (cliMaxPages) config.maxPages = std::size_t(*cliMaxPages);
  if (cliMaxDepth) config.maxDepth = int(*cliMaxDepth);
  if (cliConcurrency) config.maxConcurrency = int(*cliConcurrency);
  if (cli.recrawl) config.recrawl = true;
  {
    std::string error;
    if (!config.validate(error)) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return 2;
    }
  }
  if (dryRun) {
    // No store is opened and nothing is fetched: validate the plan only.
    int problems = 0;
    for (const auto& seed : config.seeds) {
      auto u = parseUrl(seed);
      if (!u) {
        std::printf("  seed INVALID: %s\n", seed.c_str());
        ++problems;
      } else if (!hostApproved(u->host, config.approvedDomains, config.allowSubdomains)) {
        std::printf("  seed NOT APPROVED: %s\n", seed.c_str());
        ++problems;
      } else {
        std::printf("  seed ok: %s\n", u->str().c_str());
      }
    }
    std::printf("dry run: %zu seed(s), %zu approved domain(s), max_depth=%d, "
                "max_pages=%zu, concurrency=%d, store=%s, problems=%d\n",
                config.seeds.size(), config.approvedDomains.size(), config.maxDepth,
                config.maxPages, config.maxConcurrency, config.storeKind.c_str(), problems);
    if (config.approvedDomains.empty()) {
      std::fprintf(stderr, "no approved domains: default-deny, would crawl nothing\n");
      ++problems;
    }
    return problems ? 2 : 0;
  }
  if (!query && config.approvedDomains.empty()) {
    std::fprintf(stderr,
        "no approved domains: search-bot is default-deny and will crawl nothing.\n"
        "Add approved_domains to the config or pass --approve DOMAIN.\n");
    return 2;
  }
  if (!query && config.seeds.empty() && config.searchQueries.empty()) {
    std::fprintf(stderr, "no seed URLs: add seeds to the config or pass --seed URL.\n");
    return 2;
  }
  if (!query && !haveCurl()) {
    std::fprintf(stderr, "built without libcurl; install libcurl4-openssl-dev and rebuild.\n");
    return 2;
  }
  std::unique_ptr<Store> store;
  if (config.storeKind == "mysql") {
    auto mysql = std::make_unique<MysqlStore>();
    auto env = [](const char* name, const char* fallback) {
      const char* v = std::getenv(name);
      return std::string(v ? v : fallback);
    };
    mysql->host = env("SEARCHBOT_DB_HOST", "127.0.0.1");
    long port = 0;
    if (!parseLongStrict(env("SEARCHBOT_DB_PORT", "3306"), 1, 65535, port)) {
      std::fprintf(stderr, "invalid SEARCHBOT_DB_PORT\n");
      return 2;
    }
    mysql->port = unsigned(port);
    mysql->user = env("SEARCHBOT_DB_USER", "");
    mysql->password = env("SEARCHBOT_DB_PASSWORD", "");
    mysql->database = env("SEARCHBOT_DB_NAME", "searchbot");
    mysql->tlsMode = config.dbTls;
    mysql->fetchRetentionDays = config.fetchRetentionDays;
    store = std::move(mysql);
  } else {
    store = std::make_unique<FileStore>(config.outputPath);
  }
  std::string error;
  if (!store->open(error)) {
    std::fprintf(stderr, "store: %s\n", error.c_str());
    return 1;
  }
  if (query) {
    std::vector<SearchHit> hits;
    if (!store->search(*query, 50, hits, error)) {
      std::fprintf(stderr, "query: %s\n", error.c_str());
      return 1;
    }
    for (const auto& hit : hits)
      std::printf("%s\t%s\n", hit.url.c_str(), hit.title.c_str());
    std::printf("%zu result(s)\n", hits.size());
    return 0;
  }
  Crawler crawler(config, *store);
  CrawlStats stats = crawler.run();
  if (reportJson) {
    std::printf(
        "{\"fetched\":%zu,\"stored\":%zu,\"unchanged\":%zu,\"not_modified\":%zu,"
        "\"robots_skipped\":%zu,\"domain_skipped\":%zu,\"duplicates\":%zu,"
        "\"noindex_skipped\":%zu,\"dropped_queue_full\":%zu,\"redirects\":%zu,"
        "\"retries\":%zu,\"sitemaps_fetched\":%zu,\"errors\":%zu}\n",
        stats.fetched, stats.stored, stats.unchanged, stats.notModified,
        stats.skippedRobots, stats.skippedDomain, stats.skippedDuplicate,
        stats.skippedNoindex, stats.droppedQueueFull, stats.redirects, stats.retries,
        stats.sitemapsFetched, stats.errors);
  } else {
    std::printf("fetched=%zu stored=%zu unchanged=%zu not_modified=%zu "
                "robots_skipped=%zu domain_skipped=%zu duplicates=%zu "
                "noindex_skipped=%zu dropped=%zu redirects=%zu retries=%zu "
                "sitemaps=%zu errors=%zu\n",
                stats.fetched, stats.stored, stats.unchanged, stats.notModified,
                stats.skippedRobots, stats.skippedDomain, stats.skippedDuplicate,
                stats.skippedNoindex, stats.droppedQueueFull, stats.redirects,
                stats.retries, stats.sitemapsFetched, stats.errors);
  }
  return stats.errors ? 1 : 0;
}
