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

using namespace searchbot;
static void usage() {
  std::fprintf(stderr,
      "usage: search-bot --config FILE [--seed URL]... [--approve DOMAIN]...\n"
      "                  [--max-pages N] [--max-depth N] [--dry-run]\n"
      "Environment: SEARCHBOT_DB_HOST/PORT/USER/PASSWORD/NAME for store=mysql,\n"
      "             SEARCH_API_KEY for the (provider-specific) search API adapter.\n");
}
int main(int argc, char** argv) {
  Config config;
  std::string configPath;
  bool dryRun = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    if (a == "--config") { const char* v = next(); if (!v) { usage(); return 2; } configPath = v; }
    else if (a == "--seed") { const char* v = next(); if (!v) { usage(); return 2; } config.seeds.push_back(v); }
    else if (a == "--approve") { const char* v = next(); if (!v) { usage(); return 2; } config.approvedDomains.insert(v); }
    else if (a == "--max-pages") { const char* v = next(); if (!v) { usage(); return 2; } config.maxPages = std::stoul(v); }
    else if (a == "--max-depth") { const char* v = next(); if (!v) { usage(); return 2; } config.maxDepth = std::stoi(v); }
    else if (a == "--dry-run") dryRun = true;
    else if (a == "--help" || a == "-h") { usage(); return 0; }
    else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); usage(); return 2; }
  }
  if (!configPath.empty()) {
    Config fromFile;
    std::string error;
    if (!fromFile.loadFile(configPath, error)) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return 2;
    }
    // CLI seeds/approvals/max-* override or extend the file.
    auto seeds = config.seeds;
    auto approved = config.approvedDomains;
    config = fromFile;
    config.seeds.insert(config.seeds.end(), seeds.begin(), seeds.end());
    config.approvedDomains.insert(approved.begin(), approved.end());
  }
  if (config.approvedDomains.empty()) {
    std::fprintf(stderr,
        "no approved domains: search-bot is default-deny and will crawl nothing.\n"
        "Add approved_domains to the config or pass --approve DOMAIN.\n");
    return 2;
  }
  if (config.seeds.empty()) {
    std::fprintf(stderr, "no seed URLs: add seeds to the config or pass --seed URL.\n");
    return 2;
  }
  if (!haveCurl()) {
    std::fprintf(stderr, "built without libcurl; install libcurl4-openssl-dev and rebuild.\n");
    return 2;
  }
  if (!config.searchApiUrl.empty() && !std::getenv("SEARCH_API_KEY"))
    std::fprintf(stderr,
        "note: search_api_url set but SEARCH_API_KEY is not; search discovery is\n"
        "provider-specific and not implemented in this build (see README).\n");
  std::unique_ptr<Store> store;
  if (config.storeKind == "mysql") {
    auto mysql = std::make_unique<MysqlStore>();
    auto env = [](const char* name, const char* fallback) {
      const char* v = std::getenv(name);
      return std::string(v ? v : fallback);
    };
    mysql->host = env("SEARCHBOT_DB_HOST", "127.0.0.1");
    mysql->port = unsigned(std::stoi(env("SEARCHBOT_DB_PORT", "3306")));
    mysql->user = env("SEARCHBOT_DB_USER", "");
    mysql->password = env("SEARCHBOT_DB_PASSWORD", "");
    mysql->database = env("SEARCHBOT_DB_NAME", "searchbot");
    store = std::move(mysql);
  } else if (config.storeKind == "file") {
    store = std::make_unique<FileStore>(config.outputPath);
  } else {
    std::fprintf(stderr, "unknown store '%s' (expected file or mysql)\n",
                 config.storeKind.c_str());
    return 2;
  }
  std::string error;
  if (!store->open(error)) {
    std::fprintf(stderr, "store: %s\n", error.c_str());
    return 1;
  }
  if (dryRun) {
    std::printf("dry run: %zu seed(s), %zu approved domain(s), max_depth=%d, "
                "max_pages=%zu, store=%s\n",
                config.seeds.size(), config.approvedDomains.size(), config.maxDepth,
                config.maxPages, config.storeKind.c_str());
    for (const auto& s : config.seeds) std::printf("  seed: %s\n", s.c_str());
    return 0;
  }
  Crawler crawler(config, *store);
  CrawlStats stats = crawler.run();
  std::printf("fetched=%zu stored=%zu not_modified=%zu robots_skipped=%zu "
              "domain_skipped=%zu duplicates=%zu errors=%zu\n",
              stats.fetched, stats.stored, stats.notModified, stats.skippedRobots,
              stats.skippedDomain, stats.skippedDuplicate, stats.errors);
  return stats.errors && !stats.stored ? 1 : 0;
}
