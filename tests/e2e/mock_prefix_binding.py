#!/usr/bin/env python3
"""A chat-completions gateway in front of Claude: a conversation's first reply carries signed reasoning_details, and any
request that replays them is refused as bound to another conversation prefix. argv: port, log (one line per request with a
reply in its history, which leaves out capability probes: how many signed entries it carried)."""
import json, sys
from http.server import BaseHTTPRequestHandler, HTTPServer


class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        signed = sum(1 for m in body["messages"] for d in m.get("reasoning_details", []) if d.get("signature"))
        replied = any(m["role"] == "assistant" for m in body["messages"])
        if replied: open(sys.argv[2], "a").write("%d\n" % signed)
        if signed:
            out = json.dumps({"error": {"message": "messages.1.content.0: Invalid `signature` in `thinking` block: it is bound to "
                                                   "a different conversation", "type": "invalid_request_error"}}).encode()
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
        else:
            delta = {"content": "second" if replied else "first"}
            if not replied: delta["reasoning_details"] = [{"type": "reasoning.text", "text": "t", "signature": "sig-1"}]
            chunk = {"id": "c", "choices": [{"index": 0, "delta": delta, "finish_reason": "stop"}]}
            out = ("data: %s\n\ndata: [DONE]\n\n" % json.dumps(chunk)).encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)


HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
