// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string_view>

namespace searchbot {
static std::string trim(std::string_view s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(a, b - a + 1));
}
static std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return out;
}
static bool hasControlChars(const std::string& s) {
  for (unsigned char c : s)
    if (c < 0x20 || c == 0x7F) return true;
  return false;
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
// Parse the value part of a config line, handling inline comments for
// every key type. Unquoted values end at a " #" comment, so
//   seeds = https://example.com/page#frag   (fragment preserved)
//   seeds = https://example.com/ # home     (comment stripped)
//   user_agent = my-bot/1.0 # contact       (comment stripped)
// all behave as expected. A value that must contain " #" (a search query
// for a hashtag, a path with a hash) can be single- or double-quoted;
// inside double quotes \" and \\ are escapes. Anything after a closing
// quote other than a comment is an error.
static bool parseConfigValue(const std::string& raw, std::string& value,
                             std::string& error) {
  std::string t = trim(raw);
  if (!t.empty() && (t.front() == '"' || t.front() == '\'')) {
    char quote = t.front();
    std::string out;
    std::size_t i = 1;
    bool closed = false;
    for (; i < t.size(); ++i) {
      char c = t[i];
      if (quote == '"' && c == '\\' && i + 1 < t.size() &&
          (t[i + 1] == '"' || t[i + 1] == '\\')) {
        out += t[++i];
        continue;
      }
      if (c == quote) { closed = true; ++i; break; }
      out += c;
    }
    if (!closed) { error = "unterminated quoted value"; return false; }
    std::string rest = trim(std::string_view(t).substr(i));
    if (!rest.empty() && rest.front() != '#') {
      error = "unexpected characters after quoted value";
      return false;
    }
    value = out;
    return true;
  }
  if (!t.empty() && t.front() == '#') { value = ""; return true; }
  for (std::size_t i = 1; i < t.size(); ++i) {
    if (t[i] == '#' && (t[i - 1] == ' ' || t[i - 1] == '\t')) {
      t = trim(std::string_view(t).substr(0, i));
      break;
    }
  }
  value = t;
  return true;
}
static bool validTokenChars(const std::string& token) {
  if (token.empty() || token.size() > 64) return false;
  for (unsigned char c : token)
    if (!std::isalnum(c) && c != '-' && c != '_' && c != '.') return false;
  return true;
}
// The robots token must appear in the User-Agent as a product token, so
// sites can match our robots.txt group to the agent they see in logs:
// "search-bot/0.2 (+https://...)" carries the token "search-bot".
static bool tokenInUserAgent(const std::string& userAgent,
                             const std::string& token) {
  std::string ua = lower(userAgent);
  std::string tok = lower(token);
  for (std::size_t pos = ua.find(tok); pos != std::string::npos;
       pos = ua.find(tok, pos + 1)) {
    bool beforeOk = pos == 0 ||
                    !(std::isalnum(static_cast<unsigned char>(ua[pos - 1])) ||
                      ua[pos - 1] == '-' || ua[pos - 1] == '_' ||
                      ua[pos - 1] == '.');
    std::size_t after = pos + tok.size();
    bool afterOk = after >= ua.size() || ua[after] == '/' ||
                   ua[after] == ' ' || ua[after] == '\t' ||
                   ua[after] == '(' || ua[after] == ';';
    if (beforeOk && afterOk) return true;
  }
  return false;
}
static std::string deriveToken(const std::string& userAgent) {
  std::string ua = trim(userAgent);
  // "Mozilla/5.0 (compatible; my-bot/1.0; +https://...)" -- the robot
  // token is the product after "compatible;", not "Mozilla".
  std::string low = lower(ua);
  auto compat = low.find("compatible;");
  if (compat != std::string::npos)
    ua = trim(std::string_view(ua).substr(compat + 11));
  std::size_t end = ua.find_first_of("/ \t(;:");
  std::string token = ua.substr(0, end);
  return validTokenChars(token) ? token : "";
}
static bool isIpLiteralHost(const std::string& host) {
  return host.find(':') != std::string::npos ||
         std::all_of(host.begin(), host.end(), [](unsigned char c) {
           return std::isdigit(c) || c == '.';
         });
}

// Simple key = value config. Unknown keys and duplicate scalar keys are
// errors, so typos in safety-relevant settings cannot pass silently.
// List keys (approved_domains, seeds, allowed_ports, search_queries) append
// across repeated lines. Empty values are always an error: `seeds =` with
// nothing after it is a typo, not a plan to crawl nothing. Full-line
// comments start with '#'; inline comments and quoted values are handled
// by parseConfigValue above.
bool Config::loadFile(const std::string& path, std::string& error) {
  std::ifstream f(path);
  if (!f) { error = "cannot open config: " + path; return false; }
  std::set<std::string> seenScalars;
  bool userAgentExplicit = false, tokenExplicit = false;
  std::string line;
  int lineno = 0;
  auto fail = [&](const std::string& msg) {
    error = path + ":" + std::to_string(lineno) + ": " + msg;
    return false;
  };
  while (std::getline(f, line)) {
    ++lineno;
    if (lineno == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
      line.erase(0, 3);  // UTF-8 BOM
    std::string trimmed = trim(line);
    if (trimmed.empty() || trimmed[0] == '#') continue;
    auto eq = trimmed.find('=');
    if (eq == std::string::npos) return fail("expected key = value");
    std::string key = lower(trim(std::string_view(trimmed).substr(0, eq)));
    std::string value, valueError;
    if (!parseConfigValue(trimmed.substr(eq + 1), value, valueError))
      return fail(valueError + " for '" + key + "'");
    static const std::set<std::string> kListKeys = {
        "approved_domains", "seeds", "allowed_ports", "search_queries"};
    if (!kListKeys.count(key) && !seenScalars.insert(key).second)
      return fail("duplicate key '" + key + "'");
    if (trim(value).empty())
      return fail("empty value for '" + key + "'");
    long n = 0;
    bool b = false;
    auto num = [&](long lo, long hi, long& dst) {
      if (!parseLongStrict(value, lo, hi, n)) return false;
      dst = n;
      return true;
    };
    long tmp = 0;
    if (key == "user_agent") { userAgent = trim(value); userAgentExplicit = true; }
    else if (key == "user_agent_token") {
      userAgentToken = trim(value);
      tokenExplicit = true;
    }
    else if (key == "approved_domains") {
      auto domains = splitList(value);
      if (domains.empty()) return fail("approved_domains is empty");
      for (auto& d : domains) {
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
      std::vector<std::string> found;
      if (value.find_first_of(" \t") == std::string::npos)
        found.push_back(value);
      else
        found = splitList(value);
      if (found.empty() ||
          std::all_of(found.begin(), found.end(), [](const std::string& s) {
            return s.find_first_not_of(',') == std::string::npos;
          }))
        return fail("seeds is empty");
      for (auto& s : found) seeds.push_back(s);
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
      auto ports = splitList(value);
      if (ports.empty()) return fail("allowed_ports is empty");
      for (auto& p : ports) {
        if (!parseLongStrict(p, 1, 65535, n)) return fail("invalid port '" + p + "'");
        allowedPorts.insert(int(n));
      }
    }
    else if (key == "allow_https_downgrade") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); allowHttpsDowngrade = b; }
    else if (key == "recrawl") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); recrawl = b; }
    else if (key == "strip_tracking_params") { if (!parseBoolStrict(value, b)) return fail("bad boolean"); stripTrackingParams = b; }
    else if (key == "store") storeKind = lower(trim(value));
    else if (key == "output_path") outputPath = value;
    else if (key == "db_tls") dbTls = lower(trim(value));
    else if (key == "fetch_retention_days") { if (!num(0, 3650, tmp)) return fail("fetch_retention_days out of range"); fetchRetentionDays = int(tmp); }
    else if (key == "log_level") logLevel = lower(trim(value));
    else if (key == "search_api_url") searchApiUrl = trim(value);
    else if (key == "search_queries") searchQueries.push_back(value);
    else return fail("unknown key '" + key + "'");
  }
  // Keep the robots token and the User-Agent in sync. If the operator
  // set only the User-Agent, derive the token from its product name; an
  // explicitly set token that does not appear in the User-Agent is an
  // error (validate() below), because robots.txt groups would then be
  // matched against a name sites never see.
  if (userAgentExplicit && !tokenExplicit) {
    std::string derived = deriveToken(userAgent);
    if (!derived.empty()) userAgentToken = derived;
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
  if (trim(outputPath).empty() || hasControlChars(outputPath)) {
    error = "output_path must not be empty or contain control characters";
    return false;
  }
  // Numeric ranges, re-checked here so CLI overrides and programmatic
  // configs get the same guarantees as the file parser.
  auto range = [&](bool ok, const char* what) {
    if (!ok) error = std::string(what) + " out of range";
    return ok;
  };
  if (!range(maxDepth >= 0 && maxDepth <= 20, "max_depth") ||
      !range(maxPages >= 1 && maxPages <= 1000000, "max_pages") ||
      !range(perHostDelayMs >= 0 && perHostDelayMs <= 3600000,
             "per_host_delay_ms") ||
      !range(timeoutSeconds >= 1 && timeoutSeconds <= 600,
             "timeout_seconds") ||
      !range(maxBytes >= 1024 && maxBytes <= (std::size_t(1) << 30),
             "max_bytes") ||
      !range(maxRetries >= 0 && maxRetries <= 10, "max_retries") ||
      !range(maxRetryWaitSeconds >= 0 && maxRetryWaitSeconds <= 86400,
             "max_retry_wait_seconds") ||
      !range(maxSitemaps <= 1000, "max_sitemaps") ||
      !range(maxQueue >= 1 && maxQueue <= 1000000, "max_queue") ||
      !range(maxSeen >= 1 && maxSeen <= 10000000, "max_seen") ||
      !range(maxLinksPerPage <= 100000, "max_links_per_page") ||
      !range(maxUrlLength >= 64 && maxUrlLength <= 8192,
             "max_url_length") ||
      !range(maxRedirects >= 0 && maxRedirects <= 20, "max_redirects") ||
      !range(maxConcurrency >= 1 && maxConcurrency <= 64,
             "max_concurrency") ||
      !range(fetchRetentionDays >= 0 && fetchRetentionDays <= 3650,
             "fetch_retention_days"))
    return false;
  for (int port : allowedPorts)
    if (port < 1 || port > 65535) {
      error = "allowed_ports contains an invalid port";
      return false;
    }
  for (const auto& domain : approvedDomains)
    if (normaliseDomain(domain) != domain) {
      error = "invalid approved domain '" + domain + "'";
      return false;
    }
  for (const auto& seed : seeds)
    if (trim(seed).empty() || hasControlChars(seed)) {
      error = "seeds must not contain empty or control-character entries";
      return false;
    }
  for (const auto& query : searchQueries)
    if (trim(query).empty() || hasControlChars(query)) {
      error = "search_queries must not contain empty entries";
      return false;
    }
  if (trim(userAgent).empty() || userAgent.size() > 512 ||
      hasControlChars(userAgent)) {
    error =
        "user_agent must not be empty, overlong, or contain control "
        "characters";
    return false;
  }
  if (!validTokenChars(userAgentToken)) {
    error = "user_agent_token contains invalid characters";
    return false;
  }
  if (!tokenInUserAgent(userAgent, userAgentToken)) {
    error = "user_agent_token '" + userAgentToken +
            "' does not appear in user_agent '" + userAgent +
            "'; robots.txt matching would use a name sites never see. "
            "Set both, or set only user_agent and let the token be "
            "derived from it.";
    return false;
  }
  if (!searchApiUrl.empty()) {
    // The template is only ever called with the SEARCH_API_KEY bearer
    // token, so it must carry exactly one {query} placeholder in the
    // path/query and must be https -- the key must never travel over
    // cleartext http. The single exception is a loopback/private
    // literal address with allow_private_addresses explicitly enabled,
    // i.e. a local fixture the operator opted into.
    std::size_t placeholders = 0;
    for (std::size_t pos = searchApiUrl.find("{query}");
         pos != std::string::npos;
         pos = searchApiUrl.find("{query}", pos + 1))
      ++placeholders;
    if (placeholders != 1) {
      error = "search_api_url must contain exactly one {query} placeholder";
      return false;
    }
    if (searchApiUrl.find('#') != std::string::npos ||
        hasControlChars(searchApiUrl) ||
        searchApiUrl.find_first_of(" \t") != std::string::npos) {
      error = "search_api_url must not contain a fragment, spaces or "
              "control characters";
      return false;
    }
    std::string probe = searchApiUrl;
    probe.replace(probe.find("{query}"), 7, "test");
    auto parsed = parseUrl(probe);
    if (!parsed) {
      error = "search_api_url is not a valid http(s) URL template";
      return false;
    }
    // {query} in the authority would substitute the query into the host.
    auto schemeEnd = searchApiUrl.find("://");
    auto authorityEnd = schemeEnd == std::string::npos
                            ? std::string::npos
                            : searchApiUrl.find_first_of("/?", schemeEnd + 3);
    if (authorityEnd == std::string::npos ||
        searchApiUrl.find("{query}") < authorityEnd) {
      error = "search_api_url {query} must be in the path or query string";
      return false;
    }
    if (parsed->scheme != "https") {
      bool localFixture = allowPrivateAddresses &&
                          isIpLiteralHost(parsed->host) &&
                          isPrivateOrReservedIp(parsed->host);
      const char* key = std::getenv("SEARCH_API_KEY");
      bool keyUsed = key && *key;
      if (!localFixture) {
        error = std::string("search_api_url must use https") +
                (keyUsed ? " (SEARCH_API_KEY would be sent over cleartext "
                           "http)"
                         : " (the search API key is sent as a bearer "
                           "token)") +
                "; http is only allowed for a private/loopback literal "
                "with allow_private_addresses = true (local fixtures)";
        return false;
      }
    }
  }
  return true;
}
}  // namespace searchbot
