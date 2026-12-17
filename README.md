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
  repeated groups for the same agent are merged, percent-encodings are
  normalised, oversized files are parsed up to the RFC's 500 KiB prefix,
  `Crawl-delay` is honoured, and `Sitemap:` lines are followed. Status
  semantics follow the RFC: 401/403 means complete disallowance, other 4xx
  means no restrictions, 429/5xx/network failure fails closed. Same-origin
  robots redirects are followed; a redirect to an unapproved origin fails
  closed. Page-level `meta robots` and `X-Robots-Tag` `noindex`/`nofollow`
  directives are honoured too.
- **Rate limiting.** Per-host fetching is serial with a completion-based
  minimum delay (default 1 s, or the site's crawl-delay if larger).
  Different hosts may be fetched concurrently up to `max_concurrency`.
  Transient failures (network errors, 429, 500, 502, 503, 504) retry with
  exponential backoff honouring `Retry-After` in both delta-seconds and
  HTTP-date form; a required wait beyond `max_retry_wait_seconds` means the
  URL is abandoned, never retried early. ETag/Last-Modified validators are
  persisted in the store, so recrawls use conditional requests across runs.
  With `recrawl` off, known URLs are not refetched; with it on, they are
  refetched conditionally. Pages that later return 404/410, become
  `noindex`, or become robots-disallowed are tombstoned (empty record) so
  they leave search results.
- **SSRF guard.** Approved hostnames are resolved before connecting and
  every address is checked: loopback, private, link-local (including cloud
  metadata), CGNAT, documentation, multicast and reserved ranges are
  refused, for IPv4, IPv6 and v4-mapped forms. The connection is pinned to
  the validated addresses, so DNS cannot change between check and connect.
  Only ports 80/443 are used unless `allowed_ports` /
  `allow_nonstandard_ports` say otherwise. Redirects are checked hop by hop
  (allowlist, robots, chain limit, loop detection), and https→http
  downgrades are refused unless explicitly allowed.
  `allow_private_addresses = true` disables the address guard — only use it
  for local fixture testing.
- **No access-control bypass.** No logins, paywalls, CAPTCHAs, or credential
  use. URLs with embedded credentials are rejected.
- **Search discovery via official APIs only.** Scraping search-engine result
  pages violates those engines' terms, so it is not implemented. With
  `search_api_url` (a URL template containing `{query}`) and
  `SEARCH_API_KEY` in the environment, `--search QUERY` calls that official
  API with a Bearer token and seeds the crawl from result URLs in the common
  JSON shapes (`results[].url`, Google CSE `items[].link`, Bing
  `webPages.value[].url`). Results are still filtered by the allowlist.
  Provider-specific quotas and terms remain your responsibility.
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

- Seed URLs, sitemap discovery (including sitemap indexes and gzipped
  sitemaps), link following to a configurable depth inside approved
  domains, URL normalisation and deduplication, bounded frontier
  (`max_queue` / `max_seen` / `max_links_per_page` / `max_url_length`).
- libcurl fetching with per-thread handle reuse: HTTPS certificate
  verification, timeouts, low-speed abort, header/body size caps,
  conditional requests, HTTP/2 where available.
- HTML extraction: title, meta description, Open Graph, JSON-LD, canonical
  URL, `<base href>`, visible text with boilerplate (nav/header/footer/
  aside/form), hidden content and raw-text elements excluded, image alt
  text, links with anchor text, charset conversion to UTF-8 (header, meta,
  BOM; windows-1252 label handling), language detection (stopword heuristic
  for en/de/fr/es/nl/it/pt, or `<html lang>`), SimHash for near-duplicate
  detection, and a SHA-256 content hash covering title, description, text,
  links and structured data.
- Storage: MariaDB/MySQL via Connector/C **prepared statements only**
  (scraped content is untrusted and is never interpolated into SQL), with
  full-URL-hash uniqueness, structured-data columns, batched link inserts,
  statement caching, connect/read/write timeouts, TLS policy
  (`db_tls = preferred|require|disabled`; CA via `SEARCHBOT_DB_CA`/`SEARCHBOT_DB_CAPATH` env, `require` fails if TLS cannot be enforced and verified), one reconnect attempt, fetch-log
  retention, and schema v3 with idempotent migration (`sql/migrate-v1-v2.sql` upgrades v1/v2 to v3; existing databases must run it before the new binary opens them). Or a
  JSON-lines file store: append-only, exclusive file lock, flush+fsync per
  record, unchanged pages deduplicated, fetch log included.
- Query stored pages with `--query TEXT` (MySQL FULLTEXT, or substring
  search over the file store), crawl reports with `--report-json`, and a
  side-effect-free `--dry-run` that validates seeds against the allowlist.
- Config file with unknown-key and duplicate-key rejection and strict
  numeric/boolean validation, so typos in safety settings fail loudly. CLI
  overrides (`--max-pages`, `--max-depth`, `--concurrency`) win over the
  file; seeds/approvals extend it. Exit status: 0 clean, 1 crawl/store
  errors, 2 usage/config errors.

## Build

Dependencies: CMake ≥ 3.20, a C++20 compiler, libcurl development headers,
and optionally MariaDB Connector/C headers for the MySQL store and zlib for
gzipped sitemaps. Without libcurl the program builds but refuses to fetch;
without Connector/C the file store still works and `store = mysql` reports
the missing support. Build options: `SEARCHBOT_BUILD_TESTS`,
`SEARCHBOT_WITH_CURL`, `SEARCHBOT_WITH_MYSQL`,
`SEARCHBOT_WARNINGS_AS_ERRORS`.

```sh
sudo apt install libcurl4-openssl-dev libmariadb-dev zlib1g-dev   # Debian/Ubuntu
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Use

```sh
cp examples/search-bot.conf search-bot.conf   # edit approved_domains + seeds
./build/search-bot --config search-bot.conf --dry-run
./build/search-bot --config search-bot.conf
./build/search-bot --config search-bot.conf --query "some words"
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
./build/searchbot_tests                      # unit tests
python3 tests/fixture_test.py ./build/search-bot   # local fixture sites only
SEARCHBOT_TEST_DB_HOST=127.0.0.1 ... python3 tests/mysql_test.py ./build/search-bot
```

The fixture test crawls throwaway HTTP servers on 127.0.0.1 and asserts
robots exclusion (including 403 disallowance), allowlist, SSRF refusal,
redirects, noindex/nofollow, retry with `Retry-After`, sitemap index+gzip,
search-API discovery, persistent ETag recrawl, dry-run, CLI precedence and
the query CLI. No test touches a live website. CI runs GCC and Clang
builds with warnings as errors, sanitizers, cppcheck/clang-tidy, CodeQL,
and the database test against MariaDB 10.11 and MySQL 8 services.

## Verified / unverified

Verified in development: unit tests, fixture-site crawls, sanitizer build,
and a live local MariaDB 10.11 run (schema v3, stored pages/links/fetches,
unchanged-page skipping, FULLTEXT query, and a page containing
`'; DROP TABLE pages; --` stored harmlessly as text via prepared
statements).

Unverified: behaviour against real websites (deliberately untested);
MySQL 8 locally (covered by CI service, not run in the development VM);
the HTML scanner is not a full HTML5 tree builder, so severely malformed
nesting is handled best-effort; language detection is a stopword heuristic;
search-API response shapes beyond the three documented ones (the adapter now parses real JSON and requires https for the key, except loopback fixtures); very large
crawls (the frontier is in-memory and bounded by config); JavaScript
rendering, which does not exist.

## Licence

GPL-3.0-only. See [LICENSE](LICENSE).
