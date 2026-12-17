#!/usr/bin/env python3
"""Integration test: crawl a local fixture site only. No live websites."""
import http.server, json, os, subprocess, sys, tempfile, threading

PAGES = {
    "/robots.txt": ("text/plain", "User-agent: *\nDisallow: /private/\n"),
    "/": ("text/html", "<title>Home</title><p>hello fixture</p>"
          "<a href='/page2'>two</a><a href='/private/secret'>secret</a>"
          "<a href='https://example.com/elsewhere'>external</a>"),
    "/page2": ("text/html", "<title>Two</title><p>second page</p><a href='/'>home</a>"),
    "/private/secret": ("text/html", "<title>Secret</title><p>must not be fetched</p>"),
}
hits = []

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        hits.append(self.path)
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
    server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
    port = server.server_address[1]
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.jsonl")
        config = os.path.join(tmp, "config.txt")
        with open(config, "w") as f:
            f.write(f"approved_domains = 127.0.0.1\nseeds = http://127.0.0.1:{port}/\n"
                    f"per_host_delay_ms = 0\nmax_depth = 2\noutput_path = {out}\n")
        result = subprocess.run([binary, "--config", config],
                                capture_output=True, text=True, timeout=60)
        print(result.stdout, result.stderr)
        assert result.returncode == 0, result
        rows = [json.loads(line) for line in open(out)]
        titles = sorted(r["title"] for r in rows)
        assert titles == ["Home", "Two"], titles
        assert "/private/secret" not in hits, hits
        assert all("example.com" not in r["url"] for r in rows)
    server.shutdown()
    print("fixture test passed; hits:", hits)

if __name__ == "__main__":
    main()
