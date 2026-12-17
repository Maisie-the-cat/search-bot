// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>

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
// RFC 9309 pattern: '*' matches any sequence, trailing '$' anchors the end;
// unanchored patterns match a prefix. Iterative greedy matcher with star
// backtracking: no recursion, no memo table, bounded memory regardless of
// pattern/path length.
bool robotsPatternMatch(const std::string& patternIn, const std::string& pathIn) {
  std::string pattern = normalisePercent(patternIn);
  std::string path = normalisePercent(pathIn);
  bool anchor = !pattern.empty() && pattern.back() == '$';
  std::string pat = anchor ? pattern.substr(0, pattern.size() - 1) : pattern;
  std::size_t p = 0, s = 0;
  std::size_t starP = std::string::npos, starS = 0;
  while (s < path.size()) {
    if (p == pat.size()) return !anchor;  // unanchored prefix matched
    if (p < pat.size() && pat[p] == '*') {
      starP = p++;
      starS = s;
    } else if (p < pat.size() && pat[p] == path[s]) {
      ++p;
      ++s;
    } else if (starP != std::string::npos) {
      p = starP + 1;
      s = ++starS;
    } else {
      return false;
    }
  }
  while (p < pat.size() && pat[p] == '*') ++p;
  if (p != pat.size()) return false;
  return anchor ? s == path.size() : true;
}
Robots Robots::parse(const std::string& textIn) {
  Robots r;
  r.fetched = true;
  // RFC 9309: crawlers must parse at least the first 500 KiB; parse that
  // prefix rather than discarding an oversized file wholesale.
  std::string text = textIn.substr(0, 500u << 10);
  Group* cur = nullptr;
  bool curHasRules = false;
  std::size_t i = 0;
  while (i <= text.size()) {
    auto j = text.find('\n', i);
    if (j == std::string::npos) j = text.size();
    std::string line = text.substr(i, j - i);
    i = j + 1;
    auto hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    line = trim(line);
    if (!line.empty()) {
      auto colon = line.find(':');
      if (colon != std::string::npos) {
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
          if (r.sitemaps.size() < 50 &&
              std::find(r.sitemaps.begin(), r.sitemaps.end(), value) == r.sitemaps.end())
            r.sitemaps.push_back(value);
        } else if (cur && (field == "allow" || field == "disallow")) {
          curHasRules = true;
          if (!value.empty() && value.size() <= 2048 && cur->rules.size() < 10000)
            cur->rules.push_back({field == "allow", normalisePercent(value)});
        } else if (cur && field == "crawl-delay") {
          curHasRules = true;
          long v = 0;
          // Accept integer or decimal seconds, range-checked.
          try {
            std::size_t used = 0;
            double d = std::stod(value, &used);
            if (used == value.size() && d >= 0 && d <= 3600) cur->crawlDelaySeconds = d;
          } catch (...) { cur->crawlDelaySeconds.reset(); }
          (void)v;
        }
      }
    }
    if (j == text.size()) break;
  }
  return r;
}
// All groups naming our token apply together (repeated groups merge); the
// '*' groups apply only when no specific group exists.
static std::vector<const Robots::Group*> applicableGroups(const Robots& r,
                                                          const std::string& token) {
  std::string t = lower(token);
  std::vector<const Robots::Group*> specific, star;
  for (const auto& g : r.groups) {
    bool isSpecific = false, isStar = false;
    for (const auto& a : g.agents) {
      if (a == t) isSpecific = true;
      if (a == "*") isStar = true;
    }
    if (isSpecific) specific.push_back(&g);
    else if (isStar) star.push_back(&g);
  }
  return specific.empty() ? star : specific;
}
bool Robots::allowed(const std::string& token, const std::string& pathAndQuery) const {
  if (disallowAll) return false;
  if (allowAll) return true;
  if (!fetched) return false;  // fail closed when robots.txt could not be read
  // Longest matching pattern wins; Allow wins ties (RFC 9309).
  std::size_t bestLen = 0;
  bool result = true, matched = false;
  for (const Group* g : applicableGroups(*this, token))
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
  std::optional<double> best;
  for (const Group* g : applicableGroups(*this, token))
    if (g->crawlDelaySeconds)
      best = best ? std::max(*best, *g->crawlDelaySeconds) : g->crawlDelaySeconds;
  return best;
}
}  // namespace searchbot
