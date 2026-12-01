#!/usr/bin/env python3
"""Dev-only page server for URL-read checks: cookies across redirects and refresh redirects.
usage: mock_pages.py <port>
  /redir        302 to /needs-cookie, setting cookie s=1
  /needs-cookie "cookie ok" when the request carries s=1, else "no cookie"
  /meta         HTML whose meta refresh points at /final
  /header       200 with `Refresh: 0; url=/final`
  /loop         meta refresh to itself (not followed)
  /final        "final page"
"""
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, status, body, ctype="text/html", extra=()):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        p = self.path
        if p == "/redir":
            self.send(302, "", extra=[("Location", "/needs-cookie"), ("Set-Cookie", "s=1; Path=/; HttpOnly")])
        elif p == "/needs-cookie":
            ok = "s=1" in (self.headers.get("Cookie") or "")
            self.send(200, "<html><body><p>%s</p></body></html>" % ("cookie ok" if ok else "no cookie"))
        elif p == "/meta":
            self.send(200, '<html><head><meta http-equiv="refresh" content="0; url=/final"></head><body>moved</body></html>')
        elif p == "/header":
            self.send(200, "<html><body>old</body></html>", extra=[("Refresh", "0; url=/final")])
        elif p == "/loop":
            self.send(200, '<html><head><meta http-equiv="Refresh" content="0;URL=/loop"></head><body>looping</body></html>')
        elif p == "/final":
            self.send(200, "<html><body><p>final page</p></body></html>")
        else:
            self.send(404, "nope", "text/plain")


ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
