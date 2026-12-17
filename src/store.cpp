// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#ifdef SEARCHBOT_HAVE_MARIADB
#include <mysql.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace searchbot {
static std::string lowerStr(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static std::string nowIso() {
  std::time_t t = std::time(nullptr);
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
  return buf;
}
static std::string linksHash(const std::vector<Link>& links) {
  std::string acc;
  for (const auto& l : links) { acc += l.href; acc += '\n'; acc += l.anchor; acc += '\n'; }
  return sha256Hex(acc);
}
static std::string ogJson(const std::map<std::string, std::string>& og) {
  std::string out = "{";
  bool first = true;
  for (const auto& [k, v] : og) {
    if (!first) out += ",";
    first = false;
    out += "\"" + jsonEscape(k) + "\":\"" + jsonEscape(v) + "\"";
  }
  return out + "}";
}
static std::string jsonLdJson(const std::vector<std::string>& blocks) {
  // Blocks are stored verbatim only if they look like JSON objects/arrays;
  // anything else is stored as a JSON string so the column stays valid.
  std::string out = "[";
  bool first = true;
  for (const auto& b : blocks) {
    if (!first) out += ",";
    first = false;
    const std::string& t = b;
    auto a = t.find_first_not_of(" \t\r\n");
    if (a != std::string::npos && (t[a] == '{' || t[a] == '[')) out += t;
    else out += "\"" + jsonEscape(b) + "\"";
  }
  return out + "]";
}

// ---- FileStore (JSON lines) ----
// Extract a JSON string field from one of our own records (for validators,
// dedup and search). Handles the escapes jsonEscape produces.
static std::string jsonField(const std::string& line, const std::string& key) {
  std::string needle = "\"" + key + "\":\"";
  auto p = line.find(needle);
  if (p == std::string::npos) return "";
  std::size_t i = p + needle.size();
  std::string out;
  while (i < line.size() && line[i] != '"') {
    if (line[i] == '\\' && i + 1 < line.size()) {
      char e = line[++i];
      if (e == 'n') out += '\n';
      else if (e == 'r') out += '\r';
      else if (e == 't') out += '\t';
      else if (e == 'u' && i + 4 < line.size()) {
        unsigned cp = 0;
        for (int k = 1; k <= 4; ++k) {
          char c = line[i + k];
          cp = cp * 16 + (std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                          : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : c - 'A' + 10);
        }
        i += 4;
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) {
          out += char(0xC0 | (cp >> 6));
          out += char(0x80 | (cp & 0x3F));
        } else {
          out += char(0xE0 | (cp >> 12));
          out += char(0x80 | ((cp >> 6) & 0x3F));
          out += char(0x80 | (cp & 0x3F));
        }
      } else out += e;
      ++i;
    } else {
      out += line[i++];
    }
  }
  return out;
}
FileStore::~FileStore() {
  delete static_cast<std::ofstream*>(stream_);
#if defined(__unix__) || defined(__APPLE__)
  if (fd_ >= 0) ::close(fd_);
#endif
}
bool FileStore::open(std::string& error) {
  // Load existing records for dedup + persistent validators.
  {
    std::ifstream in(path_);
    std::string line;
    while (std::getline(in, line)) {
      if (line.find("\"type\":\"page\"") == std::string::npos &&
          line.find("\"content_hash\"") == std::string::npos)
        continue;
      std::string url = jsonField(line, "url");
      if (url.empty()) continue;
      knownHashes_[url] = jsonField(line, "content_hash");
      validators_[url] = {jsonField(line, "etag"), jsonField(line, "last_modified")};
    }
  }
#if defined(__unix__) || defined(__APPLE__)
  fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd_ < 0) { error = "cannot open output file: " + path_; return false; }
  if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
    error = "output file is locked by another search-bot process: " + path_;
    ::close(fd_);
    fd_ = -1;
    return false;
  }
#endif
  auto* stream = new std::ofstream(path_, std::ios::app);
  if (!*stream) {
    error = "cannot open output file: " + path_;
    delete stream;
    return false;
  }
  stream_ = stream;
  return true;
}
bool FileStore::appendLine(const std::string& line, std::string& error) {
  auto* stream = static_cast<std::ofstream*>(stream_);
  if (!stream) { error = "file store not open"; return false; }
  *stream << line << "\n";
  stream->flush();
  if (!*stream) { error = "write failed: " + path_; return false; }
#if defined(__unix__) || defined(__APPLE__)
  if (fd_ >= 0) ::fsync(fd_);
#endif
  return true;
}
SaveOutcome FileStore::savePage(const PageRecord& p, std::string& error) {
  auto it = knownHashes_.find(p.url);
  if (it != knownHashes_.end() && it->second == p.contentHash) {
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
    << "\",\"open_graph\":" << ogJson(p.openGraph)
    << ",\"json_ld\":" << jsonLdJson(p.jsonLd)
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
  std::string needle = lowerStr(query);
  std::string line;
  std::set<std::string> seenUrls;
  while (std::getline(in, line) && hits.size() < limit) {
    if (line.find("\"type\":\"fetch\"") != std::string::npos) continue;
    std::string url = jsonField(line, "url");
    if (url.empty() || !seenUrls.insert(url).second) continue;
    std::string title = jsonField(line, "title");
    std::string text = jsonField(line, "text");
    if (lowerStr(title + " " + text + " " + url).find(needle) != std::string::npos)
      hits.push_back({url, title});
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
MysqlStore::~MysqlStore() {
#ifdef SEARCHBOT_HAVE_MARIADB
  if (stmtCache_) {
    auto* cache = static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_);
    for (auto& [sql, stmt] : *cache) mysql_stmt_close(stmt);
    delete cache;
  }
  if (conn_) mysql_close(static_cast<MYSQL*>(conn_));
#endif
}
#ifdef SEARCHBOT_HAVE_MARIADB
namespace {
// Prepared-statement helper with owned bind storage. Statements are cached
// per SQL string on the store and reset between uses; values are always
// bound, never interpolated, so scraped content cannot inject SQL.
struct Stmt {
  MYSQL_STMT* stmt = nullptr;
  std::vector<MYSQL_BIND> binds;
  std::vector<unsigned long> lengths;
  std::vector<long long> longs;
  std::vector<unsigned long long> ulongs;
  explicit Stmt(MYSQL_STMT* s) : stmt(s) {
    binds.reserve(32);
    lengths.reserve(32);
    longs.reserve(32);
    ulongs.reserve(32);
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
  std::string error() { return stmt ? mysql_stmt_error(stmt) : "stmt init failed"; }
};
MYSQL_STMT* cachedStmt(std::map<std::string, MYSQL_STMT*>* cache, MYSQL* conn,
                       const std::string& sql, std::string& error);
}  // namespace
bool MysqlStore::ensureConnected(std::string& error) {
  auto* conn = static_cast<MYSQL*>(conn_);
  if (conn && mysql_ping(conn) == 0) return true;
  // One reconnect attempt, then give up loudly.
  if (stmtCache_) {
    auto* cache = static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_);
    for (auto& [sql, stmt] : *cache) mysql_stmt_close(stmt);
    cache->clear();
  }
  if (conn) { mysql_close(conn); conn_ = nullptr; }
  return open(error);
}
bool MysqlStore::open(std::string& error) {
  MYSQL* conn = mysql_init(nullptr);
  if (!conn) { error = "mysql_init failed"; return false; }
  unsigned connectTimeout = 10, readTimeout = 30, writeTimeout = 30;
  mysql_options(conn, MYSQL_OPT_CONNECT_TIMEOUT, &connectTimeout);
  mysql_options(conn, MYSQL_OPT_READ_TIMEOUT, &readTimeout);
  mysql_options(conn, MYSQL_OPT_WRITE_TIMEOUT, &writeTimeout);
  bool local = host == "127.0.0.1" || host == "localhost" || host == "::1";
  if (tlsMode == "require" || (tlsMode == "preferred" && !local)) {
#ifdef MYSQL_OPT_SSL_ENFORCE
    my_bool enforce = 1;
    mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &enforce);
#endif
#ifdef MYSQL_OPT_SSL_VERIFY_SERVER_CERT
    my_bool verify = tlsMode == "require" ? 1 : 0;
    mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
#endif
  }
  if (!mysql_real_connect(conn, host.c_str(), user.c_str(), password.c_str(),
                          database.c_str(), port, nullptr, 0)) {
    error = mysql_error(conn);
    mysql_close(conn);
    return false;
  }
  if (mysql_set_character_set(conn, "utf8mb4") != 0) {
    error = std::string("cannot set utf8mb4: ") + mysql_error(conn);
    mysql_close(conn);
    return false;
  }
  conn_ = conn;
  {
    std::string info = mysql_get_server_info(conn);
    unsigned long version = mysql_get_server_version(conn);
    bool maria = info.find("MariaDB") != std::string::npos;
    useValuesUpsert_ = maria || version < 80019;
  }
  if (!stmtCache_) stmtCache_ = new std::map<std::string, MYSQL_STMT*>();
  if (fetchRetentionDays > 0) {
    std::string sql = "DELETE FROM fetches WHERE fetched_at < NOW() - INTERVAL " +
                      std::to_string(fetchRetentionDays) + " DAY";
    mysql_query(conn, sql.c_str());  // retention is best-effort housekeeping
  }
  return true;
}
namespace {
MYSQL_STMT* cachedStmt(std::map<std::string, MYSQL_STMT*>* cachePtr, MYSQL* conn,
                       const std::string& sql, std::string& error) {
  // Cache lives on the store; the crawler serialises store calls, which the
  // README documents. Cleared on reconnect so no statement outlives its
  // connection.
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
}  // namespace
bool MysqlStore::saveFetch(const std::string& url, long status, const std::string& errorText) {
  std::string error;
  if (!ensureConnected(error)) return false;
  auto* conn = static_cast<MYSQL*>(conn_);
  MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
      "INSERT INTO fetches (url, url_hash, http_status, error) VALUES (?, ?, ?, ?)", error);
  if (!raw) return false;
  Stmt st(raw);
  std::string hash = sha256Hex(url);
  st.bindStr(url); st.bindStr(hash); st.bindLong(status); st.bindStr(errorText);
  return st.execute();
}
SaveOutcome MysqlStore::savePage(const PageRecord& p, std::string& error) {
  if (p.url.size() > 2048 || p.finalUrl.size() > 2048) {
    error = "URL longer than 2048 characters cannot be stored";
    return {false, false};
  }
  if (!ensureConnected(error)) return {false, false};
  auto* conn = static_cast<MYSQL*>(conn_);
  std::string urlHash = sha256Hex(p.url);
  std::string lHash = linksHash(p.links);
  // Unchanged page? Skip the write entirely (validators still refreshed).
  {
    MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
        "SELECT content_hash, links_hash FROM pages WHERE url_hash = ?", error);
    if (!raw) return {false, false};
    Stmt st(raw);
    st.bindStr(urlHash);
    if (!st.execute()) { error = st.error(); return {false, false}; }
    char hashBuf[65] = {0}, linksBuf[65] = {0};
    unsigned long hashLen = 0, linksLen = 0;
    MYSQL_BIND out[2]{};
    out[0].buffer_type = MYSQL_TYPE_STRING;
    out[0].buffer = hashBuf;
    out[0].buffer_length = sizeof hashBuf - 1;
    out[0].length = &hashLen;
    out[1].buffer_type = MYSQL_TYPE_STRING;
    out[1].buffer = linksBuf;
    out[1].buffer_length = sizeof linksBuf - 1;
    out[1].length = &linksLen;
    mysql_stmt_bind_result(raw, out);
    int fetchRc = mysql_stmt_fetch(raw);
    if (fetchRc == 0 && p.contentHash == hashBuf && lHash == linksBuf) {
      mysql_stmt_free_result(raw);
      MYSQL_STMT* upd = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
          "UPDATE pages SET last_seen_at = CURRENT_TIMESTAMP, etag = ?, "
          "last_modified = ? WHERE url_hash = ?", error);
      if (upd) {
        Stmt u(upd);
        u.bindStr(p.etag); u.bindStr(p.lastModified); u.bindStr(urlHash);
        u.execute();
      }
      return {true, true};
    }
    mysql_stmt_free_result(raw);
  }
  if (mysql_query(conn, "START TRANSACTION") != 0) {
    error = mysql_error(conn);
    return {false, false};
  }
  auto fail = [&](const std::string& e) {
    error = e;
    mysql_query(conn, "ROLLBACK");
    return SaveOutcome{false, false};
  };
  unsigned long long pageId = 0;
  std::string og = ogJson(p.openGraph);
  std::string jsonLd = jsonLdJson(p.jsonLd);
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
    MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn, upsertSql, error);
    if (!raw) return fail(error);
    Stmt st(raw);
    st.bindStr(p.url); st.bindStr(urlHash); st.bindStr(p.finalUrl);
    st.bindStr(p.canonical); st.bindLong(p.status); st.bindStr(p.title);
    st.bindStr(p.description); st.bindStr(p.text); st.bindStr(p.contentHash);
    st.bindStr(lHash); st.bindStr(p.language); st.bindULong(p.simhash);
    st.bindStr(og); st.bindStr(jsonLd); st.bindStr(p.etag); st.bindStr(p.lastModified);
    if (!st.execute()) return fail(st.error());
    pageId = st.insertId();
  }
  {
    MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
        "DELETE FROM links WHERE page_id = ?", error);
    if (!raw) return fail(error);
    Stmt st(raw);
    st.bindULong(pageId);
    if (!st.execute()) return fail(st.error());
  }
  // Batched multi-row link inserts, values bound.
  const std::size_t kBatch = 100;
  for (std::size_t base = 0; base < p.links.size(); base += kBatch) {
    std::size_t count = std::min(kBatch, p.links.size() - base);
    std::string sql = "INSERT INTO links (page_id, href, href_hash, anchor_text) VALUES ";
    for (std::size_t i = 0; i < count; ++i) sql += i ? ", (?, ?, ?, ?)" : "(?, ?, ?, ?)";
    MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn, sql, error);
    if (!raw) return fail(error);
    Stmt st(raw);
    std::vector<std::string> hashes;
    hashes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) hashes.push_back(sha256Hex(p.links[base + i].href));
    for (std::size_t i = 0; i < count; ++i) {
      st.bindULong(pageId);
      st.bindStr(p.links[base + i].href);
      st.bindStr(hashes[i]);
      st.bindStr(p.links[base + i].anchor);
    }
    if (!st.execute()) return fail(st.error());
  }
  if (mysql_query(conn, "COMMIT") != 0) return fail(mysql_error(conn));
  return {true, false};
}
std::map<std::string, std::pair<std::string, std::string>> MysqlStore::loadValidators() {
  std::map<std::string, std::pair<std::string, std::string>> out;
  std::string error;
  if (!ensureConnected(error)) return out;
  auto* conn = static_cast<MYSQL*>(conn_);
  MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
      "SELECT url, etag, last_modified FROM pages LIMIT 100000", error);
  if (!raw) return out;
  Stmt st(raw);
  if (!st.execute()) return out;
  char urlBuf[2049] = {0}, etagBuf[512] = {0}, modBuf[128] = {0};
  unsigned long urlLen = 0, etagLen = 0, modLen = 0;
  MYSQL_BIND binds[3]{};
  binds[0].buffer_type = MYSQL_TYPE_STRING;
  binds[0].buffer = urlBuf;
  binds[0].buffer_length = sizeof urlBuf - 1;
  binds[0].length = &urlLen;
  binds[1].buffer_type = MYSQL_TYPE_STRING;
  binds[1].buffer = etagBuf;
  binds[1].buffer_length = sizeof etagBuf - 1;
  binds[1].length = &etagLen;
  binds[2].buffer_type = MYSQL_TYPE_STRING;
  binds[2].buffer = modBuf;
  binds[2].buffer_length = sizeof modBuf - 1;
  binds[2].length = &modLen;
  mysql_stmt_bind_result(raw, binds);
  while (mysql_stmt_fetch(raw) == 0)
    out[std::string(urlBuf, urlLen)] = {std::string(etagBuf, etagLen),
                                        std::string(modBuf, modLen)};
  mysql_stmt_free_result(raw);
  return out;
}
bool MysqlStore::search(const std::string& query, std::size_t limit,
                        std::vector<SearchHit>& hits, std::string& error) {
  if (!ensureConnected(error)) return false;
  auto* conn = static_cast<MYSQL*>(conn_);
  MYSQL_STMT* raw = cachedStmt(static_cast<std::map<std::string, MYSQL_STMT*>*>(stmtCache_), conn,
      "SELECT url, title FROM pages WHERE MATCH(title, extracted_text) "
      "AGAINST (? IN NATURAL LANGUAGE MODE) LIMIT ?", error);
  if (!raw) return false;
  Stmt st(raw);
  st.bindStr(query);
  st.bindULong(limit);
  if (!st.execute()) { error = st.error(); return false; }
  char urlBuf[2049] = {0}, titleBuf[1024] = {0};
  unsigned long urlLen = 0, titleLen = 0;
  MYSQL_BIND binds[2]{};
  binds[0].buffer_type = MYSQL_TYPE_STRING;
  binds[0].buffer = urlBuf;
  binds[0].buffer_length = sizeof urlBuf - 1;
  binds[0].length = &urlLen;
  binds[1].buffer_type = MYSQL_TYPE_STRING;
  binds[1].buffer = titleBuf;
  binds[1].buffer_length = sizeof titleBuf - 1;
  binds[1].length = &titleLen;
  mysql_stmt_bind_result(raw, binds);
  while (mysql_stmt_fetch(raw) == 0)
    hits.push_back({std::string(urlBuf, urlLen), std::string(titleBuf, titleLen)});
  mysql_stmt_free_result(raw);
  return true;
}
#else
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
