// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <cstdio>
#include <string>
using namespace searchbot;
static int failures = 0;
#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

int main() {
  // URL parsing / normalisation
  auto u = parseUrl("HTTPS://Example.COM:443/a/../b/./c?x=1#frag");
  CHECK(u && u->str() == "https://example.com/b/c?x=1");
  CHECK(!parseUrl("ftp://example.com/"));
  CHECK(!parseUrl("https://user:pass@example.com/"));
  CHECK(parseUrl("http://127.0.0.1:8080/")->origin() == "http://127.0.0.1:8080");
  auto base = parseUrl("https://example.com/dir/page.html");
  CHECK(resolveUrl(*base, "../other")->str() == "https://example.com/other");
  CHECK(resolveUrl(*base, "/abs")->str() == "https://example.com/abs");
  CHECK(resolveUrl(*base, "//cdn.example.com/x")->str() == "https://cdn.example.com/x");
  CHECK(!resolveUrl(*base, "mailto:a@example.com"));
  CHECK(!resolveUrl(*base, "#section"));
  // Domain approval: default deny, subdomains only when enabled
  CHECK(!hostApproved("example.com", {}, true));
  CHECK(hostApproved("example.com", {"example.com"}, false));
  CHECK(!hostApproved("www.example.com", {"example.com"}, false));
  CHECK(hostApproved("www.example.com", {"example.com"}, true));
  CHECK(!hostApproved("badexample.com", {"example.com"}, true));
  // Robots: longest match, Allow tie-break, wildcards, $, crawl-delay, sitemap
  Robots r = Robots::parse(
      "User-agent: *\nDisallow: /private/\nAllow: /private/public\n"
      "Disallow: /*.pdf$\nCrawl-delay: 5\n"
      "User-agent: search-bot\nDisallow: /only-us/\n"
      "Sitemap: https://example.com/sitemap.xml\n");
  CHECK(!r.allowed("otherbot", "/private/secret"));
  CHECK(r.allowed("otherbot", "/private/public/page"));
  CHECK(!r.allowed("otherbot", "/doc.pdf"));
  CHECK(r.allowed("otherbot", "/doc.pdf?dl=1"));
  CHECK(r.allowed("otherbot", "/index.html"));
  CHECK(!r.allowed("search-bot", "/only-us/x"));
  CHECK(r.allowed("search-bot", "/private/secret"));  // specific group replaces *
  CHECK(r.crawlDelay("otherbot") == std::optional<double>(5));
  CHECK(r.sitemaps.size() == 1);
  Robots unfetched;
  CHECK(!unfetched.allowed("search-bot", "/anything"));  // fail closed
  Robots allowAll;
  allowAll.fetched = true;
  allowAll.allowAll = true;
  CHECK(allowAll.allowed("search-bot", "/anything"));
  // Extraction
  Extracted ex = extractHtml(
      "<html><head><title> Fish &amp; Chips </title>"
      "<meta name=\"description\" content=\"Tasty\">"
      "<meta property=\"og:title\" content=\"OG Fish\">"
      "<script type=\"application/ld+json\">{\"@type\":\"Thing\"}</script>"
      "<style>.x{}</style></head><body><h1>Hello</h1>"
      "<script>var secret=1;</script>"
      "<p>Some <b>bold</b> text &copy; 2026</p>"
      "<a href=\"/menu\">Our menu</a> <a href=\"https://other.example/\">Else</a>"
      "</body></html>");
  CHECK(ex.title == "Fish & Chips");
  CHECK(ex.description == "Tasty");
  CHECK(ex.openGraph["og:title"] == "OG Fish");
  CHECK(ex.jsonLd.size() == 1);
  CHECK(ex.text.find("Hello") != std::string::npos);
  CHECK(ex.text.find("secret") == std::string::npos);
  CHECK(ex.links.size() == 2 && ex.links[0].href == "/menu" &&
        ex.links[0].anchor == "Our menu");
  // SHA-256 known answer
  CHECK(sha256Hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha256Hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  // JSON escaping of untrusted scraped text
  CHECK(jsonEscape("a\"b\\c\nd") == "a\\\"b\\\\c\\nd");
  if (failures) {
    std::fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  std::printf("all unit tests passed\n");
  return 0;
}
