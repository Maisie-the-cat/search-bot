// SPDX-License-Identifier: GPL-3.0-only
#include "searchbot/searchbot.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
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
  CHECK(!resolveUrl(*base, "javascript:alert(1)"));
  CHECK(!resolveUrl(*base, "data:text/html,hi"));
  CHECK(!resolveUrl(*base, "#section"));
  // Query with no path, trailing dot, percent normalisation, %2e dot segment
  CHECK(parseUrl("https://example.com?x=1")->str() == "https://example.com/?x=1");
  CHECK(parseUrl("https://example.com./a")->host == "example.com");
  CHECK(parseUrl("https://example.com/%7euser/%2e%2e/b")->str() ==
        "https://example.com/b");
  CHECK(parseUrl("https://example.com/a//b")->path == "/a//b");  // preserved
  CHECK(!parseUrl("https://example.com:80abc/"));
  CHECK(!parseUrl("https://example.com:0/"));
  CHECK(!parseUrl("https://exa mple.com/"));
  CHECK(!parseUrl("https://-bad.com/"));
  CHECK(!parseUrl("https://example..com/"));
  CHECK(!parseUrl("https://example.com/%zz"));
  CHECK(!parseUrl("https://example.com\\@evil.com/"));
  // IPv6 literals
  auto v6 = parseUrl("http://[2001:db8::1]:8080/x");
  CHECK(v6 && v6->host == "2001:db8::1" && v6->port == 8080);
  CHECK(v6 && v6->origin() == "http://[2001:db8::1]:8080");
  CHECK(parseUrl("http://[::1]/")->host == "::1");
  CHECK(!parseUrl("http://::1/"));  // bare IPv6 rejected
  // Domain approval + normalisation
  CHECK(!hostApproved("example.com", {}, true));
  CHECK(hostApproved("example.com", {"example.com"}, false));
  CHECK(!hostApproved("www.example.com", {"example.com"}, false));
  CHECK(hostApproved("www.example.com", {"example.com"}, true));
  CHECK(!hostApproved("badexample.com", {"example.com"}, true));
  CHECK(normaliseDomain("HTTPS://Example.COM./some/path") == "example.com");
  CHECK(normaliseDomain("Example.COM:8443") == "example.com");
  CHECK(normaliseDomain("not a domain") == "");
  // SSRF address classification
  CHECK(isPrivateOrReservedIp("127.0.0.1"));
  CHECK(isPrivateOrReservedIp("10.1.2.3"));
  CHECK(isPrivateOrReservedIp("172.16.0.1"));
  CHECK(!isPrivateOrReservedIp("172.32.0.1"));
  CHECK(isPrivateOrReservedIp("192.168.1.1"));
  CHECK(isPrivateOrReservedIp("169.254.169.254"));
  CHECK(isPrivateOrReservedIp("100.64.0.1"));
  CHECK(isPrivateOrReservedIp("0.0.0.0"));
  CHECK(isPrivateOrReservedIp("224.0.0.1"));
  CHECK(!isPrivateOrReservedIp("8.8.8.8"));
  CHECK(!isPrivateOrReservedIp("93.184.216.34"));
  CHECK(isPrivateOrReservedIp("::1"));
  CHECK(isPrivateOrReservedIp("fe80::1"));
  CHECK(isPrivateOrReservedIp("fd00::1"));
  CHECK(isPrivateOrReservedIp("::ffff:127.0.0.1"));
  CHECK(isPrivateOrReservedIp("::ffff:7f00:1"));
  CHECK(!isPrivateOrReservedIp("2606:4700:4700::1111"));
  CHECK(isPrivateOrReservedIp("not-an-ip"));  // fail closed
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
  // Repeated groups for the same agent merge.
  Robots merged = Robots::parse(
      "User-agent: search-bot\nDisallow: /a/\n"
      "User-agent: other\nDisallow: /b/\n"
      "User-agent: search-bot\nDisallow: /c/\nCrawl-delay: 3\n");
  CHECK(!merged.allowed("search-bot", "/a/x"));
  CHECK(!merged.allowed("search-bot", "/c/x"));
  CHECK(merged.allowed("search-bot", "/b/x"));
  CHECK(merged.crawlDelay("search-bot") == std::optional<double>(3));
  // Percent-encoded equivalence.
  Robots pct = Robots::parse("User-agent: *\nDisallow: /caf%C3%A9/\n");
  CHECK(!pct.allowed("x", "/caf%c3%a9/menu"));
  Robots disallowAll;
  disallowAll.fetched = true;
  disallowAll.disallowAll = true;
  CHECK(!disallowAll.allowed("search-bot", "/anything"));
  Robots unfetched;
  CHECK(!unfetched.allowed("search-bot", "/anything"));  // fail closed
  Robots allowAll;
  allowAll.fetched = true;
  allowAll.allowAll = true;
  CHECK(allowAll.allowed("search-bot", "/anything"));
  CHECK(robotsPatternMatch("/a/*/c", "/a/b/b/c"));
  CHECK(!robotsPatternMatch("/a/*/c$", "/a/b/c/d"));
  // Extraction
  Extracted ex = extractHtml(
      "<html lang=\"en-GB\"><head><title> Fish &amp; Chips </title>"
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
  CHECK(ex.language == "en");
  // Attribute parsing: data-href is not href, quoted '>', tab-separated attrs.
  Extracted attrs = extractHtml(
      "<a\tdata-href=\"/wrong\" href=\"/right\">x</a>"
      "<a\nhref='/single'>y</a>"
      "<p title=\"a > b\">visible</p>"
      "<!-- <a href=\"/commented\">c</a> -->"
      "<pre>preformatted</pre><header>site header</header>");
  CHECK(attrs.links.size() == 2 && attrs.links[0].href == "/right" &&
        attrs.links[1].href == "/single");
  CHECK(attrs.text.find("visible") != std::string::npos);
  CHECK(attrs.text.find("preformatted") != std::string::npos);
  CHECK(attrs.text.find("site header") == std::string::npos);  // boilerplate
  // base, canonical, meta robots, hidden, alt text
  Extracted meta = extractHtml(
      "<head><base href=\"https://example.com/sub/\">"
      "<link rel=\"canonical\" href=\"/canonical-page\">"
      "<meta name=\"robots\" content=\"noindex, nofollow\"></head>"
      "<body><p>shown</p><p hidden>hidden text</p>"
      "<p style=\"display: none\">invisible</p>"
      "<img src=\"x.png\" alt=\"a cat\"></body>");
  CHECK(meta.baseHref == "https://example.com/sub/");
  CHECK(meta.canonical == "/canonical-page");
  CHECK(meta.noindex && meta.nofollow);
  CHECK(meta.text.find("hidden text") == std::string::npos);
  CHECK(meta.text.find("invisible") == std::string::npos);
  CHECK(meta.text.find("a cat") != std::string::npos);
  // Entities: full Unicode range, surrogates replaced.
  CHECK(decodeEntities("&#x1F600;") == "\xF0\x9F\x98\x80");
  CHECK(decodeEntities("&#128512;") == "\xF0\x9F\x98\x80");
  CHECK(decodeEntities("&#xD800;") == "\xEF\xBF\xBD");
  CHECK(decodeEntities("&unknown;") == "&unknown;");
  // Charset conversion: windows-1252 smart quotes, meta charset, UTF-16 BOM.
  std::string latin = "<title>caf\xE9</title><p>\x93quote\x94</p>";
  Extracted lat = extractHtml(latin, "windows-1252");
  CHECK(lat.title == "caf\xC3\xA9");
  CHECK(lat.text.find("\xE2\x80\x9C") != std::string::npos);
  std::string metaCharset = "<meta charset=\"iso-8859-1\"><title>caf\xE9</title>";
  CHECK(extractHtml(metaCharset).title == "caf\xC3\xA9");
  std::string utf16 = "\xFF\xFE";
  for (char c : std::string("<title>Hi")) { utf16 += c; utf16 += '\0'; }
  CHECK(decodeToUtf8(utf16, "").find("Hi") != std::string::npos);
  // Invalid UTF-8 is sanitised, JSON escaping stays valid.
  CHECK(sanitiseUtf8("a\xFF""b") == "a\xEF\xBF\xBD""b");
  CHECK(jsonEscape("a\"b\\c\nd") == "a\\\"b\\\\c\\nd");
  CHECK(jsonEscape("\xFF") == "\xEF\xBF\xBD");
  // SHA-256 known answers (incl. multi-block tail path)
  CHECK(sha256Hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha256Hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256Hex(std::string(100000, 'a')) ==
        "6d1cf22d7cc09b085dfc25ee1a1f3ae0265804c607bc2074ad253bcc82fd81ee");
  // SimHash near-duplicates differ in few bits.
  std::string docA = "the quick brown fox jumps over the lazy dog near the river bank";
  std::string docB = "the quick brown fox jumps over the lazy dog near the river side";
  std::uint64_t diff = simhash64(docA) ^ simhash64(docB);
  CHECK(__builtin_popcountll(diff) <= 16);
  CHECK(simhash64(docA) == simhash64(docA));
  // Language detection
  CHECK(detectLanguage(
            "the quick brown fox and the lazy dog are in the garden with "
            "the cat and the bird for the whole of the day") == "en");
  CHECK(detectLanguage("short") == "");
  // Strict numeric / boolean parsing
  long n = 0;
  CHECK(parseLongStrict("42", 0, 100, n) && n == 42);
  CHECK(!parseLongStrict("10abc", 0, 100, n));
  CHECK(!parseLongStrict("-1", 0, 100, n));
  CHECK(!parseLongStrict("", 0, 100, n));
  CHECK(!parseLongStrict("999999999999999999", 0, 100, n));
  bool b = false;
  CHECK(parseBoolStrict("true", b) && b);
  CHECK(parseBoolStrict("NO", b) && !b);
  CHECK(!parseBoolStrict("maybe", b));
  // Retry-After: delta-seconds and HTTP-date.
  CHECK(parseRetryAfter("120") == 120);
  CHECK(parseRetryAfter("nonsense") == -1);
  long dateWait = parseRetryAfter("Wed, 01 Jan 2031 00:00:00 GMT");
  CHECK(dateWait > 0);
  // Config: strict values, duplicate scalars, comments inside URLs.
  {
    const char* path = "/tmp/searchbot-test-config.txt";
    {
      std::ofstream f(path);
      f << "# comment\napproved_domains = Example.COM, example.org\n"
        << "seeds = https://example.com/a?x=1,2#frag\n"
        << "max_pages = 10 # inline comment\nallow_subdomains = yes\n";
    }
    Config cfg;
    std::string error;
    CHECK(cfg.loadFile(path, error));
    CHECK(cfg.approvedDomains.count("example.com"));
    CHECK(cfg.seeds.size() == 1 && cfg.seeds[0] == "https://example.com/a?x=1,2#frag");
    CHECK(cfg.maxPages == 10 && cfg.allowSubdomains);
  }
  {
    const char* path = "/tmp/searchbot-test-config2.txt";
    std::ofstream f(path);
    f << "max_pages = 10\nmax_pages = 20\n";
    f.close();
    Config cfg;
    std::string error;
    CHECK(!cfg.loadFile(path, error));  // duplicate scalar
  }
  {
    const char* path = "/tmp/searchbot-test-config3.txt";
    std::ofstream f(path);
    f << "timeout_seconds = 0\n";
    f.close();
    Config cfg;
    std::string error;
    CHECK(!cfg.loadFile(path, error));  // zero timeout rejected
  }
  {
    const char* path = "/tmp/searchbot-test-config4.txt";
    std::ofstream f(path);
    f << "max_pages = -5\n";
    f.close();
    Config cfg;
    std::string error;
    CHECK(!cfg.loadFile(path, error));  // no unsigned wrap
  }

  // Crawler search-API validation: {query} is required and the key is
  // never sent over plain http to a non-loopback host. Neither case may
  // attempt a fetch (example.com is never contacted).
  {
    struct FakeStore : Store {
      std::map<std::string, std::pair<std::string, std::string>> validators;
      bool open(std::string&) override { return true; }
      SaveOutcome savePage(const PageRecord&, std::string&) override {
        return {true, false};
      }
      bool saveFetchOk = true;
      bool saveFetch(const std::string&, long, const std::string&) override {
        return saveFetchOk;
      }
      std::map<std::string, std::pair<std::string, std::string>>
      loadValidators() override {
        return validators;
      }
      bool search(const std::string&, std::size_t, std::vector<SearchHit>&,
                  std::string&) override {
        return true;
      }
    };
    setenv("SEARCH_API_KEY", "test-key", 1);
    {
      FakeStore store;
      Config cfg;
      cfg.approvedDomains = {"example.com"};
      cfg.searchQueries = {"fixture"};
      cfg.searchApiUrl = "https://api.example.com/search";  // no {query}
      Crawler crawler(cfg, store);
      CrawlStats stats = crawler.run();
      CHECK(stats.errors == 1 && stats.fetched == 0);
    }
    {
      FakeStore store;
      Config cfg;
      cfg.approvedDomains = {"example.com"};
      cfg.searchQueries = {"fixture"};
      cfg.searchApiUrl = "http://api.example.com/search?q={query}";
      Crawler crawler(cfg, store);
      CrawlStats stats = crawler.run();
      CHECK(stats.errors == 1 && stats.fetched == 0);
    }
    // Recrawl off: a URL already in the store is not refetched.
    {
      FakeStore store;
      store.validators["http://127.0.0.1:9/"] = {"\"v1\"", ""};
      Config cfg;
      cfg.approvedDomains = {"127.0.0.1"};
      cfg.seeds = {"http://127.0.0.1:9/"};
      cfg.allowPrivateAddresses = true;
      cfg.allowNonStandardPorts = true;
      cfg.followSitemaps = false;
      cfg.recrawl = false;
      cfg.logLevel = "quiet";
      Crawler crawler(cfg, store);
      CrawlStats stats = crawler.run();
      CHECK(stats.fetched == 0 && stats.skippedDuplicate == 1 &&
            stats.errors == 0);
    }

    // saveFetch failures are counted as errors, not silently dropped.
    // (Loopback port 9: robots fetch fails closed, then saveFetch fails.)
    {
      FakeStore store;
      store.saveFetchOk = false;
      Config cfg;
      cfg.approvedDomains = {"127.0.0.1"};
      cfg.seeds = {"http://127.0.0.1:9/private"};
      cfg.allowPrivateAddresses = true;
      cfg.allowNonStandardPorts = true;
      cfg.followSitemaps = false;
      cfg.recrawl = true;
      cfg.timeoutSeconds = 2;
      cfg.logLevel = "quiet";
      Crawler crawler(cfg, store);
      CrawlStats stats = crawler.run();
      CHECK(stats.skippedRobots == 1);
      CHECK(stats.errors >= 2);  // robots unavailable + saveFetch failure
    }
    unsetenv("SEARCH_API_KEY");
  }
  // Tombstone via the existing store API: an empty savePage record with
  // the terminal status supersedes the stored page record.
  {
    const char* path = "/tmp/searchbot-test-tombstone.jsonl";
    std::remove(path);
    {
      FileStore store(path);
      std::string error;
      CHECK(store.open(error));
      PageRecord page;
      page.url = "https://example.com/gone";
      page.finalUrl = page.url;
      page.title = "Old";
      page.text = "old unique text";
      page.contentHash = sha256Hex("old");
      page.status = 200;
      CHECK(store.savePage(page, error).ok);
      PageRecord tombstone;
      tombstone.url = page.url;
      tombstone.finalUrl = page.url;
      tombstone.status = 404;
      tombstone.contentHash =
          sha256Hex("searchbot-tombstone\nnot-found\n404");
      CHECK(store.savePage(tombstone, error).ok);
      CHECK(store.loadValidators().count(page.url));
    }
    std::ifstream in(path);
    std::string line, lastPage;
    while (std::getline(in, line))
      if (line.find("\"type\":\"page\"") != std::string::npos) lastPage = line;
    CHECK(lastPage.find("\"status\":404") != std::string::npos);
    CHECK(lastPage.find("\"title\":\"\"") != std::string::npos);
    CHECK(lastPage.find("old unique text") == std::string::npos);
  }
  if (failures) {
    std::fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  std::printf("all unit tests passed\n");
  return 0;
}
