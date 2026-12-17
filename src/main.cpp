// SPDX-License-Identifier: GPL-3.0-only
// search-bot: a polite crawler for normal websites, within legal limits.
// Default-deny domain allowlist, robots.txt compliance (RFC 9309), per-host
// rate limiting, no login/paywall/CAPTCHA bypass, search via official APIs
// only. See README.md for the full policy and its limits.
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <set>

using namespace searchbot;
static void usage() {
  std::fprintf(stderr,
      "usage: search-bot --config FILE [--seed URL]... [--approve DOMAIN]...\n"
      "                  [--max-pages N] [--max-depth N] [--concurrency N]\n"
      "                  [--search QUERY]... [--recrawl] [--dry-run]\n"
      "                  [--report-json] [--query TEXT]\n"
      "Values may also be given as --flag=value (required for values that\n"
      "start with '--').\n"
      "Environment: SEARCHBOT_DB_HOST/PORT/USER/PASSWORD/NAME for store=mysql,\n"
      "             SEARCH_API_KEY for the official search API adapter.\n"
      "Exit status: 0 = clean, 1 = crawl/store errors occurred, 2 = usage/config.\n");
}
// Make an untrusted string safe to print to a terminal: stored page
// titles/URLs, argv and config values can contain escape sequences
// (clear-screen, OSC hyperlinks, title changes), newlines that forge
// extra result lines, tabs that break the tab-separated query output,
// and bidi controls that visually reorder text. All become '?'; invalid
// UTF-8 is replaced and the result is length-capped.
static std::string sanitiseForTerminal(const std::string& s,
                                       std::size_t maxBytes = 512) {
  std::string clean = sanitiseUtf8(s);
  std::string out;
  out.reserve(std::min(clean.size(), maxBytes));
  for (std::size_t i = 0; i < clean.size();) {
    unsigned char c = static_cast<unsigned char>(clean[i]);
    std::size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (i + len > clean.size()) len = 1;
    std::uint32_t cp = c;
    if (len > 1) {
      cp = c & (0x7F >> len);
      for (std::size_t k = 1; k < len; ++k)
        cp = (cp << 6) |
             (static_cast<unsigned char>(clean[i + k]) & 0x3F);
    }
    bool unsafe = cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) ||
                  cp == 0x061C || cp == 0x200E || cp == 0x200F ||
                  (cp >= 0x202A && cp <= 0x202E) ||
                  (cp >= 0x2066 && cp <= 0x2069) || cp == 0xFEFF;
    if (out.size() + (unsafe ? 1 : len) > maxBytes) {
      out += "...";
      break;
    }
    if (unsafe) out += '?';
    else out.append(clean, i, len);
    i += len;
  }
  return out;
}
static bool isIpLiteralHost(const std::string& host) {
  return host.find(':') != std::string::npos ||
         std::all_of(host.begin(), host.end(), [](unsigned char c) {
           return std::isdigit(c) || c == '.';
         });
}
static bool isLocalHostName(const std::string& host) {
  return host == "localhost" ||
         (host.size() > 10 &&
          host.compare(host.size() - 10, 10, ".localhost") == 0);
}
// Mirror the fetcher's SSRF/port policy for one URL without any network
// access (dry-run must not resolve DNS): IP-literal and localhost hosts
// are checked against allow_private_addresses, and the effective port
// against allow_nonstandard_ports/allowed_ports. Hostnames that resolve
// to private addresses are still refused by the fetcher at crawl time.
// Returns "" when the URL passes, else a human-readable problem.
static std::string urlPolicyProblem(const Url& url, const Config& config) {
  if (url.str().size() > config.maxUrlLength)
    return "URL longer than max_url_length";
  if (!config.allowPrivateAddresses &&
      ((isIpLiteralHost(url.host) && isPrivateOrReservedIp(url.host)) ||
       isLocalHostName(url.host)))
    return "private/reserved address but allow_private_addresses is false";
  int port = url.effectivePort();
  if (port != 80 && port != 443 && !config.allowNonStandardPorts &&
      !config.allowedPorts.count(port))
    return "non-standard port " + std::to_string(port) +
           " but allow_nonstandard_ports is false and the port is not "
           "in allowed_ports";
  return "";
}
static bool searchApiKeyPresent() {
  const char* key = std::getenv("SEARCH_API_KEY");
  return key && *key;
}

int main(int argc, char** argv) {
  Config cli;
  std::string configPath;
  bool dryRun = false, reportJson = false, help = false;
  std::optional<long> cliMaxPages, cliMaxDepth, cliConcurrency;
  std::optional<std::string> query;
  std::set<std::string> seenScalarFlags;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    // Split --flag=value; the inline form is the escape hatch for values
    // that legitimately start with '--'.
    std::string flag = a;
    std::optional<std::string> inlineValue;
    if (a.rfind("--", 0) == 0) {
      auto eq = a.find('=');
      if (eq != std::string::npos) {
        flag = a.substr(0, eq);
        inlineValue = a.substr(eq + 1);
      }
    }
    static const std::set<std::string> kValueFlags = {
        "--config", "--seed", "--approve", "--max-pages", "--max-depth",
        "--concurrency", "--search", "--query"};
    static const std::set<std::string> kBoolFlags = {
        "--recrawl", "--dry-run", "--report-json", "--help"};
    std::string value;
    if (kValueFlags.count(flag)) {
      if (inlineValue) {
        value = *inlineValue;
      } else if (i + 1 < argc &&
                 std::string(argv[i + 1]).rfind("--", 0) != 0) {
        value = argv[++i];
      } else if (i + 1 < argc) {
        // A flag-like next argument is a missing value, not a seed/query
        // that happens to look like a flag: --seed --dry-run must not
        // silently seed "--dry-run" and skip the dry run.
        std::fprintf(stderr,
                     "missing value for %s (next argument '%s' looks like "
                     "a flag; use %s=VALUE if that is really the value)\n",
                     flag.c_str(),
                     sanitiseForTerminal(argv[i + 1]).c_str(), flag.c_str());
        usage();
        return 2;
      } else {
        std::fprintf(stderr, "missing value for %s\n", flag.c_str());
        usage();
        return 2;
      }
      if (value.empty()) {
        std::fprintf(stderr, "empty value for %s\n", flag.c_str());
        return 2;
      }
      static const std::set<std::string> kScalarFlags = {
          "--config", "--max-pages", "--max-depth", "--concurrency",
          "--query"};
      if (kScalarFlags.count(flag) && !seenScalarFlags.insert(flag).second) {
        std::fprintf(stderr, "duplicate flag %s\n", flag.c_str());
        return 2;
      }
    } else if (kBoolFlags.count(flag) || flag == "-h") {
      if (inlineValue) {
        std::fprintf(stderr, "%s does not take a value\n", flag.c_str());
        return 2;
      }
    } else {
      std::fprintf(stderr, "unknown argument: %s\n",
                   sanitiseForTerminal(a).c_str());
      usage();
      return 2;
    }
    long n = 0;
    if (flag == "--config") configPath = value;
    else if (flag == "--seed") cli.seeds.push_back(value);
    else if (flag == "--approve") {
      std::string dom = normaliseDomain(value);
      if (dom.empty()) {
        std::fprintf(stderr, "invalid --approve domain: %s\n",
                     sanitiseForTerminal(value).c_str());
        return 2;
      }
      cli.approvedDomains.insert(dom);
    } else if (flag == "--max-pages") {
      if (!parseLongStrict(value, 1, 1000000, n)) {
        std::fprintf(stderr, "invalid --max-pages: %s\n",
                     sanitiseForTerminal(value).c_str());
        return 2;
      }
      cliMaxPages = n;
    } else if (flag == "--max-depth") {
      if (!parseLongStrict(value, 0, 20, n)) {
        std::fprintf(stderr, "invalid --max-depth: %s\n",
                     sanitiseForTerminal(value).c_str());
        return 2;
      }
      cliMaxDepth = n;
    } else if (flag == "--concurrency") {
      if (!parseLongStrict(value, 1, 64, n)) {
        std::fprintf(stderr, "invalid --concurrency: %s\n",
                     sanitiseForTerminal(value).c_str());
        return 2;
      }
      cliConcurrency = n;
    } else if (flag == "--search") cli.searchQueries.push_back(value);
    else if (flag == "--query") query = value;
    else if (flag == "--recrawl") cli.recrawl = true;
    else if (flag == "--dry-run") dryRun = true;
    else if (flag == "--report-json") reportJson = true;
    else if (flag == "--help" || flag == "-h") help = true;
  }
  if (help) { usage(); return 0; }
  if (query && dryRun) {
    std::fprintf(stderr, "--query and --dry-run cannot be combined\n");
    return 2;
  }
  Config config;
  if (!configPath.empty()) {
    std::string error;
    if (!config.loadFile(configPath, error)) {
      std::fprintf(stderr, "%s\n", sanitiseForTerminal(error, 1024).c_str());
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
      std::fprintf(stderr, "%s\n", sanitiseForTerminal(error, 1024).c_str());
      return 2;
    }
  }
  if (dryRun) {
    // No store is opened and nothing is fetched or resolved: validate
    // the whole plan and exit nonzero if any part of it cannot run.
    int problems = 0;
    auto problem = [&](const std::string& msg) {
      std::printf("  problem: %s\n", sanitiseForTerminal(msg, 1024).c_str());
      ++problems;
    };
    if (config.approvedDomains.empty())
      problem("no approved domains: default-deny, would crawl nothing");
    if (config.seeds.empty() && config.searchQueries.empty())
      problem("no seed URLs and no search queries: nothing to crawl");
    std::size_t usableSeeds = 0;
    for (const auto& seed : config.seeds) {
      auto u = parseUrl(seed);
      if (!u) {
        problem("seed INVALID: " + seed);
      } else if (!hostApproved(u->host, config.approvedDomains,
                               config.allowSubdomains)) {
        problem("seed NOT APPROVED: " + seed);
      } else if (std::string why = urlPolicyProblem(*u, config);
                 !why.empty()) {
        problem("seed REFUSED (" + why + "): " + seed);
      } else {
        std::printf("  seed ok: %s\n",
                    sanitiseForTerminal(u->str(), 2048).c_str());
        ++usableSeeds;
      }
    }
    if (!config.seeds.empty() && usableSeeds == 0 &&
        config.searchQueries.empty())
      problem("no usable seeds: every seed is invalid, unapproved or "
              "refused by policy");
    if (!config.searchQueries.empty()) {
      if (config.searchApiUrl.empty())
        problem("search queries given but search_api_url is not set");
      if (!searchApiKeyPresent())
        problem("search queries given but SEARCH_API_KEY is not set");
      if (!config.searchApiUrl.empty()) {
        std::string probe = config.searchApiUrl;
        probe.replace(probe.find("{query}"), 7, "test");
        if (auto apiUrl = parseUrl(probe)) {
          if (std::string why = urlPolicyProblem(*apiUrl, config);
              !why.empty())
            problem("search_api_url REFUSED (" + why + "): " +
                    config.searchApiUrl);
          else
            std::printf("  search api ok: %zu quer%s via %s\n",
                        config.searchQueries.size(),
                        config.searchQueries.size() == 1 ? "y" : "ies",
                        sanitiseForTerminal(apiUrl->origin()).c_str());
        }
      }
    }
    std::printf("dry run: %zu seed(s), %zu approved domain(s), max_depth=%d, "
                "max_pages=%zu, concurrency=%d, store=%s, problems=%d\n",
                config.seeds.size(), config.approvedDomains.size(), config.maxDepth,
                config.maxPages, config.maxConcurrency, config.storeKind.c_str(), problems);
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
  if (!query && !config.searchQueries.empty() &&
      (config.searchApiUrl.empty() || !searchApiKeyPresent())) {
    std::fprintf(stderr,
        "search queries given but %s is missing; refusing to silently "
        "skip search discovery.\n",
        config.searchApiUrl.empty() ? "search_api_url" : "SEARCH_API_KEY");
    return 2;
  }
  if (!query && !config.seeds.empty() && config.searchQueries.empty()) {
    // Every seed unusable means the crawl would do nothing and exit 0.
    bool anyUsable = false;
    for (const auto& seed : config.seeds) {
      auto u = parseUrl(seed);
      if (u && hostApproved(u->host, config.approvedDomains,
                            config.allowSubdomains) &&
          urlPolicyProblem(*u, config).empty())
        anyUsable = true;
      else
        std::fprintf(stderr, "warning: seed will be skipped: %s\n",
                     sanitiseForTerminal(seed, 2048).c_str());
    }
    if (!anyUsable) {
      std::fprintf(stderr,
                   "no usable seeds: every seed is invalid, unapproved "
                   "or refused by policy (try --dry-run for details)\n");
      return 2;
    }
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
    std::fprintf(stderr, "store: %s\n",
                 sanitiseForTerminal(error, 1024).c_str());
    return 1;
  }
  if (query) {
    std::vector<SearchHit> hits;
    if (!store->search(*query, 50, hits, error)) {
      std::fprintf(stderr, "query: %s\n",
                   sanitiseForTerminal(error, 1024).c_str());
      return 1;
    }
    for (const auto& hit : hits)
      std::printf("%s\t%s\n", sanitiseForTerminal(hit.url, 2048).c_str(),
                  sanitiseForTerminal(hit.title).c_str());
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
