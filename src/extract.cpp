// SPDX-License-Identifier: GPL-3.0-only
// Robust HTML scanner. No Lexbor/gumbo dependency is assumed (neither is
// commonly packaged with dev headers); instead the scanner parses tags and
// attributes properly in a single linear pass: quoted '>' inside attribute
// values, exact attribute names (data-href is not href), comments and bogus
// comments, raw-text/RCDATA elements (script/style/textarea/title/xmp),
// inert template/foreign (svg/math) subtrees, hidden subtrees, and
// boilerplate subtrees (nav/header/footer/aside/form). It is not a full
// HTML5 tree builder: severely malformed nesting is handled best-effort
// (implied end tags for the common cases), which is documented in README.
//
// Policy choices worth knowing:
//  * Boilerplate *text* is excluded, but visible boilerplate *links* are
//    still collected: navigation/footer menus are how a crawler discovers
//    pages. Hidden, comment, script, template and rel=nofollow/ugc/sponsored
//    links are never collected.
//  * A meta robots directive is honoured wherever a real <meta> appears
//    (head, body, boilerplate, even a hidden subtree) so noindex cannot be
//    swallowed by an unclosed nav/div, but never from comments, script or
//    style text, templates or foreign content.
//  * extractHtml() has no user-agent-token parameter (the header API is
//    fixed), so token-specific meta directives are recognised for the
//    default token "search-bot" plus the generic "robots" name. Directives
//    for other crawlers (e.g. googlebot) are ignored. If an operator
//    renames the token, generic directives still apply; token-specific
//    meta tags for the new name will not be recognised until the API grows
//    a token parameter. Restrictive directives from generic and specific
//    tags are unioned (fail closed).
//  * The self-closing flag is ignored on non-void HTML elements, exactly
//    as browsers treat it: <script/>, <div hidden/> and <nav/> stay open
//    until their end tag. It is honoured for void and foreign elements.
#include "searchbot/searchbot.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iconv.h>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace searchbot {
namespace {
// ASCII-only lower-casing of a view. Never copies the whole document:
// tag/attribute/directive names are small, and closing-tag searches are
// case-insensitive comparisons in place.
std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return out;
}
bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = char(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = char(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}
std::string_view trimView(std::string_view s) {
  auto a = s.find_first_not_of(" \t\r\n\f");
  if (a == std::string_view::npos) return {};
  auto b = s.find_last_not_of(" \t\r\n\f");
  return s.substr(a, b - a + 1);
}
std::string trim(std::string_view s) { return std::string(trimView(s)); }
// Case-insensitive search for a lower-case ASCII needle starting with '<',
// bounded to [start, limit). Each '<' is examined once, so this is linear.
std::size_t findTagI(std::string_view hay, std::string_view needleLower,
                     std::size_t start, std::size_t limit) {
  if (limit > hay.size()) limit = hay.size();
  for (std::size_t i = start; i + needleLower.size() <= limit;) {
    auto lt = hay.find('<', i);
    if (lt == std::string_view::npos || lt + needleLower.size() > limit)
      return std::string_view::npos;
    if (iequals(hay.substr(lt, needleLower.size()), needleLower)) return lt;
    i = lt + 1;
  }
  return std::string_view::npos;
}
void appendUtf8(std::string& out, std::uint32_t cp) {
  if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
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
// Strict UTF-8 decode of one code point. Invalid bytes yield U+FFFD with
// length 1 so callers always make progress.
std::size_t decodeUtf8At(std::string_view s, std::size_t i, std::uint32_t& cp) {
  unsigned char c = static_cast<unsigned char>(s[i]);
  if (c < 0x80) { cp = c; return 1; }
  int len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3
            : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
  if (!len || i + std::size_t(len) > s.size()) { cp = 0xFFFD; return 1; }
  std::uint32_t v = c & (0x7F >> len);
  for (int k = 1; k < len; ++k) {
    unsigned char cc = static_cast<unsigned char>(s[i + std::size_t(k)]);
    if ((cc & 0xC0) != 0x80) { cp = 0xFFFD; return 1; }
    v = (v << 6) | (cc & 0x3F);
  }
  std::uint32_t minCp = len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
  if (v < minCp || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
    cp = 0xFFFD;
    return 1;
  }
  cp = v;
  return std::size_t(len);
}
bool isValidUtf8(std::string_view s) {
  for (std::size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) { ++i; continue; }
    std::uint32_t cp = 0;
    std::size_t len = decodeUtf8At(s, i, cp);
    if (cp == 0xFFFD && !(c == 0xEF && i + 2 < s.size() &&
                           static_cast<unsigned char>(s[i + 1]) == 0xBF &&
                           static_cast<unsigned char>(s[i + 2]) == 0xBD))
      return false;
    i += len;
  }
  return true;
}
void truncateUtf8(std::string& s, std::size_t maxBytes) {
  if (s.size() <= maxBytes) return;
  std::size_t cut = maxBytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  s.resize(cut);
}
bool isSpaceCp(std::uint32_t cp) {
  return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' ||
         cp == 0x0B || cp == 0xA0 || cp == 0x1680 ||
         (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F ||
         cp == 0x3000 || cp == 0xFEFF;
}
std::string collapseWs(std::string_view s, bool keepParagraphs) {
  std::string out;
  out.reserve(s.size());
  bool ws = true;
  int newlines = 0;
  for (std::size_t i = 0; i < s.size();) {
    std::uint32_t cp = 0;
    std::size_t len = decodeUtf8At(s, i, cp);
    if (cp == '\n') { ++newlines; ws = true; i += len; continue; }
    if (isSpaceCp(cp)) { ws = true; i += len; continue; }
    if (!out.empty() && ws) {
      if (keepParagraphs && newlines >= 2) out += "\n\n";
      else out += ' ';
    }
    newlines = 0;
    ws = false;
    out.append(s.substr(i, len));
    i += len;
  }
  return out;
}
}  // namespace

// Validate UTF-8, replacing invalid sequences with U+FFFD so stored text and
// JSON output are always well-formed.
std::string sanitiseUtf8(const std::string& s) {
  if (isValidUtf8(s)) return s;
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    std::uint32_t cp = 0;
    std::size_t len = decodeUtf8At(s, i, cp);
    if (cp == 0xFFFD && len == 1 &&
        static_cast<unsigned char>(s[i]) >= 0x80)
      appendUtf8(out, 0xFFFD);
    else
      out.append(s, i, len);
    i += len;
  }
  return out;
}

namespace {
// Named character references are case-sensitive in HTML: &Eacute; is É and
// &eacute; is é, &Alpha; is Α and &alpha; is α, and &Amp; is not a reference
// at all. Only the exact spellings below decode; a semicolon is required
// (legacy semicolon-less references are deliberately not decoded, so URLs
// such as ?a=1&copy=2 survive intact).
const std::map<std::string_view, std::uint32_t>& namedEntities() {
  static const std::map<std::string_view, std::uint32_t> kNamed = {
      {"amp", '&'}, {"AMP", '&'}, {"lt", '<'}, {"LT", '<'}, {"gt", '>'},
      {"GT", '>'}, {"quot", '"'}, {"QUOT", '"'}, {"apos", '\''},
      {"nbsp", 0xA0}, {"copy", 0xA9}, {"COPY", 0xA9}, {"reg", 0xAE},
      {"REG", 0xAE}, {"trade", 0x2122}, {"mdash", 0x2014}, {"ndash", 0x2013},
      {"hellip", 0x2026}, {"rsquo", 0x2019}, {"lsquo", 0x2018},
      {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"sbquo", 0x201A},
      {"bdquo", 0x201E}, {"laquo", 0xAB}, {"raquo", 0xBB}, {"deg", 0xB0},
      {"plusmn", 0xB1}, {"middot", 0xB7}, {"bull", 0x2022},
      {"dagger", 0x2020}, {"Dagger", 0x2021}, {"permil", 0x2030},
      {"euro", 0x20AC}, {"pound", 0xA3}, {"yen", 0xA5}, {"cent", 0xA2},
      {"curren", 0xA4}, {"sect", 0xA7}, {"para", 0xB6}, {"micro", 0xB5},
      {"times", 0xD7}, {"divide", 0xF7}, {"minus", 0x2212}, {"le", 0x2264},
      {"ge", 0x2265}, {"ne", 0x2260}, {"asymp", 0x2248}, {"infin", 0x221E},
      {"sum", 0x2211}, {"prod", 0x220F}, {"radic", 0x221A},
      {"alpha", 0x3B1}, {"Alpha", 0x391}, {"beta", 0x3B2}, {"Beta", 0x392},
      {"gamma", 0x3B3}, {"Gamma", 0x393}, {"delta", 0x3B4},
      {"Delta", 0x394}, {"epsilon", 0x3B5}, {"Epsilon", 0x395},
      {"zeta", 0x3B6}, {"Zeta", 0x396}, {"eta", 0x3B7}, {"Eta", 0x397},
      {"theta", 0x3B8}, {"Theta", 0x398}, {"iota", 0x3B9},
      {"Iota", 0x399}, {"kappa", 0x3BA}, {"Kappa", 0x39A},
      {"lambda", 0x3BB}, {"Lambda", 0x39B}, {"mu", 0x3BC}, {"Mu", 0x39C},
      {"nu", 0x3BD}, {"Nu", 0x39D}, {"xi", 0x3BE}, {"Xi", 0x39E},
      {"pi", 0x3C0}, {"Pi", 0x3A0}, {"rho", 0x3C1}, {"Rho", 0x3A1},
      {"sigma", 0x3C3}, {"Sigma", 0x3A3}, {"sigmaf", 0x3C2},
      {"tau", 0x3C4}, {"Tau", 0x3A4}, {"upsilon", 0x3C5},
      {"Upsilon", 0x3A5}, {"phi", 0x3C6}, {"Phi", 0x3A6}, {"chi", 0x3C7},
      {"Chi", 0x3A7}, {"psi", 0x3C8}, {"Psi", 0x3A8}, {"omega", 0x3C9},
      {"Omega", 0x3A9},
      {"Agrave", 0xC0}, {"agrave", 0xE0}, {"Aacute", 0xC1},
      {"aacute", 0xE1}, {"Acirc", 0xC2}, {"acirc", 0xE2}, {"Atilde", 0xC3},
      {"atilde", 0xE3}, {"Auml", 0xC4}, {"auml", 0xE4}, {"Aring", 0xC5},
      {"aring", 0xE5}, {"AElig", 0xC6}, {"aelig", 0xE6}, {"Ccedil", 0xC7},
      {"ccedil", 0xE7}, {"Egrave", 0xC8}, {"egrave", 0xE8},
      {"Eacute", 0xC9}, {"eacute", 0xE9}, {"Ecirc", 0xCA},
      {"ecirc", 0xEA}, {"Euml", 0xCB}, {"euml", 0xEB}, {"Igrave", 0xCC},
      {"igrave", 0xEC}, {"Iacute", 0xCD}, {"iacute", 0xED},
      {"Icirc", 0xCE}, {"icirc", 0xEE}, {"Iuml", 0xCF}, {"iuml", 0xEF},
      {"ETH", 0xD0}, {"eth", 0xF0}, {"Ntilde", 0xD1}, {"ntilde", 0xF1},
      {"Ograve", 0xD2}, {"ograve", 0xF2}, {"Oacute", 0xD3},
      {"oacute", 0xF3}, {"Ocirc", 0xD4}, {"ocirc", 0xF4},
      {"Otilde", 0xD5}, {"otilde", 0xF5}, {"Ouml", 0xD6}, {"ouml", 0xF6},
      {"Oslash", 0xD8}, {"oslash", 0xF8}, {"Ugrave", 0xD9},
      {"ugrave", 0xF9}, {"Uacute", 0xDA}, {"uacute", 0xFA},
      {"Ucirc", 0xDB}, {"ucirc", 0xFB}, {"Uuml", 0xDC}, {"uuml", 0xFC},
      {"Yacute", 0xDD}, {"yacute", 0xFD}, {"THORN", 0xDE},
      {"thorn", 0xFE}, {"szlig", 0xDF}, {"yuml", 0xFF}, {"Yuml", 0x178},
      {"iexcl", 0xA1}, {"iquest", 0xBF}, {"ordf", 0xAA}, {"ordm", 0xBA},
      {"sup1", 0xB9}, {"sup2", 0xB2}, {"sup3", 0xB3}, {"frac12", 0xBD},
      {"frac14", 0xBC}, {"frac34", 0xBE}, {"check", 0x2713},
      {"cross", 0x2717}, {"star", 0x2605}, {"heart", 0x2665},
      {"larr", 0x2190}, {"rarr", 0x2192}, {"uarr", 0x2191},
      {"darr", 0x2193}, {"harr", 0x2194}, {"lArr", 0x21D0},
      {"rArr", 0x21D2}, {"spades", 0x2660}, {"clubs", 0x2663},
      {"hearts", 0x2665}, {"diams", 0x2666}, {"OElig", 0x152},
      {"oelig", 0x153}, {"Scaron", 0x160}, {"scaron", 0x161},
      {"fnof", 0x192}, {"circ", 0x2C6}, {"tilde", 0x2DC},
      {"ensp", 0x2002}, {"emsp", 0x2003}, {"thinsp", 0x2009},
      {"zwnj", 0x200C}, {"zwj", 0x200D}, {"lrm", 0x200E}, {"rlm", 0x200F}};
  return kNamed;
}
// HTML numeric references in the C1 range are remapped through
// windows-1252 (e.g. &#150; is an en dash, not a control character).
std::uint32_t numericEntityCp(std::uint64_t cp) {
  static const std::uint32_t kC1[32] = {
      0x20AC, 0x81, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021,
      0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x8D, 0x17D, 0x8F,
      0x90, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
      0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x9D, 0x17E, 0x178};
  if (cp >= 0x80 && cp <= 0x9F) return kC1[cp - 0x80];
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) ||
      (cp < 0x20 && cp != '\t' && cp != '\n' && cp != '\f' && cp != '\r'))
    return 0xFFFD;
  return std::uint32_t(cp);
}
std::string decodeEntitiesView(std::string_view s) {
  if (s.find('&') == std::string_view::npos) return std::string(s);
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] != '&') { out += s[i++]; continue; }
    // Bounded scan: an entity is at most 32 chars, so a document full of
    // '&' with no ';' stays linear instead of rescanning to the next ';'.
    std::size_t limit = std::min(s.size(), i + 34);
    std::size_t semi = i + 1;
    while (semi < limit &&
           (std::isalnum(static_cast<unsigned char>(s[semi])) || s[semi] == '#'))
      ++semi;
    if (semi >= s.size() || s[semi] != ';' || semi == i + 1) {
      out += s[i++];
      continue;
    }
    std::string_view ent = s.substr(i + 1, semi - i - 1);
    auto it = namedEntities().find(ent);
    if (it != namedEntities().end()) {
      appendUtf8(out, it->second);
      i = semi + 1;
      continue;
    }
    if (ent[0] == '#') {
      bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
      std::string_view digits = ent.substr(hex ? 2 : 1);
      bool valid = !digits.empty();
      std::uint64_t cp = 0;
      for (char c : digits) {
        int v = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (v < 0 || (!hex && v > 9)) { valid = false; break; }
        cp = cp * (hex ? 16 : 10) + std::uint64_t(v);
        if (cp > 0x10FFFF) cp = 0x110000;  // clamp; still consume the digits
      }
      if (valid) {
        appendUtf8(out, numericEntityCp(cp));
        i = semi + 1;
        continue;
      }
    }
    out += s[i++];  // unknown entity: keep literally
  }
  return out;
}
}  // namespace
std::string decodeEntities(const std::string& s) {
  return decodeEntitiesView(s);
}

namespace {
// ---------- Tag parsing (values are views; only relevant attrs stored) --
struct Attr {
  std::string name;          // lower-case
  std::string_view value;    // raw, entities not yet decoded
  bool hasValue = false;
};
struct Tag {
  std::string name;  // lower-case, no slash
  bool closing = false;
  bool selfClosing = false;
  std::vector<Attr> attrs;
  std::size_t end = 0;  // index just past '>'
};
enum class TagParse : std::uint8_t { kNotTag, kOk, kIncomplete };
bool isRelevantAttr(std::string_view name) {
  static const char* kNames[] = {
      "href", "rel", "name", "property", "content", "charset",
      "http-equiv", "lang", "xml:lang", "type", "alt", "style", "hidden",
      "aria-hidden", "inert", "open", "src"};
  for (const char* n : kNames)
    if (iequals(name, n)) return true;
  return false;
}
// Parse a tag starting at html[pos] == '<'. kNotTag for text like "< 3".
// kIncomplete when the document ends inside the tag or a quoted value:
// the caller then stops, so an unterminated quote is scanned exactly once
// rather than retried at every following '<' (which would be quadratic).
TagParse parseTag(std::string_view html, std::size_t pos, Tag& tag) {
  std::size_t i = pos + 1;
  tag = Tag{};
  if (i < html.size() && html[i] == '/') { tag.closing = true; ++i; }
  if (i >= html.size()) return TagParse::kIncomplete;
  if (!std::isalpha(static_cast<unsigned char>(html[i])))
    return TagParse::kNotTag;
  std::size_t nameStart = i;
  while (i < html.size() &&
         (std::isalnum(static_cast<unsigned char>(html[i])) ||
          html[i] == '-' || html[i] == '_' || html[i] == ':' ||
          html[i] == '.'))
    ++i;
  tag.name = lower(html.substr(nameStart, i - nameStart));
  while (true) {
    while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i])))
      ++i;
    if (i >= html.size()) return TagParse::kIncomplete;
    if (html[i] == '>') { tag.end = i + 1; return TagParse::kOk; }
    if (html[i] == '/' && i + 1 < html.size() && html[i + 1] == '>') {
      tag.selfClosing = true;
      tag.end = i + 2;
      return TagParse::kOk;
    }
    if (html[i] == '/') { ++i; continue; }
    std::size_t attrStart = i;
    while (i < html.size() && !std::isspace(static_cast<unsigned char>(html[i])) &&
           html[i] != '=' && html[i] != '>' && html[i] != '/')
      ++i;
    std::string_view attrName = html.substr(attrStart, i - attrStart);
    while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i])))
      ++i;
    std::string_view value;
    bool hasValue = false;
    if (i < html.size() && html[i] == '=') {
      hasValue = true;
      ++i;
      while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i])))
        ++i;
      if (i >= html.size()) return TagParse::kIncomplete;
      if (html[i] == '"' || html[i] == '\'') {
        char quote = html[i++];
        auto end = html.find(quote, i);
        if (end == std::string_view::npos) return TagParse::kIncomplete;
        value = html.substr(i, end - i);
        i = end + 1;
      } else {
        std::size_t vStart = i;
        while (i < html.size() &&
               !std::isspace(static_cast<unsigned char>(html[i])) &&
               html[i] != '>')
          ++i;
        value = html.substr(vStart, i - vStart);
      }
    }
    // Store only attributes extraction actually reads, first occurrence
    // wins (per HTML). Irrelevant attributes (class, data-*, huge src
    // data URIs) are skipped as views with no copy or entity decoding.
    if (!attrName.empty() && isRelevantAttr(attrName)) {
      std::string name = lower(attrName);
      bool dup = false;
      for (const auto& a : tag.attrs)
        if (a.name == name) { dup = true; break; }
      if (!dup) tag.attrs.push_back({std::move(name), value, hasValue});
    }
  }
}
const Attr* findAttr(const Tag& tag, const char* name) {
  for (const auto& a : tag.attrs)
    if (a.name == name) return &a;
  return nullptr;
}
bool hasAttr(const Tag& tag, const char* name) {
  return findAttr(tag, name) != nullptr;
}
// Decoded attribute value, capped. Oversized hrefs are dropped rather
// than stored (the crawler's max_url_length is far below this cap).
std::string attrOr(const Tag& tag, const char* name,
                   std::size_t maxLen = 8192) {
  const Attr* a = findAttr(tag, name);
  if (!a) return "";
  if (a->value.size() > maxLen * 4) {
    if (std::string_view(name) == "href") return "";
    std::string out = decodeEntitiesView(a->value.substr(0, maxLen * 2));
    truncateUtf8(out, maxLen);
    return out;
  }
  std::string out = decodeEntitiesView(a->value);
  truncateUtf8(out, maxLen);
  return out;
}
// Exact whitespace-separated token match in a rel attribute:
// rel="nofollowx" and rel="x-nofollow" do not count.
bool relHas(const Tag& tag, const char* token) {
  const Attr* a = findAttr(tag, "rel");
  if (!a) return false;
  std::string_view v = a->value.substr(0, 4096);
  for (std::size_t i = 0; i < v.size();) {
    while (i < v.size() && std::isspace(static_cast<unsigned char>(v[i]))) ++i;
    std::size_t start = i;
    while (i < v.size() && !std::isspace(static_cast<unsigned char>(v[i]))) ++i;
    if (i > start && iequals(v.substr(start, i - start), token)) return true;
  }
  return false;
}
bool styleHides(const Tag& tag) {
  const Attr* a = findAttr(tag, "style");
  if (!a) return false;
  std::string style = lower(decodeEntitiesView(a->value.substr(0, 4096)));
  // Parse declarations properly so content:"display:none" or a custom
  // property --xdisplay:none does not hide the element.
  for (std::size_t i = 0; i < style.size();) {
    auto semi = style.find(';', i);
    if (semi == std::string::npos) semi = style.size();
    // cppcheck-suppress stlcstrConstructor -- (data,len) view, not c_str()
    std::string_view decl(style.data() + i, semi - i);
    auto colon = decl.find(':');
    if (colon != std::string_view::npos) {
      std::string_view prop = trimView(decl.substr(0, colon));
      std::string_view val = trimView(decl.substr(colon + 1));
      if (val.size() > 10 && val.substr(val.size() - 10) == "!important")
        val = trimView(val.substr(0, val.size() - 10));
      if ((prop == "display" && val == "none") ||
          (prop == "visibility" && (val == "hidden" || val == "collapse")) ||
          (prop == "content-visibility" && val == "hidden"))
        return true;
    }
    i = semi + 1;
  }
  return false;
}
bool isHiddenTag(const Tag& tag) {
  if (hasAttr(tag, "hidden")) return true;
  if (iequals(trimView(attrOr(tag, "aria-hidden", 64)), "true")) return true;
  if (tag.name == "dialog" && !hasAttr(tag, "open")) return true;
  if (tag.name == "input" &&
      iequals(trimView(attrOr(tag, "type", 64)), "hidden"))
    return true;
  return styleHides(tag);
}
bool inSet(const std::unordered_set<std::string_view>& s,
           const std::string& name) {
  return s.count(std::string_view(name)) > 0;
}
bool isVoidElement(const std::string& name) {
  static const std::unordered_set<std::string_view> kTags = {
      "area", "base", "br", "col", "embed", "hr", "img", "input", "link",
      "meta", "param", "source", "track", "wbr"};
  return inSet(kTags, name);
}
bool isBoilerplateTag(const std::string& name) {
  static const std::unordered_set<std::string_view> kTags = {"nav", "aside", "form"};
  return inSet(kTags, name);
}
bool isBlockTag(const std::string& name) {
  static const std::unordered_set<std::string_view> kTags = {
      "p", "div", "section", "article", "main", "li", "ul", "ol", "dl",
      "table", "tr", "blockquote", "pre", "figure", "figcaption", "h1",
      "h2", "h3", "h4", "h5", "h6", "address", "fieldset", "details",
      "summary", "hr", "header", "footer", "nav", "aside", "form"};
  return inSet(kTags, name);
}

// ---------- Charset handling: allowlist only, never raw iconv names ----
// A charset label comes from the server (header or meta) and must not be
// handed to iconv unchecked: labels such as UTF-7, UTF-32 or
// x-user-defined change how markup bytes decode. Only the labels below
// are honoured, mapped to a canonical iconv name. Anything else falls
// back safely (see decodeToUtf8).
std::optional<std::string> canonicalCharset(std::string_view rawLabel,
                                            bool fromMeta) {
  std::string label = lower(trimView(rawLabel));
  // Tolerate a quoted label, a trailing ';' or parameters, and a full
  // "text/html; charset=..." value passed as the hint.
  auto cs = label.find("charset");
  if (cs != std::string::npos) {
    auto eq = label.find('=', cs);
    if (eq != std::string::npos) label = label.substr(eq + 1);
  }
  label = trim(label);
  if (label.size() >= 2 &&
      ((label.front() == '"' && label.back() == '"') ||
       (label.front() == '\'' && label.back() == '\'')))
    label = trim(std::string_view(label).substr(1, label.size() - 2));
  auto semi = label.find(';');
  if (semi != std::string::npos) label = trim(std::string_view(label).substr(0, semi));
  if (!label.empty() && (label.front() == '"' || label.front() == '\''))
    label.erase(label.begin());
  if (!label.empty() && (label.back() == '"' || label.back() == '\''))
    label.pop_back();
  label.erase(std::remove_if(label.begin(), label.end(),
                             [](char c) { return c == ' ' || c == '\t'; }),
              label.end());
  std::replace(label.begin(), label.end(), '_', '-');
  static const std::unordered_map<std::string, std::string> kLabels = {
      {"utf-8", "UTF-8"}, {"utf8", "UTF-8"},
      {"unicode-1-1-utf-8", "UTF-8"}, {"unicode11utf8", "UTF-8"},
      {"unicode20utf8", "UTF-8"}, {"x-unicode20utf8", "UTF-8"},
      {"utf-16le", "UTF-16LE"}, {"utf-16be", "UTF-16BE"},
      {"utf-16", "UTF-16"}, {"unicode", "UTF-16LE"},
      {"iso-10646-ucs-2", "UTF-16LE"}, {"ucs-2", "UTF-16LE"},
      // Browsers treat these labels as windows-1252 (WHATWG standard).
      {"iso-8859-1", "WINDOWS-1252"}, {"iso8859-1", "WINDOWS-1252"},
      {"iso88591", "WINDOWS-1252"}, {"latin1", "WINDOWS-1252"},
      {"l1", "WINDOWS-1252"}, {"us-ascii", "WINDOWS-1252"},
      {"ascii", "WINDOWS-1252"}, {"ansi-x3.4-1968", "WINDOWS-1252"},
      {"windows-1252", "WINDOWS-1252"}, {"cp1252", "WINDOWS-1252"},
      {"x-cp1252", "WINDOWS-1252"},
      {"windows-1250", "WINDOWS-1250"}, {"cp1250", "WINDOWS-1250"},
      {"windows-1251", "WINDOWS-1251"}, {"cp1251", "WINDOWS-1251"},
      {"x-cp1251", "WINDOWS-1251"},
      {"windows-1253", "WINDOWS-1253"}, {"windows-1254", "WINDOWS-1254"},
      {"windows-1255", "WINDOWS-1255"}, {"windows-1256", "WINDOWS-1256"},
      {"windows-1257", "WINDOWS-1257"}, {"windows-1258", "WINDOWS-1258"},
      {"windows-874", "WINDOWS-874"}, {"dos-874", "WINDOWS-874"},
      {"iso-8859-2", "ISO-8859-2"}, {"latin2", "ISO-8859-2"},
      {"iso-8859-3", "ISO-8859-3"}, {"iso-8859-4", "ISO-8859-4"},
      {"iso-8859-5", "ISO-8859-5"}, {"iso-8859-6", "ISO-8859-6"},
      {"iso-8859-7", "ISO-8859-7"}, {"iso-8859-8", "ISO-8859-8"},
      {"iso-8859-9", "ISO-8859-9"}, {"iso-8859-10", "ISO-8859-10"},
      {"iso-8859-13", "ISO-8859-13"}, {"iso-8859-14", "ISO-8859-14"},
      {"iso-8859-15", "ISO-8859-15"}, {"iso-8859-16", "ISO-8859-16"},
      {"koi8-r", "KOI8-R"}, {"koi8-u", "KOI8-U"}, {"koi8", "KOI8-R"},
      {"macintosh", "MACINTOSH"}, {"x-mac-cyrillic", "MAC-CYRILLIC"},
      {"shift-jis", "CP932"}, {"shift-jisx0213", "CP932"},
      {"sjis", "CP932"}, {"ms932", "CP932"}, {"windows-31j", "CP932"},
      {"csshiftjis", "CP932"}, {"euc-jp", "EUC-JP"},
      {"cseucpkdfmtjapanese", "EUC-JP"}, {"iso-2022-jp", "ISO-2022-JP"},
      {"gbk", "GBK"}, {"gb2312", "GBK"}, {"gb-2312", "GBK"},
      {"chinese", "GBK"}, {"gb18030", "GB18030"},
      {"big5", "BIG5"}, {"big5-hkscs", "BIG5-HKSCS"},
      {"cn-big5", "BIG5"}, {"euc-kr", "EUC-KR"},
      {"windows-949", "CP949"}, {"ks-c-5601-1987", "EUC-KR"},
      {"iso-2022-kr", "ISO-2022-KR"}};
  auto it = kLabels.find(label);
  if (it == kLabels.end()) return std::nullopt;
  std::string canon = it->second;
  // A meta-declared UTF-16 is a lie by construction (the meta tag itself
  // was readable as ASCII); WHATWG prescan treats it as UTF-8.
  if (fromMeta && canon.rfind("UTF-16", 0) == 0) return std::string("UTF-8");
  return canon;
}
// Convert with iconv in chunks. Invalid sequences become U+FFFD and a
// truncated final sequence is reported as U+FFFD instead of being
// silently dropped; output is capped so a hostile body cannot expand
// without bound.
std::string convertWithIconv(std::string_view body, const std::string& charset) {
  iconv_t cd = iconv_open("UTF-8", charset.c_str());
  if (cd == reinterpret_cast<iconv_t>(-1)) return sanitiseUtf8(std::string(body));
  std::string out;
  out.reserve(std::min(body.size() * 2 + 16, std::size_t(1) << 20));
  const std::size_t cap = body.size() * 4 + 4096;
  char* inPtr = const_cast<char*>(body.data());
  std::size_t inLeft = body.size();
  std::array<char, 8192> buf;
  while (inLeft > 0 && out.size() <= cap) {
    char* outPtr = buf.data();
    std::size_t outLeft = buf.size();
    std::size_t rc = iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
    out.append(buf.data(), buf.size() - outLeft);
    if (rc != std::size_t(-1)) break;
    if (errno == E2BIG) continue;
    if (errno == EINVAL) {  // truncated sequence at end of body
      appendUtf8(out, 0xFFFD);
      break;
    }
    // EILSEQ: invalid byte. Emit a replacement, skip one byte, reset any
    // shift state (iso-2022-*) and keep going.
    appendUtf8(out, 0xFFFD);
    if (inLeft > 0) { ++inPtr; --inLeft; }
    iconv(cd, nullptr, nullptr, nullptr, nullptr);
  }
  iconv_close(cd);
  truncateUtf8(out, cap);
  return out;
}
// Extract a charset label from a Content-Type-like value:
// "text/html; charset='windows-1252'" -> windows-1252.
std::string charsetFromContentType(std::string_view content) {
  std::string low = lower(content.substr(0, 512));
  for (std::size_t i = 0; i < low.size();) {
    auto p = low.find("charset", i);
    if (p == std::string::npos) return "";
    bool boundary = p == 0 || !(std::isalnum(static_cast<unsigned char>(low[p - 1])) ||
                                low[p - 1] == '-' || low[p - 1] == '_');
    std::size_t j = p + 7;
    while (j < low.size() && (low[j] == ' ' || low[j] == '\t')) ++j;
    if (boundary && j < low.size() && low[j] == '=') {
      ++j;
      while (j < low.size() && (low[j] == ' ' || low[j] == '\t')) ++j;
      if (j < low.size() && (low[j] == '"' || low[j] == '\'')) ++j;
      std::size_t start = j;
      while (j < low.size() &&
             (std::isalnum(static_cast<unsigned char>(low[j])) ||
              low[j] == '-' || low[j] == '_' || low[j] == '.' ||
              low[j] == ':'))
        ++j;
      if (j > start) return low.substr(start, j - start);
    }
    i = p + 7;
  }
  return "";
}
// Prescan for a real <meta> charset declaration in the first 4 KiB.
// Comments, script/style/title/textarea content, template content and
// other tags' attributes (including a description mentioning
// "charset=...") are skipped, as is anything after </head> or <body>.
std::string sniffMetaCharset(std::string_view body) {
  const std::size_t limit = std::min(body.size(), std::size_t(4096));
  std::size_t i = 0;
  int templateDepth = 0;
  int foreignDepth = 0;
  while (i < limit) {
    auto lt = body.find('<', i);
    if (lt == std::string_view::npos || lt >= limit) break;
    if (body.compare(lt, 4, "<!--") == 0) {
      auto end = body.find("-->", lt + 4);
      if (end == std::string_view::npos || end >= limit) break;
      i = end + 3;
      continue;
    }
    Tag tag;
    TagParse parsed = parseTag(body.substr(0, limit), lt, tag);
    if (parsed != TagParse::kOk) {
      if (parsed == TagParse::kIncomplete) break;
      i = lt + 1;
      continue;
    }
    i = tag.end;
    // <template/> stays open in HTML; <svg/> does not.
    if (tag.name == "template") templateDepth += tag.closing ? -1 : 1;
    if ((tag.name == "svg" || tag.name == "math") && !tag.selfClosing)
      foreignDepth += tag.closing ? -1 : 1;
    if (templateDepth > 0 || foreignDepth > 0) continue;
    if (tag.closing && tag.name == "head") break;
    if (!tag.closing && tag.name == "body") break;
    if (!tag.closing &&
        (tag.name == "script" || tag.name == "style" ||
         tag.name == "title" || tag.name == "textarea")) {
      std::string needle = "</" + tag.name;
      auto end = findTagI(body, needle, i, limit);
      if (end == std::string_view::npos) break;
      i = end;
      continue;
    }
    if (!tag.closing && tag.name == "meta") {
      std::string cs = trim(attrOr(tag, "charset", 128));
      if (!cs.empty()) return cs;
      if (iequals(trimView(attrOr(tag, "http-equiv", 128)), "content-type")) {
        std::string fromContent =
            charsetFromContentType(attrOr(tag, "content", 512));
        if (!fromContent.empty()) return fromContent;
      }
    }
  }
  return "";
}
}  // namespace

std::string decodeToUtf8(const std::string& body, const std::string& charsetHint) {
  std::string_view view(body);
  auto byteAt = [&](std::size_t i) {
    return static_cast<unsigned char>(body[i]);
  };
  // A byte-order mark outranks header and meta declarations.
  if (body.size() >= 4 && byteAt(0) == 0xFF && byteAt(1) == 0xFE &&
      byteAt(2) == 0x00 && byteAt(3) == 0x00)
    return sanitiseUtf8(convertWithIconv(view.substr(4), "UTF-32LE"));
  if (body.size() >= 4 && byteAt(0) == 0x00 && byteAt(1) == 0x00 &&
      byteAt(2) == 0xFE && byteAt(3) == 0xFF)
    return sanitiseUtf8(convertWithIconv(view.substr(4), "UTF-32BE"));
  if (body.size() >= 3 && byteAt(0) == 0xEF && byteAt(1) == 0xBB &&
      byteAt(2) == 0xBF)
    return sanitiseUtf8(body.substr(3));
  if (body.size() >= 2 && byteAt(0) == 0xFF && byteAt(1) == 0xFE)
    return sanitiseUtf8(convertWithIconv(view.substr(2), "UTF-16LE"));
  if (body.size() >= 2 && byteAt(0) == 0xFE && byteAt(1) == 0xFF)
    return sanitiseUtf8(convertWithIconv(view.substr(2), "UTF-16BE"));

  std::optional<std::string> charset;
  if (!trim(charsetHint).empty()) charset = canonicalCharset(charsetHint, false);
  if (!charset) {
    // No hint, or a hint outside the allowlist (unknown/dangerous label):
    // fall through to a real meta declaration rather than trusting it.
    std::string meta = sniffMetaCharset(view);
    if (!meta.empty()) charset = canonicalCharset(meta, true);
  }
  if (charset) {
    if (*charset == "UTF-8") return sanitiseUtf8(body);
    if (*charset == "UTF-16")  // no BOM: assume little-endian
      return sanitiseUtf8(convertWithIconv(view, "UTF-16LE"));
    return sanitiseUtf8(convertWithIconv(view, *charset));
  }
  // No usable declaration. Valid UTF-8 stays UTF-8 (the common modern
  // case); anything else is read as windows-1252, the WHATWG fallback,
  // instead of spraying replacement characters through legacy text.
  if (isValidUtf8(view)) return body;
  return sanitiseUtf8(convertWithIconv(view, "WINDOWS-1252"));
}

namespace {
// ---------- Strict JSON validation for JSON-LD blocks -------------------
// Blocks are stored verbatim downstream, so anything that is not strict
// JSON with an object/array top level is dropped here rather than
// corrupting the stored record.
struct JsonValidator {
  std::string_view s;
  std::size_t i = 0;
  int depth = 0;
  void ws() {
    while (i < s.size() &&
           (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
      ++i;
  }
  bool literal(std::string_view word) {
    if (s.substr(i, word.size()) != word) return false;
    i += word.size();
    return true;
  }
  bool hex4(std::uint32_t& out) {
    if (i + 4 > s.size()) return false;
    out = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s[i + std::size_t(k)];
      int v = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
              : (c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
      if (v < 0) return false;
      out = out * 16 + std::uint32_t(v);
    }
    i += 4;
    return true;
  }
  bool string() {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    while (i < s.size()) {
      unsigned char c = static_cast<unsigned char>(s[i]);
      if (c == '"') { ++i; return true; }
      if (c < 0x20) return false;  // raw control character
      if (c == '\\') {
        ++i;
        if (i >= s.size()) return false;
        char e = s[i++];
        if (e == 'u') {
          std::uint32_t cp = 0;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            // High surrogate must be followed by a low surrogate escape.
            if (s.substr(i, 2) != "\\u") return false;
            i += 2;
            std::uint32_t lo = 0;
            if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;  // lone low surrogate
          }
        } else if (std::string_view("\"\\/bfnrt").find(e) ==
                   std::string_view::npos) {
          return false;
        }
        continue;
      }
      if (c >= 0x80) {  // must be well-formed UTF-8
        std::uint32_t cp = 0;
        std::size_t len = decodeUtf8At(s, i, cp);
        if (cp == 0xFFFD && len == 1) return false;
        i += len;
        continue;
      }
      ++i;
    }
    return false;
  }
  bool number() {
    if (i < s.size() && s[i] == '-') ++i;
    if (i >= s.size()) return false;
    if (s[i] == '0') ++i;
    else if (s[i] >= '1' && s[i] <= '9') {
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
        ++i;
    } else return false;
    if (i < s.size() && s[i] == '.') {
      ++i;
      if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
        return false;
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
        ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
        return false;
      while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
        ++i;
    }
    return true;
  }
  bool value() {
    if (++depth > 100) return false;
    ws();
    bool ok = false;
    if (i < s.size()) {
      char c = s[i];
      if (c == '{') ok = object();
      else if (c == '[') ok = array();
      else if (c == '"') ok = string();
      else if (c == 't') ok = literal("true");
      else if (c == 'f') ok = literal("false");
      else if (c == 'n') ok = literal("null");
      else ok = number();
    }
    --depth;
    return ok;
  }
  bool object() {
    ++i;  // '{'
    ws();
    if (i < s.size() && s[i] == '}') { ++i; return true; }
    while (true) {
      ws();
      if (!string()) return false;
      ws();
      if (i >= s.size() || s[i] != ':') return false;
      ++i;
      if (!value()) return false;
      ws();
      if (i < s.size() && s[i] == ',') { ++i; continue; }
      if (i < s.size() && s[i] == '}') { ++i; return true; }
      return false;
    }
  }
  bool array() {
    ++i;  // '['
    ws();
    if (i < s.size() && s[i] == ']') { ++i; return true; }
    while (true) {
      if (!value()) return false;
      ws();
      if (i < s.size() && s[i] == ',') { ++i; continue; }
      if (i < s.size() && s[i] == ']') { ++i; return true; }
      return false;
    }
  }
};
bool isValidJsonLd(std::string_view block) {
  JsonValidator v{trimView(block)};
  if (v.s.empty() || (v.s.front() != '{' && v.s.front() != '[')) return false;
  if (!v.value()) return false;
  v.ws();
  return v.i == v.s.size();
}
// Exact directive-token parsing for meta robots content. Tokens are
// comma/semicolon/whitespace separated; the directive name is the part
// before any ':' value, so "max-image-preview:none" is not "none" and
// "noindexfoo" is not "noindex". A "token:directive" prefix is honoured
// only for this crawler; other crawlers' prefixed directives are ignored.
void applyRobotsDirectives(const std::string& content, Extracted& ex) {
  std::string low = lower(content);
  for (std::size_t i = 0; i < low.size();) {
    while (i < low.size() &&
           (low[i] == ',' || low[i] == ';' ||
            std::isspace(static_cast<unsigned char>(low[i]))))
      ++i;
    std::size_t start = i;
    while (i < low.size() && low[i] != ',' && low[i] != ';' &&
           !std::isspace(static_cast<unsigned char>(low[i])))
      ++i;
    if (i == start) continue;
    // cppcheck-suppress stlcstrConstructor -- (data,len) view, not c_str()
    std::string_view token(low.data() + start, i - start);
    auto colon = token.find(':');
    std::string_view name =
        colon == std::string_view::npos ? token : token.substr(0, colon);
    if (name == "search-bot" && colon != std::string_view::npos) {
      token = token.substr(colon + 1);
      colon = token.find(':');
      name = colon == std::string_view::npos ? token : token.substr(0, colon);
    }
    if (name == "noindex" || name == "none") ex.noindex = true;
    if (name == "nofollow" || name == "none") ex.nofollow = true;
  }
}
std::string validLanguageTag(std::string_view raw) {
  std::string tag = lower(trimView(raw));
  // Accept BCP 47-ish tags (en, en-GB, zh-Hant, pt-BR) and keep the
  // primary subtag; reject anything with other characters or shape.
  if (tag.empty() || tag.size() > 35) return "";
  for (char c : tag)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') return "";
  auto dash = tag.find('-');
  std::string primary = dash == std::string::npos ? tag : tag.substr(0, dash);
  if (primary.size() < 2 || primary.size() > 3) return "";
  for (char c : primary)
    if (!std::isalpha(static_cast<unsigned char>(c))) return "";
  return primary;
}
}  // namespace

// ---------- HTML extraction: single-pass stack scanner ------------------
namespace {
enum FrameFlag : std::uint16_t {
  kHidden = 1u << 0,
  kBoilerplate = 1u << 1,
  kHead = 1u << 2,
  kTemplate = 1u << 3,
  kForeign = 1u << 4,
  kNoscript = 1u << 5,
  kSelect = 1u << 6,
  kMain = 1u << 7,
  kArticle = 1u << 8,
  kInertLinks = 1u << 9,
  kDetailsClosed = 1u << 10,
  kSummaryUnhide = 1u << 11,
};
struct Frame {
  std::string name;
  std::uint32_t flags = 0;
  int boilerplateBaseline = 0;  // for <main>: boilerplate depth outside it
};
struct Extractor {
  std::string_view html;
  Extracted ex;
  std::string textAll, textMain;
  std::vector<Frame> stack;
  std::unordered_map<std::string, int> openCounts;
  std::size_t overflowDepth = 0;
  int hidden = 0, boilerplate = 0, head = 0, templ = 0, foreign = 0;
  int noscript = 0, select = 0, mainDepth = 0, article = 0;
  int inertLinks = 0, detailsClosed = 0;
  std::vector<int> mainBaselines;
  struct Anchor {
    bool active = false;
    bool collect = false;
    std::string href;
    std::string text;
    std::size_t frameDepth = 0;
  } anchor;

  bool pageTextVisible() const {
    return hidden == 0 && templ == 0 && foreign == 0 && noscript == 0 &&
           select == 0 && boilerplate == 0 && head == 0;
  }
  bool mainTextVisible() const {
    // A <main> inside boilerplate still holds the page's main content,
    // but boilerplate inside the <main> (its own nav/aside/form) is
    // still boilerplate: only the depth outside <main> is overridden.
    return mainDepth > 0 && !mainBaselines.empty() &&
           boilerplate <= mainBaselines.back() && hidden == 0 &&
           templ == 0 && foreign == 0 && noscript == 0 && select == 0;
  }
  bool anchorTextVisible() const {
    return anchor.active && anchor.collect && hidden == 0 && templ == 0 &&
           foreign == 0 && noscript == 0 && select == 0;
  }
  bool linkCollectAllowed() const {
    return hidden == 0 && templ == 0 && foreign == 0 && noscript == 0 &&
           select == 0 && inertLinks == 0;
  }
  bool metaAllowed() const { return templ == 0 && foreign == 0 && select == 0; }

  void appendDecoded(std::string_view decoded) {
    if (pageTextVisible()) textAll += decoded;
    if (mainTextVisible()) textMain += decoded;
    if (anchorTextVisible() && anchor.text.size() < 1000) {
      std::size_t room = 1000 - anchor.text.size();
      anchor.text.append(decoded.substr(0, room));
    }
  }
  void appendRawText(std::string_view chunk) {
    if (!pageTextVisible() && !mainTextVisible() && !anchorTextVisible())
      return;
    // Entities are decoded per text chunk, never across a tag boundary.
    appendDecoded(decodeEntitiesView(chunk));
  }
  void appendSeparator() {
    if (pageTextVisible()) textAll += "\n\n";
    if (mainTextVisible()) textMain += "\n\n";
    if (anchorTextVisible()) anchor.text += ' ';
  }

  void adjust(const Frame& f, int delta) {
    if (f.flags & kHidden) hidden += delta;
    if (f.flags & kBoilerplate) boilerplate += delta;
    if (f.flags & kHead) head += delta;
    if (f.flags & kTemplate) templ += delta;
    if (f.flags & kForeign) foreign += delta;
    if (f.flags & kNoscript) noscript += delta;
    if (f.flags & kSelect) select += delta;
    if (f.flags & kMain) mainDepth += delta;
    if (f.flags & kArticle) article += delta;
    if (f.flags & kInertLinks) inertLinks += delta;
    if (f.flags & kDetailsClosed) detailsClosed += delta;
    if (f.flags & kSummaryUnhide) hidden -= delta;
  }
  void finalizeAnchor() {
    if (!anchor.active) return;
    if (anchor.collect && !anchor.href.empty() && ex.links.size() < 10000)
      ex.links.push_back(
          {anchor.href, collapseWs(anchor.text, false)});
    anchor = Anchor{};
  }
  void pushFrame(const Tag& tag, std::uint32_t flags) {
    if (stack.size() >= 4096) { ++overflowDepth; return; }
    stack.push_back({tag.name, flags, boilerplate});
    if (flags & kMain) mainBaselines.push_back(boilerplate);
    ++openCounts[tag.name];
    adjust(stack.back(), +1);
  }
  void popFrame() {
    Frame f = std::move(stack.back());
    stack.pop_back();
    if (f.flags & kMain) mainBaselines.pop_back();
    if (--openCounts[f.name] <= 0) openCounts.erase(f.name);
    adjust(f, -1);
    if (anchor.active && stack.size() < anchor.frameDepth) finalizeAnchor();
  }
  // Pop frames down to and including stack[index].
  void popTo(std::size_t index) {
    while (stack.size() > index) popFrame();
  }
  // Close the nearest open element with one of `names`, unless a boundary
  // element is nearer. The search is bounded so pathological nesting with
  // many unmatched end tags cannot go quadratic.
  bool closeImplied(std::initializer_list<const char*> names,
                    std::initializer_list<const char*> boundaries = {}) {
    bool anyOpen = false;
    for (const char* n : names)
      if (openCounts.count(n)) anyOpen = true;
    if (!anyOpen) return false;  // common case: nothing to close
    std::size_t searched = 0;
    for (std::size_t idx = stack.size(); idx-- > 0 && searched < 256;
         ++searched) {
      for (const char* n : names)
        if (stack[idx].name == n) { popTo(idx); return true; }
      for (const char* b : boundaries)
        if (stack[idx].name == b) return false;
    }
    return false;
  }
  void closeMatching(const std::string& name) {
    if (overflowDepth > 0) { --overflowDepth; return; }
    if (!openCounts.count(name)) return;
    std::size_t searched = 0;
    for (std::size_t idx = stack.size(); idx-- > 0 && searched < 512;
         ++searched) {
      if (stack[idx].name == name) { popTo(idx); return; }
    }
    // Match is deeper than the search bound: leave the subtree open
    // (fail closed for text/links; meta directives are still honoured).
  }

  void processMeta(const Tag& tag) {
    if (!metaAllowed()) return;
    std::string name = lower(trimView(attrOr(tag, "name", 128)));
    std::string prop = lower(trimView(attrOr(tag, "property", 128)));
    std::string content = attrOr(tag, "content");
    if (name == "description" && ex.description.empty())
      ex.description = collapseWs(content, false);
    if (prop.rfind("og:", 0) == 0 && ex.openGraph.size() < 50 &&
        !ex.openGraph.count(prop))
      ex.openGraph[prop] = collapseWs(content, false);
    if (name == "robots" || name == "search-bot") {
      // Generic plus this crawler's token only; other crawlers'
      // directives (googlebot, bingbot, ...) do not apply to us.
      if (ex.metaRobots.size() < 4096) {
        if (!ex.metaRobots.empty()) ex.metaRobots += ",";
        ex.metaRobots += lower(trimView(content));
        truncateUtf8(ex.metaRobots, 4096);
      }
      applyRobotsDirectives(content, ex);
    }
    if (ex.language.empty() &&
        (name == "language" ||
         iequals(trimView(attrOr(tag, "http-equiv", 128)),
                 "content-language"))) {
      std::string first = trim(content.substr(0, content.find_first_of(",;")));
      ex.language = validLanguageTag(first);
    }
  }
  void processVoid(const Tag& tag) {
    const std::string& n = tag.name;
    if (n == "meta") {
      processMeta(tag);
    } else if (n == "base") {
      if (metaAllowed() && ex.baseHref.empty())
        ex.baseHref = trim(attrOr(tag, "href"));
    } else if (n == "link") {
      if (metaAllowed() && relHas(tag, "canonical") && ex.canonical.empty())
        ex.canonical = trim(attrOr(tag, "href"));
    } else if (n == "br") {
      appendDecoded("\n");
    } else if (n == "hr") {
      appendSeparator();
    } else if (n == "img" || n == "area") {
      std::string alt = trim(attrOr(tag, "alt", 1000));
      if (n == "area") {
        std::string href = trim(attrOr(tag, "href"));
        if (!href.empty() && linkCollectAllowed() && !relHas(tag, "nofollow") &&
            !relHas(tag, "ugc") && !relHas(tag, "sponsored") &&
            ex.links.size() < 10000)
          ex.links.push_back({href, collapseWs(alt, false)});
      } else if (!alt.empty() && !isHiddenTag(tag)) {
        appendDecoded(" " + alt + " ");
      }
    }
    // input/source/track/col/param/embed/wbr carry no extractable text.
  }
  void startAnchor(const Tag& tag) {
    finalizeAnchor();  // a new <a> implicitly closes any open one
    closeImplied({"a"});
    anchor.active = true;
    anchor.href = trim(attrOr(tag, "href"));
    // Per-link rel=nofollow (and ugc/sponsored): the Link struct has no
    // rel field, so such links are excluded from the link list entirely.
    // Their anchor text is still page text.
    anchor.collect = !anchor.href.empty() && linkCollectAllowed() &&
                     !relHas(tag, "nofollow") && !relHas(tag, "ugc") &&
                     !relHas(tag, "sponsored");
  }
  // Find the appropriate end tag for a raw-text/RCDATA element: "</name"
  // followed by whitespace, '/', '>' or end of input. Nested opening
  // tags inside the content are just text, so the first appropriate end
  // tag closes the element (no depth counting).
  std::size_t findRawEnd(const std::string& name, std::size_t from) const {
    std::string needle = "</" + name;
    std::size_t pos = from;
    while (true) {
      auto found = findTagI(html, needle, pos, html.size());
      if (found == std::string_view::npos) return found;
      std::size_t after = found + needle.size();
      if (after >= html.size() || html[after] == '>' || html[after] == '/' ||
          std::isspace(static_cast<unsigned char>(html[after])))
        return found;
      pos = found + 1;
    }
  }
};
}  // namespace

Extracted extractHtml(const std::string& rawHtml, const std::string& charsetHint) {
  std::string decoded = decodeToUtf8(rawHtml, charsetHint);
  Extractor st;
  st.html = decoded;
  std::string_view html = st.html;
  std::size_t i = 0;
  static const std::unordered_set<std::string_view> kRawText = {
      "script", "style", "textarea", "title", "xmp", "iframe", "noembed",
      "noframes"};
  static const std::unordered_set<std::string_view> kPClosers = {
      "address", "article", "aside", "blockquote", "details", "div", "dl",
      "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2",
      "h3", "h4", "h5", "h6", "header", "hgroup", "hr", "main", "menu",
      "nav", "ol", "p", "pre", "section", "table", "ul"};
  static const std::unordered_set<std::string_view> kHeadAllowed = {
      "html", "head", "title", "meta", "link", "base", "script", "style",
      "noscript", "template"};

  while (i < html.size()) {
    if (html[i] != '<') {
      auto j = html.find('<', i);
      if (j == std::string_view::npos) j = html.size();
      st.appendRawText(html.substr(i, j - i));
      i = j;
      continue;
    }
    // Comments: content is never text, links or directives.
    if (html.compare(i, 4, "<!--") == 0) {
      if (html.compare(i, 5, "<!-->") == 0) { i += 5; continue; }
      if (html.compare(i, 6, "<!--->") == 0) { i += 6; continue; }
      // Single scan for the first "-->" or "--!>": searching for both
      // separately would rescan the rest of the document for whichever
      // terminator is absent, once per comment.
      std::size_t pos = i + 4;
      bool terminated = false;
      while (true) {
        auto dash = html.find("--", pos);
        if (dash == std::string_view::npos) break;
        if (html.compare(dash, 3, "-->") == 0) {
          i = dash + 3;
          terminated = true;
          break;
        }
        if (html.compare(dash, 4, "--!>") == 0) {
          i = dash + 4;
          terminated = true;
          break;
        }
        pos = dash + 1;
      }
      if (!terminated) break;  // unterminated comment swallows the rest
      continue;
    }
    if (html.compare(i, 9, "<![CDATA[") == 0 && st.foreign > 0) {
      auto end = html.find("]]>", i + 9);
      if (end == std::string_view::npos) break;
      i = end + 3;
      continue;
    }
    // Doctype and bogus comments (<!...>, <?...>, </ x>, <![CDATA[ in
    // HTML content) run to the first '>'.
    if (html.compare(i, 2, "<!") == 0 || html.compare(i, 2, "<?") == 0 ||
        (html.compare(i, 2, "</") == 0 &&
         (i + 2 >= html.size() ||
          !std::isalpha(static_cast<unsigned char>(html[i + 2]))))) {
      if (html.compare(i, 3, "</>") == 0) { i += 3; continue; }
      auto end = html.find('>', i);
      if (end == std::string_view::npos) break;
      i = end + 1;
      continue;
    }
    Tag tag;
    TagParse parsed = parseTag(html, i, tag);
    if (parsed == TagParse::kNotTag) {
      st.appendRawText("<");
      ++i;
      continue;
    }
    if (parsed == TagParse::kIncomplete) break;  // rest is an unfinished tag
    i = tag.end;

    if (tag.closing) {
      if (isVoidElement(tag.name)) continue;
      // A raw-text end tag is normally consumed with its element; one
      // that reaches here is stray, unless the element was pushed as a
      // generic frame inside foreign content (svg <title> etc.).
      if (kRawText.count(std::string_view(tag.name)) && !st.openCounts.count(tag.name))
        continue;
      bool wasBlock = isBlockTag(tag.name);
      st.closeMatching(tag.name);
      if (tag.name == "a") st.finalizeAnchor();
      if (wasBlock) st.appendSeparator();
      continue;
    }

    const std::string& name = tag.name;
    // Content that cannot live in <head> implicitly closes it, so an
    // unclosed head cannot suppress the whole body. Template/noscript/
    // foreign content inside head is exempt.
    if (st.head > 0 && st.templ == 0 && st.foreign == 0 &&
        st.noscript == 0 && !kHeadAllowed.count(std::string_view(name)))
      st.closeImplied({"head"});
    // Implied end tags for the common malformed-nesting cases, so e.g.
    // "<p hidden>x<p>visible" does not hide the second paragraph.
    if (kPClosers.count(std::string_view(name)))
      st.closeImplied({"p"},
                      {"article", "aside", "main", "nav", "section",
                       "table", "td", "th", "button", "select", "template",
                       "svg", "math"});
    if (name == "li") st.closeImplied({"li"}, {"ul", "ol", "menu"});
    if (name == "dt" || name == "dd") st.closeImplied({"dt", "dd"}, {"dl"});
    if (name == "tr") st.closeImplied({"tr"}, {"table"});
    if (name == "td" || name == "th")
      st.closeImplied({"td", "th"}, {"tr", "table"});
    if (name == "thead" || name == "tbody" || name == "tfoot")
      st.closeImplied({"thead", "tbody", "tfoot", "tr"}, {"table"});
    if (name == "option") st.closeImplied({"option"});
    if (name == "optgroup") st.closeImplied({"option", "optgroup"});
    if (name == "button") st.closeImplied({"button"});
    if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' &&
        name[1] <= '6' && !st.stack.empty() &&
        st.stack.back().name.size() == 2 && st.stack.back().name[0] == 'h')
      st.popFrame();

    if (name == "plaintext") {
      st.appendRawText(html.substr(i));
      break;
    }
    // Raw-text / RCDATA elements. The self-closing flag is ignored here
    // (<script/> still swallows everything up to </script>).
    if (kRawText.count(std::string_view(name)) && st.foreign == 0) {
      auto end = st.findRawEnd(name, i);
      std::string_view content =
          html.substr(i, (end == std::string_view::npos ? html.size() : end) - i);
      if (name == "script") {
        std::string type = lower(trimView(attrOr(tag, "type", 128)));
        auto semi = type.find(';');
        if (semi != std::string::npos) type = trim(std::string_view(type).substr(0, semi));
        if (type == "application/ld+json" && st.hidden == 0 &&
            st.templ == 0 && st.noscript == 0 && st.select == 0 &&
            !isHiddenTag(tag) && st.ex.jsonLd.size() < 20 &&
            content.size() <= (256u << 10)) {
          std::string block = trim(content);
          if (isValidJsonLd(block)) st.ex.jsonLd.push_back(std::move(block));
          // Invalid JSON-LD is dropped, never stored verbatim.
        }
      } else if (name == "title") {
        if (st.ex.title.empty() && st.templ == 0 && st.select == 0) {
          st.ex.title =
              collapseWs(decodeEntitiesView(content.substr(0, 10000)), false);
          truncateUtf8(st.ex.title, 1000);
        }
      } else if (name == "xmp") {
        st.appendSeparator();
        st.appendDecoded(content);  // xmp content is literal visible text
        st.appendSeparator();
      }
      // style/textarea/iframe/noembed/noframes content is not page text.
      if (end == std::string_view::npos) break;
      Tag closeTag;
      i = parseTag(html, end, closeTag) == TagParse::kOk ? closeTag.end
                                                         : html.size();
      continue;
    }

    if (name == "html" && st.ex.language.empty()) {
      st.ex.language = validLanguageTag(attrOr(tag, "lang", 64));
      if (st.ex.language.empty())
        st.ex.language = validLanguageTag(attrOr(tag, "xml:lang", 64));
    }
    if (isVoidElement(name)) {
      st.processVoid(tag);
      continue;
    }
    // Foreign content honours self-closing; HTML content does not.
    if (tag.selfClosing && (st.foreign > 0 || name == "svg" || name == "math"))
      continue;
    if ((name == "html" || name == "body") && st.openCounts.count(name))
      continue;  // duplicate html/body start tags are ignored
    if (name == "form" && st.openCounts.count("form"))
      continue;  // nested form start tag is ignored by HTML parsers

    if (name == "a" && st.foreign == 0 && st.templ == 0) st.startAnchor(tag);
    if (isBlockTag(name)) st.appendSeparator();

    std::uint32_t flags = 0;
    if (isHiddenTag(tag)) flags |= kHidden;
    if (hasAttr(tag, "inert")) flags |= kInertLinks;
    if (isBoilerplateTag(name)) flags |= kBoilerplate;
    // A header/footer inside an article/section is that article's own
    // heading/colophon, not site boilerplate.
    if ((name == "header" || name == "footer") && st.article == 0)
      flags |= kBoilerplate;
    if (name == "head") flags |= kHead;
    if (name == "template") flags |= kTemplate;
    if (name == "svg" || name == "math") flags |= kForeign;
    if (name == "noscript") flags |= kNoscript;
    if (name == "select") flags |= kSelect;
    if (name == "main") flags |= kMain;
    if (name == "article" || name == "section") flags |= kArticle;
    if (name == "details" && !hasAttr(tag, "open"))
      flags |= kHidden | kDetailsClosed;
    if (name == "summary" && st.detailsClosed > 0) flags |= kSummaryUnhide;
    st.pushFrame(tag, flags);
    if (name == "a") st.anchor.frameDepth = st.stack.size();
  }
  st.finalizeAnchor();

  Extracted& ex = st.ex;
  std::string mainText = collapseWs(st.textMain, true);
  std::string allText = collapseWs(st.textAll, true);
  // Prefer <main> when it is substantial, or when it holds more than
  // the non-boilerplate text does (a <main> nested in boilerplate).
  ex.text = (mainText.size() >= 200 || mainText.size() > allText.size())
                ? std::move(mainText)
                : std::move(allText);
  truncateUtf8(ex.text, 2000000);
  ex.title = sanitiseUtf8(ex.title);
  ex.description = sanitiseUtf8(ex.description);
  truncateUtf8(ex.description, 1000);
  if (ex.description.empty()) {
    auto it = ex.openGraph.find("og:description");
    if (it != ex.openGraph.end()) ex.description = it->second;
  }
  for (auto& [k, v] : ex.openGraph) v = sanitiseUtf8(v);
  if (ex.language.empty()) ex.language = detectLanguage(ex.text);
  return ex;
}
// SHA-256 (FIPS 180-4), streaming over the input without copying it.
std::string sha256Hex(const std::string& data) {
  static const uint32_t K[64] = {
      0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
      0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
      0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
      0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
      0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
      0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
      0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
      0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
  uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                   0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  auto block = [&](const unsigned char* msg) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(msg[std::size_t(i) * 4]) << 24) |
             (uint32_t(msg[std::size_t(i) * 4 + 1]) << 16) |
             (uint32_t(msg[std::size_t(i) * 4 + 2]) << 8) |
             uint32_t(msg[std::size_t(i) * 4 + 3]);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e,6)^rotr(e,11)^rotr(e,25);
      uint32_t ch = (e&f)^(~e&g);
      uint32_t t1 = hh+S1+ch+K[i]+w[i];
      uint32_t S0 = rotr(a,2)^rotr(a,13)^rotr(a,22);
      uint32_t mj = (a&b)^(a&c)^(b&c);
      uint32_t t2 = S0+mj;
      hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
  };
  const auto* bytes = reinterpret_cast<const unsigned char*>(data.data());
  std::size_t full = data.size() / 64 * 64;
  for (std::size_t off = 0; off < full; off += 64) block(bytes + off);
  unsigned char tail[128] = {0};
  std::size_t rem = data.size() - full;
  std::memcpy(tail, bytes + full, rem);
  tail[rem] = 0x80;
  std::size_t tailLen = rem < 56 ? 64 : 128;
  std::uint64_t bits = std::uint64_t(data.size()) * 8;
  for (int i = 0; i < 8; ++i) tail[tailLen - 1 - std::size_t(i)] =
        static_cast<unsigned char>(bits >> (i * 8));
  block(tail);
  if (tailLen == 128) block(tail + 64);
  const char* hex = "0123456789abcdef";
  std::string out;
  for (uint32_t v : h)
    for (int i = 7; i >= 0; --i) out += hex[(v >> (i * 4)) & 0xf];
  return out;
}

// ---------- Unicode tokenisation, SimHash and language detection -------
// Tokens are built from decoded code points, not ASCII bytes: Cyrillic,
// Greek, Arabic, Hebrew, Indic and other scripts form word tokens, and
// scripts written without spaces (Han, kana, Thai, Lao, Khmer, Myanmar)
// form character bigrams. Previously every non-Latin document hashed to
// simhash 0 and detected as no language.
namespace {
enum class Script : std::uint8_t {
  kOther, kLatin, kGreek, kCyrillic, kArmenian, kHebrew, kArabic,
  kSyriac, kThaana, kDevanagari, kBengali, kGurmukhi, kGujarati, kOriya,
  kTamil, kTelugu, kKannada, kMalayalam, kSinhala, kThai, kLao,
  kTibetan, kMyanmar, kGeorgian, kHangul, kEthiopic, kCherokee,
  kMongolian, kKhmer, kHan, kHiragana, kKatakana, kBopomofo, kYi
};
Script scriptOf(std::uint32_t cp) {
  struct Range { std::uint32_t lo, hi; Script script; };
  static const Range kRanges[] = {
      {0x41, 0x5A, Script::kLatin}, {0x61, 0x7A, Script::kLatin},
      {0xAA, 0xAA, Script::kLatin}, {0xBA, 0xBA, Script::kLatin},
      {0xC0, 0xFF, Script::kLatin}, {0x100, 0x24F, Script::kLatin},
      {0x1E00, 0x1EFF, Script::kLatin}, {0x2C60, 0x2C7F, Script::kLatin},
      {0xA720, 0xA7FF, Script::kLatin}, {0xAB30, 0xAB6F, Script::kLatin},
      {0xFF21, 0xFF3A, Script::kLatin}, {0xFF41, 0xFF5A, Script::kLatin},
      {0x370, 0x3FF, Script::kGreek}, {0x1F00, 0x1FFF, Script::kGreek},
      {0x400, 0x4FF, Script::kCyrillic}, {0x500, 0x52F, Script::kCyrillic},
      {0x1C80, 0x1C8F, Script::kCyrillic}, {0xA640, 0xA69F, Script::kCyrillic},
      {0x530, 0x58F, Script::kArmenian}, {0xFB13, 0xFB17, Script::kArmenian},
      {0x590, 0x5FF, Script::kHebrew}, {0xFB1D, 0xFB4F, Script::kHebrew},
      {0x600, 0x6FF, Script::kArabic}, {0x750, 0x77F, Script::kArabic},
      {0x8A0, 0x8FF, Script::kArabic}, {0xFB50, 0xFDFF, Script::kArabic},
      {0xFE70, 0xFEFF, Script::kArabic},
      {0x700, 0x74F, Script::kSyriac}, {0x780, 0x7BF, Script::kThaana},
      {0x900, 0x97F, Script::kDevanagari}, {0xA8E0, 0xA8FF, Script::kDevanagari},
      {0x980, 0x9FF, Script::kBengali}, {0xA00, 0xA7F, Script::kGurmukhi},
      {0xA80, 0xAFF, Script::kGujarati}, {0xB00, 0xB7F, Script::kOriya},
      {0xB80, 0xBFF, Script::kTamil}, {0xC00, 0xC7F, Script::kTelugu},
      {0xC80, 0xCFF, Script::kKannada}, {0xD00, 0xD7F, Script::kMalayalam},
      {0xD80, 0xDFF, Script::kSinhala}, {0xE00, 0xE7F, Script::kThai},
      {0xE80, 0xEFF, Script::kLao}, {0xF00, 0xFFF, Script::kTibetan},
      {0x1000, 0x109F, Script::kMyanmar}, {0x10A0, 0x10FF, Script::kGeorgian},
      {0x1C90, 0x1CBF, Script::kGeorgian}, {0x2D00, 0x2D2F, Script::kGeorgian},
      {0x1100, 0x11FF, Script::kHangul}, {0x3130, 0x318F, Script::kHangul},
      {0xAC00, 0xD7AF, Script::kHangul}, {0xA960, 0xA97F, Script::kHangul},
      {0xD7B0, 0xD7FF, Script::kHangul},
      {0x1200, 0x137F, Script::kEthiopic}, {0x1380, 0x139F, Script::kEthiopic},
      {0x2D80, 0x2DDF, Script::kEthiopic},
      {0x13A0, 0x13FF, Script::kCherokee}, {0xAB70, 0xABBF, Script::kCherokee},
      {0x1800, 0x18AF, Script::kMongolian}, {0x1780, 0x17FF, Script::kKhmer},
      {0x3400, 0x4DBF, Script::kHan}, {0x4E00, 0x9FFF, Script::kHan},
      {0xF900, 0xFAFF, Script::kHan}, {0x20000, 0x2FA1F, Script::kHan},
      {0x3040, 0x309F, Script::kHiragana}, {0x30A0, 0x30FF, Script::kKatakana},
      {0x31F0, 0x31FF, Script::kKatakana}, {0xFF66, 0xFF9D, Script::kKatakana},
      {0x3100, 0x312F, Script::kBopomofo}, {0x31A0, 0x31BF, Script::kBopomofo},
      {0xA000, 0xA48F, Script::kYi}};
  for (const auto& r : kRanges)
    if (cp >= r.lo && cp <= r.hi) return r.script;
  return Script::kOther;
}
bool isDigitCp(std::uint32_t cp) {
  return (cp >= '0' && cp <= '9') || (cp >= 0x660 && cp <= 0x669) ||
         (cp >= 0x6F0 && cp <= 0x6F9) || (cp >= 0x7C0 && cp <= 0x7C9) ||
         (cp >= 0x966 && cp <= 0x96F) || (cp >= 0x9E6 && cp <= 0x9EF) ||
         (cp >= 0xA66 && cp <= 0xA6F) || (cp >= 0xAE6 && cp <= 0xAEF) ||
         (cp >= 0xB66 && cp <= 0xB6F) || (cp >= 0xBE6 && cp <= 0xBEF) ||
         (cp >= 0xC66 && cp <= 0xC6F) || (cp >= 0xCE6 && cp <= 0xCEF) ||
         (cp >= 0xD66 && cp <= 0xD6F) || (cp >= 0xDE6 && cp <= 0xDEF) ||
         (cp >= 0xE50 && cp <= 0xE59) || (cp >= 0xED0 && cp <= 0xED9) ||
         (cp >= 0xF20 && cp <= 0xF29) || (cp >= 0x1040 && cp <= 0x1049) ||
         (cp >= 0x17E0 && cp <= 0x17E9) || (cp >= 0x1810 && cp <= 0x1819) ||
         (cp >= 0x1946 && cp <= 0x194F) || (cp >= 0x19D0 && cp <= 0x19D9) ||
         (cp >= 0xFF10 && cp <= 0xFF19);
}
bool isMarkCp(std::uint32_t cp) {
  return (cp >= 0x300 && cp <= 0x36F) || (cp >= 0x483 && cp <= 0x489) ||
         (cp >= 0x591 && cp <= 0x5BD) || cp == 0x5BF ||
         (cp >= 0x610 && cp <= 0x61A) || (cp >= 0x64B && cp <= 0x65F) ||
         cp == 0x670 || (cp >= 0x6D6 && cp <= 0x6DC) ||
         (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF) ||
         (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F);
}
bool isLetterCp(std::uint32_t cp) {
  if (cp == 0xD7 || cp == 0xF7) return false;  // multiplication/division
  if (isDigitCp(cp) || isMarkCp(cp)) return false;
  return scriptOf(cp) != Script::kOther;
}
// Simple Unicode lower-casing for the scripts we tokenise. Full case
// folding (ß, ligatures) is out of scope; final sigma folds to sigma.
std::uint32_t lowerCp(std::uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z') return cp + 32;
  if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 32;
  if (cp >= 0x100 && cp <= 0x12F) return cp + (cp % 2 == 0 ? 1 : 0);
  if (cp >= 0x132 && cp <= 0x137) return cp + (cp % 2 == 0 ? 1 : 0);
  if (cp >= 0x139 && cp <= 0x148) return cp + (cp % 2 == 1 ? 1 : 0);
  if (cp >= 0x14A && cp <= 0x177) return cp + (cp % 2 == 0 ? 1 : 0);
  if (cp == 0x178) return 0xFF;
  if (cp >= 0x179 && cp <= 0x17E) return cp + (cp % 2 == 1 ? 1 : 0);
  if (cp == 0x130) return 'i';  // İ: dotless fold is close enough to tokenise
  if (cp >= 0x391 && cp <= 0x3A1) return cp + 32;
  if (cp >= 0x3A3 && cp <= 0x3AB) return cp + 32;
  if (cp == 0x3C2) return 0x3C3;
  if (cp >= 0x400 && cp <= 0x40F) return cp + 80;
  if (cp >= 0x410 && cp <= 0x42F) return cp + 32;
  if (cp >= 0x460 && cp <= 0x481) return cp + (cp % 2 == 0 ? 1 : 0);
  if (cp >= 0x531 && cp <= 0x556) return cp + 48;          // Armenian
  if (cp >= 0x10A0 && cp <= 0x10C5) return cp + 48;        // Georgian
  if (cp >= 0x1C90 && cp <= 0x1CBA) return cp - 0x1C90 + 0x10D0;
  if (cp >= 0xFF21 && cp <= 0xFF3A) return cp + 32;        // fullwidth
  if (cp >= 0x10400 && cp <= 0x10427) return cp + 40;      // Deseret
  return cp;
}
std::vector<std::uint32_t> decodeCodePoints(std::string_view s) {
  std::vector<std::uint32_t> out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    std::uint32_t cp = 0;
    i += decodeUtf8At(s, i, cp);
    out.push_back(cp);
  }
  return out;
}
bool isNoSpaceScript(Script s) {
  return s == Script::kHan || s == Script::kHiragana ||
         s == Script::kKatakana || s == Script::kBopomofo ||
         s == Script::kYi || s == Script::kThai || s == Script::kLao ||
         s == Script::kKhmer || s == Script::kMyanmar ||
         s == Script::kTibetan;
}
struct Token {
  std::string text;  // normalised UTF-8
  int codePoints = 0;
  bool bigram = false;
  bool hasDigit = false;
};
// Emit word tokens for spaced scripts and character bigrams for
// no-space scripts. Hangul words also emit bigrams when asked (SimHash),
// which makes near-duplicates robust to word-boundary changes.
template <typename Emit>
void tokenise(const std::vector<std::uint32_t>& cps, bool hangulBigrams,
              Emit&& emit) {
  std::string word;
  int wordCps = 0;
  bool wordDigit = false;
  bool wordHangul = false;
  std::vector<std::uint32_t> run;  // no-space script run
  Script runScript = Script::kOther;
  auto flushWord = [&] {
    if (wordCps > 0) {
      emit(Token{word, wordCps, false, wordDigit});
      if (hangulBigrams && wordHangul && wordCps > 3) {
        auto wps = decodeCodePoints(word);
        for (std::size_t k = 0; k + 1 < wps.size(); ++k) {
          std::string bg;
          appendUtf8(bg, wps[k]);
          appendUtf8(bg, wps[k + 1]);
          emit(Token{bg, 2, true, false});
        }
      }
    }
    word.clear();
    wordCps = 0;
    wordDigit = false;
    wordHangul = false;
  };
  auto flushRun = [&] {
    if (run.size() == 1) {
      std::string t;
      appendUtf8(t, run[0]);
      emit(Token{t, 1, true, false});
    } else {
      for (std::size_t k = 0; k + 1 < run.size(); ++k) {
        std::string bg;
        appendUtf8(bg, run[k]);
        appendUtf8(bg, run[k + 1]);
        emit(Token{bg, 2, true, false});
      }
    }
    run.clear();
    runScript = Script::kOther;
  };
  for (std::size_t idx = 0; idx < cps.size(); ++idx) {
    std::uint32_t cp = cps[idx];
    Script script = scriptOf(cp);
    bool letter = isLetterCp(cp);
    if (letter && isNoSpaceScript(script)) {
      flushWord();
      // Han+kana form one Japanese run; other no-space scripts break
      // runs at script boundaries.
      bool cjk = script == Script::kHan || script == Script::kHiragana ||
                 script == Script::kKatakana || script == Script::kBopomofo;
      bool runCjk = runScript == Script::kHan ||
                    runScript == Script::kHiragana ||
                    runScript == Script::kKatakana ||
                    runScript == Script::kBopomofo;
      if (!run.empty() && !(cjk && runCjk) && script != runScript) flushRun();
      runScript = script;
      run.push_back(lowerCp(cp));
      continue;
    }
    if (!run.empty()) flushRun();
    if (letter || isDigitCp(cp) ||
        (wordCps > 0 && (isMarkCp(cp) || cp == 0x200C || cp == 0x200D)) ||
        (wordCps > 0 && (cp == '\'' || cp == 0x2019) &&
         idx + 1 < cps.size() && isLetterCp(cps[idx + 1]))) {
      if (script == Script::kHangul) wordHangul = true;
      if (isDigitCp(cp)) wordDigit = true;
      appendUtf8(word, lowerCp(cp));
      ++wordCps;
      if (wordCps >= 64) flushWord();  // bound token size
    } else {
      flushWord();
    }
  }
  flushWord();
  flushRun();
}
}  // namespace

// 64-bit SimHash over Unicode word/bigram tokens for near-duplicate
// detection: pages whose simhashes differ in only a few bits are
// near-duplicates, in any script.
std::uint64_t simhash64(const std::string& text) {
  std::int64_t weights[64] = {0};
  auto cps = decodeCodePoints(text);
  std::size_t tokens = 0;
  tokenise(cps, true, [&](const Token& tok) {
    if (tokens >= 250000) return;
    if (!tok.bigram && tok.codePoints < 3 &&
        !(tok.hasDigit && tok.codePoints >= 2))
      return;
    ++tokens;
    std::uint64_t hash = 1469598103934665603ULL;  // FNV-1a
    for (unsigned char c : tok.text) { hash ^= c; hash *= 1099511628211ULL; }
    for (int i = 0; i < 64; ++i) weights[i] += (hash >> i) & 1 ? 1 : -1;
  });
  std::uint64_t out = 0;
  for (int i = 0; i < 64; ++i)
    if (weights[i] > 0) out |= 1ULL << i;
  return out;
}

namespace {
// Stopwords by language, inverted once into word -> languages so scoring
// is one hash lookup per token.
const std::unordered_map<std::string, std::vector<std::string>>&
stopwordIndex() {
  static const std::map<std::string, std::vector<std::string>> kStop = {
      {"en", {"the", "and", "of", "to", "in", "is", "you", "that", "it",
              "for", "on", "are", "with", "as", "this", "by", "an", "be",
              "or", "not", "from", "at", "we", "can", "have", "will"}},
      {"de", {"der", "die", "und", "in", "den", "von", "zu", "mit", "sich",
              "des", "auf", "für", "ist", "im", "dem", "nicht", "ein",
              "eine", "als", "auch", "es", "an", "werden", "aus", "er",
              "hat", "dass", "sie", "nach", "wird", "bei"}},
      {"fr", {"le", "la", "de", "des", "et", "les", "pour", "que", "dans",
              "qui", "sur", "plus", "pas", "ce", "au", "aux", "il", "ne",
              "se", "sont", "avec", "par", "une", "est", "vous", "nous"}},
      {"es", {"el", "la", "de", "que", "los", "del", "las", "por", "con",
              "una", "para", "es", "en", "se", "no", "su", "al", "lo",
              "como", "más", "pero", "sus", "le", "ya", "este"}},
      {"nl", {"de", "het", "een", "van", "ik", "te", "dat", "die", "in",
              "is", "op", "aan", "met", "voor", "zijn", "er", "maar", "om",
              "door", "ook", "als", "bij", "nog", "tot", "uit"}},
      {"it", {"il", "di", "che", "e", "la", "per", "un", "in", "con",
              "del", "sono", "le", "si", "dei", "a", "da", "come", "lo",
              "ma", "anche", "gli", "ne", "una", "questo"}},
      {"pt", {"o", "a", "de", "que", "e", "do", "da", "em", "um", "para",
              "com", "não", "uma", "os", "no", "se", "na", "por", "mais",
              "as", "dos", "como", "mas", "foi", "ao"}},
      {"sv", {"och", "det", "att", "i", "en", "jag", "hon", "som", "han",
              "på", "den", "med", "var", "sig", "för", "så", "till", "är",
              "men", "ett", "om", "hade", "de", "av", "icke"}},
      {"da", {"og", "i", "jeg", "det", "at", "en", "den", "til", "er",
              "som", "på", "de", "med", "han", "af", "for", "ikke", "der",
              "var", "mig", "sig", "men", "et", "have"}},
      {"no", {"og", "i", "jeg", "det", "at", "en", "den", "til", "er",
              "som", "på", "de", "med", "han", "av", "for", "ikke", "der",
              "var", "meg", "seg", "men", "et", "ha"}},
      {"fi", {"ja", "on", "ei", "että", "se", "kun", "niin", "kuin",
              "mutta", "ovat", "oli", "hän", "mitä", "minä", "tämä", "jos",
              "vain", "myös", "sen", "joka", "tai", "emme"}},
      {"pl", {"i", "w", "nie", "to", "się", "na", "z", "do", "tak", "jak",
              "ale", "o", "po", "jest", "co", "za", "od", "dla", "przez",
              "być", "tym", "jego", "jej", "który"}},
      {"cs", {"a", "v", "se", "na", "je", "to", "že", "s", "z", "do",
              "jak", "ale", "po", "o", "k", "by", "i", "u", "pro", "za",
              "který", "byl", "jsou", "nebo", "při"}},
      {"sk", {"a", "v", "sa", "na", "je", "to", "že", "s", "z", "do",
              "ako", "ale", "po", "o", "k", "by", "i", "u", "pre", "za",
              "ktorý", "bol", "sú", "alebo", "pri"}},
      {"hu", {"a", "az", "és", "hogy", "nem", "van", "volt", "meg", "el",
              "is", "de", "mint", "egy", "azt", "csak", "nagyon", "kell",
              "ahol", "amely", "vagy", "már", "még"}},
      {"ro", {"și", "în", "de", "la", "un", "o", "pe", "cu", "este", "nu",
              "că", "din", "pentru", "mai", "dar", "care", "prin", "sau",
              "după", "acest", "fost", "sunt", "lui"}},
      {"tr", {"bir", "ve", "bu", "da", "de", "ne", "çok", "için", "gibi",
              "daha", "en", "hiç", "kadar", "sonra", "önce", "olarak",
              "ile", "ama", "ise", "ya", "hem", "şey"}},
      {"id", {"dan", "yang", "di", "ini", "dengan", "untuk", "tidak",
              "dari", "dalam", "akan", "pada", "juga", "saya", "ke",
              "adalah", "itu", "atau", "anda", "bisa", "ada"}},
      {"vi", {"và", "của", "là", "trong", "cho", "không", "có", "một",
              "người", "này", "được", "các", "để", "với", "như", "đã",
              "từ", "khi", "về", "theo", "những"}},
      {"ca", {"i", "de", "que", "el", "la", "els", "les", "un", "una",
              "en", "per", "amb", "no", "és", "del", "al", "com", "més",
              "però", "aquest", "seva", "també"}},
      {"hr", {"i", "u", "je", "na", "se", "da", "su", "za", "od", "s",
              "a", "do", "kao", "ali", "po", "o", "k", "bi", "ili", "ne",
              "sam", "što", "koji", "bio"}},
      {"lt", {"ir", "į", "yra", "kad", "su", "iš", "ant", "tai", "kaip",
              "bet", "po", "už", "per", "apie", "buvo", "jis", "ji",
              "kuris", "ar", "ne", "nuo"}},
      {"lv", {"un", "ir", "nav", "ar", "no", "par", "uz", "kas", "bet",
              "kā", "pēc", "pie", "bija", "viņš", "viņa", "kurš", "vai",
              "ne", "līdz", "tika"}},
      {"et", {"ja", "on", "ei", "et", "see", "kui", "nii", "kuid", "ole",
              "oli", "ta", "mis", "ma", "kõik", "ka", "aga", "seda",
              "kes", "või", "ju", "ära"}},
      {"is", {"og", "í", "að", "það", "er", "sem", "á", "ekki", "til",
              "um", "með", "hann", "var", "en", "þegar", "þeir", "eða",
              "vera", "fyrir", "þetta", "frá"}},
      {"ru", {"в", "и", "не", "на", "я", "быть", "он", "с", "что", "а",
              "по", "это", "она", "этот", "к", "но", "они", "мы", "как",
              "из", "у", "который", "то", "за", "свой"}},
      {"uk", {"в", "і", "не", "на", "я", "що", "з", "до", "як", "але",
              "по", "це", "вона", "цей", "у", "та", "вони", "ми", "із",
              "який", "за", "свій", "від", "для", "його"}},
      {"bg", {"в", "и", "не", "на", "е", "се", "че", "с", "за", "от",
              "до", "като", "но", "по", "това", "той", "тя", "те", "ние",
              "как", "из", "у", "който", "то"}},
      {"sr", {"у", "и", "не", "на", "је", "се", "да", "с", "за", "од",
              "до", "као", "али", "по", "то", "он", "она", "они", "ми",
              "како", "из", "који", "што", "а"}},
      {"mk", {"во", "и", "не", "на", "е", "се", "да", "со", "за", "од",
              "до", "како", "но", "по", "тоа", "тој", "таа", "тие", "ние",
              "како", "из", "кој", "што", "а"}},
      {"be", {"ў", "і", "не", "на", "я", "што", "з", "да", "як", "але",
              "па", "гэта", "яна", "гэты", "у", "та", "яны", "мы", "з",
              "які", "за", "свой", "ад", "для"}},
      {"el", {"και", "το", "η", "ο", "να", "είναι", "με", "για", "από",
              "που", "δεν", "σε", "στο", "στη", "τα", "των", "του",
              "την", "θα", "ως", "ή", "αυτό"}},
      {"ar", {"في", "من", "إلى", "على", "أن", "ما", "لا", "هذا", "مع",
              "عن", "هو", "هي", "كان", "بعد", "قبل", "عند", "لدى", "بين",
              "غير", "أي", "كل", "لم", "لن"}},
      {"fa", {"و", "در", "به", "از", "که", "این", "را", "با", "است",
              "برای", "آن", "یک", "می", "شود", "شد", "خواهد", "بود",
              "نیز", "هم", "تا", "بر", "یا"}},
      {"ur", {"اور", "میں", "کے", "کی", "کا", "ہے", "سے", "کو", "نے",
              "پر", "بھی", "یہ", "وہ", "ایک", "ہیں", "تھا", "کر", "جو",
              "اس", "لیے", "بعد", "قبل"}},
      {"he", {"של", "את", "על", "לא", "הוא", "היא", "עם", "זה", "כי",
              "גם", "אבל", "או", "אם", "כל", "מה", "אין", "יש", "היה",
              "אחרי", "לפני", "בין", "אשר"}},
      {"hi", {"है", "के", "में", "और", "का", "की", "को", "से", "पर",
              "यह", "वह", "एक", "हैं", "था", "कर", "जो", "इस", "लिए",
              "बाद", "पहले", "भी", "नहीं", "हो"}},
      {"mr", {"आहे", "च्या", "मध्ये", "आणि", "चा", "ची", "ला", "पासून",
              "वर", "हे", "ते", "एक", "आहेत", "होता", "करून", "जे",
              "या", "साठी", "नंतर", "आधी", "ही", "नाही"}},
      {"ne", {"छ", "को", "मा", "र", "का", "की", "लाई", "बाट", "माथि",
              "यो", "त्यो", "एक", "छन्", "थियो", "गरेर", "जो", "यस",
              "लागि", "पछि", "अघि", "पनि", "होइन"}}};
  static const std::unordered_map<std::string, std::vector<std::string>>
      kIndex = [] {
        std::unordered_map<std::string, std::vector<std::string>> idx;
        for (const auto& [lang, words] : kStop)
          for (const auto& w : words) idx[w].push_back(lang);
        return idx;
      }();
  return kIndex;
}
std::string bestOf(const std::map<std::string, int>& score,
                   std::initializer_list<const char*> langs,
                   const char* fallback) {
  std::string best = fallback;
  int bestScore = 1;  // need at least 2 stopword hits to override fallback
  for (const char* lang : langs) {
    auto it = score.find(lang);
    if (it != score.end() && it->second > bestScore) {
      bestScore = it->second;
      best = lang;
    }
  }
  return best;
}
}  // namespace

// Language guess: script detection first (Han/kana/Hangul/Cyrillic/
// Arabic/Hebrew/Greek/Indic/Thai/...), then stopword frequency for
// languages sharing a script, with diacritic hints for Latin scripts.
// Heuristic only; returns "" when there is too little evidence.
std::string detectLanguage(const std::string& text) {
  auto cps = decodeCodePoints(text);
  std::map<Script, int> scriptCount;
  int totalLetters = 0;
  std::map<std::string, int> score;
  auto bonus = [&](const char* lang, int points) {
    if (score[lang] < 12) score[lang] += points;
  };
  for (std::uint32_t cp : cps) {
    if (!isLetterCp(cp)) continue;
    ++totalLetters;
    ++scriptCount[scriptOf(cp)];
    std::uint32_t lo = lowerCp(cp);
    // Distinctive-letter hints (capped per language by bonus()).
    if ((lo >= 0x1EA0 && lo <= 0x1EF9) || lo == 0x111 || lo == 0x1A1 ||
        lo == 0x1B0) bonus("vi", 2);
    else if (lo == 0x142 || lo == 0x17C || lo == 0x17A) bonus("pl", 2);
    else if (lo == 0x159 || lo == 0x16F || lo == 0x11B) bonus("cs", 2);
    else if (lo == 0x131 || lo == 0x15F || lo == 0x11F) bonus("tr", 2);
    else if (lo == 0x219 || lo == 0x21B) bonus("ro", 2);
    else if (lo == 0x151 || lo == 0x171) bonus("hu", 2);
    else if (lo == 0x101 || lo == 0x113 || lo == 0x12B || lo == 0x16B ||
             lo == 0x123 || lo == 0x137 || lo == 0x13C || lo == 0x146)
      bonus("lv", 2);
    else if (lo == 0x105 || lo == 0x119 || lo == 0x117 || lo == 0x12F ||
             lo == 0x173) bonus("lt", 2);
    else if (lo == 0xF5) bonus("et", 2);
    else if (lo == 0xFE || lo == 0xF0) bonus("is", 2);
    else if (lo == 0x175 || lo == 0x177) bonus("cy", 2);
    else if (lo == 0xDF) bonus("de", 1);
    else if (lo == 0xE3 || lo == 0xF5) bonus("pt", 1);
    else if (lo == 0xF1) bonus("es", 1);
  }
  if (totalLetters < 10) return "";
  int wordTokens = 0;
  tokenise(cps, false, [&](const Token& tok) {
    if (tok.bigram) return;
    ++wordTokens;
    auto it = stopwordIndex().find(tok.text);
    if (it != stopwordIndex().end())
      for (const auto& lang : it->second) ++score[lang];
  });
  auto count = [&](Script s) {
    auto it = scriptCount.find(s);
    return it == scriptCount.end() ? 0 : it->second;
  };
  int kana = count(Script::kHiragana) + count(Script::kKatakana);
  int han = count(Script::kHan);
  if (kana >= 10 && han + kana >= totalLetters / 2) return "ja";
  if (count(Script::kHangul) >= 10 &&
      count(Script::kHangul) * 2 >= totalLetters)
    return "ko";
  // Dominant non-Latin script decides, with sub-decisions where a script
  // serves several languages.
  Script dominant = Script::kOther;
  int dominantCount = 0;
  for (const auto& [script, n] : scriptCount) {
    if (script == Script::kLatin || script == Script::kOther) continue;
    if (n > dominantCount) { dominantCount = n; dominant = script; }
  }
  if (dominantCount >= 10 &&
      (dominantCount * 2 >= totalLetters ||
       (dominantCount >= 20 && dominantCount * 5 >= totalLetters * 2))) {
    switch (dominant) {
      case Script::kHan: return "zh";
      case Script::kHiragana: case Script::kKatakana: return "ja";
      case Script::kHangul: return "ko";
      case Script::kThai: return "th";
      case Script::kLao: return "lo";
      case Script::kKhmer: return "km";
      case Script::kMyanmar: return "my";
      case Script::kTibetan: return "bo";
      case Script::kHebrew: return "he";
      case Script::kGreek: return "el";
      case Script::kArmenian: return "hy";
      case Script::kGeorgian: return "ka";
      case Script::kEthiopic: return "am";
      case Script::kSinhala: return "si";
      case Script::kMongolian: return "mn";
      case Script::kBengali: return "bn";
      case Script::kTamil: return "ta";
      case Script::kTelugu: return "te";
      case Script::kKannada: return "kn";
      case Script::kMalayalam: return "ml";
      case Script::kGujarati: return "gu";
      case Script::kGurmukhi: return "pa";
      case Script::kOriya: return "or";
      case Script::kSyriac: return "syr";
      case Script::kThaana: return "dv";
      case Script::kCherokee: return "chr";
      case Script::kBopomofo: return "zh";
      case Script::kYi: return "ii";
      case Script::kCyrillic: {
        // Letters unique to one Cyrillic language outweigh stopwords.
        std::map<std::string, int> specific;
        for (std::uint32_t cp : cps) {
          std::uint32_t lo = lowerCp(cp);
          if (lo == 0x456 || lo == 0x457 || lo == 0x454 || lo == 0x491)
            specific["uk"] += 2;
          else if (lo == 0x44B || lo == 0x44D || lo == 0x451)
            specific["ru"] += 2;
          else if (lo == 0x452 || lo == 0x45B || lo == 0x45F ||
                   lo == 0x459 || lo == 0x45A)
            specific["sr"] += 2;
          else if (lo == 0x453 || lo == 0x45C || lo == 0x455)
            specific["mk"] += 2;
          else if (lo == 0x45E)
            specific["be"] += 2;
        }
        std::string byLetter =
            bestOf(specific, {"uk", "ru", "sr", "mk", "be"}, "");
        if (!byLetter.empty()) return byLetter;
        return bestOf(score, {"ru", "uk", "bg", "sr", "mk", "be"}, "ru");
      }
      case Script::kArabic: {
        std::map<std::string, int> specific;
        for (std::uint32_t cp : cps) {
          if (cp == 0x67E || cp == 0x686 || cp == 0x6AF || cp == 0x698)
            specific["fa"] += 2;  // also used in Urdu
          if (cp == 0x679 || cp == 0x688 || cp == 0x691 || cp == 0x6D2 ||
              cp == 0x6BE || cp == 0x6C1)
            specific["ur"] += 3;
          if (cp == 0x67C || cp == 0x67D || cp == 0x681 || cp == 0x6CD)
            specific["ps"] += 3;
        }
        std::string byLetter = bestOf(specific, {"ur", "ps", "fa"}, "");
        if (byLetter == "ur" || byLetter == "ps") return byLetter;
        return bestOf(score, {"ar", "fa", "ur"}, "ar");
      }
      case Script::kDevanagari:
        return bestOf(score, {"hi", "mr", "ne"}, "hi");
      default:
        break;
    }
  }
  // Latin (or mixed) script: stopword frequency with a margin, so a tie
  // or near-tie is reported as unknown rather than guessed.
  if (wordTokens < 12) return "";
  std::string best;
  int bestScore = 0, secondScore = 0;
  for (const auto& [lang, s] : score) {
    if (s > bestScore) { secondScore = bestScore; bestScore = s; best = lang; }
    else if (s > secondScore) secondScore = s;
  }
  if (bestScore < 3 || bestScore <= secondScore) return "";
  if (secondScore >= 3 && bestScore < secondScore + 2) return "";
  return best;
}
std::string jsonEscape(const std::string& s) {
  std::string clean = sanitiseUtf8(s);
  std::string out;
  out.reserve(clean.size() + 8);
  for (unsigned char c : clean) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof buf, "\\u%04x", c); out += buf; }
        else out += char(c);
    }
  }
  return out;
}
}  // namespace searchbot
