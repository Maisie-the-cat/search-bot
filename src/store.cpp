// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#ifdef SEARCHBOT_HAVE_MARIADB
#include <mysql.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace searchbot {
namespace {
// Schema version this build requires. v3 adds the links
// UNIQUE(page_id, href_hash) key (link diffing/upserts) and a FULLTEXT
// index covering description. sql/migrate-v1-v2.sql upgrades v1/v2
// databases to v3 idempotently despite its historical name.
constexpr int kSchemaVersion = 3;
constexpr std::size_t kMaxUrlChars = 2048;       // VARCHAR(2048) columns
constexpr std::size_t kMaxEtagChars = 512;       // VARCHAR(512)
constexpr std::size_t kMaxModifiedChars = 128;   // VARCHAR(128)
constexpr std::size_t kMaxLanguageChars = 16;    // VARCHAR(16)
constexpr std::size_t kMaxTitleBytes = 8192;     // TEXT, capped well below 64K
constexpr std::size_t kMaxDescriptionBytes = 8192;
constexpr std::size_t kMaxAnchorBytes = 4096;    // TEXT
constexpr std::size_t kMaxTextBytes = 1u << 20;  // MEDIUMTEXT
constexpr std::size_t kMaxOgBytes = 60000;       // TEXT (64K hard limit)
constexpr std::size_t kMaxJsonLdBytes = 1u << 20;
constexpr std::size_t kMaxFetchErrorBytes = 8192;
constexpr std::size_t kValidatorCap = 100000;

std::string lowerStr(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
std::string nowIso() {
  std::time_t t = std::time(nullptr);
  char buf[32] = {0};
  std::tm* tm = std::gmtime(&t);
  if (tm) std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", tm);
  return buf;
}
// Truncate to at most maxBytes without splitting a UTF-8 sequence.
std::string truncateUtf8Bytes(const std::string& s, std::size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  std::size_t cut = maxBytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  return s.substr(0, cut);
}
// True if s has more than maxChars UTF-8 code points (VARCHAR(n) counts
// characters, not bytes, under utf8mb4).
bool utf8ExceedsChars(const std::string& s, std::size_t maxChars) {
  std::size_t count = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80 && ++count > maxChars) return true;
  }
  return false;
}
std::string truncateUtf8Chars(const std::string& s, std::size_t maxChars) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
      if (++count > maxChars) return s.substr(0, i);
    }
  }
  return s;
}
// Scraped titles/URLs are printed to the operator's terminal by --query;
// strip C0/C1 controls (including ESC), DEL and bidi overrides so a page
// cannot inject terminal escape sequences via a search hit.
std::string sanitiseForTerminal(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7F) { out += ' '; continue; }
    if (c == 0xC2 && i + 1 < s.size()) {  // U+0080..U+009F
      unsigned char n = static_cast<unsigned char>(s[i + 1]);
      if (n >= 0x80 && n <= 0x9F) { out += ' '; ++i; continue; }
    }
    if (i + 2 < s.size()) {
      unsigned char b = static_cast<unsigned char>(s[i + 1]);
      unsigned char d = static_cast<unsigned char>(s[i + 2]);
      bool bidi = (c == 0xE2 && b == 0x80 && d >= 0xAA && d <= 0xAE) ||   // U+202A-E
                  (c == 0xE2 && b == 0x81 && d >= 0xA6 && d <= 0xA9) ||   // U+2066-9
                  (c == 0xEF && b == 0xBB && d == 0xBF);                  // U+FEFF
      if (bidi) { i += 2; continue; }
    }
    out += char(c);
  }
  return out;
}
std::string linksHash(const std::vector<Link>& links) {
  std::string acc;
  for (const auto& l : links) { acc += l.href; acc += '\n'; acc += l.anchor; acc += '\n'; }
  return sha256Hex(acc);
}
std::string ogJson(const std::map<std::string, std::string>& og, std::size_t maxBytes) {
  std::string out = "{";
  bool first = true;
  for (const auto& [k, v] : og) {
    std::string entry = "\"" + jsonEscape(truncateUtf8Bytes(k, 1024)) + "\":\"" +
                        jsonEscape(truncateUtf8Bytes(v, 4096)) + "\"";
    if (out.size() + entry.size() + 2 > maxBytes) continue;  // drop, keep valid JSON
    if (!first) out += ",";
    first = false;
    out += entry;
  }
  return out + "}";
}
// Balanced braces/brackets outside strings; unbalanced JSON-LD is stored
// as an escaped string instead of corrupting the record/column.
bool jsonLooksBalanced(const std::string& s) {
  std::string stack;
  bool inStr = false, esc = false;
  for (char c : s) {
    if (inStr) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') inStr = false;
      continue;
    }
    if (c == '"') inStr = true;
    else if (c == '{' || c == '[') stack += c;
    else if (c == '}' || c == ']') {
      if (stack.empty()) return false;
      char open = stack.back();
      if ((c == '}' && open != '{') || (c == ']' && open != '[')) return false;
      stack.pop_back();
    }
  }
  return !inStr && stack.empty();
}
std::string jsonLdJson(const std::vector<std::string>& blocks, std::size_t maxBytes) {
  // Blocks are stored verbatim only if they look like balanced JSON
  // objects/arrays; anything else is stored as a JSON string so the
  // column/record stays valid. Oversized blocks are dropped, not fatal.
  std::string out = "[";
  bool first = true;
  for (const auto& b : blocks) {
    auto a = b.find_first_not_of(" \t\r\n");
    std::string entry;
    if (a != std::string::npos && (b[a] == '{' || b[a] == '[') && jsonLooksBalanced(b))
      entry = b;
    else
      entry = "\"" + jsonEscape(truncateUtf8Bytes(b, 65536)) + "\"";
    if (out.size() + entry.size() + 2 > maxBytes) continue;
    if (!first) out += ",";
    first = false;
    out += entry;
  }
  return out + "]";
}
// Fit a page into the MySQL column limits without losing the page where
// possible: identity fields (url/final_url/content_hash) reject, a
// too-long canonical/etag/last_modified is dropped (a truncated value
// would be wrong), long text fields truncate on a UTF-8 boundary, and
// links with over-long hrefs are skipped individually.
bool preparePageForDb(const PageRecord& p, PageRecord& out, std::string& error) {
  out = p;
  if (utf8ExceedsChars(out.url, kMaxUrlChars) ||
      utf8ExceedsChars(out.finalUrl, kMaxUrlChars)) {
    error = "URL longer than 2048 characters cannot be stored";
    return false;
  }
  if (out.contentHash.size() > 64) {
    error = "content hash longer than 64 characters cannot be stored";
    return false;
  }
  if (utf8ExceedsChars(out.canonical, kMaxUrlChars)) out.canonical.clear();
  if (utf8ExceedsChars(out.etag, kMaxEtagChars)) out.etag.clear();
  if (utf8ExceedsChars(out.lastModified, kMaxModifiedChars)) out.lastModified.clear();
  out.language = truncateUtf8Chars(out.language, kMaxLanguageChars);
  out.title = truncateUtf8Bytes(out.title, kMaxTitleBytes);
  out.description = truncateUtf8Bytes(out.description, kMaxDescriptionBytes);
  out.text = truncateUtf8Bytes(out.text, kMaxTextBytes);
  std::vector<Link> links;
  std::set<std::string> seenHrefs;
  for (const auto& l : p.links) {
    if (l.href.empty() || utf8ExceedsChars(l.href, kMaxUrlChars)) continue;
    if (!seenHrefs.insert(l.href).second) continue;  // one row per href
    links.push_back({l.href, truncateUtf8Bytes(l.anchor, kMaxAnchorBytes)});
  }
  out.links = std::move(links);
  return true;
}
}  // namespace

// ---- FileStore (JSON lines) ----
// Extract a top-level JSON string field from one of our own records (for
// validators, dedup and search). Nested objects (open_graph, json_ld,
// links) are skipped structurally, so a verbatim JSON-LD block containing
// e.g. "text":"..." cannot shadow the record's real fields.
namespace {
void skipWs(const std::string& s, std::size_t& i) {
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}
bool parseJsonString(const std::string& s, std::size_t& i, std::string& out) {
  if (i >= s.size() || s[i] != '"') return false;
  ++i;
  out.clear();
  auto appendUtf8 = [&out](unsigned cp) {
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
  };
  auto parseHex4 = [&s, &i](unsigned& cp) {
    if (i + 4 >= s.size()) return false;
    cp = 0;
    for (int k = 1; k <= 4; ++k) {
      char c = s[i + k];
      cp = cp * 16 + (std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                      : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                      : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 0);
    }
    i += 4;
    return true;
  };
  while (i < s.size() && s[i] != '"') {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char e = s[++i];
      if (e == 'n') out += '\n';
      else if (e == 'r') out += '\r';
      else if (e == 't') out += '\t';
      else if (e == 'b') out += '\b';
      else if (e == 'f') out += '\f';
      else if (e == 'u') {
        unsigned cp = 0;
        if (!parseHex4(cp)) return false;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 2 < s.size() && s[i + 1] == '\\' &&
            s[i + 2] == 'u') {
          std::size_t save = i;
          i += 2;
          unsigned lo = 0;
          if (parseHex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          else
            i = save;
        }
        appendUtf8(cp);
      } else out += e;
      ++i;
    } else {
      out += s[i++];
    }
  }
  if (i >= s.size()) return false;
  ++i;  // closing quote
  return true;
}
bool skipJsonValue(const std::string& s, std::size_t& i) {
  skipWs(s, i);
  if (i >= s.size()) return false;
  if (s[i] == '"') { std::string discard; return parseJsonString(s, i, discard); }
  if (s[i] == '{' || s[i] == '[') {
    std::string stack;
    bool inStr = false, esc = false;
    for (; i < s.size(); ++i) {
      char c = s[i];
      if (inStr) {
        if (esc) esc = false;
        else if (c == '\\') esc = true;
        else if (c == '"') inStr = false;
        continue;
      }
      if (c == '"') inStr = true;
      else if (c == '{' || c == '[') stack += c;
      else if (c == '}' || c == ']') {
        if (stack.empty()) return false;
        stack.pop_back();
        if (stack.empty()) { ++i; return true; }
      }
    }
    return false;
  }
  while (i < s.size() && s[i] != ',' && s[i] != '}') ++i;
  return true;
}
std::string jsonField(const std::string& line, const std::string& key) {
  std::size_t i = line.find('{');
  if (i == std::string::npos) return "";
  ++i;
  while (i < line.size()) {
    skipWs(line, i);
    if (i < line.size() && line[i] == ',') { ++i; continue; }
    if (i >= line.size() || line[i] == '}') break;
    std::string k;
    if (!parseJsonString(line, i, k)) return "";
    skipWs(line, i);
    if (i >= line.size() || line[i] != ':') return "";
    ++i;
    skipWs(line, i);
    if (i < line.size() && line[i] == '"') {
      std::string v;
      if (!parseJsonString(line, i, v)) return "";
      if (k == key) return v;
    } else {
      if (!skipJsonValue(line, i)) return "";
      if (k == key) return "";  // present but not a string
    }
  }
  return "";
}
bool isCompleteRecord(const std::string& line) {
  std::size_t end = line.find_last_not_of(" \t\r");
  return end != std::string::npos && line[end] == '}' &&
         !jsonField(line, "type").empty();
}
#if defined(__unix__) || defined(__APPLE__)
// Repair a torn final line (crash mid-append) while holding the write
// lock: a complete record merely missing its newline is kept, a partial
// record is truncated away so later appends stay parseable.
bool repairTornTail(int fd, const std::string& path, std::string& error) {
  struct stat st {};
  if (::fstat(fd, &st) != 0) { error = "cannot stat output file: " + path; return false; }
  if (st.st_size == 0) return true;
  char last = 0;
  if (::pread(fd, &last, 1, st.st_size - 1) != 1) {
    error = "cannot read output file: " + path;
    return false;
  }
  if (last == '\n') return true;
  off_t tailStart = 0;
  off_t pos = st.st_size;
  std::vector<char> chunk(65536);
  while (pos > 0) {
    off_t n = std::min<off_t>(pos, static_cast<off_t>(chunk.size()));
    off_t start = pos - n;
    if (::pread(fd, chunk.data(), static_cast<std::size_t>(n), start) != n) {
      error = "cannot read output file: " + path;
      return false;
    }
    bool found = false;
    for (off_t j = n - 1; j >= 0; --j) {
      if (chunk[static_cast<std::size_t>(j)] == '\n') {
        tailStart = start + j + 1;
        found = true;
        break;
      }
    }
    if (found) break;
    pos = start;
  }
  off_t tailLen = st.st_size - tailStart;
  bool keep = false;
  if (tailLen > 0 && tailLen <= (64 << 20)) {
    std::string tail(static_cast<std::size_t>(tailLen), '\0');
    if (::pread(fd, tail.data(), tail.size(), tailStart) == tailLen)
      keep = isCompleteRecord(tail);
  }
  if (keep) {
    if (::write(fd, "\n", 1) != 1 || ::fsync(fd) != 0) {
      error = "cannot repair output file: " + path;
      return false;
    }
    return true;
  }
  if (::ftruncate(fd, tailStart) != 0 || ::fsync(fd) != 0) {
    error = "cannot repair output file: " + path;
    return false;
  }
  return true;
}
void fsyncParentDir(const std::string& path) {
  std::size_t slash = path.find_last_of('/');
  std::string dir = slash == std::string::npos ? "."
                    : slash == 0 ? "/" : path.substr(0, slash);
  int dfd = ::open(dir.c_str(), O_RDONLY);
  if (dfd >= 0) {
    ::fsync(dfd);  // best effort: some filesystems reject directory fsync
    ::close(dfd);
  }
}
#endif
}  // namespace
FileStore::~FileStore() {
  delete static_cast<std::ofstream*>(stream_);
#if defined(__unix__) || defined(__APPLE__)
  if (fd_ >= 0) ::close(fd_);  // releases the flock
#endif
}
// open() is read-only: it loads dedup/validator state if the file exists
// but neither creates it nor takes the exclusive lock, so --query works
// while a crawl is running and leaves no empty file behind. The lock is
// taken lazily on the first write (see appendLine), after which state is
// reloaded under the lock so no concurrent append is missed.
bool FileStore::open(std::string& error) {
  std::ifstream in(path_);
  if (!in) {
#if defined(__unix__) || defined(__APPLE__)
    struct stat st {};
    if (::stat(path_.c_str(), &st) != 0 && errno == ENOENT) return true;
#endif
    error = "cannot open output file: " + path_;
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    if (!isCompleteRecord(line) || jsonField(line, "type") != "page") continue;
    std::string url = jsonField(line, "url");
    if (url.empty()) continue;
    knownHashes_[url] = jsonField(line, "content_hash");
    validators_[url] = {jsonField(line, "etag"), jsonField(line, "last_modified")};
  }
  return true;
}
// An empty line is an internal sentinel: acquire the write lock (and
// reload state under it) without appending anything.
bool FileStore::appendLine(const std::string& line, std::string& error) {
#if defined(__unix__) || defined(__APPLE__)
  if (fd_ < 0) {
    struct stat st {};
    bool existed = ::stat(path_.c_str(), &st) == 0;
    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_APPEND, 0644);
    if (fd_ < 0) { error = "cannot open output file: " + path_; return false; }
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      error = "output file is locked by another search-bot process: " + path_;
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    auto abandon = [this]() { ::close(fd_); fd_ = -1; };
    if (!repairTornTail(fd_, path_, error)) { abandon(); return false; }
    // Lock-before-load: refresh dedup/validators now that no other writer
    // can append, so unchanged detection sees the latest records.
    knownHashes_.clear();
    validators_.clear();
    if (!open(error)) { abandon(); return false; }
    if (!existed) fsyncParentDir(path_);
  }
  if (line.empty()) return true;
  std::string full = line + "\n";
  std::size_t written = 0;
  while (written < full.size()) {
    ssize_t n = ::write(fd_, full.data() + written, full.size() - written);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { error = "write failed: " + path_; return false; }
    written += static_cast<std::size_t>(n);
  }
  if (::fsync(fd_) != 0) {
    error = "fsync failed: " + path_ + ": " + std::strerror(errno);
    return false;
  }
  return true;
#else
  if (!stream_) {
    auto* stream = new std::ofstream(path_, std::ios::app);
    if (!*stream) {
      error = "cannot open output file: " + path_;
      delete stream;
      return false;
    }
    stream_ = stream;
  }
  if (line.empty()) return true;
  auto* stream = static_cast<std::ofstream*>(stream_);
  *stream << line << "\n";
  stream->flush();
  if (!*stream) { error = "write failed: " + path_; return false; }
  return true;
#endif
}
SaveOutcome FileStore::savePage(const PageRecord& p, std::string& error) {
  // Take the write lock (reloading state under it) before deciding the
  // page is unchanged, so the decision uses the latest records.
  if (!appendLine("", error)) return {false, false};
  auto it = knownHashes_.find(p.url);
  if (it != knownHashes_.end() && it->second == p.contentHash && !p.contentHash.empty()) {
    validators_[p.url] = {p.etag, p.lastModified};
    return {true, true};  // unchanged: no duplicate record appended
  }
  std::ostringstream f;
  f << "{\"type\":\"page\",\"fetched_at\":\"" << nowIso() << "\",\"url\":\""
    << jsonEscape(p.url) << "\",\"final_url\":\"" << jsonEscape(p.finalUrl)
    << "\",\"canonical\":\"" << jsonEscape(p.canonical) << "\",\"status\":" << p.status
    << ",\"title\":\"" << jsonEscape(p.title) << "\",\"description\":\""
    << jsonEscape(p.description) << "\",\"language\":\"" << jsonEscape(p.language)
    << "\",\"simhash\":\"" << std::hex << p.simhash << std::dec
    << "\",\"content_hash\":\"" << p.contentHash << "\",\"etag\":\""
    << jsonEscape(p.etag) << "\",\"last_modified\":\"" << jsonEscape(p.lastModified)
    << "\",\"open_graph\":" << ogJson(p.openGraph, 16u << 20)
    << ",\"json_ld\":" << jsonLdJson(p.jsonLd, 16u << 20)
    << ",\"text\":\"" << jsonEscape(p.text) << "\",\"links\":[";
  for (std::size_t i = 0; i < p.links.size(); ++i) {
    if (i) f << ",";
    f << "{\"href\":\"" << jsonEscape(p.links[i].href) << "\",\"anchor\":\""
      << jsonEscape(p.links[i].anchor) << "\"}";
  }
  f << "]}";
  if (!appendLine(f.str(), error)) return {false, false};
  knownHashes_[p.url] = p.contentHash;
  validators_[p.url] = {p.etag, p.lastModified};
  return {true, false};
}
bool FileStore::saveFetch(const std::string& url, long status, const std::string& errorText) {
  std::string error;
  std::ostringstream f;
  f << "{\"type\":\"fetch\",\"fetched_at\":\"" << nowIso() << "\",\"url\":\""
    << jsonEscape(url) << "\",\"status\":" << status << ",\"error\":\""
    << jsonEscape(errorText) << "\"}";
  return appendLine(f.str(), error);
}
std::map<std::string, std::pair<std::string, std::string>> FileStore::loadValidators() {
  return validators_;
}
bool FileStore::search(const std::string& query, std::size_t limit,
                       std::vector<SearchHit>& hits, std::string& error) {
  std::ifstream in(path_);
  if (!in) { error = "cannot open output file: " + path_; return false; }
  if (query.empty() || limit == 0) return true;
  // Latest record per URL only: first pass remembers the offset of each
  // URL's newest page record, second pass reads those newest-first.
  std::map<std::string, std::streampos> latest;
  std::string line;
  while (true) {
    std::streampos offset = in.tellg();
    if (!std::getline(in, line)) break;
    if (!isCompleteRecord(line) || jsonField(line, "type") != "page") continue;
    std::string url = jsonField(line, "url");
    if (!url.empty()) latest[url] = offset;
  }
  std::vector<std::streampos> offsets;
  offsets.reserve(latest.size());
  for (const auto& [url, offset] : latest) offsets.push_back(offset);
  std::sort(offsets.begin(), offsets.end(),
            [](std::streampos a, std::streampos b) { return a > b; });
  std::string needle = lowerStr(query);
  in.clear();
  for (std::streampos offset : offsets) {
    if (hits.size() >= limit) break;
    in.seekg(offset);
    if (!std::getline(in, line)) continue;
    std::string url = jsonField(line, "url");
    std::string title = jsonField(line, "title");
    std::string haystack = lowerStr(title + " " + jsonField(line, "description") + " " +
                                    jsonField(line, "text") + " " + url);
    if (haystack.find(needle) != std::string::npos)
      hits.push_back({sanitiseForTerminal(url), sanitiseForTerminal(title)});
  }
  return true;
}

// ---- MysqlStore (MariaDB Connector/C, prepared statements) ----
bool haveMysql() {
#ifdef SEARCHBOT_HAVE_MARIADB
  return true;
#else
  return false;
#endif
}
#ifdef SEARCHBOT_HAVE_MARIADB
namespace {
// Prepared-statement helper with owned bind storage. Statements are cached
// per SQL string on the store and reset between uses; values are always
// bound, never interpolated, so scraped content cannot inject SQL.
//
// Bind storage is reserved to the exact bind count up front: binds hold
// pointers into lengths/longs/ulongs, so a vector reallocation while
// binding (e.g. a 100-row link batch = 400 binds) would leave those
// pointers dangling into freed heap.
struct Stmt {
  MYSQL_STMT* stmt = nullptr;
  std::vector<MYSQL_BIND> binds;
  std::vector<unsigned long> lengths;
  std::vector<long long> longs;
  std::vector<unsigned long long> ulongs;
  Stmt(MYSQL_STMT* s, std::size_t bindCount) : stmt(s) {
    binds.reserve(bindCount);
    lengths.reserve(bindCount);
    longs.reserve(bindCount);
    ulongs.reserve(bindCount);
    if (stmt) mysql_stmt_reset(stmt);
  }
  void bindStr(const std::string& s) {
    lengths.push_back(static_cast<unsigned long>(s.size()));
    MYSQL_BIND b{};
    b.buffer_type = MYSQL_TYPE_STRING;
    b.buffer = const_cast<char*>(s.data());
    b.buffer_length = static_cast<unsigned long>(s.size());
    b.length = &lengths.back();
    binds.push_back(b);
  }
  void bindLong(long long v) {
    longs.push_back(v);
    MYSQL_BIND b{};
    b.buffer_type = MYSQL_TYPE_LONGLONG;
    b.buffer = &longs.back();
    b.is_unsigned = 0;
    binds.push_back(b);
  }
  void bindULong(unsigned long long v) {
    ulongs.push_back(v);
    MYSQL_BIND b{};
    b.buffer_type = MYSQL_TYPE_LONGLONG;
    b.buffer = &ulongs.back();
    b.is_unsigned = 1;
    binds.push_back(b);
  }
  bool execute() {
    if (!stmt) return false;
    if (!binds.empty() && mysql_stmt_bind_param(stmt, binds.data()) != 0) return false;
    return mysql_stmt_execute(stmt) == 0;
  }
  unsigned long long insertId() { return mysql_stmt_insert_id(stmt); }
  unsigned errNo() { return stmt ? mysql_stmt_errno(stmt) : 0; }
  std::string error() { return stmt ? mysql_stmt_error(stmt) : "stmt init failed"; }
};
using StmtCache = std::map<std::string, MYSQL_STMT*>;
MYSQL_STMT* cachedStmt(StmtCache* cachePtr, MYSQL* conn, const std::string& sql,
                       std::string& error) {
  // Cache lives on the store; the crawler serialises store calls, which the
  // README documents. Cleared on reconnect so no statement outlives its
  // connection. All SQL strings are fixed (the link batch is always 100
  // rows, padded), so the cache stays small and bounded.
  auto& cache = *cachePtr;
  auto it = cache.find(sql);
  if (it != cache.end()) return it->second;
  MYSQL_STMT* stmt = mysql_stmt_init(conn);
  if (!stmt || mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0) {
    error = stmt ? mysql_stmt_error(stmt) : "stmt init failed";
    if (stmt) mysql_stmt_close(stmt);
    return nullptr;
  }
  cache[sql] = stmt;
  return stmt;
}
// Close every cached statement and the connection, leaving no stale
// statement bound to a dead connection and no leaked MYSQL handle.
void closeMysql(void*& connPtr, void*& cachePtr) {
  if (cachePtr) {
    auto* cache = static_cast<StmtCache*>(cachePtr);
    for (auto& [sql, stmt] : *cache) mysql_stmt_close(stmt);
    cache->clear();
  }
  if (connPtr) {
    mysql_close(static_cast<MYSQL*>(connPtr));
    connPtr = nullptr;
  }
}
// Last successful use per store instance, so ensureConnected only pings
// after an idle gap instead of before every operation. Keyed by `this`;
// entries are erased on destruction and refreshed on open.
std::unordered_map<const void*, std::chrono::steady_clock::time_point>& lastUseMap() {
  static std::unordered_map<const void*, std::chrono::steady_clock::time_point> m;
  return m;
}
std::mutex& lastUseMutex() {
  static std::mutex m;
  return m;
}
void touchLastUse(const void* self) {
  std::lock_guard<std::mutex> lock(lastUseMutex());
  lastUseMap()[self] = std::chrono::steady_clock::now();
}
bool idleTooLong(const void* self) {
  std::lock_guard<std::mutex> lock(lastUseMutex());
  auto it = lastUseMap().find(self);
  if (it == lastUseMap().end()) return true;
  return std::chrono::steady_clock::now() - it->second > std::chrono::seconds(60);
}
void eraseLastUse(const void* self) {
  std::lock_guard<std::mutex> lock(lastUseMutex());
  lastUseMap().erase(self);
}
bool isDeadlock(unsigned errNo) { return errNo == 1205 || errNo == 1213; }
bool isConnError(unsigned errNo) {
  return errNo == 2002 || errNo == 2003 || errNo == 2006 || errNo == 2013 ||
         errNo == 2055 || errNo == 4031;
}
void backoff(int attempt) {
  std::this_thread::sleep_for(std::chrono::milliseconds(50 << attempt));
}
// Fetch all rows of an executed statement as strings (nullopt for SQL
// NULL). Columns are first bound with zero-length buffers so the server
// reports each value's true length, then mysql_stmt_fetch_column copies
// the full value: no fixed buffer can truncate a value, and the reported
// length is never used to read past a buffer.
bool fetchAllRows(MYSQL_STMT* raw, std::size_t ncols,
                  std::vector<std::vector<std::optional<std::string>>>& rows,
                  std::string& error, unsigned& errNo) {
  rows.clear();
  if (mysql_stmt_store_result(raw) != 0) {
    error = mysql_stmt_error(raw);
    errNo = mysql_stmt_errno(raw);
    return false;
  }
  auto lengths = std::make_unique<unsigned long[]>(ncols);
  auto isNull = std::make_unique<my_bool[]>(ncols);
  auto truncated = std::make_unique<my_bool[]>(ncols);
  std::vector<MYSQL_BIND> binds(ncols);
  for (std::size_t i = 0; i < ncols; ++i) {
    binds[i].buffer_type = MYSQL_TYPE_STRING;
    binds[i].buffer = nullptr;
    binds[i].buffer_length = 0;
    binds[i].length = &lengths[i];
    binds[i].is_null = &isNull[i];
    binds[i].error = &truncated[i];
  }
  if (mysql_stmt_bind_result(raw, binds.data()) != 0) {
    error = mysql_stmt_error(raw);
    errNo = mysql_stmt_errno(raw);
    mysql_stmt_free_result(raw);
    return false;
  }
  while (true) {
    int rc = mysql_stmt_fetch(raw);
    if (rc == MYSQL_NO_DATA) break;
    if (rc != 0 && rc != MYSQL_DATA_TRUNCATED) {
      error = mysql_stmt_error(raw);
      errNo = mysql_stmt_errno(raw);
      mysql_stmt_free_result(raw);
      return false;
    }
    std::vector<std::optional<std::string>> row(ncols);
    for (std::size_t i = 0; i < ncols; ++i) {
      if (isNull[i]) continue;
      if (lengths[i] == 0) { row[i] = ""; continue; }
      std::string value(lengths[i] + 1, '\0');
      unsigned long got = 0;
      my_bool colNull = 0, colTrunc = 0;
      MYSQL_BIND b{};
      b.buffer_type = MYSQL_TYPE_STRING;
      b.buffer = value.data();
      b.buffer_length = lengths[i] + 1;
      b.length = &got;
      b.is_null = &colNull;
      b.error = &colTrunc;
      if (mysql_stmt_fetch_column(raw, &b, static_cast<unsigned>(i), 0) != 0) {
        error = mysql_stmt_error(raw);
        errNo = mysql_stmt_errno(raw);
        mysql_stmt_free_result(raw);
        return false;
      }
      value.resize(std::min<unsigned long>(got, lengths[i]));
      row[i] = std::move(value);
    }
    rows.push_back(std::move(row));
  }
  mysql_stmt_free_result(raw);
  return true;
}
}  // namespace
MysqlStore::~MysqlStore() {
  eraseLastUse(this);
  if (stmtCache_) {
    auto* cache = static_cast<StmtCache*>(stmtCache_);
    for (auto& [sql, stmt] : *cache) mysql_stmt_close(stmt);
    delete cache;
    stmtCache_ = nullptr;
  }
  if (conn_) {
    mysql_close(static_cast<MYSQL*>(conn_));
    conn_ = nullptr;
  }
}
bool MysqlStore::ensureConnected(std::string& error) {
  auto* conn = static_cast<MYSQL*>(conn_);
  if (conn && !idleTooLong(this)) return true;  // recently used: no ping
  if (conn && mysql_ping(conn) == 0) {
    touchLastUse(this);
    return true;
  }
  // Never connected, or the idle ping failed: (re)open once. open()
  // closes any previous connection and clears the statement cache first,
  // so nothing stale survives the reconnect.
  return open(error);
}
bool MysqlStore::open(std::string& error) {
  closeMysql(conn_, stmtCache_);
  if (tlsMode != "preferred" && tlsMode != "require" && tlsMode != "disabled") {
    error = "db_tls must be preferred, require or disabled";
    return false;
  }
  // Optional CA bundle/directory for verifying the server certificate,
  // e.g. a private CA. There is no config-file field for it (the header
  // is fixed), so it comes from the environment like the credentials.
  const char* caEnv = std::getenv("SEARCHBOT_DB_CA");
  const char* capathEnv = std::getenv("SEARCHBOT_DB_CAPATH");
  std::string ca = caEnv ? caEnv : "";
  std::string capath = capathEnv ? capathEnv : "";
  if ((!ca.empty() || !capath.empty()) && tlsMode == "disabled") {
    error = "SEARCHBOT_DB_CA is set but db_tls=disabled; refusing to ignore the CA";
    return false;
  }
  bool local = host.empty() || host == "127.0.0.1" || host == "localhost" || host == "::1";
  // require: TLS enforced and certificate verified, or fail.
  // preferred: remote hosts (or a configured CA) get enforced TLS with
  // certificate verification; only a TLS-specific failure falls back to
  // plaintext, and never when a CA was explicitly configured. Local
  // hosts without a CA stay plaintext (typical socket/loopback setup).
  bool wantTls = tlsMode == "require" || !ca.empty() || !capath.empty() ||
                 (tlsMode == "preferred" && !local);

  auto connectOnce = [&](bool useTls, std::string& err) -> MYSQL* {
    MYSQL* conn = mysql_init(nullptr);
    if (!conn) { err = "mysql_init failed"; return nullptr; }
    auto failWith = [&](const std::string& e) {
      err = e;
      mysql_close(conn);
      return nullptr;
    };
    unsigned connectTimeout = 10, readTimeout = 30, writeTimeout = 30;
    my_bool noReconnect = 0;  // silent reconnect would orphan cached stmts
    if (mysql_options(conn, MYSQL_OPT_CONNECT_TIMEOUT, &connectTimeout) != 0 ||
        mysql_options(conn, MYSQL_OPT_READ_TIMEOUT, &readTimeout) != 0 ||
        mysql_options(conn, MYSQL_OPT_WRITE_TIMEOUT, &writeTimeout) != 0 ||
        mysql_options(conn, MYSQL_OPT_RECONNECT, &noReconnect) != 0)
      return failWith("cannot set MySQL connection options");
    if (useTls) {
      // MYSQL_OPT_SSL_* are enum values, not macros: do not #ifdef them
      // (that was why db_tls=require previously enforced nothing).
      my_bool enforce = 1, verify = 1;
      if (mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &enforce) != 0 ||
          mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify) != 0)
        return failWith("cannot enforce/verify TLS for the database connection");
      if (!ca.empty() && mysql_options(conn, MYSQL_OPT_SSL_CA, ca.c_str()) != 0)
        return failWith("cannot set database CA from SEARCHBOT_DB_CA");
      if (!capath.empty() &&
          mysql_options(conn, MYSQL_OPT_SSL_CAPATH, capath.c_str()) != 0)
        return failWith("cannot set database CA path from SEARCHBOT_DB_CAPATH");
    } else {
      my_bool enforce = 0, verify = 0;
      mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &enforce);
      mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
    }
    if (!mysql_real_connect(conn, host.c_str(), user.c_str(), password.c_str(),
                            database.c_str(), port, nullptr, 0))
      return failWith(mysql_error(conn));
    if (mysql_set_character_set(conn, "utf8mb4") != 0)
      return failWith(std::string("cannot set utf8mb4: ") + mysql_error(conn));
    if (mysql_query(conn, "SET SESSION sql_mode = "
                          "'STRICT_TRANS_TABLES,ERROR_FOR_DIVISION_BY_ZERO,"
                          "NO_ENGINE_SUBSTITUTION'") != 0)
      return failWith(std::string("cannot set strict sql_mode: ") + mysql_error(conn));
    if (useTls) {
      const char* cipher = mysql_get_ssl_cipher(conn);
      if (!cipher || !*cipher)
        return failWith("database connection is not using TLS despite db_tls=" + tlsMode);
    }
    return conn;
  };

  std::string connectError;
  MYSQL* conn = connectOnce(wantTls, connectError);
  if (!conn && wantTls && tlsMode == "preferred" && ca.empty() && capath.empty()) {
    std::string lower = lowerStr(connectError);
    bool tlsFailure = lower.find("ssl") != std::string::npos ||
                      lower.find("tls") != std::string::npos ||
                      lower.find("certificate") != std::string::npos;
    if (tlsFailure) conn = connectOnce(false, connectError);  // preferred: plain fallback
  }
  if (!conn) { error = connectError; return false; }
  conn_ = conn;
  {
    std::string info = mysql_get_server_info(conn);
    unsigned long version = mysql_get_server_version(conn);
    bool maria = info.find("MariaDB") != std::string::npos;
    useValuesUpsert_ = maria || version < 80019;
  }
  if (!stmtCache_) stmtCache_ = new StmtCache();
  // Schema version check: refuse to run against a missing/old/newer
  // schema instead of failing obscurely on the first statement.
  {
    auto schemaFail = [&](const std::string& e) {
      error = e;
      closeMysql(conn_, stmtCache_);
      return false;
    };
    if (mysql_query(conn, "SELECT COALESCE(MAX(version), 0) FROM schema_migrations") != 0)
      return schemaFail(std::string("cannot read schema version (apply sql/schema.sql "
                                    "or sql/migrate-v1-v2.sql first): ") +
                        mysql_error(conn));
    MYSQL_RES* res = mysql_store_result(conn);
    if (!res) return schemaFail(std::string("cannot read schema version: ") + mysql_error(conn));
    MYSQL_ROW row = mysql_fetch_row(res);
    long version = row && row[0] ? std::atol(row[0]) : 0;
    mysql_free_result(res);
    if (version < kSchemaVersion)
      return schemaFail("database schema is v" + std::to_string(version) + ", need v" +
                        std::to_string(kSchemaVersion) +
                        ": run sql/migrate-v1-v2.sql");
    if (version > kSchemaVersion)
      return schemaFail("database schema is v" + std::to_string(version) +
                        ", newer than this build supports (v" +
                        std::to_string(kSchemaVersion) + ")");
  }
  if (fetchRetentionDays > 0) {
    // Batched retention so a huge fetch log does not lock the table in
    // one giant DELETE. Errors are surfaced, not silently ignored.
    std::string sql = "DELETE FROM fetches WHERE fetched_at < NOW() - INTERVAL " +
                      std::to_string(fetchRetentionDays) + " DAY LIMIT 1000";
    for (int batch = 0; batch < 100000; ++batch) {
      int rc = mysql_query(conn, sql.c_str());
      if (rc != 0 && isDeadlock(mysql_errno(conn))) {
        backoff(1);
        rc = mysql_query(conn, sql.c_str());
      }
      if (rc != 0) {
        error = std::string("fetch-log retention failed: ") + mysql_error(conn);
        closeMysql(conn_, stmtCache_);
        return false;
      }
      if (mysql_affected_rows(conn) < 1000) break;
    }
  }
  touchLastUse(this);
  return true;
}
bool MysqlStore::saveFetch(const std::string& url, long status, const std::string& errorText) {
  if (url.empty()) return false;
  // The fetch log is diagnostic: keep the row even for an over-long URL
  // by truncating the stored copy (url_hash still covers the full URL).
  std::string storedUrl = truncateUtf8Chars(url, kMaxUrlChars);
  std::string hash = sha256Hex(url);
  std::string storedError = truncateUtf8Bytes(errorText, kMaxFetchErrorBytes);
  for (int attempt = 0; attempt < 4; ++attempt) {
    std::string error;
    if (!ensureConnected(error)) return false;
    auto* conn = static_cast<MYSQL*>(conn_);
    MYSQL_STMT* raw = cachedStmt(static_cast<StmtCache*>(stmtCache_), conn,
        "INSERT INTO fetches (url, url_hash, http_status, error) VALUES (?, ?, ?, ?)",
        error);
    unsigned errNo = raw ? 0 : mysql_errno(conn);
    if (raw) {
      Stmt st(raw, 4);
      st.bindStr(storedUrl); st.bindStr(hash); st.bindLong(status); st.bindStr(storedError);
      if (st.execute()) {
        touchLastUse(this);
        return true;
      }
      errNo = st.errNo();
    }
    if (isDeadlock(errNo) && attempt < 3) { backoff(attempt); continue; }
    if (isConnError(errNo) && attempt < 3) {
      closeMysql(conn_, stmtCache_);  // force a clean reconnect next attempt
      continue;
    }
    return false;
  }
  return false;
}
SaveOutcome MysqlStore::savePage(const PageRecord& p, std::string& error) {
  PageRecord page;
  if (!preparePageForDb(p, page, error)) return {false, false};
  std::string urlHash = sha256Hex(page.url);
  std::string lHash = linksHash(page.links);
  std::string og = ogJson(page.openGraph, kMaxOgBytes);
  std::string jsonLd = jsonLdJson(page.jsonLd, kMaxJsonLdBytes);

  // One attempt; the wrapper retries deadlocks and dropped connections.
  auto attemptOnce = [&](std::string& err, unsigned& errNo) -> SaveOutcome {
    errNo = 0;
    // ensureConnected already made its one reconnect attempt; do not
    // retry open() here (auth/schema failures would just repeat).
    if (!ensureConnected(err)) return {false, false};
    auto* conn = static_cast<MYSQL*>(conn_);
    auto* cache = static_cast<StmtCache*>(stmtCache_);
    // Unchanged page? Skip the write entirely (validators still refreshed).
    {
      MYSQL_STMT* raw = cachedStmt(cache, conn,
          "SELECT content_hash, links_hash FROM pages WHERE url_hash = ?", err);
      if (!raw) { errNo = mysql_errno(conn); return {false, false}; }
      Stmt st(raw, 1);
      st.bindStr(urlHash);
      if (!st.execute()) { err = st.error(); errNo = st.errNo(); return {false, false}; }
      std::vector<std::vector<std::optional<std::string>>> rows;
      if (!fetchAllRows(raw, 2, rows, err, errNo)) return {false, false};
      if (!rows.empty() && rows[0][0] && rows[0][1] &&
          *rows[0][0] == page.contentHash && *rows[0][1] == lHash) {
        MYSQL_STMT* upd = cachedStmt(cache, conn,
            "UPDATE pages SET last_seen_at = CURRENT_TIMESTAMP, etag = ?, "
            "last_modified = ? WHERE url_hash = ?", err);
        if (!upd) { errNo = mysql_errno(conn); return {false, false}; }
        Stmt u(upd, 3);
        u.bindStr(page.etag); u.bindStr(page.lastModified); u.bindStr(urlHash);
        if (!u.execute()) { err = u.error(); errNo = u.errNo(); return {false, false}; }
        return {true, true};
      }
    }
    if (mysql_query(conn, "START TRANSACTION") != 0) {
      err = mysql_error(conn);
      errNo = mysql_errno(conn);
      return {false, false};
    }
    auto fail = [&](const std::string& e, unsigned no) {
      err = e;
      errNo = no;
      mysql_query(conn, "ROLLBACK");
      return SaveOutcome{false, false};
    };
    unsigned long long pageId = 0;
    {
      // Upsert syntax differs: MySQL 8.0.19+ deprecates VALUES() in favour
      // of a row alias; MariaDB (<=10.11 at least) rejects the alias. Pick
      // by server flavour at connect time.
      std::string upsertSql =
          "INSERT INTO pages (url, url_hash, final_url, canonical, http_status, "
          "title, description, extracted_text, content_hash, links_hash, language, "
          "simhash, open_graph, json_ld, etag, last_modified) "
          "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) ";
      if (useValuesUpsert_) {
        upsertSql +=
            "ON DUPLICATE KEY UPDATE final_url=VALUES(final_url), "
            "canonical=VALUES(canonical), http_status=VALUES(http_status), "
            "title=VALUES(title), description=VALUES(description), "
            "extracted_text=VALUES(extracted_text), content_hash=VALUES(content_hash), "
            "links_hash=VALUES(links_hash), language=VALUES(language), "
            "simhash=VALUES(simhash), open_graph=VALUES(open_graph), "
            "json_ld=VALUES(json_ld), etag=VALUES(etag), "
            "last_modified=VALUES(last_modified), id=LAST_INSERT_ID(id)";
      } else {
        upsertSql +=
            "AS new ON DUPLICATE KEY UPDATE final_url=new.final_url, "
            "canonical=new.canonical, http_status=new.http_status, title=new.title, "
            "description=new.description, extracted_text=new.extracted_text, "
            "content_hash=new.content_hash, links_hash=new.links_hash, "
            "language=new.language, simhash=new.simhash, open_graph=new.open_graph, "
            "json_ld=new.json_ld, etag=new.etag, last_modified=new.last_modified, "
            "id=LAST_INSERT_ID(id)";
      }
      MYSQL_STMT* raw = cachedStmt(cache, conn, upsertSql, err);
      if (!raw) return fail(err, mysql_errno(conn));
      Stmt st(raw, 16);
      st.bindStr(page.url); st.bindStr(urlHash); st.bindStr(page.finalUrl);
      st.bindStr(page.canonical); st.bindLong(page.status); st.bindStr(page.title);
      st.bindStr(page.description); st.bindStr(page.text); st.bindStr(page.contentHash);
      st.bindStr(lHash); st.bindStr(page.language); st.bindULong(page.simhash);
      st.bindStr(og); st.bindStr(jsonLd); st.bindStr(page.etag);
      st.bindStr(page.lastModified);
      if (!st.execute()) return fail(st.error(), st.errNo());
      pageId = st.insertId();
      if (pageId == 0) return fail("page upsert returned no id", 0);
    }
    // Link diff by href_hash: delete removed links, upsert only new or
    // anchor-changed ones, instead of delete-all + reinsert churn.
    std::map<std::string, std::string> existing;  // href_hash -> anchor
    {
      MYSQL_STMT* raw = cachedStmt(cache, conn,
          "SELECT href_hash, anchor_text FROM links WHERE page_id = ?", err);
      if (!raw) return fail(err, mysql_errno(conn));
      Stmt st(raw, 1);
      st.bindULong(pageId);
      if (!st.execute()) return fail(st.error(), st.errNo());
      std::vector<std::vector<std::optional<std::string>>> rows;
      if (!fetchAllRows(raw, 2, rows, err, errNo)) {
        return fail(err, errNo);
      }
      for (const auto& row : rows)
        if (row[0]) existing[*row[0]] = row[1] ? *row[1] : "";
    }
    std::map<std::string, const Link*> current;  // href_hash -> link
    for (const auto& l : page.links) current[sha256Hex(l.href)] = &l;
    {
      MYSQL_STMT* raw = cachedStmt(cache, conn,
          "DELETE FROM links WHERE page_id = ? AND href_hash = ?", err);
      if (!raw) return fail(err, mysql_errno(conn));
      for (const auto& [hash, anchor] : existing) {
        if (current.count(hash)) continue;
        Stmt st(raw, 2);
        st.bindULong(pageId);
        st.bindStr(hash);
        if (!st.execute()) return fail(st.error(), st.errNo());
      }
    }
    std::vector<const Link*> changed;
    std::vector<std::string> changedHashes;
    for (const auto& [hash, link] : current) {
      auto it = existing.find(hash);
      if (it == existing.end() || it->second != link->anchor) {
        changed.push_back(link);
        changedHashes.push_back(hash);
      }
    }
    // Fixed-size 100-row batches (final batch padded by repeating its
    // last row, which the UNIQUE(page_id, href_hash) upsert makes a
    // no-op) so the statement cache holds one link-insert SQL string
    // instead of one per possible batch size.
    const std::size_t kBatch = 100;
    if (!changed.empty()) {
      std::string sql = "INSERT INTO links (page_id, href, href_hash, anchor_text) VALUES ";
      for (std::size_t i = 0; i < kBatch; ++i) sql += i ? ", (?, ?, ?, ?)" : "(?, ?, ?, ?)";
      sql += useValuesUpsert_
                 ? " ON DUPLICATE KEY UPDATE href=VALUES(href), "
                   "anchor_text=VALUES(anchor_text)"
                 : " AS new ON DUPLICATE KEY UPDATE href=new.href, "
                   "anchor_text=new.anchor_text";
      MYSQL_STMT* raw = cachedStmt(cache, conn, sql, err);
      if (!raw) return fail(err, mysql_errno(conn));
      for (std::size_t base = 0; base < changed.size(); base += kBatch) {
        std::size_t count = std::min(kBatch, changed.size() - base);
        Stmt st(raw, kBatch * 4);  // exact reserve: bind pointers stay valid
        for (std::size_t i = 0; i < kBatch; ++i) {
          std::size_t idx = base + std::min(i, count - 1);  // pad with last row
          st.bindULong(pageId);
          st.bindStr(changed[idx]->href);
          st.bindStr(changedHashes[idx]);
          st.bindStr(changed[idx]->anchor);
        }
        if (!st.execute()) return fail(st.error(), st.errNo());
      }
    }
    if (mysql_query(conn, "COMMIT") != 0)
      return fail(mysql_error(conn), mysql_errno(conn));
    return {true, false};
  };

  for (int attempt = 0; attempt < 4; ++attempt) {
    unsigned errNo = 0;
    SaveOutcome outcome = attemptOnce(error, errNo);
    if (outcome.ok) {
      touchLastUse(this);
      return outcome;
    }
    if (isDeadlock(errNo) && attempt < 3) { backoff(attempt); continue; }
    if (isConnError(errNo) && attempt < 3) {
      closeMysql(conn_, stmtCache_);  // force a clean reconnect next attempt
      continue;
    }
    return outcome;
  }
  return {false, false};
}
std::map<std::string, std::pair<std::string, std::string>> MysqlStore::loadValidators() {
  std::map<std::string, std::pair<std::string, std::string>> out;
  for (int attempt = 0; attempt < 4; ++attempt) {
    std::string error;
    unsigned errNo = 0;
    if (!ensureConnected(error)) return out;
    auto* conn = static_cast<MYSQL*>(conn_);
    // Newest first so the cap keeps the most useful rows. All known URLs
    // are returned (empty validators included) so recrawl-off can skip
    // known pages, and final_url is mapped too for redirect validators.
    MYSQL_STMT* raw = cachedStmt(static_cast<StmtCache*>(stmtCache_), conn,
        "SELECT url, final_url, etag, last_modified FROM pages "
        "ORDER BY last_seen_at DESC, id DESC LIMIT " +
            std::to_string(kValidatorCap),
        error);
    if (!raw) {
      errNo = mysql_errno(conn);
    } else {
      Stmt st(raw, 0);
      if (!st.execute()) {
        errNo = st.errNo();
      } else {
        std::vector<std::vector<std::optional<std::string>>> rows;
        if (fetchAllRows(raw, 4, rows, error, errNo)) {
          for (const auto& row : rows) {
            auto val = std::pair<std::string, std::string>{
                row[2].value_or(""), row[3].value_or("")};
            if (const auto& u = row[0]; u.has_value() && !u->empty())
              out[*u] = val;
            if (const auto& f = row[1]; f.has_value() && !f->empty())
              out.emplace(*f, val);
          }
          touchLastUse(this);
          return out;
        }
      }
    }
    if (isDeadlock(errNo) && attempt < 3) { backoff(attempt); continue; }
    if (isConnError(errNo) && attempt < 3) {
      closeMysql(conn_, stmtCache_);
      continue;
    }
    return out;  // no error channel in the API; empty = recrawl unconditionally
  }
  return out;
}
bool MysqlStore::search(const std::string& query, std::size_t limit,
                        std::vector<SearchHit>& hits, std::string& error) {
  if (query.empty() || limit == 0) return true;
  limit = std::min<std::size_t>(limit, 1000);
  std::string q = truncateUtf8Bytes(query, 8192);
  for (int attempt = 0; attempt < 4; ++attempt) {
    unsigned errNo = 0;
    if (!ensureConnected(error)) return false;
    auto* conn = static_cast<MYSQL*>(conn_);
    MYSQL_STMT* raw = cachedStmt(static_cast<StmtCache*>(stmtCache_), conn,
        "SELECT url, title, MATCH(title, description, extracted_text) "
        "AGAINST (? IN NATURAL LANGUAGE MODE) AS relevance FROM pages "
        "WHERE http_status BETWEEN 200 AND 299 AND extracted_text <> '' "
        "AND MATCH(title, description, extracted_text) "
        "AGAINST (? IN NATURAL LANGUAGE MODE) "
        "ORDER BY relevance DESC, last_seen_at DESC LIMIT ?",
        error);
    if (!raw) {
      errNo = mysql_errno(conn);
    } else {
      Stmt st(raw, 3);
      st.bindStr(q);
      st.bindStr(q);
      st.bindULong(limit);
      if (!st.execute()) {
        error = st.error();
        errNo = st.errNo();
      } else {
        std::vector<std::vector<std::optional<std::string>>> rows;
        if (fetchAllRows(raw, 3, rows, error, errNo)) {
          for (const auto& row : rows) {
            const auto& url = row[0];
            if (!url.has_value()) continue;
            hits.push_back({sanitiseForTerminal(*url),
                            sanitiseForTerminal(row[1].value_or(""))});
          }
          touchLastUse(this);
          return true;
        }
      }
    }
    if (isDeadlock(errNo) && attempt < 3) { backoff(attempt); continue; }
    if (isConnError(errNo) && attempt < 3) {
      closeMysql(conn_, stmtCache_);
      continue;
    }
    return false;
  }
  return false;
}
#else
MysqlStore::~MysqlStore() = default;
bool MysqlStore::ensureConnected(std::string& error) {
  error = "MySQL support not compiled in";
  return false;
}
bool MysqlStore::open(std::string& error) {
  error = "built without MariaDB Connector/C: install libmariadb-dev and rebuild, "
          "or use store=file";
  return false;
}
SaveOutcome MysqlStore::savePage(const PageRecord&, std::string& error) {
  error = "MySQL support not compiled in";
  return {false, false};
}
bool MysqlStore::saveFetch(const std::string&, long, const std::string&) { return false; }
std::map<std::string, std::pair<std::string, std::string>> MysqlStore::loadValidators() {
  return {};
}
bool MysqlStore::search(const std::string&, std::size_t, std::vector<SearchHit>&,
                        std::string& error) {
  error = "MySQL support not compiled in";
  return false;
}
#endif
}  // namespace searchbot
