// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>

namespace searchbot {
static std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
bool parseLongStrict(const std::string& s, long minV, long maxV, long& out) {
  std::string t = trim(s);
  if (t.empty()) return false;
  std::size_t i = 0;
  bool neg = false;
  if (t[i] == '+' || t[i] == '-') { neg = t[i] == '-'; ++i; }
  if (i >= t.size()) return false;
  long long v = 0;
  for (; i < t.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    v = v * 10 + (t[i] - '0');
    if (v > 4000000000LL) return false;
  }
  if (neg) v = -v;
  if (v < minV || v > maxV) return false;
  out = long(v);
  return true;
}
bool parseBoolStrict(const std::string& s, bool& out) {
  std::string t = lower(trim(s));
  if (t == "true" || t == "yes" || t == "1") { out = true; return true; }
  if (t == "false" || t == "no" || t == "0") { out = false; return true; }
  return false;
}
static std::vector<std::string> splitList(const std::string& s) {
  // Comma- or whitespace-separated. A seed URL containing a comma in its
  // query must be given as its own repeated `seeds =` line (documented).
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == ',' || c == ' ' || c == '\t') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else cur += c;
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}
// Simple key = value config. Unknown keys and duplicate scalar keys are
// errors, so typos in safety-relevant settings cannot pass silently.
// List keys (approved_domains, seeds, allowed_ports, search_queries) append
// across repeated lines. Full-line comments start with '#'; an inline
// comment is only recognised as " # " outside URL/string values, so '#'
// inside a seed URL or user-agent is preserved.
bool Config::loadFile(const std::string& path, std::string& error) {
  std::ifstream f(path);
  if (!f) { error = "cannot open config: " + path; return false; }
  std::set<std::string> seenScalars;
  std::string line;
  int lineno = 0;
  auto fail = [&](const std::string& msg) {
    error = path + ":" + std::to_string(lineno) + ": " + msg;
    return false;
  };
  while (std::getline(f, line)) {
    ++lineno;
    std::string trimmed = trim(line);
    if (trimmed.empty() || trimmed[0] == '#') continue;
    auto eq = trimmed.find('=');
    if (eq == std::string::npos) return fail("expected key = value");
    std::string key = lower(trim(trimmed.substr(0, eq)));
    std::string value = trim(trimmed.substr(eq + 1));
    static const std::set<std::string> kStringValued = {
        "seeds", "user_agent", "search_api_url", "output_path", "search_queries"};
    if (!kStringValued.count(key)) {
      auto hash = value.find(" #");
      if (hash != std::string::npos) value = trim(value.substr(0, hash));
    }
    static const std::set<std::string> kListKeys = {
        "approved_domains", "seeds", "allowed_ports", "search_queries"};
    if (!kListKeys.count(key) && !seenScalars.insert(key).second)
      return fail("duplicate key '" + key + "'");
    long n = 0;
    bool b = false;
    auto num = [&](long lo, long hi, long& dst) {
      if (!parseLongStrict(value, lo, hi, n)) return false;
      dst = n;
      return true;
    };
    long tmp = 0;
    if (key == "user_agent") userAgent = value;
    else if (key == "user_agent_token") userAgentToken = value;
    else if (key == "approved_domains") {
      for (auto& d : splitList(value)) {
        std::string dom = normaliseDomain(d);
        if (dom.empty()) return fail("invalid approved domain '" + d + "'");
        approvedDomains.insert(dom);
      }
    } else if (key == "allow_subdomains") {
      if (!parseBoolStrict(value, b)) return fail("bad boolean for allow_subdomains");
      allowSubdomains = b;
    } else if (key == "seeds") {
      // One seed per token; a value with no separators is taken whole so
      // commas inside a query string survive on a single-seed line.
      if (value.find_first_of(" \t") == std::string::npos)
        seeds.push_back(value);  // single seed: commas in query survive
      else
        for (auto& s : splitList(value)) seeds.push_back(s);
    }
    else if (key == "max_depth") { if (!num(0, 20, tmp)) return fail("max_depth out of range 0..20"); maxDepth = int(tmp); }
    else if (key == "max_pages") { if (!num(1, 1000000, tmp)) return fail("max_pages out of range"); maxPages = std::size_t(tmp); }
    else if (key == "per_host_delay_ms") { if (!num(0, 3600000, tmp)) return fail("per_host_delay_ms out of range"); perHostDelayMs = int(tmp); }
    else if (key == "timeout_seconds") { if (!num(1, 600, tmp)) return fail("timeout_seconds out of range 1..600 (0 would mean no timeout)"); timeoutSeconds = int(tmp); }
    else if (key == "max_bytes") { if (!num(1024, 1L << 30, tmp)) return fail("max_bytes out of range"); maxBytes = std::size_t(tmp); }
    else if (key == "max_retries") { if (!num(0, 10, tmp)) return fail("max_retries out of range 0..10"); maxRetries = int(tmp); }
    else if (key == "max_retry_wait_seconds") { if (!num(0, 86400, tmp)) return fail("max_retry_wait_seconds out of range"); maxRetryWaitSeconds = int(tmp); }
    else if (key == "follow_sitemaps") { if (!parseBoolStrict(value, b)) return fail("bad boolean for follow_sitemaps"); followSitemaps = b; }
    else if (key == "max_sitemaps") { if (!num(0, 1000, tmp)) return fail("max_sitemaps out of range"); maxSitemaps = std::size_t(tmp); }
    else if (key == "max_queue") { if (!num(1, 1000000, tmp)) return fail("max_queue out of range"); maxQueue = std::size_t(tmp); }
    else if (key == "max_seen") { if (!num(1, 10000000, tmp)) return fail("max_seen out of range"); maxSeen = std::size_t(tmp); }
    else if (key == "max_links_per_page") { if (!num(0, 100000, tmp)) return fail("max_links_per_page out of range"); maxLinksPerPage = std::size_t(tmp); }
    else if (key == "max_url_length") { if (!num(64, 8192, tmp)) return fail("max_url_length out of range"); maxUrlLength = std::size_t(tmp); }
    else if (key == "max_redirects") { if (!num(0, 20, tmp)) return fail("max_redirects out of range"); maxRedirects = int(tmp); }
    else if (key == "max_concurrency") { if (!num(1, 64, tmp)) return fail("max_concurrency out of range 1..64"); maxConcurrency = int(tmp); }
    else if (key == "allow_private_addresses") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); allowPrivateAddresses = b; }
    else if (key == "allow_nonstandard_ports") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); allowNonStandardPorts = b; }
    else if (key == "allowed_ports") {
      for (auto& p : splitList(value)) {
        if (!parseLongStrict(p, 1, 65535, n)) return fail("invalid port '" + p + "'");
        allowedPorts.insert(int(n));
      }
    }
    else if (key == "allow_https_downgrade") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); allowHttpsDowngrade = b; }
    else if (key == "recrawl") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); recrawl = b; }
    else if (key == "strip_tracking_params") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); stripTrackingParams = b; }
    else if (key == "store") storeKind = lower(value);
    else if (key == "output_path") outputPath = value;
    else if (key == "db_tls") dbTls = lower(value);
    else if (key == "fetch_retention_days") { if (!num(0, 3650, tmp)) return fail("fetch_retention_days out of range"); fetchRetentionDays = int(tmp); }
    else if (key == "log_level") logLevel = lower(value);
    else if (key == "search_api_url") searchApiUrl = value;
    else if (key == "search_queries") searchQueries.push_back(value);
    else return fail("unknown key '" + key + "'");
  }
  return validate(error);
}
bool Config::validate(std::string& error) const {
  if (storeKind != "file" && storeKind != "mysql") {
    error = "store must be 'file' or 'mysql'";
    return false;
  }
  if (dbTls != "preferred" && dbTls != "require" && dbTls != "disabled") {
    error = "db_tls must be preferred, require or disabled";
    return false;
  }
  if (logLevel != "quiet" && logLevel != "info" && logLevel != "debug") {
    error = "log_level must be quiet, info or debug";
    return false;
  }
  if (userAgent.empty() || userAgentToken.empty()) {
    error = "user_agent and user_agent_token must not be empty";
    return false;
  }
  for (unsigned char c : userAgentToken)
    if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') {
      error = "user_agent_token contains invalid characters";
      return false;
    }
  if (!searchApiUrl.empty()) {
    std::string probe = searchApiUrl;
    auto pos = probe.find("{query}");
    if (pos != std::string::npos) probe.replace(pos, 7, "test");
    if (!parseUrl(probe)) {
      error = "search_api_url is not a valid http(s) URL template";
      return false;
    }
  }
  return true;
}
}  // namespace searchbot
