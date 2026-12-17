#!/usr/bin/env python3
"""Integration test: crawl local fixture sites only. No live websites."""
import gzip, http.server, json, os, subprocess, sys, tempfile, threading

hits = []
retry_count = {"n": 0}
etag_hits = []

def page(title, body):
    return ("text/html; charset=utf-8",
            f"<html><head><title>{title}</title></head><body>{body}</body></html>")

class Handler(http.server.BaseHTTPRequestHandler):
    # Port is filled in after the server starts (sitemap needs absolute URLs).
    port = 0
    def do_GET(self):
        hits.append(self.path)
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
            "/sitemap-index.xml": ("application/xml",
                "<?xml version='1.0'?><sitemapindex>"
                f"<sitemap><loc>{base}/sitemap.xml.gz</loc></sitemap>"
                "</sitemapindex>"),
            "/search": ("application/json", json.dumps({"results": [
                {"url": f"{base}/from-search"},
                {"url": "https://example.com/not-approved"}]})),
            "/from-search": page("FromSearch", "<p>via search api</p>"),
        }
        if self.path == "/sitemap.xml.gz":
            xml = ("<?xml version='1.0'?><urlset>"
                   f"<url><loc>{base}/sitemap-page</loc></url></urlset>")
            data = gzip.compress(xml.encode())
            self.send_response(200)
            self.send_header("Content-Type", "application/gzip")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/target")
            self.end_headers()
            return
        if self.path == "/flaky":
            retry_count["n"] += 1
            if retry_count["n"] == 1:
                self.send_response(503)
                self.send_header("Retry-After", "1")
                self.end_headers()
                return
            ctype, body = page("Flaky", "<p>recovered</p>")
        elif self.path == "/etag":
            etag_hits.append(self.headers.get("If-None-Match"))
            if self.headers.get("If-None-Match") == '"v1"':
                self.send_response(304)
                self.end_headers()
                return
            data = b"<title>Etag</title><p>etag page</p>"
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("ETag", '"v1"')
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        elif self.path.startswith("/search"):
            ctype, body = routes["/search"]
        elif self.path in routes:
            ctype, body = routes[self.path]
        else:
            self.send_response(404); self.end_headers()
            return
        data = body.encode()
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
    def log_message(self, *args):
        pass

class ForbiddenRobots(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        hits.append("forbidden:" + self.path)
        self.send_response(403 if self.path == "/robots.txt" else 200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(b"<title>Forbidden</title>")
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

def main():
    binary = sys.argv[1]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    Handler.port = server.server_address[1]
    port = Handler.port
    threading.Thread(target=server.serve_forever, daemon=True).start()
    forbidden = http.server.ThreadingHTTPServer(("127.0.0.1", 0), ForbiddenRobots)
    fport = forbidden.server_address[1]
    threading.Thread(target=forbidden.serve_forever, daemon=True).start()
    base_config = (
        "approved_domains = 127.0.0.1\n"
        f"seeds = http://127.0.0.1:{port}/\n"
        "per_host_delay_ms = 0\nmax_depth = 2\nmax_pages = 50\n"
        "allow_private_addresses = true\nallow_nonstandard_ports = true\n"
        "output_path = {TMP}/out.jsonl\n")
    try:
        # Main crawl: robots, allowlist, redirect, noindex/nofollow, retry,
        # sitemap index + gzip.
        result, rows, tmp, out_path = run(binary, base_config)
        print(result.stdout, result.stderr)
        assert result.returncode == 0, result
        titles = sorted(r["title"] for r in rows)
        assert titles == ["Etag", "Flaky", "Home", "NoFollow", "SitemapPage",
                          "Target", "Two"], titles
        assert "/private/secret" not in hits, hits
        assert "/only-via-nofollow" not in hits, hits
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

        # SSRF guard: without allow_private_addresses the loopback seed is
        # refused even though the domain is approved.
        ssrf_config = base_config.replace("allow_private_addresses = true\n", "")
        result, rows, tmp, out_path = run(binary, ssrf_config)
        assert rows == [], rows
        assert "private" in result.stderr, result.stderr

        # 403 robots.txt = complete disallowance.
        hits.clear()
        forbidden_config = (
            "approved_domains = 127.0.0.1\n"
            f"seeds = http://127.0.0.1:{fport}/\n"
            "per_host_delay_ms = 0\nallow_private_addresses = true\n"
            "allow_nonstandard_ports = true\nfollow_sitemaps = false\n"
            "output_path = {TMP}/out.jsonl\n")
        result, rows, tmp, out_path = run(binary, forbidden_config)
        assert rows == [], rows
        assert "forbidden:/" not in hits, hits

        # Search-API discovery: results approval-filtered.
        hits.clear()
        search_config = base_config + \
            f"search_api_url = http://127.0.0.1:{port}/search?q={{query}}\n"
        result, rows, tmp, out_path = run(
            binary, search_config, ["--search", "fixture"],
            env_extra={"SEARCH_API_KEY": "test-key"})
        assert result.returncode == 0, result
        assert "FromSearch" in [r["title"] for r in rows], rows

        # Persistent validators: second run over the same output file sends
        # If-None-Match and gets 304; unchanged pages are not duplicated.
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            with open(config, "w") as f:
                f.write(base_config.replace("{TMP}", tmp))
            subprocess.run([binary, "--config", config], capture_output=True,
                           text=True, timeout=120)
            etag_hits.clear()
            result = subprocess.run([binary, "--config", config, "--recrawl",
                                     "--report-json"],
                                    capture_output=True, text=True, timeout=120)
            print(result.stdout, result.stderr)
            assert '"v1"' in etag_hits, etag_hits
            report = json.loads(result.stdout.strip().splitlines()[-1])
            assert report["not_modified"] >= 1, report
            # Query CLI over the file store.
            result = subprocess.run([binary, "--config", config,
                                     "--query", "second page"],
                                    capture_output=True, text=True, timeout=60)
            assert "Two" in result.stdout, result.stdout
    finally:
        server.shutdown()
        forbidden.shutdown()
    print("fixture test passed")

if __name__ == "__main__":
    main()
