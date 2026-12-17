#!/usr/bin/env python3
"""Integration test: crawl local fixture sites only. No live websites."""
import gzip, http.server, json, os, subprocess, sys, tempfile, threading, time

hits = []
retry_count = {"n": 0}
etag_hits = []
etag_final_hits = []
mutable_mode = {"mode": "ok"}
slow_active = {"n": 0, "max": 0}
slow_lock = threading.Lock()

def page(title, body):
    return ("text/html; charset=utf-8",
            f"<html><head><title>{title}</title></head><body>{body}</body></html>")

def send(handler, code, ctype, body, headers=()):
    data = body.encode() if isinstance(body, str) else body
    handler.send_response(code)
    if ctype:
        handler.send_header("Content-Type", ctype)
    for name, value in headers:
        handler.send_header(name, value)
    handler.send_header("Content-Length", str(len(data)))
    handler.end_headers()
    if data:
        handler.wfile.write(data)

def slow_send(handler, ctype, body):
    with slow_lock:
        slow_active["n"] += 1
        slow_active["max"] = max(slow_active["max"], slow_active["n"])
    try:
        time.sleep(0.25)
        send(handler, 200, ctype, body)
    finally:
        with slow_lock:
            slow_active["n"] -= 1

class Handler(http.server.BaseHTTPRequestHandler):
    # Port is filled in after the server starts (sitemap needs absolute URLs).
    port = 0
    def do_GET(self):
        hits.append(self.path)
        path = self.path.split("?")[0]
        base = f"http://127.0.0.1:{self.port}"
        routes = {
            "/robots.txt": ("text/plain",
                "User-agent: *\nDisallow: /private/\n"
                f"Sitemap: {base}/sitemap-index.xml\n"),
            "/": page("Home",
                "<main><p>hello fixture</p>"
                "<a href='/page2'>two</a><a href='/private/secret'>secret</a>"
                "<a href='/redirect'>redir</a><a href='/noindex'>ni</a>"
                "<a href='/nofollow'>nf</a><a href='/flaky'>flaky</a>"
                "<a href='/etag'>etag</a>"
                "<a href='https://example.com/elsewhere'>external</a></main>"),
            "/page2": page("Two", "<p>second page</p><a href='/'>home</a>"),
            "/private/secret": page("Secret", "<p>must not be fetched</p>"),
            "/target": page("Target", "<p>redirect target</p>"),
            "/noindex": ("text/html",
                "<head><title>NoIndex</title>"
                "<meta name='robots' content='noindex'></head><p>hidden gem</p>"),
            "/nofollow": ("text/html",
                "<head><title>NoFollow</title>"
                "<meta name='robots' content='nofollow'></head>"
                "<p>nf</p><a href='/only-via-nofollow'>x</a>"),
            "/only-via-nofollow": page("OnlyVia", "<p>must not be fetched</p>"),
            "/sitemap-page": page("SitemapPage", "<p>from sitemap</p>"),
            "/sitemap-multi": page("SitemapMulti", "<p>second gzip member</p>"),
            "/sitemap-relative-page": page("SitemapRelativePage", "<p>relative loc</p>"),
            "/sitemap-redirect-page": page("SitemapRedirectPage", "<p>redirected sitemap</p>"),
            # Namespace-prefixed index, CDATA loc, relative loc, redirecting
            # sitemap, robots-disallowed sitemap, and a duplicate entry.
            "/sitemap-index.xml": ("application/xml",
                "<?xml version='1.0'?>"
                "<sm:sitemapindex xmlns:sm='http://www.sitemaps.org/schemas/sitemap/0.9'>"
                f"<sm:sitemap><sm:loc><![CDATA[{base}/sitemap.xml.gz]]></sm:loc></sm:sitemap>"
                "<sitemap><loc>/sitemap-relative.xml</loc></sitemap>"
                f"<sitemap><loc>{base}/sitemap-redirect</loc></sitemap>"
                f"<sitemap><loc>{base}/private/sitemap.xml</loc></sitemap>"
                f"<sitemap><loc>{base}/sitemap.xml.gz</loc></sitemap>"
                "</sm:sitemapindex>"),
            "/sitemap-relative.xml": ("application/xml",
                "<?xml version='1.0'?><urlset>"
                "<url><loc>sitemap-relative-page</loc></url>"
                f"<url><loc>{base}/sitemap-page</loc></url></urlset>"),
            "/sitemap-redirected.xml": ("application/xml",
                "<?xml version='1.0'?><urlset>"
                "<url><loc>sitemap-redirect-page</loc></url></urlset>"),
            "/from-search": page("FromSearch", "<p>via search api</p>"),
            "/decoy": page("Decoy", "<p>must not be fetched</p>"),
            "/etag-child": page("EtagChild", "<p>etag child</p>"),
            "/etag-final-child": page("EtagFinalChild", "<p>etag final child</p>"),
            "/xrobots": page("XRobots", "<p>x</p><a href='/xrobots-child'>c</a>"),
            "/xrobots-child": page("XRobotsChild", "<p>must not be fetched</p>"),
            "/exact-robots": page("ExactRobots",
                                  "<p>x</p><a href='/exact-child'>c</a>"),
            "/exact-child": page("ExactChild", "<p>exact child</p>"),
            "/target-long": page("TargetLong", "<p>must not be fetched</p>"),
        }
        if path == "/sitemap.xml.gz":
            # Multi-member gzip: CDATA loc in member 1, namespace-prefixed
            # relative loc in member 2. Both members must be read.
            member1 = ("<?xml version='1.0'?><urlset>"
                       f"<url><loc><![CDATA[{base}/sitemap-page]]></loc></url>"
                       "</urlset>")
            member2 = ("<?xml version='1.0'?>"
                       "<sm:urlset xmlns:sm='http://www.sitemaps.org/schemas/sitemap/0.9'>"
                       "<sm:url><sm:loc>/sitemap-multi</sm:loc></sm:url>"
                       "</sm:urlset>")
            data = gzip.compress(member1.encode()) + gzip.compress(member2.encode())
            send(self, 200, "application/gzip", data)
            return
        if path == "/sitemap-redirect":
            send(self, 302, None, b"", [("Location", "/sitemap-redirected.xml")])
            return
        if path == "/redirect":
            send(self, 302, None, b"", [("Location", "/target")])
            return
        if path == "/redirect-etag":
            send(self, 302, None, b"", [("Location", "/etag-final")])
            return
        if path == "/redirect-slow":
            send(self, 302, None, b"", [("Location", "/slow1")])
            return
        if path == "/redirect-long":
            send(self, 302, None, b"",
                 [("Location", "/target-long?x=" + "a" * 100)])
            return
        if path == "/redirect-loop":
            send(self, 302, None, b"", [("Location", "/redirect-loop")])
            return
        if path in ("/slow1", "/slow2"):
            title = "Slow1" if path == "/slow1" else "Slow2"
            ctype, body = page(title, "<p>slow</p>")
            slow_send(self, ctype, body)
            return
        if path == "/retry-after-long":
            send(self, 503, "text/plain", "busy", [("Retry-After", "3600")])
            return
        if path == "/gone":
            send(self, 404, "text/html", "<title>Gone</title>")
            return
        if path == "/mutable":
            if mutable_mode["mode"] == "gone":
                send(self, 404, "text/html", "<title>Gone</title>")
            elif mutable_mode["mode"] == "noindex":
                send(self, 200, "text/html",
                     "<head><title>Mutable</title>"
                     "<meta name='robots' content='noindex'></head>"
                     "<p>mutable unique</p>")
            else:
                ctype, body = page("Mutable", "<p>mutable unique</p>")
                send(self, 200, ctype, body)
            return
        if path == "/xrobots":
            ctype, body = routes[path]
            # Repeated headers (fetcher accumulates them into a comma
            # list): exact tokens only, agent-prefixed token applies.
            send(self, 200, ctype, body,
                 [("X-Robots-Tag", "nofollow"),
                  ("X-Robots-Tag", "search-bot: noindex, noindexx")])
            return
        if path == "/exact-robots":
            ctype, body = routes[path]
            send(self, 200, ctype, body,
                 [("X-Robots-Tag", "noindexx, nofollowx, otherbot: noindex")])
            return
        if path == "/flaky":
            retry_count["n"] += 1
            if retry_count["n"] == 1:
                send(self, 503, "text/plain", "busy", [("Retry-After", "1")])
                return
            ctype, body = page("Flaky", "<p>recovered</p>")
            send(self, 200, ctype, body)
            return
        if path in ("/etag", "/etag-final"):
            log = etag_hits if path == "/etag" else etag_final_hits
            version = '"v1"' if path == "/etag" else '"v9"'
            child = "/etag-child" if path == "/etag" else "/etag-final-child"
            title = "Etag" if path == "/etag" else "EtagFinal"
            log.append(self.headers.get("If-None-Match"))
            if self.headers.get("If-None-Match") == version:
                send(self, 304, None, b"", [("ETag", version)])
                return
            body = (f"<title>{title}</title><p>etag page</p>"
                    f"<a href='{child}'>child</a>")
            send(self, 200, "text/html", body, [("ETag", version)])
            return
        if path in ("/search", "/search-badtype"):
            # Real JSON parsing: decoy url outside results, escaped slash
            # and \u escape in the result URL, and a duplicate result.
            body = ('{"meta":{"url":"' + base + '/decoy"},"results":['
                    '{"url":"http:\\/\\/127.0.0.1:' + str(self.port) +
                    '\\/\\u0066rom-search"},'
                    '{"url":"' + base + '/from-search"},'
                    '{"url":"https://example.com/not-approved"}]}')
            ctype = "application/json" if path == "/search" else "text/html"
            send(self, 200, ctype, body)
            return
        if path in routes:
            ctype, body = routes[path]
            send(self, 200, ctype, body)
            return
        send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class ForbiddenRobots(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        hits.append("forbidden:" + self.path)
        send(self, 403 if self.path == "/robots.txt" else 200,
             "text/html", "<title>Forbidden</title>")
    def log_message(self, *args):
        pass

class RobotsRedirect(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        hits.append("robotsredir:" + self.path)
        if self.path == "/robots.txt":
            send(self, 302, None, b"", [("Location", "/robots-real.txt")])
        elif self.path == "/robots-real.txt":
            send(self, 200, "text/plain", "User-agent: *\nDisallow: /private/\n")
        elif self.path == "/":
            ctype, body = page("RobotsRedirectHome", "<p>home</p>")
            send(self, 200, ctype, body)
        elif self.path == "/private/secret":
            ctype, body = page("Secret", "<p>must not be fetched</p>")
            send(self, 200, ctype, body)
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class RobotsRealOnly(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        hits.append("robotsreal:" + self.path)
        if self.path == "/robots.txt":
            send(self, 200, "text/plain", "User-agent: *\nDisallow: /private/\n")
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class RobotsCrossPortRedirect(http.server.BaseHTTPRequestHandler):
    # Simulates an http->https style same-host robots redirect: same host,
    # different origin (port). target_port filled in after servers start.
    target_port = 0
    def do_GET(self):
        hits.append("robotscross:" + self.path)
        if self.path == "/robots.txt":
            send(self, 302, None, b"",
                 [("Location", f"http://127.0.0.1:{self.target_port}/robots.txt")])
        elif self.path == "/":
            ctype, body = page("RobotsCrossHome", "<p>home</p>")
            send(self, 200, ctype, body)
        elif self.path == "/private/secret":
            ctype, body = page("Secret", "<p>must not be fetched</p>")
            send(self, 200, ctype, body)
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class SitemapCap(http.server.BaseHTTPRequestHandler):
    port = 0
    def do_GET(self):
        hits.append("cap:" + self.path)
        base = f"http://127.0.0.1:{self.port}"
        if self.path == "/robots.txt":
            send(self, 200, "text/plain",
                 "User-agent: *\nDisallow: /private/\n"
                 f"Sitemap: {base}/sitemap-index.xml\n")
        elif self.path == "/sitemap-index.xml":
            locs = [f"{base}/private/sm1.xml", f"{base}/private/sm2.xml",
                    f"{base}/good.xml"]
            locs += [f"{base}/private/filler{i}.xml" for i in range(2000)]
            body = ("<sitemapindex>" + "".join(
                f"<sitemap><loc>{loc}</loc></sitemap>" for loc in locs) +
                "</sitemapindex>")
            send(self, 200, "application/xml", body)
        elif self.path == "/good.xml":
            send(self, 200, "application/xml",
                 f"<urlset><url><loc>{base}/good-page</loc></url></urlset>")
        elif self.path == "/":
            ctype, body = page("CapHome", "<p>home</p>")
            send(self, 200, ctype, body)
        elif self.path == "/good-page":
            ctype, body = page("GoodPage", "<p>good</p>")
            send(self, 200, ctype, body)
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class CorruptGzip(http.server.BaseHTTPRequestHandler):
    port = 0
    def do_GET(self):
        hits.append("corrupt:" + self.path)
        base = f"http://127.0.0.1:{self.port}"
        if self.path == "/robots.txt":
            send(self, 200, "text/plain",
                 "User-agent: *\n"
                 f"Sitemap: {base}/sitemap.xml.gz\n")
        elif self.path == "/sitemap.xml.gz":
            xml = (f"<urlset><url><loc>{base}/corrupt-page</loc></url></urlset>")
            data = bytearray(gzip.compress(xml.encode()))
            data[-8] ^= 0xFF  # break the CRC32 in the gzip trailer
            send(self, 200, "application/gzip", bytes(data))
        elif self.path == "/":
            ctype, body = page("CorruptHome", "<p>home</p>")
            send(self, 200, ctype, body)
        elif self.path == "/corrupt-page":
            ctype, body = page("CorruptPage", "<p>must not be fetched</p>")
            send(self, 200, ctype, body)
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

class SlowSitemap(http.server.BaseHTTPRequestHandler):
    port = 0
    def do_GET(self):
        hits.append("slowmap:" + self.path)
        base = f"http://127.0.0.1:{self.port}"
        if self.path == "/robots.txt":
            send(self, 200, "text/plain",
                 "User-agent: *\n"
                 f"Sitemap: {base}/slow-sitemap.xml\n")
        elif self.path == "/slow-sitemap.xml":
            slow_send(self, "application/xml",
                      f"<urlset><url><loc>{base}/slow-sitemap-page</loc></url>"
                      "</urlset>")
        elif self.path == "/slow-page":
            ctype, body = page("SlowPage", "<p>slow page</p>")
            slow_send(self, ctype, body)
        elif self.path == "/":
            ctype, body = page("SlowSitemapHome", "<p>home</p>")
            send(self, 200, ctype, body)
        elif self.path == "/slow-sitemap-page":
            ctype, body = page("SlowSitemapPage", "<p>from slow sitemap</p>")
            send(self, 200, ctype, body)
        else:
            send(self, 404, None, b"")
    def log_message(self, *args):
        pass

def run(binary, config_text, extra_args=(), env_extra=None):
    with tempfile.TemporaryDirectory() as tmp:
        config = os.path.join(tmp, "config.txt")
        with open(config, "w") as f:
            f.write(config_text.replace("{TMP}", tmp))
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        result = subprocess.run([binary, "--config", config, *extra_args],
                                capture_output=True, text=True, timeout=120, env=env)
        out_path = os.path.join(tmp, "out.jsonl")
        rows = []
        if os.path.exists(out_path):
            rows = [json.loads(line) for line in open(out_path)
                    if '"type":"page"' in line]
        return result, rows, tmp, out_path

def make_config(port, seeds, extra="", max_depth=2, max_pages=50, delay=0):
    return (
        "approved_domains = 127.0.0.1\n"
        "seeds = " + " ".join(f"http://127.0.0.1:{port}{s}" for s in seeds) + "\n"
        f"per_host_delay_ms = {delay}\nmax_depth = {max_depth}\n"
        f"max_pages = {max_pages}\n"
        "allow_private_addresses = true\nallow_nonstandard_ports = true\n"
        "output_path = {TMP}/out.jsonl\n" + extra)

def titles_of(rows):
    return sorted(r["title"] for r in rows if r["title"])

def main():
    binary = sys.argv[1]
    servers = []
    def start(handler):
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        servers.append(server)
        return server.server_address[1]
    port = start(Handler)
    Handler.port = port
    fport = start(ForbiddenRobots)
    rport = start(RobotsRedirect)
    real_port = start(RobotsRealOnly)
    cross_port = start(RobotsCrossPortRedirect)
    RobotsCrossPortRedirect.target_port = real_port
    cap_port = start(SitemapCap)
    SitemapCap.port = cap_port
    corrupt_port = start(CorruptGzip)
    CorruptGzip.port = corrupt_port
    slowmap_port = start(SlowSitemap)
    SlowSitemap.port = slowmap_port
    base_config = make_config(port, ["/"])
    try:
        # Main crawl: robots, allowlist, redirect, noindex/nofollow, retry,
        # sitemap index (ns/CDATA/relative/redirect/duplicate) + multi-member
        # gzip sitemap.
        result, rows, tmp, out_path = run(binary, base_config)
        print(result.stdout, result.stderr)
        assert result.returncode == 0, result
        assert titles_of(rows) == ["Etag", "EtagChild", "Flaky", "Home",
                                   "NoFollow", "SitemapMulti", "SitemapPage",
                                   "SitemapRedirectPage",
                                   "SitemapRelativePage", "Target", "Two"], rows
        # Noindex page is tombstoned: empty superseding record, not stored.
        tomb = [r for r in rows if r["url"].endswith("/noindex")]
        assert tomb and tomb[-1]["title"] == "" and tomb[-1]["status"] == 200, rows
        assert "/private/secret" not in hits, hits
        assert "/private/sitemap.xml" not in hits, hits
        assert "/only-via-nofollow" not in hits, hits
        assert hits.count("/sitemap.xml.gz") == 1, hits  # duplicate deduped
        assert all("example.com" not in r["url"] for r in rows)
        target = [r for r in rows if r["title"] == "Target"][0]
        assert target["final_url"].endswith("/target"), target
        assert retry_count["n"] == 2, retry_count  # 503 + Retry-After, then 200

        # Dry run: no output file created, seeds validated.
        result, rows, tmp, out_path = run(binary, base_config, ["--dry-run"])
        assert result.returncode == 0, result
        assert not os.path.exists(out_path), "dry run created output"

        # CLI overrides beat the file: --max-pages 1 fetches one page only.
        hits.clear()
        result, rows, tmp, out_path = run(binary, base_config, ["--max-pages", "1"])
        assert result.returncode == 0, result
        assert "fetched=1" in result.stdout, result.stdout

        # max_depth = 0: sitemap pages (depth 1) are not expanded/fetched.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/"], max_depth=0))
        assert result.returncode == 0, result
        assert "fetched=1" in result.stdout, result.stdout
        assert "/sitemap-index.xml" not in hits, hits
        assert "/page2" not in hits, hits
        assert titles_of(rows) == ["Home"], rows

        # Robots-disallowed seed does not consume max_pages.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/private/secret", "/page2"],
                                "follow_sitemaps = false\n", max_pages=1))
        assert result.returncode == 0, result
        assert "fetched=1" in result.stdout, result.stdout
        assert titles_of(rows) == ["Two"], rows
        assert "/private/secret" not in hits, hits
        tomb = [r for r in rows if r["url"].endswith("/private/secret")]
        assert tomb and tomb[-1]["title"] == "" and tomb[-1]["status"] == 0, rows

        # SSRF guard: without allow_private_addresses the loopback seed is
        # refused even though the domain is approved.
        ssrf_config = base_config.replace("allow_private_addresses = true\n", "")
        result, rows, tmp, out_path = run(binary, ssrf_config)
        assert rows == [], rows
        assert ("private" in result.stderr or
                "refused by policy" in result.stderr), result.stderr

        # 403 robots.txt = complete disallowance.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(fport, ["/"], "follow_sitemaps = false\n"))
        # Complete disallowance: page never fetched, only a tombstone row.
        assert titles_of(rows) == [], rows
        assert rows and rows[-1]["status"] == 0, rows
        assert "forbidden:/" not in hits, hits

        # Robots redirects: same-origin path change, and same-host
        # cross-origin (the http->https upgrade shape).
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(rport, ["/", "/private/secret"],
                                "follow_sitemaps = false\n"))
        assert titles_of(rows) == ["RobotsRedirectHome"], rows
        assert "robotsredir:/private/secret" not in hits, hits
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(cross_port, ["/", "/private/secret"],
                                "follow_sitemaps = false\n"))
        assert titles_of(rows) == ["RobotsCrossHome"], rows
        assert "robotscross:/private/secret" not in hits, hits
        assert "robotsreal:/robots.txt" in hits, hits

        # Search-API discovery: real JSON parsing (decoy ignored, unicode
        # escapes decoded, duplicates deduped), approval-filtered.
        hits.clear()
        search_config = base_config + \
            f"search_api_url = http://127.0.0.1:{port}/search?q={{query}}\n"
        result, rows, tmp, out_path = run(
            binary, search_config, ["--search", "fixture"],
            env_extra={"SEARCH_API_KEY": "test-key"})
        assert result.returncode == 0, result
        assert "FromSearch" in titles_of(rows), rows
        assert "/decoy" not in hits, hits
        assert hits.count("/from-search") == 1, hits

        # Search API: wrong Content-Type, missing {query}, and http key
        # delivery to a non-loopback host are all refused with an error.
        for url, needle in [
                (f"http://127.0.0.1:{port}/search-badtype?q={{query}}",
                 "not JSON"),
                (f"http://127.0.0.1:{port}/search", "{query}"),
                ("http://api.example.com/search?q={query}", "https")]:
            hits.clear()
            cfg = make_config(port, ["/"], max_depth=0) + \
                f"search_api_url = {url}\n"
            result, rows, tmp, out_path = run(
                binary, cfg, ["--search", "fixture"],
                env_extra={"SEARCH_API_KEY": "test-key"})
            assert result.returncode in (1, 2), (url, result.stdout, result.stderr)
            assert needle in result.stderr, (url, result.stderr)
            assert "FromSearch" not in titles_of(rows), rows
            assert "/search" not in hits, hits

        # Retry-After beyond the cap: defer, count an error, never retry
        # early (exactly one hit, and the run does not wait).
        hits.clear()
        started = time.time()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/retry-after-long"],
                                "follow_sitemaps = false\nmax_retries = 2\n"
                                "max_retry_wait_seconds = 1\n"))
        assert time.time() - started < 30
        assert result.returncode == 1, result
        assert hits.count("/retry-after-long") == 1, hits
        assert "errors=1" in result.stdout, result.stdout

        # Permanent failure (404): no retry, tombstone record stored.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/gone"],
                                "follow_sitemaps = false\nmax_retries = 3\n"))
        assert result.returncode == 1, result
        assert hits.count("/gone") == 1, hits
        tomb = [r for r in rows if r["url"].endswith("/gone")]
        assert tomb and tomb[-1]["title"] == "" and tomb[-1]["status"] == 404, rows

        # Redirect target over max_url_length is not fetched; loop stops.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/redirect-long"],
                                "follow_sitemaps = false\n"
                                "max_url_length = 64\n"))
        assert result.returncode == 1, result
        assert not any(h.startswith("/target-long") for h in hits), hits
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/redirect-loop"],
                                "follow_sitemaps = false\n"))
        assert result.returncode == 1, result
        assert hits.count("/redirect-loop") == 1, hits

        # X-Robots-Tag combined list: exact tokens, agent prefix applies,
        # noindex tombstones and nofollow blocks the child.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/xrobots"], "follow_sitemaps = false\n"))
        assert result.returncode == 0, result
        assert "XRobots" not in titles_of(rows), rows
        assert "/xrobots-child" not in hits, hits
        tomb = [r for r in rows if r["url"].endswith("/xrobots")]
        assert tomb and tomb[-1]["title"] == "", rows
        # Look-alike tokens and another agent's directive do not apply.
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/exact-robots"],
                                "follow_sitemaps = false\n", max_depth=1))
        assert titles_of(rows) == ["ExactChild", "ExactRobots"], rows

        # A page that turns 404 on recrawl is tombstoned over its old record.
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            cfg = make_config(port, ["/mutable"], "follow_sitemaps = false\n")
            with open(config, "w") as f:
                f.write(cfg.replace("{TMP}", tmp))
            mutable_mode["mode"] = "ok"
            subprocess.run([binary, "--config", config], capture_output=True,
                           text=True, timeout=120)
            mutable_mode["mode"] = "gone"
            try:
                result = subprocess.run(
                    [binary, "--config", config, "--recrawl"],
                    capture_output=True, text=True, timeout=120)
            finally:
                mutable_mode["mode"] = "ok"
            rows = [json.loads(line)
                    for line in open(os.path.join(tmp, "out.jsonl"))
                    if '"type":"page"' in line]
            mutable = [r for r in rows if r["url"].endswith("/mutable")]
            assert mutable[0]["title"] == "Mutable", rows
            assert mutable[-1]["title"] == "" and \
                mutable[-1]["status"] == 404, rows

        # Disallowed sitemaps count against max_sitemaps, and the frontier
        # is bounded: index (1) + first disallowed sitemap (2) exhausts a
        # cap of 2, so the good sitemap is never reached.
        hits.clear()
        result, rows, tmp, out_path = run(
            binary, make_config(cap_port, ["/"], "max_sitemaps = 2\n"))
        assert result.returncode == 0, result
        assert "cap:/sitemap-index.xml" in hits, hits
        assert "cap:/private/sm1.xml" not in hits, hits
        assert "cap:/good.xml" not in hits, hits
        assert "cap:/good-page" not in hits, hits

        # Corrupt gzip sitemap (bad CRC) is rejected, not partially parsed.
        hits.clear()
        result, rows, tmp, out_path = run(binary, make_config(corrupt_port, ["/"]))
        assert result.returncode == 1, result
        assert "corrupt:/corrupt-page" not in hits, hits
        assert "errors=1" in result.stdout, result.stdout

        # Per-host serialisation across a redirect: slow1 (via redirect)
        # and slow2 never overlap despite concurrency.
        hits.clear()
        slow_active["max"] = 0
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/redirect-slow", "/slow2"],
                                "follow_sitemaps = false\nmax_concurrency = 4\n"))
        assert titles_of(rows) == ["Slow1", "Slow2"], rows
        assert slow_active["max"] == 1, slow_active

        # Per-host serialisation across sitemap and page fetches.
        hits.clear()
        slow_active["max"] = 0
        result, rows, tmp, out_path = run(
            binary, make_config(slowmap_port, ["/", "/slow-page"],
                                "max_concurrency = 4\n", max_depth=1))
        assert "SlowSitemapPage" in titles_of(rows), rows
        assert "SlowPage" in titles_of(rows), rows
        assert slow_active["max"] == 1, slow_active

        # Per-host rate limit: robots + two pages at 300 ms delay cannot
        # complete in under ~600 ms.
        started = time.time()
        result, rows, tmp, out_path = run(
            binary, make_config(port, ["/page2", "/target"],
                                "follow_sitemaps = false\nmax_concurrency = 4\n",
                                max_depth=0, delay=300))
        elapsed = time.time() - started
        assert titles_of(rows) == ["Target", "Two"], rows
        assert elapsed >= 0.55, elapsed

        # Persistent validators: second run over the same output file sends
        # If-None-Match and gets 304; unchanged pages are not duplicated.
        # The 304 page's links are still traversed (unconditional refetch).
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            with open(config, "w") as f:
                f.write(base_config.replace("{TMP}", tmp))
            subprocess.run([binary, "--config", config], capture_output=True,
                           text=True, timeout=120)
            etag_hits.clear()
            hits.clear()
            result = subprocess.run([binary, "--config", config, "--recrawl",
                                     "--report-json"],
                                    capture_output=True, text=True, timeout=120)
            print(result.stdout, result.stderr)
            assert '"v1"' in etag_hits, etag_hits
            assert "/etag-child" in hits, hits  # 304 traversal/discovery
            report = json.loads(result.stdout.strip().splitlines()[-1])
            assert report["not_modified"] >= 1, report
            # Query CLI over the file store.
            result = subprocess.run([binary, "--config", config,
                                     "--query", "second page"],
                                    capture_output=True, text=True, timeout=60)
            assert "Two" in result.stdout, result.stdout

        # Recrawl flag: known seed is skipped without it; with it, a 304
        # is followed by an unconditional refetch so links are traversed.
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            cfg = make_config(port, ["/etag"], "follow_sitemaps = false\n",
                              max_depth=1)
            with open(config, "w") as f:
                f.write(cfg.replace("{TMP}", tmp))
            subprocess.run([binary, "--config", config], capture_output=True,
                           text=True, timeout=120)
            hits.clear()
            etag_hits.clear()
            result = subprocess.run([binary, "--config", config],
                                    capture_output=True, text=True, timeout=120)
            assert "fetched=0" in result.stdout, result.stdout
            assert "/etag" not in hits, hits
            hits.clear()
            etag_hits.clear()
            result = subprocess.run([binary, "--config", config, "--recrawl",
                                     "--report-json"],
                                    capture_output=True, text=True, timeout=120)
            assert etag_hits == ['"v1"', None], etag_hits
            assert "/etag-child" in hits, hits
            report = json.loads(result.stdout.strip().splitlines()[-1])
            assert report["not_modified"] >= 1, report

        # Redirect validators: stored under the original URL, transferred
        # to the final URL on recrawl (conditional request to the final).
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            cfg = make_config(port, ["/redirect-etag"],
                              "follow_sitemaps = false\n", max_depth=1)
            with open(config, "w") as f:
                f.write(cfg.replace("{TMP}", tmp))
            subprocess.run([binary, "--config", config], capture_output=True,
                           text=True, timeout=120)
            hits.clear()
            etag_final_hits.clear()
            result = subprocess.run([binary, "--config", config, "--recrawl"],
                                    capture_output=True, text=True, timeout=120)
            assert etag_final_hits == ['"v9"', None], etag_final_hits
            assert "/etag-final-child" in hits, hits
    finally:
        for server in servers:
            server.shutdown()
    print("fixture test passed")

if __name__ == "__main__":
    main()
