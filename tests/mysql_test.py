#!/usr/bin/env python3
"""MySQL/MariaDB store test. Skips unless SEARCHBOT_TEST_DB_* is set.

CI provides a MariaDB and a MySQL 8 service; locally, point it at a
throwaway server. The schema must already be applied to the test database.
Crawls a local fixture site only.
"""
import http.server, json, os, subprocess, sys, tempfile, threading

PAGES = {
    "/robots.txt": ("text/plain", "User-agent: *\n"),
    "/": ("text/html",
          "<title>DbHome</title><meta property='og:title' content='OG Db'>"
          "<script type='application/ld+json'>{\"@type\":\"Thing\"}</script>"
          "<p>'; DROP TABLE pages; --</p><a href='/two'>two</a>"),
    "/two": ("text/html", "<title>DbTwo</title><p>second db page</p>"),
}

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path in PAGES:
            ctype, body = PAGES[self.path]
            data = body.encode()
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        else:
            self.send_response(404); self.end_headers()
    def log_message(self, *args):
        pass

def main():
    binary = sys.argv[1]
    if not os.environ.get("SEARCHBOT_TEST_DB_HOST"):
        print("mysql test skipped: SEARCHBOT_TEST_DB_HOST not set")
        return
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = dict(os.environ)
    env.update({
        "SEARCHBOT_DB_HOST": os.environ["SEARCHBOT_TEST_DB_HOST"],
        "SEARCHBOT_DB_PORT": os.environ.get("SEARCHBOT_TEST_DB_PORT", "3306"),
        "SEARCHBOT_DB_USER": os.environ.get("SEARCHBOT_TEST_DB_USER", "searchbot"),
        "SEARCHBOT_DB_PASSWORD": os.environ.get("SEARCHBOT_TEST_DB_PASSWORD", ""),
        "SEARCHBOT_DB_NAME": os.environ.get("SEARCHBOT_TEST_DB_NAME", "searchbot"),
    })
    try:
        with tempfile.TemporaryDirectory() as tmp:
            config = os.path.join(tmp, "config.txt")
            with open(config, "w") as f:
                f.write("approved_domains = 127.0.0.1\n"
                        f"seeds = http://127.0.0.1:{port}/\n"
                        "per_host_delay_ms = 0\nmax_depth = 2\n"
                        "allow_private_addresses = true\n"
                        "allow_nonstandard_ports = true\n"
                        "follow_sitemaps = false\nstore = mysql\n")
            for run_no in (1, 2):  # second run: unchanged pages skipped
                result = subprocess.run([binary, "--config", config, "--report-json"],
                                        capture_output=True, text=True,
                                        timeout=120, env=env)
                print(result.stdout, result.stderr)
                assert result.returncode == 0, result
                report = json.loads(result.stdout.strip().splitlines()[-1])
                if run_no == 1:
                    assert report["stored"] == 2, report
                else:
                    assert report["unchanged"] == 2, report
            result = subprocess.run([binary, "--config", config,
                                     "--query", "second db page"],
                                    capture_output=True, text=True,
                                    timeout=60, env=env)
            print(result.stdout, result.stderr)
            assert "DbTwo" in result.stdout, result.stdout
    finally:
        server.shutdown()
    print("mysql test passed")

if __name__ == "__main__":
    main()
