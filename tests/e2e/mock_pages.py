#!/usr/bin/env python3
"""Dev-only page server for URL-read checks: cookies across redirects and refresh redirects.
usage: mock_pages.py <port>
  /redir        302 to /needs-cookie, setting cookie s=1
  /needs-cookie "cookie ok" when the request carries s=1, else "no cookie"
  /meta         HTML whose meta refresh points at /final
  /header       200 with `Refresh: 0; url=/final`
  /loop         meta refresh to itself (not followed)
  /delayed-away a download page whose meta refresh moves to another host after 3 s (not followed)
  /delayed-here a meta refresh to /final on this host after 3 s (followed)
  /final        "final page"
  /picky        403 unless the agent is a current-major Chrome sending navigation headers; then the agents tried
"""
import re
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    agents = []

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
        elif p == "/delayed-away":
            port = self.server.server_address[1]
            self.send(200, '<html><head><meta http-equiv="refresh" content="3; url=http://localhost:%d/final"></head>'
                      '<body><p>download page</p></body></html>' % port)
        elif p == "/delayed-here":
            self.send(200, '<html><head><meta http-equiv="refresh" content="3; url=/final"></head><body>wait</body></html>')
        elif p == "/final":
            self.send(200, "<html><body><p>final page</p></body></html>")
        elif p == "/picky":
            ua = self.headers.get("User-Agent") or ""
            H.agents.append(ua.split(" ")[0] if not ua.startswith("Mozilla/5.0 (c") else "TextBot")
            m = re.search(r"Chrome/(\d+)\.0\.0\.0", ua)
            if not m or int(m.group(1)) < 150 or self.headers.get("Sec-Fetch-Mode") != "navigate":
                self.send(403, "denied", "text/plain")
            else:
                self.send(200, "<html><body><p>agents %s</p></body></html>" % ",".join(H.agents))
        else:
            self.send(404, "nope", "text/plain")


ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
