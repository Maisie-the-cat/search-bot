// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#ifdef SEARCHBOT_HAVE_MARIADB
#include <mysql.h>
#endif

namespace searchbot {
// ---- FileStore (JSON lines) ----
bool FileStore::open(std::string& error) {
  std::ofstream f(path_, std::ios::app);
  if (!f) { error = "cannot open output file: " + path_; return false; }
  return true;
}
bool FileStore::savePage(const PageRecord& p, std::string& error) {
  std::ofstream f(path_, std::ios::app);
  if (!f) { error = "cannot open output file: " + path_; return false; }
  f << "{\"url\":\"" << jsonEscape(p.url) << "\",\"final_url\":\"" << jsonEscape(p.finalUrl)
    << "\",\"status\":" << p.status << ",\"title\":\"" << jsonEscape(p.title)
    << "\",\"description\":\"" << jsonEscape(p.description) << "\",\"content_hash\":\""
    << p.contentHash << "\",\"text\":\"" << jsonEscape(p.text) << "\",\"links\":[";
  for (std::size_t i = 0; i < p.links.size(); ++i) {
    if (i) f << ",";
    f << "{\"href\":\"" << jsonEscape(p.links[i].href) << "\",\"anchor\":\""
      << jsonEscape(p.links[i].anchor) << "\"}";
  }
  f << "]}\n";
  return bool(f);
}
bool FileStore::saveFetch(const std::string&, long, const std::string&) { return true; }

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
  if (conn_) mysql_close(static_cast<MYSQL*>(conn_));
#endif
}
#ifdef SEARCHBOT_HAVE_MARIADB
namespace {
// RAII prepared statement with string/long binds; all values are bound,
// never interpolated, so scraped content cannot inject SQL.
struct Stmt {
  MYSQL_STMT* stmt = nullptr;
  std::vector<MYSQL_BIND> binds;
  std::vector<unsigned long> lengths;
  explicit Stmt(MYSQL* conn) : stmt(mysql_stmt_init(conn)) {
    binds.reserve(16);
    lengths.reserve(16);  // bind length pointers must stay valid
  }
  ~Stmt() { if (stmt) mysql_stmt_close(stmt); }
  bool prepare(const char* sql) { return stmt && mysql_stmt_prepare(stmt, sql, std::strlen(sql)) == 0; }
  void bindStr(const std::string& s) {
    lengths.push_back(s.size());
    MYSQL_BIND b{};
    b.buffer_type = MYSQL_TYPE_STRING;
    b.buffer = const_cast<char*>(s.data());
    b.buffer_length = s.size();
    b.length = &lengths.back();
    binds.push_back(b);
  }
  void bindLong(long v) {
    lengths.push_back(0);
    MYSQL_BIND b{};
    b.buffer_type = MYSQL_TYPE_LONG;
    b.buffer = new long(v);  // freed by caller via clearLongs
    binds.push_back(b);
  }
  bool execute() {
    if (!binds.empty() && mysql_stmt_bind_param(stmt, binds.data()) != 0) return false;
    return mysql_stmt_execute(stmt) == 0;
  }
  unsigned long long insertId() { return mysql_stmt_insert_id(stmt); }
  std::string error() { return stmt ? mysql_stmt_error(stmt) : "stmt init failed"; }
};
}  // namespace
bool MysqlStore::open(std::string& error) {
  MYSQL* conn = mysql_init(nullptr);
  if (!conn) { error = "mysql_init failed"; return false; }
  if (!mysql_real_connect(conn, host.c_str(), user.c_str(), password.c_str(),
                          database.c_str(), port, nullptr, 0)) {
    error = mysql_error(conn);
    mysql_close(conn);
    return false;
  }
  mysql_set_character_set(conn, "utf8mb4");
  conn_ = conn;
  return true;
}
bool MysqlStore::saveFetch(const std::string& url, long status, const std::string& errorText) {
  auto* conn = static_cast<MYSQL*>(conn_);
  if (!conn) return false;
  Stmt st(conn);
  if (!st.prepare("INSERT INTO fetches (url, http_status, error) VALUES (?, ?, ?)")) return false;
  st.bindStr(url); st.bindLong(status); st.bindStr(errorText);
  bool ok = st.execute();
  for (auto& b : st.binds) if (b.buffer_type == MYSQL_TYPE_LONG) delete static_cast<long*>(b.buffer);
  return ok;
}
bool MysqlStore::savePage(const PageRecord& p, std::string& error) {
  auto* conn = static_cast<MYSQL*>(conn_);
  if (!conn) { error = "database not open"; return false; }
  if (mysql_query(conn, "START TRANSACTION") != 0) { error = mysql_error(conn); return false; }
  auto fail = [&](const std::string& e) {
    error = e;
    mysql_query(conn, "ROLLBACK");
    return false;
  };
  unsigned long long pageId = 0;
  {
    Stmt st(conn);
    if (!st.prepare(
            "INSERT INTO pages (url, final_url, http_status, title, description, "
            "extracted_text, content_hash) VALUES (?, ?, ?, ?, ?, ?, ?) "
            "ON DUPLICATE KEY UPDATE final_url=VALUES(final_url), "
            "http_status=VALUES(http_status), title=VALUES(title), "
            "description=VALUES(description), extracted_text=VALUES(extracted_text), "
            "content_hash=VALUES(content_hash), id=LAST_INSERT_ID(id)"))
      return fail(st.error());
    st.bindStr(p.url); st.bindStr(p.finalUrl); st.bindLong(p.status);
    st.bindStr(p.title); st.bindStr(p.description); st.bindStr(p.text);
    st.bindStr(p.contentHash);
    bool ok = st.execute();
    pageId = st.insertId();
    for (auto& b : st.binds) if (b.buffer_type == MYSQL_TYPE_LONG) delete static_cast<long*>(b.buffer);
    if (!ok) return fail(st.error());
  }
  {
    Stmt del(conn);
    if (!del.prepare("DELETE FROM links WHERE page_id = ?")) return fail(del.error());
    del.bindLong(long(pageId));
    bool ok = del.execute();
    for (auto& b : del.binds) if (b.buffer_type == MYSQL_TYPE_LONG) delete static_cast<long*>(b.buffer);
    if (!ok) return fail(del.error());
  }
  for (const auto& link : p.links) {
    Stmt st(conn);
    if (!st.prepare("INSERT INTO links (page_id, href, anchor_text) VALUES (?, ?, ?)"))
      return fail(st.error());
    st.bindLong(long(pageId)); st.bindStr(link.href); st.bindStr(link.anchor);
    bool ok = st.execute();
    for (auto& b : st.binds) if (b.buffer_type == MYSQL_TYPE_LONG) delete static_cast<long*>(b.buffer);
    if (!ok) return fail(st.error());
  }
  if (mysql_query(conn, "COMMIT") != 0) return fail(mysql_error(conn));
  return true;
}
#else
bool MysqlStore::open(std::string& error) {
  error = "built without MariaDB Connector/C: install libmariadb-dev and rebuild, "
          "or use store=file";
  return false;
}
bool MysqlStore::savePage(const PageRecord&, std::string& error) {
  error = "MySQL support not compiled in";
  return false;
}
bool MysqlStore::saveFetch(const std::string&, long, const std::string&) { return false; }
#endif
}  // namespace searchbot
