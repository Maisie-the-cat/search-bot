// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <functional>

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
// RFC 9309 pattern: '*' matches any sequence, trailing '$' anchors the end.
bool robotsPatternMatch(const std::string& pattern, const std::string& path) {
  bool anchor = !pattern.empty() && pattern.back() == '$';
  std::string pat = anchor ? pattern.substr(0, pattern.size() - 1) : pattern;
  // Unanchored patterns match a prefix of the path; '*' matches any sequence.
  std::vector<std::vector<char>> memo(pat.size() + 1,
                                      std::vector<char>(path.size() + 1, -1));
  std::function<char(std::size_t, std::size_t)> go = [&](std::size_t p, std::size_t s) -> char {
    char& m = memo[p][s];
    if (m != -1) return m;
    if (p == pat.size()) return m = (!anchor || s == path.size());
    if (pat[p] == '*') {
      for (std::size_t k = s; k <= path.size(); ++k)
        if (go(p + 1, k)) return m = 1;
      return m = 0;
    }
    if (s < path.size() && pat[p] == path[s]) return m = go(p + 1, s + 1);
    return m = 0;
  };
  return go(0, 0);
}
Robots Robots::parse(const std::string& text) {
  Robots r;
  r.fetched = true;
  Group* cur = nullptr;
  bool curHasRules = false;
  std::size_t i = 0;
  while (i <= text.size()) {
    auto j = text.find('\n', i);
    if (j == std::string::npos) j = text.size();
    std::string line = text.substr(i, j - i);
    i = j + 1;
    auto hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);
    line = trim(line);
    if (line.empty()) continue;
    auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string field = lower(trim(line.substr(0, colon)));
    std::string value = trim(line.substr(colon + 1));
    if (field == "user-agent") {
      if (!cur || curHasRules) {
        r.groups.push_back(Group{});
        cur = &r.groups.back();
        curHasRules = false;
      }
      cur->agents.push_back(lower(value));
    } else if (field == "sitemap") {
      r.sitemaps.push_back(value);
    } else if (cur && (field == "allow" || field == "disallow")) {
      curHasRules = true;
      if (!value.empty()) cur->rules.push_back({field == "allow", value});
    } else if (cur && field == "crawl-delay") {
      curHasRules = true;
      try { cur->crawlDelaySeconds = std::stod(value); } catch (...) {}
    }
    if (j == text.size()) break;
  }
  return r;
}
static const Robots::Group* bestGroup(const Robots& r, const std::string& token) {
  std::string t;
  for (char c : token) t += std::tolower((unsigned char)c);
  const Robots::Group* star = nullptr;
  for (const auto& g : r.groups)
    for (const auto& a : g.agents) {
      if (a == t) return &g;
      if (a == "*") star = &g;
    }
  return star;
}
bool Robots::allowed(const std::string& token, const std::string& pathAndQuery) const {
  if (allowAll) return true;
  if (!fetched) return false;  // fail closed when robots.txt could not be read
  const Group* g = bestGroup(*this, token);
  if (!g) return true;
  // Longest matching pattern wins; Allow wins ties (RFC 9309).
  std::size_t bestLen = 0;
  bool result = true, matched = false;
  for (const auto& rule : g->rules) {
    if (!robotsPatternMatch(rule.pattern, pathAndQuery)) continue;
    if (!matched || rule.pattern.size() > bestLen ||
        (rule.pattern.size() == bestLen && rule.allow)) {
      matched = true;
      bestLen = rule.pattern.size();
      result = rule.allow;
    }
  }
  return result;
}
std::optional<double> Robots::crawlDelay(const std::string& token) const {
  const Group* g = bestGroup(*this, token);
  return g ? g->crawlDelaySeconds : std::nullopt;
}
}  // namespace searchbot
