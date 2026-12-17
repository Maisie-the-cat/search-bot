// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <cctype>
#include <cstdio>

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
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static bool isUnreserved(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}
static void appendPercentEncoded(std::string& out, unsigned char c) {
  char buf[4];
  std::snprintf(buf, sizeof buf, "%%%02X", c);
  out += buf;
}
// Canonical form shared by patterns and paths so that equivalent spellings
// compare equal byte-for-byte:
//  - percent-encoded unreserved characters decode to the literal character,
//    other percent-encodings are upper-cased (%c3%a9 == %C3%A9);
//  - literal non-ASCII bytes (UTF-8) percent-encode, so a robots rule
//    written with a literal "café" matches the URL path "/caf%C3%A9" and
//    vice versa;
//  - a literal '%' that is not a valid escape encodes as %25, and literal
//    space/control/unsafe characters percent-encode, so such a rule matches
//    the encoded URL form instead of silently never matching;
//  - in a pattern, '*' stays the wildcard and a trailing '$' stays the end
//    anchor, while a non-trailing '$' is a literal dollar (%24); in a path,
//    literal '*' and '$' encode as %2A/%24 so an encoded pattern ("%2A")
//    matches a literal asterisk without acting as a wildcard.
static std::string canonicalise(const std::string& s, bool isPattern) {
  bool anchor = isPattern && !s.empty() && s.back() == '$';
  std::size_t end = anchor ? s.size() - 1 : s.size();
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < end;) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == '%' && i + 2 < end && hexVal(s[i + 1]) >= 0 && hexVal(s[i + 2]) >= 0) {
      unsigned char byte =
          static_cast<unsigned char>(hexVal(s[i + 1]) * 16 + hexVal(s[i + 2]));
      if (isUnreserved(byte)) out += char(byte);
      else appendPercentEncoded(out, byte);
      i += 3;
    } else if (isPattern && c == '*') {
      out += '*';
      ++i;
    } else if (c >= 0x80 || c <= 0x20 || c == 0x7f || c == '%' || c == '"' ||
               c == '<' || c == '>' || c == '\\' || c == '^' || c == '`' ||
               c == '{' || c == '|' || c == '}' || c == '#' ||
               (!isPattern && (c == '*' || c == '$')) || (isPattern && c == '$')) {
      appendPercentEncoded(out, c);
      ++i;
    } else {
      out += char(c);
      ++i;
    }
  }
  if (anchor) out += '$';
  return out;
}
// Knuth-Morris-Pratt search: linear in haystack + needle even for
// pathological inputs (long runs of one byte), unlike a naive find.
static std::size_t kmpFind(const std::string& hay, const std::string& needle,
                           std::size_t start) {
  if (needle.empty()) return start <= hay.size() ? start : std::string::npos;
  if (start > hay.size() || needle.size() > hay.size() - start)
    return std::string::npos;
  std::vector<std::size_t> lps(needle.size(), 0);
  for (std::size_t i = 1, len = 0; i < needle.size();) {
    if (needle[i] == needle[len]) lps[i++] = ++len;
    else if (len) len = lps[len - 1];
    else lps[i++] = 0;
  }
  for (std::size_t i = start, j = 0; i < hay.size();) {
    if (hay[i] == needle[j]) {
      ++i;
      if (++j == needle.size()) return i - j;
    } else if (j) {
      j = lps[j - 1];
    } else {
      ++i;
    }
  }
  return std::string::npos;
}
// RFC 9309 pattern: '*' matches any sequence, trailing '$' anchors the end;
// unanchored patterns match a prefix. Implemented by splitting the pattern
// on '*' and locating each literal segment in order (KMP), which is linear
// in pattern + path length and has no recursion or backtracking blow-up.
// In particular a pattern ending in "*$" (or "*" alone) matches any
// continuation, which a greedy star-backtracking matcher gets wrong when
// the pattern is exhausted via the star.
static bool matchCanonical(const std::string& pattern, const std::string& path) {
  bool anchor = !pattern.empty() && pattern.back() == '$';
  std::string pat = anchor ? pattern.substr(0, pattern.size() - 1) : pattern;
  // Split into literal segments separated by '*'.
  std::vector<std::string> segments;
  std::size_t segStart = 0;
  for (std::size_t i = 0; i <= pat.size(); ++i) {
    if (i == pat.size() || pat[i] == '*') {
      segments.push_back(pat.substr(segStart, i - segStart));
      segStart = i + 1;
    }
  }
  if (segments.size() == 1) {  // no wildcard
    if (anchor) return pat == path;
    return path.size() >= pat.size() && path.compare(0, pat.size(), pat) == 0;
  }
  std::size_t pos = 0;
  // First segment (pattern does not start with '*') must be a prefix.
  if (!segments.front().empty()) {
    if (path.compare(0, segments.front().size(), segments.front()) != 0) return false;
    pos = segments.front().size();
  }
  // Middle segments must occur in order, non-overlapping.
  for (std::size_t k = 1; k + 1 < segments.size(); ++k) {
    if (segments[k].empty()) continue;  // consecutive '*'
    std::size_t found = kmpFind(path, segments[k], pos);
    if (found == std::string::npos) return false;
    pos = found + segments[k].size();
  }
  const std::string& last = segments.back();
  if (last.empty()) return true;  // pattern ends with '*': rest is free
  if (anchor) {
    // Last segment must end exactly at the end of the path and start no
    // earlier than the position the earlier segments consumed up to.
    return path.size() >= last.size() &&
           path.size() - last.size() >= pos &&
           path.compare(path.size() - last.size(), last.size(), last) == 0;
  }
  return kmpFind(path, last, pos) != std::string::npos;
}
bool robotsPatternMatch(const std::string& patternIn, const std::string& pathIn) {
  return matchCanonical(canonicalise(patternIn, true), canonicalise(pathIn, false));
}
// Strict crawl-delay: decimal seconds, optional fraction, no sign, no
// exponent, no inf/nan (std::stod accepted all of those). Values above the
// cap clamp to it rather than being dropped, which would remove the delay
// the operator asked for.
static std::optional<double> parseCrawlDelay(const std::string& value) {
  if (value.empty() || value.size() > 32) return std::nullopt;
  double whole = 0;
  std::size_t i = 0;
  bool anyDigit = false;
  while (i < value.size() && std::isdigit(static_cast<unsigned char>(value[i]))) {
    whole = whole * 10 + (value[i++] - '0');
    anyDigit = true;
    if (whole > 3600) whole = 3601;  // saturate; clamped below
  }
  double frac = 0, scale = 0.1;
  if (i < value.size() && value[i] == '.') {
    ++i;
    while (i < value.size() && std::isdigit(static_cast<unsigned char>(value[i]))) {
      frac += (value[i++] - '0') * scale;
      scale /= 10;
      anyDigit = true;
    }
  }
  if (!anyDigit || i != value.size()) return std::nullopt;
  return std::min(whole + frac, 3600.0);
}
Robots Robots::parse(const std::string& textIn) {
  Robots r;
  r.fetched = true;
  // RFC 9309: crawlers must parse at least the first 500 KiB; parse that
  // prefix rather than discarding an oversized file wholesale.
  std::string text = textIn.substr(0, 500u << 10);
  // Strip a UTF-8 BOM; otherwise it glues itself to the first field name
  // ("\xEF\xBB\xBFuser-agent") and the whole first group is silently lost.
  if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xef &&
      static_cast<unsigned char>(text[1]) == 0xbb &&
      static_cast<unsigned char>(text[2]) == 0xbf)
    text.erase(0, 3);
  // Limits: exceeding one must fail closed (disallowAll), never silently
  // drop a Disallow rule and crawl what the file tried to protect.
  constexpr std::size_t kMaxGroups = 1000;
  constexpr std::size_t kMaxAgentsPerGroup = 100;
  constexpr std::size_t kMaxRulesTotal = 10000;
  constexpr std::size_t kMaxPatternBytes = 2048;
  std::size_t totalRules = 0;
  bool failClosed = false;
  Group* cur = nullptr;
  bool curHasMembers = false;  // rules or crawl-delay seen in current group
  std::size_t i = 0;
  while (i <= text.size()) {
    // Lines end at '\n' or '\r' (CRLF counts as one terminator).
    auto j = text.find_first_of("\r\n", i);
    if (j == std::string::npos) j = text.size();
    std::string line = text.substr(i, j - i);
    if (j < text.size() && text[j] == '\r' && j + 1 < text.size() && text[j + 1] == '\n')
      i = j + 2;
    else
      i = j + 1;
    auto hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    line = trim(line);
    if (!line.empty()) {
      auto colon = line.find(':');
      if (colon == std::string::npos) {
        // A recognisable directive without its colon is a malformed rule we
        // cannot honour; fail closed rather than ignore it.
        std::string first = lower(line.substr(0, line.find_first_of(" \t")));
        if (first == "allow" || first == "disallow" || first == "user-agent")
          failClosed = true;
      } else {
        std::string field = lower(trim(line.substr(0, colon)));
        std::string value = trim(line.substr(colon + 1));
        if (field == "user-agent") {
          if (value.empty()) {
            failClosed = true;  // group with no agent: its rules would vanish
          } else {
            if (!cur || curHasMembers) {
              if (r.groups.size() >= kMaxGroups) {
                failClosed = true;
                cur = nullptr;
              } else {
                r.groups.push_back(Group{});
                cur = &r.groups.back();
              }
              curHasMembers = false;
            }
            if (cur) {
              if (cur->agents.size() >= kMaxAgentsPerGroup) failClosed = true;
              else cur->agents.push_back(lower(value));
            }
          }
        } else if (field == "sitemap") {
          // Dropping surplus sitemaps is safe (they only add crawl
          // candidates, each still robots-checked), so this cap may drop.
          if (!value.empty() && value.size() <= 8192 && r.sitemaps.size() < 50 &&
              std::find(r.sitemaps.begin(), r.sitemaps.end(), value) == r.sitemaps.end())
            r.sitemaps.push_back(value);
        } else if (field == "allow" || field == "disallow") {
          if (!cur) {
            // Rule before any user-agent group: cannot tell who it binds,
            // so honour the restrictive reading.
            if (!value.empty()) failClosed = true;
          } else {
            curHasMembers = true;
            if (!value.empty()) {
              if (value.size() > kMaxPatternBytes || totalRules >= kMaxRulesTotal) {
                failClosed = true;
              } else {
                std::string pattern = value;
                // Patterns are path-absolute; a missing leading '/' (or '*')
                // is a common authoring slip that would otherwise never
                // match a path and silently allow the protected area.
                if (pattern[0] != '/' && pattern[0] != '*') pattern = "/" + pattern;
                cur->rules.push_back({field == "allow", canonicalise(pattern, true)});
                ++totalRules;
              }
            }
            // Empty Allow/Disallow means "no restriction" and adds no rule.
          }
        } else if (field == "crawl-delay") {
          if (cur) {
            curHasMembers = true;
            if (auto delay = parseCrawlDelay(value)) cur->crawlDelaySeconds = delay;
          }
        }
        // Unknown fields are extensions and are ignored.
      }
    }
    if (j == text.size()) break;
  }
  if (failClosed) r.disallowAll = true;
  return r;
}
namespace {
struct Applicable {
  std::vector<const Robots::Group*> specific;
  std::vector<const Robots::Group*> star;
};
Applicable applicableGroups(const Robots& r, const std::string& token) {
  std::string t = lower(token);
  Applicable out;
  for (const auto& g : r.groups) {
    bool isSpecific = false, isStar = false;
    for (const auto& a : g.agents) {
      if (a == t) isSpecific = true;
      if (a == "*") isStar = true;
    }
    if (isSpecific) out.specific.push_back(&g);
    else if (isStar) out.star.push_back(&g);
  }
  return out;
}
}  // namespace
bool Robots::allowed(const std::string& token, const std::string& pathAndQuery) const {
  if (disallowAll) return false;
  if (allowAll) return true;
  if (!fetched) return false;  // fail closed when robots.txt could not be read
  Applicable groups = applicableGroups(*this, token);
  // The most specific group governs access only if it actually carries
  // rules. A group naming us solely to set crawl-delay (or an empty group)
  // must not discard the '*' access rules; likewise repeated groups for
  // the same agent merge.
  bool specificHasRules = false;
  for (const Group* g : groups.specific)
    if (!g->rules.empty()) specificHasRules = true;
  const auto& use = specificHasRules ? groups.specific : groups.star;
  // Longest matching pattern wins; Allow wins ties (RFC 9309).
  std::size_t bestLen = 0;
  bool result = true, matched = false;
  std::string path = canonicalise(pathAndQuery, false);  // once, not per rule
  for (const Group* g : use)
    for (const auto& rule : g->rules) {
      if (!matchCanonical(canonicalise(rule.pattern, true), path)) continue;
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
  Applicable groups = applicableGroups(*this, token);
  // Our own delay if any specific group sets one, else the '*' delay (a
  // specific group carrying only access rules does not cancel it).
  for (const auto* set : {&groups.specific, &groups.star}) {
    std::optional<double> best;
    for (const Group* g : *set)
      if (g->crawlDelaySeconds)
        best = best ? std::max(*best, *g->crawlDelaySeconds) : g->crawlDelaySeconds;
    if (best) return best;
  }
  return std::nullopt;
}
}  // namespace searchbot
