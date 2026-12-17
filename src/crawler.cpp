// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
std::string trimStr(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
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
// Media type only: "Text/HTML; charset=utf-8" -> "text/html".
std::string mediaType(const std::string& contentType) {
  return lowerStr(trimStr(contentType.substr(0, contentType.find(';'))));
}
bool isHtmlType(const std::string& contentType) {
  std::string type = mediaType(contentType);
  return type == "text/html" || type == "application/xhtml+xml";
}
bool isJsonType(const std::string& contentType) {
  std::string type = mediaType(contentType);
  if (type == "application/json") return true;
  const std::string suffix = "+json";
  return type.size() > suffix.size() &&
         type.compare(type.size() - suffix.size(), suffix.size(), suffix) == 0;
}

struct RobotsDirectives {
  bool noindex = false;
  bool nofollow = false;
};
// Exact-token directive parsing for X-Robots-Tag and meta robots. The
// fetcher may combine repeated X-Robots-Tag headers into one comma list;
// tokens such as "noindexx" must not match, and an agent-prefixed token
// ("search-bot: noindex") applies only to that agent (or "*").
RobotsDirectives parseRobotsDirectives(const std::string& value,
                                       const std::string& agentToken) {
  static const std::set<std::string> kKnown = {
      "all", "index", "follow", "noindex", "nofollow", "none", "noarchive",
      "nosnippet", "noimageindex", "notranslate", "max-snippet",
      "max-image-preview", "max-video-preview", "unavailable_after",
      "unavailable-after"};
  RobotsDirectives out;
  std::string agent = lowerStr(agentToken);
  std::size_t i = 0;
  while (i <= value.size()) {
    auto comma = value.find(',', i);
    if (comma == std::string::npos) comma = value.size();
    std::string token = lowerStr(trimStr(value.substr(i, comma - i)));
    i = comma + 1;
    if (token.empty()) {
      if (comma == value.size()) break;
      continue;
    }
    std::string directive = token;
    if (!kKnown.count(directive)) {
      auto colon = token.find(':');
      if (colon == std::string::npos) {
        if (comma == value.size()) break;
        continue;
      }
      std::string prefix = trimStr(token.substr(0, colon));
      std::string rest = trimStr(token.substr(colon + 1));
      if (kKnown.count(prefix)) {
        directive = prefix;  // parameterised directive, e.g. max-snippet: 20
      } else if ((prefix == agent || prefix == "*") && kKnown.count(rest)) {
        directive = rest;
      } else {
        if (comma == value.size()) break;
        continue;
      }
    }
    if (directive == "noindex" || directive == "none") out.noindex = true;
    if (directive == "nofollow" || directive == "none") out.nofollow = true;
    if (comma == value.size()) break;
  }
  return out;
}

// ---- Sitemap XML ----
// Handles namespace-prefixed elements (<sm:loc>), CDATA loc text, entity
// references, and (via the caller resolving against the final sitemap URL)
// relative loc values. The root element decides index vs urlset; a plain
// text sitemap (one URL per line) is also accepted.
struct SitemapDoc {
  bool valid = false;
  bool isIndex = false;
  std::vector<std::string> locs;
};
std::string xmlLocalName(const std::string& qualified) {
  auto colon = qualified.rfind(':');
  return colon == std::string::npos ? qualified : qualified.substr(colon + 1);
}
std::string xmlTextContent(const std::string& content) {
  std::string out;
  std::size_t i = 0;
  while (i < content.size()) {
    auto cdata = content.find("<![CDATA[", i);
    if (cdata == std::string::npos) {
      out += decodeEntities(content.substr(i));
      break;
    }
    out += decodeEntities(content.substr(i, cdata - i));
    auto end = content.find("]]>", cdata + 9);
    if (end == std::string::npos) break;  // unterminated CDATA: drop the rest
    out += content.substr(cdata + 9, end - cdata - 9);  // CDATA is literal
    i = end + 3;
  }
  return trimStr(out);
}
SitemapDoc parseSitemap(const std::string& body, std::size_t cap) {
  SitemapDoc doc;
  std::size_t start = 0;
  if (body.compare(0, 3, "\xEF\xBB\xBF") == 0) start = 3;  // UTF-8 BOM
  auto first = body.find_first_not_of(" \t\r\n", start);
  if (first == std::string::npos) return doc;
  if (body[first] != '<') {  // text sitemap: one URL per line
    doc.valid = true;
    std::size_t i = first;
    while (i < body.size() && doc.locs.size() < cap) {
      auto j = body.find('\n', i);
      if (j == std::string::npos) j = body.size();
      std::string line = trimStr(body.substr(i, j - i));
      if (!line.empty()) doc.locs.push_back(line);
      i = j + 1;
    }
    return doc;
  }
  bool rootSeen = false;
  std::size_t i = first;
  while (i < body.size()) {
    auto lt = body.find('<', i);
    if (lt == std::string::npos) break;
    if (body.compare(lt, 4, "<!--") == 0) {
      auto end = body.find("-->", lt + 4);
      if (end == std::string::npos) break;
      i = end + 3;
      continue;
    }
    if (body.compare(lt, 9, "<![CDATA[") == 0) {
      auto end = body.find("]]>", lt + 9);
      if (end == std::string::npos) break;
      i = end + 3;
      continue;
    }
    if (body.compare(lt, 2, "<?") == 0 || body.compare(lt, 2, "<!") == 0) {
      auto end = body.find('>', lt + 2);
      if (end == std::string::npos) break;
      i = end + 1;
      continue;
    }
    if (body.compare(lt, 2, "</") == 0) {
      auto end = body.find('>', lt + 2);
      if (end == std::string::npos) break;
      i = end + 1;
      continue;
    }
    // Opening tag: name, then scan to '>' respecting quoted attributes.
    std::size_t nameBegin = lt + 1;
    std::size_t nameEnd = nameBegin;
    while (nameEnd < body.size()) {
      unsigned char c = static_cast<unsigned char>(body[nameEnd]);
      if (!std::isalnum(c) && c != ':' && c != '-' && c != '_' && c != '.') break;
      ++nameEnd;
    }
    if (nameEnd == nameBegin) { i = lt + 1; continue; }
    std::string qualified = body.substr(nameBegin, nameEnd - nameBegin);
    std::size_t gt = nameEnd;
    char quote = 0;
    for (; gt < body.size(); ++gt) {
      char c = body[gt];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') quote = c;
      else if (c == '>') break;
    }
    if (gt >= body.size()) break;
    bool selfClosing = gt > nameEnd && body[gt - 1] == '/';
    std::string local = xmlLocalName(qualified);
    if (!rootSeen) {
      rootSeen = true;
      if (local == "sitemapindex") { doc.valid = true; doc.isIndex = true; }
      else if (local == "urlset") doc.valid = true;
      else return doc;  // not a sitemap document (e.g. an HTML error page)
      i = gt + 1;
      continue;
    }
    if (local == "loc" && !selfClosing) {
      std::string closeTag = "</" + qualified + ">";
      auto close = body.find(closeTag, gt + 1);
      if (close == std::string::npos) break;
      if (doc.locs.size() < cap) {
        std::string loc = xmlTextContent(body.substr(gt + 1, close - gt - 1));
        if (!loc.empty()) doc.locs.push_back(std::move(loc));
      }
      i = close + closeTag.size();
      if (doc.locs.size() >= cap) break;
      continue;
    }
    i = gt + 1;
  }
  return doc;
}

// Decompress a (possibly multi-member) gzip body. Returns nullopt on any
// corruption, truncation, trailing garbage, or output over the cap, so a
// damaged sitemap is never partially parsed. With zlib's gzip wrapper,
// reaching Z_STREAM_END means the member CRC32 and ISIZE were verified.
// Without zlib there is no inflate implementation here, so gzipped
// sitemaps fail closed (the caller logs and counts an error) rather than
// being guessed at; build with zlib to enable them.
std::optional<std::string> gunzip(const std::string& body, std::size_t cap) {
#ifdef SEARCHBOT_HAVE_ZLIB
  if (body.empty()) return std::nullopt;
  std::string out;
  std::size_t offset = 0;
  bool anyMember = false;
  while (offset < body.size()) {
    if (body.size() - offset < 18) return std::nullopt;  // header+trailer min
    z_stream zs{};
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(body.data() + offset));
    std::size_t remaining = body.size() - offset;
    zs.avail_in = static_cast<uInt>(std::min<std::size_t>(remaining, 1u << 30));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return std::nullopt;
    char chunk[16384];
    int rc = Z_OK;
    while (rc == Z_OK) {
      zs.next_out = reinterpret_cast<Bytef*>(chunk);
      zs.avail_out = sizeof chunk;
      rc = inflate(&zs, Z_NO_FLUSH);
      std::size_t produced = sizeof chunk - zs.avail_out;
      if (out.size() + produced > cap) {
        inflateEnd(&zs);
        return std::nullopt;
      }
      out.append(chunk, produced);
      if (rc == Z_OK && produced == 0 && zs.avail_in == 0) rc = Z_BUF_ERROR;
    }
    std::size_t consumed = static_cast<std::size_t>(zs.total_in);
    inflateEnd(&zs);
    if (rc != Z_STREAM_END || consumed == 0) return std::nullopt;
    offset += consumed;
    anyMember = true;
  }
  if (!anyMember) return std::nullopt;
  return out;
#else
  (void)body;
  (void)cap;
  return std::nullopt;
#endif
}

// ---- Minimal strict JSON parser (search-API responses) ----
// Bounded depth/node count, full string escapes including \uXXXX surrogate
// pairs decoded to UTF-8, strict number grammar, no trailing garbage.
// Result URLs are taken only from the documented shapes, never by
// substring search, so decoy "url" fields elsewhere are ignored.
struct Json {
  enum class Type : std::uint8_t { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;
  bool boolean = false;
  std::string str;
  std::vector<Json> array;
  std::vector<std::string> objectKeys;
  std::vector<Json> objectValues;
  const Json* find(const std::string& key) const {
    if (type != Type::Object) return nullptr;
    for (std::size_t i = 0; i < objectKeys.size(); ++i)
      if (objectKeys[i] == key) return &objectValues[i];
    return nullptr;
  }
};
struct JsonParser {
  const std::string& s;
  std::size_t i = 0;
  std::size_t nodes = 0;
  static constexpr std::size_t kMaxNodes = 200000;
  static constexpr int kMaxDepth = 64;
  explicit JsonParser(const std::string& text) : s(text) {}
  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
      ++i;
  }
  bool consume(char c) {
    ws();
    if (i < s.size() && s[i] == c) { ++i; return true; }
    return false;
  }
  bool literal(const char* word) {
    std::size_t n = std::strlen(word);
    if (s.compare(i, n, word) == 0) { i += n; return true; }
    return false;
  }
  static void appendUtf8(std::string& out, unsigned cp) {
    if (cp < 0x80) out += char(cp);
    else if (cp < 0x800) {
      out += char(0xC0 | (cp >> 6));
      out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += char(0xE0 | (cp >> 12));
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    } else {
      out += char(0xF0 | (cp >> 18));
      out += char(0x80 | ((cp >> 12) & 0x3F));
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    }
  }
  bool hex4(unsigned& cp) {
    if (i + 4 > s.size()) return false;
    cp = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s[i++];
      cp <<= 4;
      if (c >= '0' && c <= '9') cp |= unsigned(c - '0');
      else if (c >= 'a' && c <= 'f') cp |= unsigned(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') cp |= unsigned(c - 'A' + 10);
      else return false;
    }
    return true;
  }
  bool parseString(std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
      unsigned char c = static_cast<unsigned char>(s[i++]);
      if (c == '"') return true;
      if (c < 0x20) return false;  // unescaped control character
      if (c != '\\') { out += char(c); continue; }
      if (i >= s.size()) return false;
      char e = s[i++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          unsigned cp = 0;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {  // high surrogate: pair required
            if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u') return false;
            i += 2;
            unsigned low = 0;
            if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;  // lone low surrogate
          }
          appendUtf8(out, cp);
          break;
        }
        default: return false;
      }
      if (out.size() > (1u << 20)) return false;
    }
    return false;  // unterminated
  }
  bool parseNumber(Json& out) {
    std::size_t begin = i;
    if (i < s.size() && s[i] == '-') ++i;
    if (i >= s.size()) return false;
    if (s[i] == '0') ++i;
    else if (s[i] >= '1' && s[i] <= '9')
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    else return false;
    if (i < s.size() && s[i] == '.') {
      ++i;
      if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
    }
    out.type = Json::Type::Number;
    out.str = s.substr(begin, i - begin);
    return true;
  }
  bool parseValue(Json& out, int depth) {
    if (depth > kMaxDepth || ++nodes > kMaxNodes) return false;
    ws();
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '{') {
      ++i;
      out.type = Json::Type::Object;
      if (consume('}')) return true;
      while (true) {
        ws();
        std::string key;
        if (!parseString(key)) return false;
        if (!consume(':')) return false;
        Json value;
        if (!parseValue(value, depth + 1)) return false;
        out.objectKeys.push_back(std::move(key));
        out.objectValues.push_back(std::move(value));
        if (consume('}')) return true;
        if (!consume(',')) return false;
      }
    }
    if (c == '[') {
      ++i;
      out.type = Json::Type::Array;
      if (consume(']')) return true;
      while (true) {
        Json value;
        if (!parseValue(value, depth + 1)) return false;
        out.array.push_back(std::move(value));
        if (consume(']')) return true;
        if (!consume(',')) return false;
      }
    }
    if (c == '"') {
      out.type = Json::Type::String;
      return parseString(out.str);
    }
    if (literal("true")) { out.type = Json::Type::Bool; out.boolean = true; return true; }
    if (literal("false")) { out.type = Json::Type::Bool; out.boolean = false; return true; }
    if (literal("null")) { out.type = Json::Type::Null; return true; }
    return parseNumber(out);
  }
  bool parse(Json& out) {
    if (!parseValue(out, 0)) return false;
    ws();
    return i == s.size();
  }
};
// Documented shapes: {"results":[{"url":...}]}, Google CSE
// {"items":[{"link":...}]}, Bing {"webPages":{"value":[{"url":...}]}},
// plus a bare top-level array of such objects. Deduplicated, capped.
std::optional<std::vector<std::string>> searchApiUrls(const std::string& json,
                                                      std::size_t cap) {
  Json root;
  JsonParser parser(json);
  if (!parser.parse(root)) return std::nullopt;
  std::vector<std::string> out;
  std::unordered_set<std::string> seenUrls;
  auto addFrom = [&](const Json& item, const char* primary, const char* fallback) {
    if (out.size() >= cap || item.type != Json::Type::Object) return;
    const Json* value = item.find(primary);
    if (!value || value->type != Json::Type::String) value = item.find(fallback);
    if (value && value->type == Json::Type::String && !value->str.empty() &&
        seenUrls.insert(value->str).second)
      out.push_back(value->str);
  };
  auto addArray = [&](const Json* arr, const char* primary, const char* fallback) {
    if (!arr || arr->type != Json::Type::Array) return;
    for (const auto& item : arr->array) addFrom(item, primary, fallback);
  };
  if (root.type == Json::Type::Array) {
    addArray(&root, "url", "link");
  } else if (root.type == Json::Type::Object) {
    addArray(root.find("results"), "url", "link");
    addArray(root.find("items"), "link", "url");
    if (const Json* webPages = root.find("webPages"))
      addArray(webPages->find("value"), "url", "link");
  }
  return out;
}

// Permanent failures are never retried: most HTTP statuses, and network
// errors that retrying cannot fix (policy refusals, DNS, TLS, size caps).
bool retryableFetch(const FetchResult& res) {
  std::string error = lowerStr(res.error);
  static const char* kPermanent[] = {
      "max_bytes", "headers exceeded", "private", "reserved",
      "non-standard port", "dns resolution", "built without", "certificate",
      "ssl", "unsupported protocol", "url rejected", "malformed",
      "couldn't resolve", "could not resolve", "hostname"};
  for (const char* marker : kPermanent)
    if (error.find(marker) != std::string::npos) return false;
  if (res.status == 408 || res.status == 425 || res.status == 429 ||
      res.status == 500 || res.status == 502 || res.status == 503 ||
      res.status == 504)
    return true;
  if (res.status != 0) return false;
  return !res.error.empty();  // transient network error
}

struct Item {
  Url url;
  std::string key;  // url.str(), computed once
  int depth = 0;
};

struct Shared {
  const Config& config;
  Store& store;
  CrawlStats stats;
  std::mutex mutex;
  std::condition_variable cv;
  // Per-host ready queues: workers dispatch only from a host that is idle
  // and past its rate-limit ready time, instead of scanning one global
  // queue and polling.
  struct HostState {
    std::deque<Item> queue;
    bool reserved = false;  // a claim/lease holder owns this host
    std::thread::id owner{};
    std::chrono::steady_clock::time_point readyAt{};
    std::chrono::steady_clock::time_point lastDone{};
    bool hasLastDone = false;
  };
  std::unordered_map<std::string, HostState> hosts;
  std::size_t queued = 0;
  std::unordered_set<std::string> seen;
  std::unordered_map<std::string, std::shared_ptr<const Robots>> robotsCache;
  std::unordered_set<std::string> robotsFetching;
  std::unordered_set<std::string> sitemapOriginsDone;
  std::size_t sitemapAttempts = 0;  // global, includes disallowed sitemaps
  std::unordered_map<std::string, std::pair<std::string, std::string>> validators;
  std::unordered_set<std::string> knownUrls;  // already in the store at start
  std::unordered_map<std::string, int> fetchedAtDepth;  // shallowest fetch depth
  std::size_t pagesClaimed = 0;       // items that passed robots and fetch
  std::size_t unclaimedInFlight = 0;  // dispatched, budget not yet claimed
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
  void bump(std::size_t CrawlStats::*field) {
    std::lock_guard<std::mutex> lock(mutex);
    ++(stats.*field);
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

  // Host reservation token. A dispatched item holds a Claim on its host;
  // every actual fetch (page, redirect hop, robots.txt, sitemap, search
  // API) runs under a claim/lease for the target host, so per-host
  // fetching is serial and rate-limited across all of them. A claim is
  // always released before acquiring a different host, so cross-host
  // redirects cannot deadlock. Rate limiting is completion-based: the
  // next fetch to a host starts no earlier than the previous fetch's
  // completion plus max(per_host_delay_ms, crawl-delay).
  struct Claim {
    Shared* sh = nullptr;
    std::string host;
    bool active = false;
    Claim() = default;
    Claim(Shared* s, std::string h, bool a) : sh(s), host(std::move(h)), active(a) {}
    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;
    Claim(Claim&& other) noexcept
        : sh(other.sh), host(std::move(other.host)), active(other.active) {
      other.active = false;
    }
    Claim& operator=(Claim&& other) noexcept {
      if (this != &other) {
        release();
        sh = other.sh;
        host = std::move(other.host);
        active = other.active;
        other.active = false;
      }
      return *this;
    }
    ~Claim() { release(); }
    void release() {
      if (active && sh) sh->releaseClaim(*this);
      active = false;
    }
  };
  void releaseClaimLocked(Claim& claim) {  // mutex held
    if (!claim.active) return;
    auto it = hosts.find(claim.host);
    if (it != hosts.end() && it->second.owner == std::this_thread::get_id())
      it->second.reserved = false;
    claim.active = false;
    cv.notify_all();
  }
  void releaseClaim(Claim& claim) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      releaseClaimLocked(claim);
    }
  }
  double delayMsFor(double crawlDelaySeconds) const {
    return std::max<double>(config.perHostDelayMs, crawlDelaySeconds * 1000.0);
  }
  // Earliest start for the next fetch to this host. Mutex held.
  std::chrono::steady_clock::time_point effectiveReadyLocked(
      const HostState& hs, double crawlDelaySeconds) const {
    auto ready = hs.readyAt;
    if (hs.hasLastDone) {
      auto byDelay = hs.lastDone +
                     std::chrono::milliseconds(long(delayMsFor(crawlDelaySeconds)));
      ready = std::max(ready, byDelay);
    }
    return ready;
  }
  // Acquire a claim on a host (waits for the current holder). The fetch
  // itself still waits out the rate-limit ready time in fetchPolite.
  Claim acquireClaim(const std::string& host) {
    std::unique_lock<std::mutex> lock(mutex);
    HostState& hs = hosts[host];
    cv.wait(lock, [&] { return !hs.reserved; });
    hs.reserved = true;
    hs.owner = std::this_thread::get_id();
    return Claim(this, host, true);
  }
  // Fetch one URL under the host reservation for its host. If the caller
  // holds a claim on a different host it is released first (no
  // hold-and-wait); a claim on the same host is reused and kept, with the
  // cooldown enforced before the fetch starts.
  FetchResult fetchPolite(const Url& url, double crawlDelaySeconds, Claim* claim,
                          const FetchRequest& req) {
    bool usingClaim = false;
    {
      std::unique_lock<std::mutex> lock(mutex);
      if (claim && claim->active && claim->host != url.host)
        releaseClaimLocked(*claim);
      HostState& hs = hosts[url.host];
      if (claim && claim->active && claim->host == url.host) {
        usingClaim = true;
        auto ready = effectiveReadyLocked(hs, crawlDelaySeconds);
        cv.wait_until(lock, ready, [&] {
          return std::chrono::steady_clock::now() >= ready;
        });
      } else {
        while (true) {
          auto ready = effectiveReadyLocked(hs, crawlDelaySeconds);
          auto now = std::chrono::steady_clock::now();
          if (!hs.reserved && now >= ready) break;
          if (hs.reserved)
            cv.wait(lock);
          else
            cv.wait_until(lock, ready);
        }
        hs.reserved = true;
        hs.owner = std::this_thread::get_id();
      }
    }
    FetchResult res;
    try {
      res = fetchUrl(req);
    } catch (const std::exception& e) {
      res.error = std::string("fetch exception: ") + e.what();
    } catch (...) {
      res.error = "fetch exception";
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      HostState& hs = hosts[url.host];
      hs.lastDone = std::chrono::steady_clock::now();
      hs.hasLastDone = true;
      hs.readyAt = hs.lastDone +
                   std::chrono::milliseconds(long(delayMsFor(crawlDelaySeconds)));
      if (!usingClaim) hs.reserved = false;
      cv.notify_all();
    }
    return res;
  }

  // Store writes are serialised; a failed saveFetch is a counted error,
  // never silently dropped.
  void saveFetchCounted(const std::string& url, long status,
                        const std::string& errorText) {
    bool ok = false;
    try {
      std::lock_guard<std::mutex> lock(storeMutex);
      ok = store.saveFetch(url, status, errorText);
    } catch (...) {
      ok = false;
    }
    if (!ok) {
      bump(&CrawlStats::errors);
      log("store saveFetch failed for " + url);
    }
  }
  // Tombstone a URL that is gone (404/410), noindex, or robots-disallowed
  // so previously stored content stops being served as current. The store
  // API has no delete/tombstone operation, so this uses the existing API:
  // savePage with an empty record (status + tombstone content hash, no
  // title/text/links) overwrites the stored page in MySQL and appends a
  // superseding empty record in the file store, and saveFetch records the
  // reason where no page fetch happened. Dependency on the store layer:
  // search and loadValidators should treat such empty/status records as
  // deleted; until then the crawler still tracks them via knownUrls and
  // the fetch log. Both the original and final URL are tombstoned when a
  // redirect chain ends in a tombstone state.
  void tombstone(const std::string& originalKey, const Url& finalUrl, long status,
                 const std::string& reason, const std::string& etag,
                 const std::string& lastModified) {
    std::vector<std::string> urls{originalKey};
    if (finalUrl.str() != originalKey) urls.push_back(finalUrl.str());
    for (const auto& url : urls) {
      PageRecord page;
      page.url = url;
      page.finalUrl = finalUrl.str();
      page.status = status;
      page.etag = etag;
      page.lastModified = lastModified;
      page.contentHash = sha256Hex("searchbot-tombstone\n" + reason + "\n" +
                                   std::to_string(status));
      std::string error;
      SaveOutcome outcome;
      try {
        std::lock_guard<std::mutex> lock(storeMutex);
        outcome = store.savePage(page, error);
      } catch (...) {
        outcome = {false, false};
        error = "store exception";
      }
      if (!outcome.ok) {
        bump(&CrawlStats::errors);
        log("store tombstone failed for " + url + ": " + error);
      }
    }
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& url : urls) {
      knownUrls.insert(url);
      if (reason == "noindex")
        validators[url] = {etag, lastModified};
      else
        validators.erase(url);
    }
  }

  // Fetch robots.txt for an origin, following redirects that stay on the
  // same host (including http->https upgrades and same-host port/path
  // changes), never an https->http downgrade unless allowed, and never to
  // an unapproved host. RFC 9309 status semantics; fail closed otherwise.
  std::pair<std::shared_ptr<const Robots>, std::string> fetchRobots(
      const Url& url, Claim* claim) {
    auto failClosed = [] {
      return std::make_shared<const Robots>(Robots{});
    };
    Url current = url;
    current.path = "/robots.txt";
    current.query.clear();
    std::unordered_set<std::string> chain{current.str()};
    for (int hop = 0;; ++hop) {
      FetchRequest req = makeRequest(current, 1u << 20);
      req.truncateAtCap = true;  // parse the permitted prefix of a huge file
      FetchResult res = fetchPolite(current, 0, claim, req);
      if (res.ok())
        return {std::make_shared<const Robots>(Robots::parse(res.body)),
                current.origin()};
      if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
        auto target = resolveUrl(current, res.location);
        bool bad = !target || hop >= config.maxRedirects ||
                   target->str().size() > config.maxUrlLength ||
                   target->host != url.host ||
                   !hostApproved(target->host, config.approvedDomains,
                                 config.allowSubdomains) ||
                   (current.scheme == "https" && target->scheme == "http" &&
                    !config.allowHttpsDowngrade) ||
                   !chain.insert(target->str()).second;
        if (bad) {
          bump(&CrawlStats::errors);
          log(current.str() + ": refusing robots.txt redirect to " + res.location +
              "; failing closed for this origin");
          return {failClosed(), url.origin()};
        }
        bump(&CrawlStats::redirects);
        current = *target;
        continue;
      }
      if (res.status == 401 || res.status == 403) {
        Robots robots;
        robots.fetched = true;
        robots.disallowAll = true;  // RFC 9309: complete disallowance
        return {std::make_shared<const Robots>(robots), current.origin()};
      }
      if (res.status >= 400 && res.status < 500 && res.status != 429) {
        Robots robots;
        robots.fetched = true;
        robots.allowAll = true;  // other 4xx: no restrictions
        return {std::make_shared<const Robots>(robots), current.origin()};
      }
      bump(&CrawlStats::errors);
      log(current.str() + ": robots.txt unavailable (HTTP " +
          std::to_string(res.status) + " " + res.error +
          "); failing closed for this origin");
      return {failClosed(), url.origin()};  // 429 / 5xx / network
    }
  }
  // Cached robots per origin, shared_ptr so workers never copy rule sets.
  // Concurrent requests for one origin share a single fetch.
  std::shared_ptr<const Robots> robotsFor(const Url& url, Claim* claim) {
    std::string origin = url.origin();
    {
      std::unique_lock<std::mutex> lock(mutex);
      while (true) {
        auto it = robotsCache.find(origin);
        if (it != robotsCache.end()) return it->second;
        if (!robotsFetching.count(origin)) {
          robotsFetching.insert(origin);
          break;
        }
        // Another worker is fetching it; do not hold a different host's
        // claim while waiting (the fetcher may need that host).
        if (claim && claim->active && claim->host != url.host)
          releaseClaimLocked(*claim);
        cv.wait(lock);
      }
    }
    std::shared_ptr<const Robots> robots;
    std::string finalOrigin = origin;
    try {
      auto fetched = fetchRobots(url, claim);
      robots = fetched.first;
      finalOrigin = fetched.second;
    } catch (...) {
      robots = std::make_shared<const Robots>(Robots{});
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      robotsCache[origin] = robots;
      if (finalOrigin != origin) robotsCache[finalOrigin] = robots;
      robotsFetching.erase(origin);
      cv.notify_all();
    }
    return robots;
  }

  // Batch enqueue under one lock with one notify, however many URLs.
  // allowKnown is for seeds/search results: a known URL is still queued
  // at depth 0 so its sitemaps can be discovered, then skipped at fetch
  // time when recrawl is off. Link/sitemap discoveries of known URLs are
  // dropped here when recrawl is off.
  void enqueueBatch(const std::vector<std::pair<Url, int>>& batch, bool allowKnown) {
    bool added = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (const auto& [uIn, depth] : batch) {
        if (depth > config.maxDepth) continue;
        Url u = uIn;
        if (config.stripTrackingParams) u.query = stripTracking(u.query);
        std::string key = u.str();
        if (key.size() > config.maxUrlLength) {
          ++stats.droppedQueueFull;
          continue;
        }
        if (!hostApproved(u.host, config.approvedDomains, config.allowSubdomains)) {
          ++stats.skippedDomain;
          continue;
        }
        if (seen.count(key)) {
          ++stats.skippedDuplicate;
          continue;
        }
        if (!config.recrawl && !allowKnown && knownUrls.count(key)) {
          ++stats.skippedDuplicate;
          continue;
        }
        if (queued >= config.maxQueue || seen.size() >= config.maxSeen) {
          ++stats.droppedQueueFull;
          continue;
        }
        seen.insert(key);
        hosts[u.host].queue.push_back({u, key, depth});
        ++queued;
        added = true;
      }
    }
    if (added) cv.notify_all();
  }
  void enqueue(const Url& u, int depth, bool allowKnown = false) {
    enqueueBatch({{u, depth}}, allowKnown);
  }

  // Expand sitemaps for one origin. The frontier is bounded by
  // max_sitemaps (globally, counting disallowed/unapproved sitemaps
  // against the cap), index depth, and the queue/seen caps for page URLs.
  // Sitemap-discovered pages sit at depth 1, so nothing is expanded when
  // max_depth is 0.
  void expandSitemaps(const Url& seedUrl, const Robots& robots, Claim* claim) {
    if (!config.followSitemaps || config.maxDepth < 1 || config.maxSitemaps == 0)
      return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!sitemapOriginsDone.insert(seedUrl.origin()).second) return;
    }
    const std::size_t frontierCap = config.maxSitemaps;
    std::deque<std::pair<Url, int>> pending;  // url, index depth
    std::unordered_set<std::string> frontierSeen;
    auto pushFrontier = [&](const Url& u, int indexDepth) {
      if (pending.size() >= frontierCap) return;
      if (u.str().size() > config.maxUrlLength) {
        bump(&CrawlStats::droppedQueueFull);
        return;
      }
      if (frontierSeen.insert(u.str()).second) pending.push_back({u, indexDepth});
    };
    for (const auto& sm : robots.sitemaps)
      if (auto u = resolveUrl(seedUrl, sm)) pushFrontier(*u, 0);
    std::unordered_set<std::string> done;
    while (!pending.empty()) {
      auto [smUrl, indexDepth] = pending.front();
      pending.pop_front();
      if (!done.insert(smUrl.str()).second) continue;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (sitemapAttempts >= config.maxSitemaps) return;
        ++sitemapAttempts;  // disallowed/unapproved count against the cap
      }
      Url current = smUrl;
      std::unordered_set<std::string> chain{current.str()};
      for (int hop = 0;; ++hop) {
        if (!hostApproved(current.host, config.approvedDomains,
                          config.allowSubdomains)) {
          bump(&CrawlStats::skippedDomain);
          break;
        }
        auto smRobots = robotsFor(current, claim);
        if (!smRobots->allowed(config.userAgentToken, current.pathAndQuery())) {
          bump(&CrawlStats::skippedRobots);
          break;
        }
        double crawlDelay = smRobots->crawlDelay(config.userAgentToken).value_or(0);
        FetchResult res =
            fetchPolite(current, crawlDelay, claim, makeRequest(current, 10u << 20));
        bump(&CrawlStats::sitemapsFetched);
        if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
          auto target = resolveUrl(current, res.location);
          bool bad = !target || hop >= config.maxRedirects ||
                     (current.scheme == "https" && target->scheme == "http" &&
                      !config.allowHttpsDowngrade) ||
                     !chain.insert(target->str()).second;
          if (bad) {
            bump(&CrawlStats::errors);
            log(current.str() + ": refusing sitemap redirect to " + res.location);
            break;
          }
          if (target->str().size() > config.maxUrlLength) {
            bump(&CrawlStats::droppedQueueFull);
            log(current.str() + ": sitemap redirect exceeds max_url_length");
            break;
          }
          bump(&CrawlStats::redirects);
          done.insert(target->str());
          current = *target;
          continue;
        }
        if (!res.ok()) {
          bump(&CrawlStats::errors);
          log(current.str() + ": sitemap fetch failed (HTTP " +
              std::to_string(res.status) + " " + res.error + ")");
          break;
        }
        std::string body = res.body;
        bool gzipped = body.size() >= 2 &&
                       static_cast<unsigned char>(body[0]) == 0x1f &&
                       static_cast<unsigned char>(body[1]) == 0x8b;
        if (gzipped) {
          auto plain = gunzip(body, 50u << 20);
          if (!plain) {
            bump(&CrawlStats::errors);
            log(current.str() +
                ": sitemap gzip corrupt, truncated, over size cap, or zlib "
                "unavailable; skipping");
            break;
          }
          body = std::move(*plain);
        }
        // Index locs only need to fill the bounded frontier; urlset locs
        // are bounded by the queue cap and then by enqueueBatch itself.
        std::size_t locCap = std::max(config.maxQueue, frontierCap);
        SitemapDoc doc = parseSitemap(body, locCap);
        if (!doc.valid) {
          bump(&CrawlStats::errors);
          log(current.str() + ": not a sitemap document; skipping");
          break;
        }
        if (doc.isIndex) {
          if (indexDepth < 2)
            for (const auto& loc : doc.locs) {
              if (pending.size() >= frontierCap) break;
              if (auto u = resolveUrl(current, loc)) pushFrontier(*u, indexDepth + 1);
            }
        } else {
          std::vector<std::pair<Url, int>> batch;
          batch.reserve(doc.locs.size());
          for (const auto& loc : doc.locs)
            if (auto u = resolveUrl(current, loc)) batch.push_back({*u, 1});
          enqueueBatch(batch, false);
        }
        break;
      }
    }
  }

  struct FetchOutcome {
    FetchResult res;
    bool deferredRetryAfter = false;
  };
  // Fetch with retries. The host claim is held across backoff sleeps so a
  // Retry-After applies to the whole host, not just this URL. A required
  // Retry-After wait beyond max_retry_wait_seconds is never shortened:
  // the URL is deferred (skipped this run) and counted as an error by the
  // caller. Permanent failures are not retried at all.
  FetchOutcome fetchWithRetries(const Url& url, double crawlDelaySeconds,
                                Claim* claim, const FetchRequest& baseReq,
                                const std::vector<std::string>& validatorKeys,
                                bool sendValidators) {
    Claim localClaim;
    Claim* effectiveClaim = claim;
    if (!claim || !claim->active || claim->host != url.host) {
      if (claim && claim->active) claim->release();
      localClaim = acquireClaim(url.host);
      effectiveClaim = &localClaim;
    }
    FetchOutcome outcome;
    for (int attempt = 0;; ++attempt) {
      FetchRequest req = baseReq;
      if (sendValidators) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& key : validatorKeys) {
          auto it = validators.find(key);
          if (it != validators.end() &&
              (!it->second.first.empty() || !it->second.second.empty())) {
            req.etag = it->second.first;
            req.lastModified = it->second.second;
            break;
          }
        }
      }
      outcome.res = fetchPolite(url, crawlDelaySeconds, effectiveClaim, req);
      if (!retryableFetch(outcome.res) || attempt >= config.maxRetries) break;
      if (outcome.res.retryAfterSeconds > config.maxRetryWaitSeconds) {
        outcome.deferredRetryAfter = true;
        log(url.str() + ": Retry-After " +
            std::to_string(outcome.res.retryAfterSeconds) +
            "s exceeds max_retry_wait_seconds; deferring, not retrying early");
        break;
      }
      long backoff = (1L << attempt) * 2;
      long wait = std::min<long>(
          config.maxRetryWaitSeconds,
          std::max(backoff, outcome.res.retryAfterSeconds));
      bump(&CrawlStats::retries);
      log(url.str() + ": HTTP " + std::to_string(outcome.res.status) + " " +
          outcome.res.error + ", backing off " + std::to_string(wait) + "s");
      if (wait > 0) std::this_thread::sleep_for(std::chrono::seconds(wait));
    }
    return outcome;
  }

  bool processItem(const Item& item, Claim& claim, bool& budgetClaimed);
  void worker() {
    while (true) {
      Item item;
      Claim claim;
      {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
          if (queued == 0 && inFlight == 0) return;
          if (pagesClaimed + unclaimedInFlight >= config.maxPages) {
            // In-flight items may still turn out robots-disallowed and
            // refund their slot; only exit when none can.
            if (inFlight == 0) return;
            cv.wait(lock);
            continue;
          }
          // Dispatch from a ready host queue: idle host, past its
          // rate-limit ready time (including known crawl-delay).
          auto now = std::chrono::steady_clock::now();
          HostState* best = nullptr;
          std::string bestHost;
          std::chrono::steady_clock::time_point bestReady{};
          std::optional<std::chrono::steady_clock::time_point> earliest;
          for (auto& [host, hs] : hosts) {
            if (hs.queue.empty() || hs.reserved) continue;
            double crawlDelay = 0;
            auto rit = robotsCache.find(hs.queue.front().url.origin());
            if (rit != robotsCache.end())
              crawlDelay = rit->second->crawlDelay(config.userAgentToken).value_or(0);
            auto ready = effectiveReadyLocked(hs, crawlDelay);
            if (!earliest || ready < *earliest) earliest = ready;
            if (ready <= now && (!best || ready < bestReady)) {
              best = &hs;
              bestHost = host;
              bestReady = ready;
            }
          }
          if (best) {
            item = best->queue.front();
            best->queue.pop_front();
            --queued;
            best->reserved = true;
            best->owner = std::this_thread::get_id();
            claim = Claim(this, bestHost, true);
            ++inFlight;
            ++unclaimedInFlight;
            break;
          }
          if (queued > 0 && earliest)
            cv.wait_until(lock, *earliest);  // no polling
          else
            cv.wait(lock);
        }
      }
      bool budgetClaimed = false;
      try {
        processItem(item, claim, budgetClaimed);
      } catch (const std::exception& e) {
        bump(&CrawlStats::errors);
        log(item.key + ": processing exception: " + e.what());
      } catch (...) {
        bump(&CrawlStats::errors);
        log(item.key + ": processing exception");
      }
      claim.release();
      {
        std::lock_guard<std::mutex> lock(mutex);
        --inFlight;
        if (!budgetClaimed && unclaimedInFlight > 0) --unclaimedInFlight;
        cv.notify_all();
      }
    }
  }
};

// Returns true when the item claimed a max_pages slot (it passed robots
// and fetched, or tried to). Robots-disallowed, already-known (recrawl
// off), and duplicate items return false and do not consume max_pages.
//
// Recrawl semantics: with recrawl off, URLs already in the store are not
// refetched (depth-0 seeds still expand sitemaps for discovery); with
// recrawl on, known URLs are refetched with conditional validators.
bool Shared::processItem(const Item& item, Claim& claim, bool& budgetClaimed) {
  if (item.depth > config.maxDepth) return false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!config.recrawl && knownUrls.count(item.key) &&
        (item.depth > 0 || !config.followSitemaps || config.maxDepth == 0)) {
      ++stats.skippedDuplicate;
      return false;
    }
  }
  Url current = item.url;
  std::vector<std::string> chainKeys{item.key};
  std::unordered_set<std::string> chain{item.key};
  budgetClaimed = false;
  bool sitemapExpanded = false;
  for (int redirectHop = 0;; ++redirectHop) {
    std::string currentKey = current.str();
    auto robots = robotsFor(current, &claim);
    bool allowed = robots->allowed(config.userAgentToken, current.pathAndQuery());
    if (redirectHop == 0 && item.depth == 0 && !sitemapExpanded) {
      sitemapExpanded = true;
      expandSitemaps(current, *robots, &claim);
    }
    if (!allowed) {
      bump(&CrawlStats::skippedRobots);
      if (robots->fetched) {
        // Explicit disallowance (rule or 401/403 robots): tombstone any
        // previously stored copy. A transient robots failure
        // (!fetched, fail-closed) must not delete stored content.
        tombstone(item.key, current, 0, "robots-disallowed", "", "");
        saveFetchCounted(currentKey, 0, "robots-disallowed");
      } else {
        saveFetchCounted(currentKey, 0, "robots-unavailable");
      }
      return budgetClaimed;
    }
    if (redirectHop == 0) {
      std::lock_guard<std::mutex> lock(mutex);
      auto fit = fetchedAtDepth.find(item.key);
      if (fit != fetchedAtDepth.end() && fit->second <= item.depth) {
        ++stats.skippedDuplicate;  // already fetched as a redirect final
        return false;
      }
      if (!config.recrawl && knownUrls.count(item.key)) {
        ++stats.skippedDuplicate;  // known seed: sitemaps expanded above
        return false;
      }
      // Claim the max_pages slot only now: robots-disallowed and known
      // items above never consume it.
      ++pagesClaimed;
      if (unclaimedInFlight > 0) --unclaimedInFlight;
      budgetClaimed = true;
    } else if (!config.recrawl) {
      std::lock_guard<std::mutex> lock(mutex);
      if (knownUrls.count(currentKey)) {
        ++stats.skippedDuplicate;  // redirect final already stored
        return budgetClaimed;
      }
    }
    double crawlDelay = robots->crawlDelay(config.userAgentToken).value_or(0);
    // Validators are keyed by final and original (and every chain) URL,
    // so a conditional request for the final URL works whichever form
    // was stored or seeded. They are sent only on recrawl.
    std::vector<std::string> validatorKeys{currentKey};
    for (const auto& key : chainKeys)
      if (key != currentKey) validatorKeys.push_back(key);
    FetchOutcome outcome = fetchWithRetries(
        current, crawlDelay, &claim, makeRequest(current, config.maxBytes),
        validatorKeys, config.recrawl);
    FetchResult res = outcome.res;
    bump(&CrawlStats::fetched);
    saveFetchCounted(currentKey, res.status,
                     outcome.deferredRetryAfter
                         ? "retry-after exceeds max_retry_wait_seconds; deferred"
                         : res.error);
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto [it, inserted] = fetchedAtDepth.emplace(currentKey, item.depth);
      if (!inserted) it->second = std::min(it->second, item.depth);
    }
    if (res.status == 304) {
      bump(&CrawlStats::notModified);
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (!res.etag.empty() || !res.lastModified.empty())
          for (const auto& key : validatorKeys)
            validators[key] = {res.etag, res.lastModified};
      }
      RobotsDirectives xRobots =
          parseRobotsDirectives(res.xRobotsTag, config.userAgentToken);
      if (item.depth >= config.maxDepth || xRobots.nofollow) {
        if (xRobots.noindex)
          tombstone(item.key, current, res.status, "noindex", res.etag,
                    res.lastModified);
        return budgetClaimed;
      }
      // 304 traversal/discovery: the store API does not expose stored
      // links, so following links from an unchanged page requires the
      // body. Refetch unconditionally (same max_pages slot; the store
      // deduplicates the unchanged record). Dependency: a store
      // loadLinks(url) API would avoid this refetch.
      FetchOutcome refetch = fetchWithRetries(
          current, crawlDelay, &claim, makeRequest(current, config.maxBytes),
          validatorKeys, false);
      res = refetch.res;
      bump(&CrawlStats::fetched);
      saveFetchCounted(currentKey, res.status,
                       refetch.deferredRetryAfter
                           ? "retry-after exceeds max_retry_wait_seconds; deferred"
                           : res.error);
      if (res.status == 304) {
        bump(&CrawlStats::errors);
        log(currentKey + ": 304 to an unconditional request");
        return budgetClaimed;
      }
    }
    if (res.status >= 300 && res.status < 400 && !res.location.empty()) {
      auto target = resolveUrl(current, res.location);
      if (!target) {
        bump(&CrawlStats::errors);
        log(currentKey + ": invalid redirect location " + res.location);
        return budgetClaimed;
      }
      if (target->str().size() > config.maxUrlLength) {
        bump(&CrawlStats::droppedQueueFull);
        bump(&CrawlStats::errors);
        log(currentKey + ": redirect target exceeds max_url_length");
        return budgetClaimed;
      }
      if (redirectHop >= config.maxRedirects) {
        bump(&CrawlStats::errors);
        log(currentKey + ": redirect chain exceeds max_redirects");
        return budgetClaimed;
      }
      if (current.scheme == "https" && target->scheme == "http" &&
          !config.allowHttpsDowngrade) {
        bump(&CrawlStats::errors);
        log(currentKey + ": refusing https->http downgrade redirect");
        return budgetClaimed;
      }
      if (!hostApproved(target->host, config.approvedDomains,
                        config.allowSubdomains)) {
        bump(&CrawlStats::skippedDomain);
        return budgetClaimed;
      }
      if (!chain.insert(target->str()).second) {
        bump(&CrawlStats::errors);
        log(currentKey + ": redirect loop");
        return budgetClaimed;
      }
      bump(&CrawlStats::redirects);
      chainKeys.push_back(target->str());
      {
        std::lock_guard<std::mutex> lock(mutex);
        // The final URL is the page identity; mark it seen so a direct
        // link does not enqueue a second fetch. If it is already queued,
        // fetchedAtDepth makes that item skip after this fetch. If it
        // was already fetched at this depth or shallower, stop here.
        if (seen.size() < config.maxSeen) seen.insert(target->str());
        auto fit = fetchedAtDepth.find(target->str());
        if (fit != fetchedAtDepth.end() && fit->second <= item.depth) {
          ++stats.skippedDuplicate;
          return budgetClaimed;
        }
      }
      current = *target;
      continue;
    }
    if (!res.ok()) {
      bump(&CrawlStats::errors);
      log(currentKey + ": HTTP " + std::to_string(res.status) + " " + res.error);
      if (res.status == 404 || res.status == 410)
        tombstone(item.key, current, res.status,
                  res.status == 410 ? "gone" : "not-found", "", "");
      return budgetClaimed;
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (const auto& key : validatorKeys)
        validators[key] = {res.etag, res.lastModified};
      knownUrls.insert(item.key);
      knownUrls.insert(currentKey);
    }
    RobotsDirectives xRobots =
        parseRobotsDirectives(res.xRobotsTag, config.userAgentToken);
    if (!isHtmlType(res.contentType)) {
      // Missing Content-Type is not assumed to be HTML.
      if (xRobots.noindex) {
        bump(&CrawlStats::skippedNoindex);
        tombstone(item.key, current, res.status, "noindex", res.etag,
                  res.lastModified);
      } else if (config.logLevel == "debug") {
        log(currentKey + ": skipping non-HTML content type '" + res.contentType + "'");
      }
      return budgetClaimed;
    }
    Extracted ex = extractHtml(res.body, res.charset);
    // Exact-token meta directives (extract's substring flags are not
    // trusted here) combined with X-Robots-Tag.
    RobotsDirectives meta =
        parseRobotsDirectives(ex.metaRobots, config.userAgentToken);
    bool noindex = meta.noindex || xRobots.noindex;
    bool nofollow = meta.nofollow || xRobots.nofollow;
    Url linkBase = current;
    if (!ex.baseHref.empty())
      if (auto b = resolveUrl(current, ex.baseHref)) linkBase = *b;
    std::vector<Link> resolvedLinks;
    std::unordered_set<std::string> linkSeen;
    for (const auto& link : ex.links) {
      if (resolvedLinks.size() >= config.maxLinksPerPage) break;
      auto target = resolveUrl(linkBase, link.href);
      if (!target) continue;
      std::string href = target->str();
      if (href.size() > config.maxUrlLength) continue;
      if (linkSeen.insert(href).second)
        resolvedLinks.push_back({href, link.anchor});
    }
    std::string canonical;
    if (!ex.canonical.empty())
      if (auto c = resolveUrl(linkBase, ex.canonical))
        if (c->str().size() <= config.maxUrlLength) canonical = c->str();
    if (noindex) {
      bump(&CrawlStats::skippedNoindex);
      log(currentKey + ": noindex, tombstoning any stored copy");
      tombstone(item.key, current, res.status, "noindex", res.etag,
                res.lastModified);
    } else {
      PageRecord page;
      page.url = item.key;
      page.finalUrl = currentKey;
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
      // Hash covers identity and content, so any meaningful change is
      // detected.
      // Length-prefixed fields: no field-boundary ambiguity.
      std::string hashInput;
      auto addField = [&hashInput](const std::string& f) {
        hashInput += std::to_string(f.size());
        hashInput += ':';
        hashInput += f;
        hashInput += '\n';
      };
      addField(page.finalUrl); addField(page.canonical); addField(page.title);
      addField(page.description); addField(page.language); addField(page.text);
      addField(std::to_string(page.links.size()));
      for (const auto& l : page.links) { addField(l.href); addField(l.anchor); }
      addField(std::to_string(page.openGraph.size()));
      for (const auto& [k, v] : page.openGraph) { addField(k); addField(v); }
      addField(std::to_string(page.jsonLd.size()));
      for (const auto& b : page.jsonLd) addField(b);
      page.contentHash = sha256Hex(hashInput);
      std::string error;
      SaveOutcome outcomeSave;
      try {
        std::lock_guard<std::mutex> lock(storeMutex);
        outcomeSave = store.savePage(page, error);
      } catch (...) {
        outcomeSave = {false, false};
        error = "store exception";
      }
      if (outcomeSave.ok) {
        bump(outcomeSave.unchanged ? &CrawlStats::unchanged
                                   : &CrawlStats::stored);
      } else {
        bump(&CrawlStats::errors);
        log("store failed for " + page.url + ": " + error);
      }
    }
    if (!nofollow && item.depth < config.maxDepth) {
      std::vector<std::pair<Url, int>> batch;
      batch.reserve(resolvedLinks.size());
      for (const auto& link : resolvedLinks)
        if (auto target = parseUrl(link.href))
          batch.push_back({*target, item.depth + 1});
      enqueueBatch(batch, false);
    }
    return budgetClaimed;
  }
}
}  // namespace

CrawlStats Crawler::run() {
  Shared shared(config, store);
  try {
    // Known URLs are derived from loadValidators keys. Dependency: a
    // store that only returns validator-bearing rows (or only original
    // URLs, not final_url) makes recrawl-off skip / final-URL validators
    // incomplete for those rows; a loadKnownUrls/final mapping in the
    // store API would close that gap.
    for (const auto& [url, v] : store.loadValidators()) {
      shared.knownUrls.insert(url);
      shared.validators[url] = v;
    }
  } catch (...) {
    shared.log("store loadValidators failed; treating store as empty");
    ++shared.stats.errors;
  }
  // Official search-API discovery (never SERP scraping). The template
  // must contain {query}, the response must be JSON, and the API key is
  // sent only over https (loopback/private-IP http is allowed only when
  // private addresses are explicitly enabled, for local fixtures).
  // Results are approval-filtered like any other seed.
  if (!config.searchQueries.empty()) {
    const char* key = std::getenv("SEARCH_API_KEY");
    if (config.searchApiUrl.empty() ||
        config.searchApiUrl.find("{query}") == std::string::npos || !key || !*key) {
      shared.log("search queries given but search_api_url (with {query}) / "
                 "SEARCH_API_KEY missing; skipping search discovery");
      ++shared.stats.errors;
    } else {
      for (const auto& query : config.searchQueries) {
        std::string url = config.searchApiUrl;
        for (std::size_t pos = 0;
             (pos = url.find("{query}", pos)) != std::string::npos;) {
          url.replace(pos, 7, urlEncode(query));
          pos += urlEncode(query).size();
        }
        auto apiUrl = parseUrl(url);
        if (!apiUrl || url.find_first_of("{}") != std::string::npos) {
          shared.log("search_api_url is not a valid URL template: " +
                     config.searchApiUrl);
          ++shared.stats.errors;
          continue;
        }
        bool ipLiteral = apiUrl->host.find(':') != std::string::npos ||
                         std::all_of(apiUrl->host.begin(), apiUrl->host.end(),
                                     [](unsigned char c) {
                                       return std::isdigit(c) || c == '.';
                                     });
        bool loopbackHttp = apiUrl->scheme == "http" &&
                            config.allowPrivateAddresses &&
                            (apiUrl->host == "localhost" ||
                             (ipLiteral && isPrivateOrReservedIp(apiUrl->host)));
        if (apiUrl->scheme != "https" && !loopbackHttp) {
          shared.log("refusing to send SEARCH_API_KEY over non-https "
                     "search_api_url: " +
                     apiUrl->origin());
          ++shared.stats.errors;
          continue;
        }
        FetchRequest req = shared.makeRequest(*apiUrl, 2u << 20);
        req.extraHeaders.push_back(std::string("Authorization: Bearer ") + key);
        req.extraHeaders.push_back("Accept: application/json");
        FetchResult res = shared.fetchPolite(*apiUrl, 0, nullptr, req);
        if (!res.ok()) {
          shared.log("search API request failed: HTTP " +
                     std::to_string(res.status) + " " + res.error);
          ++shared.stats.errors;
          continue;
        }
        if (!isJsonType(res.contentType)) {
          shared.log("search API response is not JSON (Content-Type '" +
                     res.contentType + "'); ignoring");
          ++shared.stats.errors;
          continue;
        }
        auto resultUrls = searchApiUrls(res.body, 100);
        if (!resultUrls) {
          shared.log("search API response is not valid JSON; ignoring");
          ++shared.stats.errors;
          continue;
        }
        std::vector<std::pair<Url, int>> batch;
        for (const auto& resultUrl : *resultUrls)
          if (auto u = parseUrl(resultUrl)) batch.push_back({*u, 0});
        shared.enqueueBatch(batch, true);
      }
    }
  }
  {
    std::vector<std::pair<Url, int>> batch;
    for (const auto& seed : config.seeds) {
      auto u = parseUrl(seed);
      if (u) batch.push_back({*u, 0});
      else {
        shared.log("ignoring invalid seed: " + seed);
        ++shared.stats.errors;
      }
    }
    shared.enqueueBatch(batch, true);
  }
  int workers = std::max(1, std::min(config.maxConcurrency, 64));
  std::vector<std::thread> threads;
  threads.reserve(std::size_t(workers));
  for (int i = 0; i < workers; ++i) threads.emplace_back([&] { shared.worker(); });
  for (auto& t : threads) t.join();
  return shared.stats;
}
}  // namespace searchbot
