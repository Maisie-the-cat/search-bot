// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>

namespace searchbot {
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
std::string normalisePath(const std::string& path) {
  if (path.empty()) return "/";
  std::vector<std::string> parts;
  std::size_t i = 0;
  bool trailingSlash = path.back() == '/';
  while (i < path.size()) {
    auto j = path.find('/', i);
    if (j == std::string::npos) j = path.size();
    std::string seg = path.substr(i, j - i);
    if (seg == "..") { if (!parts.empty()) parts.pop_back(); }
    else if (!seg.empty() && seg != ".") parts.push_back(seg);
    i = j + 1;
  }
  std::string out = "/";
  for (std::size_t k = 0; k < parts.size(); ++k) {
    if (k) out += "/";
    out += parts[k];
  }
  if (trailingSlash && out.size() > 1) out += "/";
  return out;
}
std::string Url::origin() const {
  std::string o = scheme + "://" + host;
  if (port) o += ":" + std::to_string(port);
  return o;
}
std::string Url::pathAndQuery() const {
  return query.empty() ? path : path + "?" + query;
}
std::string Url::str() const { return origin() + pathAndQuery(); }

std::optional<Url> parseUrl(const std::string& input) {
  auto p = input.find("://");
  if (p == std::string::npos) return std::nullopt;
  Url u;
  u.scheme = lower(input.substr(0, p));
  if (u.scheme != "http" && u.scheme != "https") return std::nullopt;
  std::string rest = input.substr(p + 3);
  auto hash = rest.find('#');
  if (hash != std::string::npos) rest = rest.substr(0, hash);
  auto slash = rest.find('/');
  std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
  std::string tail = slash == std::string::npos ? "/" : rest.substr(slash);
  if (authority.empty() || authority.find('@') != std::string::npos)
    return std::nullopt;  // no embedded credentials
  auto colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(']') == std::string::npos) {
    try {
      int port = std::stoi(authority.substr(colon + 1));
      if (port < 1 || port > 65535) return std::nullopt;
      u.port = port;
    } catch (...) { return std::nullopt; }
    authority = authority.substr(0, colon);
  }
  u.host = lower(authority);
  if (u.host.empty()) return std::nullopt;
  if ((u.scheme == "http" && u.port == 80) || (u.scheme == "https" && u.port == 443))
    u.port = 0;
  auto q = tail.find('?');
  u.path = normalisePath(q == std::string::npos ? tail : tail.substr(0, q));
  if (q != std::string::npos) u.query = tail.substr(q + 1);
  return u;
}
std::optional<Url> resolveUrl(const Url& base, const std::string& ref) {
  if (ref.empty() || ref[0] == '#') return std::nullopt;
  if (ref.find("://") != std::string::npos) return parseUrl(ref);
  if (ref.rfind("//", 0) == 0) return parseUrl(base.scheme + ":" + ref);
  std::string lowerRef = lower(ref.substr(0, 11));
  for (auto bad : {"mailto:", "tel:", "javascript:", "data:"})
    if (lowerRef.rfind(bad, 0) == 0) return std::nullopt;
  Url u = base;
  auto hash = ref.find('#');
  std::string r = hash == std::string::npos ? ref : ref.substr(0, hash);
  auto q = r.find('?');
  std::string path = q == std::string::npos ? r : r.substr(0, q);
  u.query = q == std::string::npos ? "" : r.substr(q + 1);
  if (path.empty()) { /* same path, new query */ }
  else if (path[0] == '/') u.path = normalisePath(path);
  else {
    std::string dir = base.path.substr(0, base.path.rfind('/') + 1);
    u.path = normalisePath(dir + path);
  }
  return u;
}
bool hostApproved(const std::string& host, const std::set<std::string>& approved,
                  bool allowSubdomains) {
  if (approved.count(host)) return true;
  if (!allowSubdomains) return false;
  for (const auto& d : approved)
    if (host.size() > d.size() && host.compare(host.size() - d.size(), d.size(), d) == 0 &&
        host[host.size() - d.size() - 1] == '.')
      return true;
  return false;
}
}  // namespace searchbot
