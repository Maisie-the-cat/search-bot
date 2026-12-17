// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>

namespace searchbot {
static std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return s;
}
static std::string collapseWs(const std::string& s) {
  std::string out;
  bool ws = true;
  for (char c : s) {
    if (std::isspace((unsigned char)c)) { if (!ws) out += ' '; ws = true; }
    else { out += c; ws = false; }
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}
std::string decodeEntities(const std::string& s) {
  static const std::map<std::string, std::string> named = {
      {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""},
      {"apos", "'"}, {"nbsp", " "}, {"copy", "(c)"}, {"mdash", "-"},
      {"ndash", "-"}, {"hellip", "..."}, {"rsquo", "'"}, {"ldquo", "\""},
      {"rdquo", "\""}};
  std::string out;
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      auto semi = s.find(';', i);
      if (semi != std::string::npos && semi - i <= 10) {
        std::string ent = s.substr(i + 1, semi - i - 1);
        auto it = named.find(lower(ent));
        if (it != named.end()) { out += it->second; i = semi + 1; continue; }
        if (!ent.empty() && ent[0] == '#') {
          try {
            long cp = std::stol(ent.substr(1), nullptr,
                                ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? 16 : 10);
            if (cp > 0 && cp < 128) out += char(cp);
            else if (cp >= 128 && cp < 0x800) {
              out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F));
            } else if (cp >= 0x800 && cp < 0x10000) {
              out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F));
              out += char(0x80 | (cp & 0x3F));
            }
            i = semi + 1; continue;
          } catch (...) {}
        }
      }
    }
    out += s[i++];
  }
  return out;
}
static std::string attr(const std::string& tag, const std::string& name) {
  std::string low = lower(tag);
  std::size_t p = 0;
  while ((p = low.find(name, p)) != std::string::npos) {
    std::size_t q = p + name.size();
    while (q < tag.size() && std::isspace((unsigned char)tag[q])) ++q;
    if (q < tag.size() && tag[q] == '=') {
      ++q;
      while (q < tag.size() && std::isspace((unsigned char)tag[q])) ++q;
      if (q < tag.size() && (tag[q] == '"' || tag[q] == '\'')) {
        char quote = tag[q++];
        auto end = tag.find(quote, q);
        if (end != std::string::npos) return decodeEntities(tag.substr(q, end - q));
      } else {
        auto end = tag.find_first_of(" \t\r\n>", q);
        return decodeEntities(tag.substr(q, end - q));
      }
    }
    p += name.size();
  }
  return "";
}
Extracted extractHtml(const std::string& html) {
  Extracted ex;
  std::string low = lower(html);
  // Title
  auto t1 = low.find("<title");
  if (t1 != std::string::npos) {
    auto gt = low.find('>', t1);
    auto t2 = low.find("</title", gt);
    if (gt != std::string::npos && t2 != std::string::npos)
      ex.title = collapseWs(decodeEntities(html.substr(gt + 1, t2 - gt - 1)));
  }
  // Meta tags + JSON-LD + links, and visible text in one tag scan.
  std::string text;
  std::size_t i = 0;
  std::string skipUntil;  // script/style content
  while (i < html.size()) {
    if (html[i] != '<') {
      auto j = html.find('<', i);
      if (j == std::string::npos) j = html.size();
      if (skipUntil.empty()) text += html.substr(i, j - i);
      i = j;
      continue;
    }
    auto gt = html.find('>', i);
    if (gt == std::string::npos) break;
    std::string tag = html.substr(i, gt - i + 1);
    std::string ltag = lower(tag);
    if (!skipUntil.empty()) {
      if (ltag.rfind("</" + skipUntil, 0) == 0) skipUntil.clear();
      i = gt + 1;
      continue;
    }
    if (ltag.rfind("<script", 0) == 0) {
      if (lower(attr(tag, "type")).find("ld+json") != std::string::npos) {
        auto end = low.find("</script", gt);
        if (end != std::string::npos) ex.jsonLd.push_back(html.substr(gt + 1, end - gt - 1));
      }
      skipUntil = "script";
    } else if (ltag.rfind("<style", 0) == 0) {
      skipUntil = "style";
    } else if (ltag.rfind("<meta", 0) == 0) {
      std::string name = lower(attr(tag, "name"));
      std::string prop = lower(attr(tag, "property"));
      std::string content = attr(tag, "content");
      if (name == "description") ex.description = content;
      if (prop.rfind("og:", 0) == 0) ex.openGraph[prop] = content;
    } else if (ltag.rfind("<a ", 0) == 0 || ltag == "<a>") {
      std::string href = attr(tag, "href");
      auto end = low.find("</a", gt);
      std::string anchor;
      if (end != std::string::npos) {
        std::string inner = html.substr(gt + 1, end - gt - 1);
        std::string plain;
        for (std::size_t k = 0; k < inner.size();) {
          if (inner[k] == '<') {
            auto e = inner.find('>', k);
            if (e == std::string::npos) break;
            k = e + 1;
          } else plain += inner[k++];
        }
        anchor = collapseWs(decodeEntities(plain));
      }
      if (!href.empty()) ex.links.push_back({href, anchor});
      text += ' ';
    } else if (ltag.rfind("<p", 0) == 0 || ltag.rfind("<br", 0) == 0 ||
               ltag.rfind("<h", 0) == 0 || ltag.rfind("<li", 0) == 0 ||
               ltag.rfind("<div", 0) == 0) {
      text += '\n';
    }
    i = gt + 1;
  }
  ex.text = collapseWs(decodeEntities(text));
  if (ex.description.empty()) {
    auto it = ex.openGraph.find("og:description");
    if (it != ex.openGraph.end()) ex.description = it->second;
  }
  return ex;
}
// SHA-256 (FIPS 180-4), compact implementation for content hashing.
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
  std::string msg = data;
  uint64_t bits = uint64_t(data.size()) * 8;
  msg += char(0x80);
  while (msg.size() % 64 != 56) msg += char(0);
  for (int i = 7; i >= 0; --i) msg += char((bits >> (i * 8)) & 0xff);
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  for (std::size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(uint8_t(msg[off + i * 4])) << 24) |
             (uint32_t(uint8_t(msg[off + i * 4 + 1])) << 16) |
             (uint32_t(uint8_t(msg[off + i * 4 + 2])) << 8) |
             uint32_t(uint8_t(msg[off + i * 4 + 3]));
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
  }
  const char* hex = "0123456789abcdef";
  std::string out;
  for (uint32_t v : h)
    for (int i = 7; i >= 0; --i) out += hex[(v >> (i * 4)) & 0xf];
  return out;
}
std::string jsonEscape(const std::string& s) {
  std::string out;
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof buf, "\\u%04x", c); out += buf; }
        else out += char(c);
    }
  }
  return out;
}
}  // namespace searchbot
