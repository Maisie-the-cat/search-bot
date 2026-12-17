// SPDX-License-Identifier: GPL-3.0-only
// Robust HTML scanner. No Lexbor/gumbo dependency is assumed (neither is
// commonly packaged with dev headers); instead the scanner parses tags and
// attributes properly: quoted '>' inside attribute values, exact attribute
// names (data-href is not href), comments, raw-text elements
// (script/style/textarea/template/noscript/svg/math), hidden and boilerplate
// subtrees (nav/header/footer/aside/form), <base href>, canonical and
// meta-robots directives. It is not a full HTML5 tree builder: severely
// malformed nesting is handled best-effort, which is documented in README.
#include "searchbot/searchbot.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iconv.h>
#include <unordered_map>

namespace searchbot {
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static std::string trim(const std::string& s) {
  auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  auto b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}
static void appendUtf8(std::string& out, std::uint32_t cp) {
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
// Validate UTF-8, replacing invalid sequences with U+FFFD so stored text and
// JSON output are always well-formed.
std::string sanitiseUtf8(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  std::size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) { out += char(c); ++i; continue; }
    int len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3
              : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
    bool ok = len > 0 && i + std::size_t(len) <= s.size();
    std::uint32_t cp = len ? (c & (0x7F >> len)) : 0;
    for (int k = 1; ok && k < len; ++k) {
      unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) ok = false;
      else cp = (cp << 6) | (cc & 0x3F);
    }
    if (ok) {
      std::uint32_t minCp = len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
      if (cp < minCp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) ok = false;
    }
    if (!ok) { appendUtf8(out, 0xFFFD); ++i; continue; }
    out.append(s, i, std::size_t(len));
    i += std::size_t(len);
  }
  return out;
}
static std::string convertWithIconv(const std::string& body, const std::string& charset) {
  iconv_t cd = iconv_open("UTF-8//IGNORE", charset.c_str());
  if (cd == reinterpret_cast<iconv_t>(-1)) return "";
  std::string out;
  out.resize(body.size() * 4 + 16);
  char* inPtr = const_cast<char*>(body.data());
  std::size_t inLeft = body.size();
  char* outPtr = out.data();
  std::size_t outLeft = out.size();
  std::size_t rc = iconv(cd, &inPtr, &inLeft, &outPtr, &outLeft);
  iconv_close(cd);
  if (rc == std::size_t(-1) && outPtr == out.data()) return "";
  out.resize(out.size() - outLeft);
  return out;
}
static std::string sniffMetaCharset(const std::string& body) {
  std::string head = lower(body.substr(0, 4096));
  auto p = head.find("charset");
  if (p == std::string::npos) return "";
  auto eq = head.find('=', p);
  if (eq == std::string::npos || eq - p > 32) return "";
  std::size_t i = eq + 1;
  while (i < head.size() && (head[i] == ' ' || head[i] == '"' || head[i] == '\'')) ++i;
  std::size_t start = i;
  while (i < head.size() &&
         (std::isalnum(static_cast<unsigned char>(head[i])) || head[i] == '-' || head[i] == '_'))
    ++i;
  return head.substr(start, i - start);
}
std::string decodeToUtf8(const std::string& body, const std::string& charsetHint) {
  if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
      static_cast<unsigned char>(body[1]) == 0xBB &&
      static_cast<unsigned char>(body[2]) == 0xBF)
    return sanitiseUtf8(body.substr(3));
  if (body.size() >= 2 && static_cast<unsigned char>(body[0]) == 0xFF &&
      static_cast<unsigned char>(body[1]) == 0xFE)
    return sanitiseUtf8(convertWithIconv(body.substr(2), "UTF-16LE"));
  if (body.size() >= 2 && static_cast<unsigned char>(body[0]) == 0xFE &&
      static_cast<unsigned char>(body[1]) == 0xFF)
    return sanitiseUtf8(convertWithIconv(body.substr(2), "UTF-16BE"));
  std::string charset = lower(trim(charsetHint));
  if (charset.empty()) charset = sniffMetaCharset(body);
  if (charset.empty() || charset == "utf-8" || charset == "utf8")
    return sanitiseUtf8(body);
  // Browsers treat these labels as windows-1252 (WHATWG encoding standard).
  if (charset == "iso-8859-1" || charset == "latin1" || charset == "us-ascii" ||
      charset == "ascii")
    charset = "windows-1252";
  std::string converted = convertWithIconv(body, charset);
  if (!converted.empty()) return sanitiseUtf8(converted);
  return sanitiseUtf8(convertWithIconv(body, "windows-1252"));
}
std::string decodeEntities(const std::string& s) {
  static const std::unordered_map<std::string, std::uint32_t> named = {
      {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
      {"nbsp", 0xA0}, {"copy", 0xA9}, {"reg", 0xAE}, {"trade", 0x2122},
      {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026},
      {"rsquo", 0x2019}, {"lsquo", 0x2018}, {"ldquo", 0x201C}, {"rdquo", 0x201D},
      {"laquo", 0xAB}, {"raquo", 0xBB}, {"deg", 0xB0}, {"plusmn", 0xB1},
      {"middot", 0xB7}, {"bull", 0x2022}, {"dagger", 0x2020}, {"permil", 0x2030},
      {"euro", 0x20AC}, {"pound", 0xA3}, {"yen", 0xA5}, {"cent", 0xA2},
      {"sect", 0xA7}, {"para", 0xB6}, {"micro", 0xB5}, {"times", 0xD7},
      {"divide", 0xF7}, {"minus", 0x2212}, {"le", 0x2264}, {"ge", 0x2265},
      {"ne", 0x2260}, {"asymp", 0x2248}, {"infin", 0x221E}, {"sum", 0x2211},
      {"prod", 0x220F}, {"radic", 0x221A}, {"alpha", 0x3B1}, {"beta", 0x3B2},
      {"gamma", 0x3B3}, {"delta", 0x3B4}, {"epsilon", 0x3B5}, {"lambda", 0x3BB},
      {"mu", 0x3BC}, {"pi", 0x3C0}, {"sigma", 0x3C3}, {"omega", 0x3C9},
      {"eacute", 0xE9}, {"egrave", 0xE8}, {"agrave", 0xE0}, {"ccedil", 0xE7},
      {"uuml", 0xFC}, {"ouml", 0xF6}, {"auml", 0xE4}, {"szlig", 0xDF},
      {"ntilde", 0xF1}, {"iexcl", 0xA1}, {"iquest", 0xBF}, {"check", 0x2713},
      {"cross", 0x2717}, {"star", 0x2605}, {"heart", 0x2665}, {"larr", 0x2190},
      {"rarr", 0x2192}, {"uarr", 0x2191}, {"darr", 0x2193}, {"harr", 0x2194}};
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] != '&') { out += s[i++]; continue; }
    auto semi = s.find(';', i);
    if (semi == std::string::npos || semi - i > 12 || semi == i + 1) {
      out += s[i++];
      continue;
    }
    std::string ent = s.substr(i + 1, semi - i - 1);
    auto it = named.find(lower(ent));
    if (it != named.end()) { appendUtf8(out, it->second); i = semi + 1; continue; }
    if (ent[0] == '#') {
      bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
      std::string digits = ent.substr(hex ? 2 : 1);
      bool valid = !digits.empty();
      std::uint64_t cp = 0;
      for (char c : digits) {
        int v = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (v < 0 || (!hex && v > 9)) { valid = false; break; }
        cp = cp * (hex ? 16 : 10) + std::uint64_t(v);
        if (cp > 0x110000) { valid = false; break; }
      }
      if (valid) {
        appendUtf8(out, std::uint32_t(cp));
        i = semi + 1;
        continue;
      }
    }
    out += s[i++];  // unknown entity: keep literally
  }
  return out;
}
static std::string collapseWs(const std::string& s, bool keepParagraphs) {
  std::string out;
  out.reserve(s.size());
  bool ws = true;
  int newlines = 0;
  for (char c : s) {
    if (c == '\n') { ++newlines; ws = true; continue; }
    if (std::isspace(static_cast<unsigned char>(c))) { ws = true; continue; }
    if (!out.empty() && ws) {
      if (keepParagraphs && newlines >= 2) out += "\n\n";
      else out += ' ';
    }
    newlines = 0;
    ws = false;
    out += c;
  }
  return out;
}
namespace {
struct Tag {
  std::string name;  // lower-case, no slash
  bool closing = false;
  bool selfClosing = false;
  std::unordered_map<std::string, std::string> attrs;
  std::size_t end = 0;  // index just past '>'
};
// Parse a tag starting at html[pos] == '<'. Returns false for text like "< 3".
bool parseTag(const std::string& html, std::size_t pos, Tag& tag) {
  std::size_t i = pos + 1;
  tag = Tag{};
  if (i < html.size() && html[i] == '/') { tag.closing = true; ++i; }
  if (i >= html.size() || !std::isalpha(static_cast<unsigned char>(html[i]))) return false;
  std::size_t nameStart = i;
  while (i < html.size() &&
         (std::isalnum(static_cast<unsigned char>(html[i])) || html[i] == '-'))
    ++i;
  tag.name = lower(html.substr(nameStart, i - nameStart));
  while (i < html.size()) {
    while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i]))) ++i;
    if (i >= html.size()) return false;
    if (html[i] == '>') { tag.end = i + 1; return true; }
    if (html[i] == '/' && i + 1 < html.size() && html[i + 1] == '>') {
      tag.selfClosing = true;
      tag.end = i + 2;
      return true;
    }
    if (html[i] == '/') { ++i; continue; }
    std::size_t attrStart = i;
    while (i < html.size() && !std::isspace(static_cast<unsigned char>(html[i])) &&
           html[i] != '=' && html[i] != '>' && html[i] != '/')
      ++i;
    std::string attrName = lower(html.substr(attrStart, i - attrStart));
    while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i]))) ++i;
    std::string value;
    if (i < html.size() && html[i] == '=') {
      ++i;
      while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i]))) ++i;
      if (i < html.size() && (html[i] == '"' || html[i] == '\'')) {
        char quote = html[i++];
        auto end = html.find(quote, i);
        if (end == std::string::npos) return false;
        value = html.substr(i, end - i);
        i = end + 1;
      } else {
        std::size_t vStart = i;
        while (i < html.size() && !std::isspace(static_cast<unsigned char>(html[i])) &&
               html[i] != '>')
          ++i;
        value = html.substr(vStart, i - vStart);
      }
    }
    if (!attrName.empty() && !tag.attrs.count(attrName))
      tag.attrs[attrName] = decodeEntities(value);
  }
  return false;
}
std::string attrOr(const Tag& tag, const std::string& name) {
  auto it = tag.attrs.find(name);
  return it == tag.attrs.end() ? "" : it->second;
}
bool isHidden(const Tag& tag) {
  if (tag.attrs.count("hidden")) return true;
  if (lower(attrOr(tag, "aria-hidden")) == "true") return true;
  std::string style = lower(attrOr(tag, "style"));
  style.erase(std::remove_if(style.begin(), style.end(),
                             [](unsigned char c) { return std::isspace(c); }),
              style.end());
  return style.find("display:none") != std::string::npos ||
         style.find("visibility:hidden") != std::string::npos;
}
bool isBoilerplate(const std::string& name) {
  static const std::set<std::string> kTags = {"nav", "header", "footer", "aside", "form"};
  return kTags.count(name) > 0;
}
bool isRawText(const std::string& name) {
  static const std::set<std::string> kTags = {
      "script", "style", "textarea", "template", "noscript", "svg", "math", "iframe"};
  return kTags.count(name) > 0;
}
bool isBlock(const std::string& name) {
  static const std::set<std::string> kTags = {
      "p", "div", "section", "article", "main", "li", "ul", "ol", "table", "tr",
      "blockquote", "pre", "figure", "figcaption", "h1", "h2", "h3", "h4", "h5", "h6"};
  return kTags.count(name) > 0;
}
}  // namespace

Extracted extractHtml(const std::string& rawHtml, const std::string& charsetHint) {
  std::string html = decodeToUtf8(rawHtml, charsetHint);
  std::string low = lower(html);
  Extracted ex;
  std::string textAll, textMain;
  int skipDepth = 0;       // raw-text / hidden / boilerplate subtree depth
  std::string skipName;
  int mainDepth = 0;
  std::size_t i = 0;
  auto appendText = [&](const std::string& chunk) {
    if (skipDepth > 0) return;
    textAll += chunk;
    if (mainDepth > 0) textMain += chunk;
  };
  while (i < html.size()) {
    if (html[i] != '<') {
      auto j = html.find('<', i);
      if (j == std::string::npos) j = html.size();
      appendText(html.substr(i, j - i));
      i = j;
      continue;
    }
    if (html.compare(i, 4, "<!--") == 0) {
      auto end = html.find("-->", i + 4);
      i = end == std::string::npos ? html.size() : end + 3;
      continue;
    }
    if (html.compare(i, 2, "<!") == 0 || html.compare(i, 2, "<?") == 0) {
      auto end = html.find('>', i);
      i = end == std::string::npos ? html.size() : end + 1;
      continue;
    }
    Tag tag;
    if (!parseTag(html, i, tag)) { appendText("<"); ++i; continue; }
    i = tag.end;
    if (skipDepth > 0) {
      if (tag.name == skipName) {
        if (tag.closing) --skipDepth;
        else if (!tag.selfClosing) ++skipDepth;
      }
      continue;
    }
    if (tag.closing) {
      if (tag.name == "main" && mainDepth > 0) --mainDepth;
      if (isBlock(tag.name)) appendText("\n\n");
      continue;
    }
    if (tag.name == "html" && ex.language.empty())
      ex.language = lower(trim(attrOr(tag, "lang"))).substr(0, 8);
    if (tag.name == "title") {
      auto end = low.find("</title", i);
      if (end != std::string::npos && ex.title.empty())
        ex.title = collapseWs(decodeEntities(html.substr(i, end - i)), false);
      i = end == std::string::npos ? html.size() : end;
      continue;
    }
    if (isRawText(tag.name) && !tag.selfClosing) {
      if (tag.name == "script" &&
          lower(attrOr(tag, "type")).find("ld+json") != std::string::npos &&
          ex.jsonLd.size() < 20) {
        auto end = low.find("</script", i);
        if (end != std::string::npos && end - i <= (256u << 10))
          ex.jsonLd.push_back(trim(html.substr(i, end - i)));
      }
      skipName = tag.name;
      skipDepth = 1;
      continue;
    }
    if ((isBoilerplate(tag.name) || isHidden(tag)) && !tag.selfClosing) {
      // Links inside boilerplate are still collected below only when the
      // subtree is skipped for text; navigation links matter for crawling,
      // so scan the subtree for anchors but not text.
      if (isBoilerplate(tag.name) && !isHidden(tag)) {
        std::size_t scan = i;
        int depth = 1;
        while (scan < html.size() && depth > 0) {
          auto lt = html.find('<', scan);
          if (lt == std::string::npos) break;
          Tag inner;
          if (!parseTag(html, lt, inner)) { scan = lt + 1; continue; }
          scan = inner.end;
          if (inner.name == tag.name) depth += inner.closing ? -1 : (inner.selfClosing ? 0 : 1);
          else if (inner.name == "a" && !inner.closing) {
            std::string href = attrOr(inner, "href");
            if (!href.empty() && ex.links.size() < 10000) ex.links.push_back({href, ""});
          }
        }
        i = scan;
        continue;
      }
      skipName = tag.name;
      skipDepth = 1;
      continue;
    }
    if (tag.name == "main" && !tag.selfClosing) ++mainDepth;
    if (tag.name == "meta") {
      std::string name = lower(attrOr(tag, "name"));
      std::string prop = lower(attrOr(tag, "property"));
      std::string content = attrOr(tag, "content");
      if (name == "description" && ex.description.empty()) ex.description = content;
      if (prop.rfind("og:", 0) == 0 && ex.openGraph.size() < 50)
        ex.openGraph[prop] = content;
      if (name == "robots" || name == "googlebot") {
        if (!ex.metaRobots.empty()) ex.metaRobots += ",";
        ex.metaRobots += lower(content);
      }
    } else if (tag.name == "base") {
      if (ex.baseHref.empty()) ex.baseHref = attrOr(tag, "href");
    } else if (tag.name == "link") {
      std::string rel = lower(attrOr(tag, "rel"));
      if (rel.find("canonical") != std::string::npos && ex.canonical.empty())
        ex.canonical = attrOr(tag, "href");
    } else if (tag.name == "a") {
      std::string href = attrOr(tag, "href");
      std::string anchor;
      auto end = low.find("</a", i);
      if (end != std::string::npos && end - i <= 8192) {
        std::string inner = html.substr(i, end - i);
        std::string plain;
        for (std::size_t k = 0; k < inner.size();) {
          if (inner[k] == '<') {
            Tag innerTag;
            if (parseTag(inner, k, innerTag)) { k = innerTag.end; continue; }
          }
          plain += inner[k++];
        }
        anchor = collapseWs(decodeEntities(plain), false);
      }
      if (!href.empty() && ex.links.size() < 10000) ex.links.push_back({href, anchor});
      appendText(" ");
    } else if (tag.name == "img") {
      std::string alt = trim(attrOr(tag, "alt"));
      if (!alt.empty()) appendText(" " + alt + " ");
    } else if (tag.name == "br") {
      appendText("\n");
    } else if (isBlock(tag.name)) {
      appendText("\n\n");
    }
  }
  std::string chosen = collapseWs(decodeEntities(textMain), true).size() >= 200
                           ? textMain
                           : textAll;
  ex.text = collapseWs(decodeEntities(chosen), true);
  ex.title = sanitiseUtf8(ex.title);
  ex.description = sanitiseUtf8(ex.description);
  if (ex.description.empty()) {
    auto it = ex.openGraph.find("og:description");
    if (it != ex.openGraph.end()) ex.description = it->second;
  }
  // Meta robots directives.
  std::string directives = ex.metaRobots;
  auto has = [&](const char* word) {
    return directives.find(word) != std::string::npos;
  };
  ex.noindex = has("noindex") || has("none");
  ex.nofollow = has("nofollow") || has("none");
  if (ex.language.empty()) ex.language = detectLanguage(ex.text);
  else {
    auto dash = ex.language.find('-');
    if (dash != std::string::npos) ex.language = ex.language.substr(0, dash);
  }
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
// 64-bit SimHash over word tokens for near-duplicate detection: pages whose
// simhashes differ in only a few bits are near-duplicates.
std::uint64_t simhash64(const std::string& text) {
  long weights[64] = {0};
  std::string token;
  auto flush = [&] {
    if (token.size() < 3) { token.clear(); return; }
    std::uint64_t hash = 1469598103934665603ULL;  // FNV-1a
    for (unsigned char c : token) { hash ^= c; hash *= 1099511628211ULL; }
    for (int i = 0; i < 64; ++i) weights[i] += (hash >> i) & 1 ? 1 : -1;
    token.clear();
  };
  for (unsigned char c : text) {
    if (std::isalnum(c)) token += char(std::tolower(c));
    else flush();
  }
  flush();
  std::uint64_t out = 0;
  for (int i = 0; i < 64; ++i)
    if (weights[i] > 0) out |= 1ULL << i;
  return out;
}
// Stopword-frequency language guess for a handful of European languages.
// Heuristic only; returns "" when there is too little evidence.
std::string detectLanguage(const std::string& text) {
  static const std::map<std::string, std::set<std::string>> kStop = {
      {"en", {"the", "and", "of", "to", "in", "is", "you", "that", "it", "for"}},
      {"de", {"der", "die", "und", "in", "den", "von", "zu", "mit", "sich", "des"}},
      {"fr", {"le", "la", "de", "des", "et", "les", "pour", "que", "dans", "qui"}},
      {"es", {"el", "la", "de", "que", "los", "del", "las", "por", "con", "una"}},
      {"nl", {"de", "het", "een", "van", "ik", "te", "dat", "die", "in", "is"}},
      {"it", {"il", "di", "che", "e", "la", "per", "un", "in", "con", "del"}},
      {"pt", {"o", "a", "de", "que", "e", "do", "da", "em", "um", "para"}}};
  std::map<std::string, int> score;
  std::string token;
  int tokens = 0;
  auto flush = [&] {
    if (token.empty()) return;
    ++tokens;
    for (const auto& [lang, words] : kStop)
      if (words.count(token)) score[lang]++;
    token.clear();
  };
  for (unsigned char c : text) {
    if (std::isalpha(c)) token += char(std::tolower(c));
    else flush();
  }
  flush();
  if (tokens < 20) return "";
  std::string best;
  int bestScore = 2;
  for (const auto& [lang, s] : score)
    if (s > bestScore) { bestScore = s; best = lang; }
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
