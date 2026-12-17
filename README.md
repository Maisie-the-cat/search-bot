# search-bot

A polite C++20 crawler for normal websites, designed to stay within legal
limits, storing extracted page data in MySQL/MariaDB (or a JSON-lines file).

## Legal and ethical boundaries — read first

This tool is built around restraint. It will not help you evade access
controls, and its defaults refuse to crawl anything you have not approved.

- **Default-deny allowlist.** Only domains listed in `approved_domains`
  (optionally their subdomains) are ever fetched. An empty allowlist crawls
  nothing. Approving a domain is your decision: check the site's terms of
  use as well as its robots.txt before adding it. robots.txt compliance is
  necessary, not sufficient — a site can forbid scraping in its terms even
  where robots.txt allows it.
- **robots.txt (RFC 9309).** Fetched per origin and cached for the run;
  `Allow`/`Disallow` with wildcards and `$` anchors, longest-match wins,
  `Crawl-delay` honoured, `Sitemap:` lines followed. A 4xx robots.txt means
  no restrictions; a 5xx or network failure fails closed (nothing on that
  origin is crawled) rather than assuming permission.
- **Rate limiting.** Per-host minimum delay (default 1 s, or the site's
  crawl-delay if larger), single-threaded fetching, exponential backoff on
  HTTP 429/503 honouring `Retry-After`. Conditional requests
  (`If-None-Match` / `If-Modified-Since`) avoid re-downloading unchanged
  pages within a run.
- **No access-control bypass.** No logins, paywalls, CAPTCHAs, or credential
  use. URLs with embedded credentials are rejected. Redirects are checked
  hop by hop against the allowlist and robots rules.
- **Search discovery via official APIs only.** Scraping search-engine result
  pages violates those engines' terms, so it is not implemented. The
  `search_api_url` / `SEARCH_API_KEY` settings are placeholders for a
  provider-specific official-API adapter, which is **not implemented in
  this build** — discovery today is seed URLs, sitemaps, and link following
  within approved domains.
- **Copyright and personal data.** The store keeps extracted text for your
  own indexing/research. Republishing other people's content, or collecting
  personal data, carries legal duties this tool cannot discharge for you:
  store facts and short excerpts where possible, keep source URLs and
  timestamps (the schema does), and delete data you have no basis to hold.
- **Identification.** The default user-agent names the bot and links to this
  repository. Keep it identifiable, and use an address you monitor if you
  change it, so site operators can contact you.

JavaScript rendering is **not implemented**: pages are parsed as static
HTML. Sites that require JavaScript will yield little or no text.

## Features

- Seed URLs, sitemap.xml discovery, link following to a configurable depth,
  staying inside approved domains; URL normalisation and deduplication.
- libcurl fetching: HTTPS with certificate verification, timeouts,
  response-size and content-type caps, ETag/Last-Modified validators.
- HTML extraction: title, meta description, Open Graph, JSON-LD blocks,
  visible text (scripts/styles stripped), links with anchor text,
  SHA-256 content hash for change detection.
- Storage: MariaDB/MySQL via Connector/C **prepared statements only**
  (scraped content is untrusted and is never interpolated into SQL), or a
  JSON-lines file store that needs no database.
- Config file with unknown-key rejection, so typos in safety settings fail
  loudly. CLI overrides for seeds, approvals, depth, and page cap.

## Build

Dependencies: CMake ≥ 3.20, a C++20 compiler, libcurl development headers,
and optionally MariaDB Connector/C headers for the MySQL store. Without
libcurl the program builds but refuses to fetch; without Connector/C the
file store still works and `store = mysql` reports the missing support.

```sh
sudo apt install libcurl4-openssl-dev libmariadb-dev   # Debian/Ubuntu
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Use

```sh
cp examples/search-bot.conf search-bot.conf   # edit approved_domains + seeds
./build/search-bot --config search-bot.conf --dry-run
./build/search-bot --config search-bot.conf
```

For MySQL storage:

```sh
mysql -u root -p < sql/schema.sql
# create the least-privilege user shown at the end of sql/schema.sql
export SEARCHBOT_DB_HOST=127.0.0.1 SEARCHBOT_DB_PORT=3306
export SEARCHBOT_DB_USER=searchbot SEARCHBOT_DB_PASSWORD=... SEARCHBOT_DB_NAME=searchbot
# set store = mysql in the config, then run as above
```

Credentials come from the environment only, never the config file or code.

## Tests

```sh
./build/searchbot_tests                      # unit: URL, robots, extraction, hashing
python3 tests/fixture_test.py ./build/search-bot   # local fixture site only
```

The fixture test crawls a throwaway HTTP server on 127.0.0.1 and asserts
that robots-disallowed and off-allowlist pages are never requested. No test
touches a live website. CI also builds with AddressSanitizer/UBSan.

## Verified / unverified

Verified in development: unit tests, fixture-site crawl (robots exclusion,
allowlist, deduplication), sanitizer build, and a live local MariaDB
10.11 run storing pages/links/fetches — including a page containing
`'; DROP TABLE pages; --`, stored harmlessly as text via prepared
statements.

Unverified: behaviour against real websites (deliberately untested),
MySQL 8 specifically (MariaDB Connector/C should work, untested), very
large crawls (single-threaded by design), and the search-API adapter,
which does not exist yet.

## Licence

GPL-3.0-only. See [LICENSE](LICENSE).
