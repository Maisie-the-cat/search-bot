// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace searchbot {

// ---------- URL ----------
struct Url {
  std::string scheme;  // http or https
  std::string host;    // lower-case, no port
  int port = 0;        // 0 = default for scheme
  std::string path = "/";
  std::string query;   // without '?'
  std::string str() const;
  std::string origin() const;
  std::string pathAndQuery() const;
};
std::optional<Url> parseUrl(const std::string& input);
std::optional<Url> resolveUrl(const Url& base, const std::string& ref);
std::string normalisePath(const std::string& path);
bool hostApproved(const std::string& host, const std::set<std::string>& approved,
                  bool allowSubdomains);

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
  bool fetched = false;      // false => treat as disallow-all (fail closed)
  bool allowAll = false;     // 404 robots.txt => no restrictions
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
};
Extracted extractHtml(const std::string& html);
std::string decodeEntities(const std::string& s);
std::string sha256Hex(const std::string& data);

// ---------- Fetching ----------
struct FetchRequest {
  Url url;
  std::string userAgent;
  int timeoutSeconds = 20;
  std::size_t maxBytes = 5u << 20;
  std::string etag, lastModified;
};
struct FetchResult {
  long status = 0;
  std::string body, contentType, etag, lastModified, location;
  long retryAfterSeconds = -1;
  std::string error;
  bool ok() const { return error.empty() && status >= 200 && status < 300; }
};
FetchResult fetchUrl(const FetchRequest& req);
bool haveCurl();

// ---------- Storage ----------
struct PageRecord {
  std::string url, finalUrl, title, description, text, contentHash;
  long status = 0;
  std::vector<Link> links;
};
struct Store {
  virtual ~Store() = default;
  virtual bool open(std::string& error) = 0;
  virtual bool savePage(const PageRecord& page, std::string& error) = 0;
  virtual bool saveFetch(const std::string& url, long status, const std::string& errorText) = 0;
};
// JSON-lines file store: default, no database required.
struct FileStore : Store {
  explicit FileStore(std::string path) : path_(std::move(path)) {}
  bool open(std::string& error) override;
  bool savePage(const PageRecord& page, std::string& error) override;
  bool saveFetch(const std::string& url, long status, const std::string& errorText) override;
 private:
  std::string path_;
};
// MariaDB/MySQL store using prepared statements. Compiled in only when the
// MariaDB Connector/C headers are found at build time; otherwise open()
// reports that clearly instead of pretending to store anything.
struct MysqlStore : Store {
  std::string host = "127.0.0.1", user, password, database;
  unsigned port = 3306;
  bool open(std::string& error) override;
  bool savePage(const PageRecord& page, std::string& error) override;
  bool saveFetch(const std::string& url, long status, const std::string& errorText) override;
  ~MysqlStore() override;
 private:
  void* conn_ = nullptr;  // MYSQL*
};
bool haveMysql();
std::string jsonEscape(const std::string& s);

// ---------- Config ----------
struct Config {
  std::string userAgent = "search-bot/0.1 (+https://github.com/Maisie-the-cat/search-bot)";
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
  bool followSitemaps = true;
  std::string storeKind = "file";  // file | mysql
  std::string outputPath = "search-bot-output.jsonl";
  // Official search API only (never scrape result pages). Key from env.
  std::string searchApiUrl;  // e.g. provider endpoint; adapter is provider-specific
  bool loadFile(const std::string& path, std::string& error);
};

// ---------- Crawler ----------
struct CrawlStats {
  std::size_t fetched = 0, stored = 0, skippedRobots = 0, skippedDomain = 0,
              skippedDuplicate = 0, errors = 0, notModified = 0;
};
struct Crawler {
  Config config;
  Store& store;
  Crawler(Config c, Store& s) : config(std::move(c)), store(s) {}
  CrawlStats run();
 private:
  std::map<std::string, Robots> robotsCache_;
  std::map<std::string, std::chrono::steady_clock::time_point> lastFetch_;
  std::map<std::string, std::pair<std::string, std::string>> validators_;
  const Robots& robotsFor(const Url& url);
  void politeWait(const std::string& host, double extraDelaySeconds);
};

}  // namespace searchbot
