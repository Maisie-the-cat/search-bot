// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace searchbot {

// ---------- URL ----------
struct Url {
  std::string scheme;  // http or https
  std::string host;    // lower-case, no port, no brackets, no trailing dot
  int port = 0;        // 0 = default for scheme
  std::string path = "/";
  std::string query;   // without '?'
  int effectivePort() const { return port ? port : (scheme == "https" ? 443 : 80); }
  bool isIpv6() const { return host.find(':') != std::string::npos; }
  std::string str() const;
  std::string origin() const;
  std::string pathAndQuery() const;
};
std::optional<Url> parseUrl(const std::string& input);
std::optional<Url> resolveUrl(const Url& base, const std::string& ref);
std::string normalisePath(const std::string& path);
std::string normalisePercent(const std::string& s);
bool hostApproved(const std::string& host, const std::set<std::string>& approved,
                  bool allowSubdomains);
// Normalise an operator-supplied approved domain ("HTTPS://Example.COM./x"
// -> "example.com"). Returns "" when invalid.
std::string normaliseDomain(const std::string& input);
// True for loopback/private/link-local/reserved/multicast/documentation/
// CGNAT/unspecified addresses (IPv4, IPv6, and v4-mapped IPv6).
bool isPrivateOrReservedIp(const std::string& ip);

// ---------- robots.txt (RFC 9309) ----------
struct Robots {
  struct Rule { bool allow; std::string pattern; };
  struct Group {
    std::vector<std::string> agents;
    std::vector<Rule> rules;
    std::optional<double> crawlDelaySeconds;
  };
  std::vector<Group> groups;
  std::vector<std::string> sitemaps;
  bool fetched = false;   // false => treat as disallow-all (fail closed)
  bool allowAll = false;  // e.g. 404 robots.txt => no restrictions
  bool disallowAll = false;  // 401/403 robots.txt => no crawling
  static Robots parse(const std::string& text);
  bool allowed(const std::string& userAgentToken, const std::string& pathAndQuery) const;
  std::optional<double> crawlDelay(const std::string& userAgentToken) const;
};
bool robotsPatternMatch(const std::string& pattern, const std::string& path);

// ---------- HTML extraction ----------
struct Link { std::string href; std::string anchor; };
struct Extracted {
  std::string title;
  std::string description;
  std::map<std::string, std::string> openGraph;
  std::vector<std::string> jsonLd;
  std::string text;
  std::vector<Link> links;
  std::string baseHref;    // first <base href>, if any
  std::string canonical;   // <link rel="canonical">, if any
  std::string metaRobots;  // lower-case directives, comma separated
  std::string language;    // <html lang> or detected language code
  bool noindex = false;
  bool nofollow = false;
};
// charsetHint: charset from the HTTP Content-Type header, may be empty.
Extracted extractHtml(const std::string& html, const std::string& charsetHint = "");
std::string decodeEntities(const std::string& s);
std::string decodeToUtf8(const std::string& body, const std::string& charsetHint);
std::string sanitiseUtf8(const std::string& s);
std::string sha256Hex(const std::string& data);
std::uint64_t simhash64(const std::string& text);
std::string detectLanguage(const std::string& text);

// ---------- Fetching ----------
struct FetchRequest {
  Url url;
  std::string userAgent;
  int timeoutSeconds = 20;
  std::size_t maxBytes = 5u << 20;
  std::string etag, lastModified;
  bool allowPrivateAddresses = false;
  bool allowNonStandardPorts = false;
  std::set<int> allowedPorts;      // extra ports beyond 80/443
  bool truncateAtCap = false;      // keep first maxBytes instead of erroring
  std::vector<std::string> extraHeaders;  // e.g. search-API Authorization
};
struct FetchResult {
  long status = 0;
  std::string body, contentType, charset, etag, lastModified, location;
  std::string xRobotsTag;
  long retryAfterSeconds = -1;
  std::string error;
  bool truncated = false;
  bool ok() const { return error.empty() && status >= 200 && status < 300; }
};
FetchResult fetchUrl(const FetchRequest& req);
bool haveCurl();
long parseRetryAfter(const std::string& value);  // seconds or HTTP-date; -1 if invalid

// ---------- Storage ----------
struct PageRecord {
  std::string url, finalUrl, canonical, title, description, text, contentHash;
  std::string language;
  std::uint64_t simhash = 0;
  std::map<std::string, std::string> openGraph;
  std::vector<std::string> jsonLd;
  std::string etag, lastModified;
  long status = 0;
  std::vector<Link> links;
};
struct SaveOutcome { bool ok = false; bool unchanged = false; };
struct SearchHit { std::string url, title; };
struct Store {
  virtual ~Store() = default;
  virtual bool open(std::string& error) = 0;
  virtual SaveOutcome savePage(const PageRecord& page, std::string& error) = 0;
  virtual bool saveFetch(const std::string& url, long status, const std::string& errorText) = 0;
  // url -> {etag, lastModified} for conditional recrawl across runs.
  virtual std::map<std::string, std::pair<std::string, std::string>> loadValidators() {
    return {};
  }
  virtual bool search(const std::string& query, std::size_t limit,
                      std::vector<SearchHit>& hits, std::string& error) = 0;
};
// JSON-lines file store: default, no database required. Append-only with an
// exclusive file lock, flush+fsync per record, dedup of unchanged pages.
struct FileStore : Store {
  explicit FileStore(std::string path) : path_(std::move(path)) {}
  ~FileStore() override;
  bool open(std::string& error) override;
  SaveOutcome savePage(const PageRecord& page, std::string& error) override;
  bool saveFetch(const std::string& url, long status, const std::string& errorText) override;
  std::map<std::string, std::pair<std::string, std::string>> loadValidators() override;
  bool search(const std::string& query, std::size_t limit,
              std::vector<SearchHit>& hits, std::string& error) override;
 private:
  std::string path_;
  void* stream_ = nullptr;  // std::ofstream*
  int fd_ = -1;
  std::map<std::string, std::string> knownHashes_;  // url -> content hash
  std::map<std::string, std::pair<std::string, std::string>> validators_;
  bool appendLine(const std::string& line, std::string& error);
};
// MariaDB/MySQL store using prepared statements. Compiled in only when the
// MariaDB Connector/C headers are found at build time; otherwise open()
// reports that clearly instead of pretending to store anything.
struct MysqlStore : Store {
  std::string host = "127.0.0.1", user, password, database;
  unsigned port = 3306;
  std::string tlsMode = "preferred";  // preferred | require | disabled
  int fetchRetentionDays = 0;         // 0 = keep fetch log forever
  bool open(std::string& error) override;
  SaveOutcome savePage(const PageRecord& page, std::string& error) override;
  bool saveFetch(const std::string& url, long status, const std::string& errorText) override;
  std::map<std::string, std::pair<std::string, std::string>> loadValidators() override;
  bool search(const std::string& query, std::size_t limit,
              std::vector<SearchHit>& hits, std::string& error) override;
  ~MysqlStore() override;
 private:
  void* conn_ = nullptr;  // MYSQL*
  void* stmtCache_ = nullptr;
  bool useValuesUpsert_ = true;  // MariaDB / old MySQL: VALUES(); MySQL 8: row alias
  bool ensureConnected(std::string& error);
};
bool haveMysql();
std::string jsonEscape(const std::string& s);

// ---------- Config ----------
struct Config {
  std::string userAgent = "search-bot/0.2 (+https://github.com/Maisie-the-cat/search-bot)";
  std::string userAgentToken = "search-bot";
  std::set<std::string> approvedDomains;  // default deny: empty = crawl nothing
  bool allowSubdomains = false;
  std::vector<std::string> seeds;
  int maxDepth = 2;
  std::size_t maxPages = 100;
  int perHostDelayMs = 1000;
  int timeoutSeconds = 20;
  std::size_t maxBytes = 5u << 20;
  int maxRetries = 2;
  int maxRetryWaitSeconds = 3600;
  bool followSitemaps = true;
  std::size_t maxSitemaps = 50;
  std::size_t maxQueue = 10000;
  std::size_t maxSeen = 100000;
  std::size_t maxLinksPerPage = 1000;
  std::size_t maxUrlLength = 2048;
  int maxRedirects = 5;
  int maxConcurrency = 4;  // global workers; per-host fetching stays serial
  bool allowPrivateAddresses = false;
  bool allowNonStandardPorts = false;
  std::set<int> allowedPorts;
  bool allowHttpsDowngrade = false;
  bool recrawl = false;
  bool stripTrackingParams = false;
  std::string storeKind = "file";  // file | mysql
  std::string outputPath = "search-bot-output.jsonl";
  std::string dbTls = "preferred";
  int fetchRetentionDays = 0;
  std::string logLevel = "info";  // quiet | info | debug
  // Official search API only (never scrape result pages). URL template may
  // contain {query}; the key comes from SEARCH_API_KEY and is sent as a
  // Bearer token. Results are still filtered by the approved-domain list.
  std::string searchApiUrl;
  std::vector<std::string> searchQueries;
  bool loadFile(const std::string& path, std::string& error);
  bool validate(std::string& error) const;
};
// Strict whole-string numeric parsing with range checks (no partial parses,
// no sign wrapping). Exposed for tests.
bool parseLongStrict(const std::string& s, long minV, long maxV, long& out);
bool parseBoolStrict(const std::string& s, bool& out);

// ---------- Crawler ----------
struct CrawlStats {
  std::size_t fetched = 0, stored = 0, unchanged = 0, skippedRobots = 0,
              skippedDomain = 0, skippedDuplicate = 0, skippedNoindex = 0,
              droppedQueueFull = 0, errors = 0, notModified = 0, redirects = 0,
              retries = 0, sitemapsFetched = 0;
};
struct Crawler {
  Config config;
  Store& store;
  Crawler(Config c, Store& s) : config(std::move(c)), store(s) {}
  CrawlStats run();
};

}  // namespace searchbot
