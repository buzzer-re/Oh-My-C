#!/usr/bin/env python3
"""Dev-only mock Google endpoints for omc end-to-end tests (never real credentials).

  POST /token                                   OAuth2 token endpoint: jwt-bearer grant (service-account ADC) whose
                                                assertion must be an RS256 JWT from sa@mock.iam.gserviceaccount.com
                                                -> access token ya29.mock-sa
  POST /v1beta1/projects/P/locations/L/publishers/google/models/M:streamGenerateContent?alt=sse
                                                Vertex AI (Bearer ya29.mock-sa), Gemini SSE chunks
  POST /v1beta/interactions:createPerUserQuota  Gemini Interactions (Google AI Ultra, Bearer ultra-tok): step events
                                                (step.start/step.delta/step.stop, interaction.completed); a
                                                google_search tool -> a grounded answer with url_citation annotations;
                                                "quota:allowance" -> 429 monthly allowance (RetryInfo 3600s), "quota:plan"
                                                -> 403 plan eligibility, "quota:scope" -> 403 insufficient scopes
Replies: last user text "bash:<cmd>" -> functionCall bash; a functionResponse -> "Tool said: <output>";
"segments:<n>" -> a long decode split into n segments (Gemini 4 Hydrogen): each but the last ends with finishReason
CONTINUATION + continuationToken "tok-<k>", and a resend carrying that token (top level)
streams segment k+1 ("seg<k+1> "); usage is per segment (prompt 12 + 4 per earlier segment, 4 candidates);
anything else -> a thought part plus "plain google answer".
Requests are appended to $MOCK_LOG (JSONL: path, headers subset, body)."""
import base64, json, os, sys, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = os.environ.get("MOCK_LOG")


def b64url_json(seg):
    seg += "=" * (-len(seg) % 4)
    return json.loads(base64.urlsafe_b64decode(seg))


def segment_reply(contents, token):
    """`segments:<n>` long decode: (parts, finish, continuationToken, usage) of the segment after `token`, else None"""
    last = contents[-1] if contents else {}
    text = "".join(p.get("text", "") for p in last.get("parts", []) if not p.get("text", "").startswith("<system-reminder>"))
    if not text.startswith("segments:"):
        return None
    n = int(text[9:])
    k = int(token[4:]) if token else 0
    usage = {"promptTokenCount": 12 + 4 * k, "candidatesTokenCount": 4, "totalTokenCount": 16 + 4 * k}
    if k + 1 < n:
        return [{"text": "seg%d " % (k + 1)}], "CONTINUATION", "tok-%d" % (k + 1), usage
    return [{"text": "seg%d" % (k + 1)}], "STOP", None, usage


def reply_parts(contents, plain):
    last = contents[-1] if contents else {}
    parts = last.get("parts", [])
    responses = [p["functionResponse"] for p in parts if "functionResponse" in p]
    if responses:
        out = responses[0].get("response", {})
        said = str(out.get("output", out.get("error", ""))).strip()
        return [{"text": "Tool said: "}, {"text": said}], "STOP"
    text = "".join(p.get("text", "") for p in parts if not p.get("text", "").startswith("<system-reminder>"))
    if text.startswith("bash:"):
        return [{"functionCall": {"name": "bash", "args": {"command": text[5:]}}, "thoughtSignature": "c2ln"}], "STOP"
    return [{"text": "hmm", "thought": True, "thoughtSignature": "c2ln"}, {"text": plain}], "STOP"


def interaction_events(req):
    """(status, events | error body) for one Interactions request"""
    steps = req.get("input", [])
    last = steps[-1] if steps else {}
    if any(t.get("type") == "google_search" for t in req.get("tools", [])):
        text = "Ultra grounded answer"
        return 200, [
            {"event_type": "step.start", "index": 0, "step": {"type": "google_search_call"}},
            {"event_type": "step.delta", "index": 0, "delta": {"type": "google_search_call", "arguments": {"queries": ["ultra q"]}}},
            {"event_type": "step.start", "index": 1, "step": {"type": "model_output"}},
            {"event_type": "step.delta", "index": 1, "delta": {"type": "text", "text": text}},
            {"event_type": "step.delta", "index": 1, "delta": {"type": "text_annotation_delta", "annotations": [
                {"type": "url_citation", "url": "https://ultra.example/a", "title": "Ultra A", "start_index": 0, "end_index": 5}]}},
            {"event_type": "interaction.completed", "interaction": {"status": "completed", "model": req.get("model"), "usage": {
                "total_input_tokens": 7, "total_output_tokens": 3, "total_tokens": 10,
                "grounding_tool_count": [{"type": "google_search", "count": 1}]}}}]
    if last.get("type") == "function_result":
        return 200, [
            {"event_type": "step.start", "index": 0, "step": {"type": "model_output", "content": [{"type": "text", "text": "Tool said: "}]}},
            {"event_type": "step.delta", "index": 0, "delta": {"type": "text", "text": str(last.get("result", "")).strip()}},
            {"event_type": "step.stop", "index": 0},
            {"event_type": "interaction.completed", "interaction": {"status": "completed"}}]
    text = "".join(c.get("text", "") for c in last.get("content", []) if not c.get("text", "").startswith("<system-reminder>"))
    if text == "quota:allowance":
        return 429, {"error": {"code": 429, "status": "RESOURCE_EXHAUSTED", "message": "You exceeded your current quota. Please upgrade your tier.",
                               "details": [{"@type": "type.googleapis.com/google.rpc.QuotaFailure", "violations": [
                                   {"quotaId": "GenerateRequestsPerMonthPerUser", "quotaValue": "100"}]},
                                   {"@type": "type.googleapis.com/google.rpc.RetryInfo", "retryDelay": "3600s"}]}}
    if text == "quota:plan":
        return 403, [{"error": {"code": 403, "status": "PERMISSION_DENIED", "message": "The caller does not have permission"}}]
    if text == "quota:scope":
        return 403, {"error": {"code": 403, "status": "PERMISSION_DENIED", "message": "Request had insufficient authentication scopes.",
                               "details": [{"@type": "type.googleapis.com/google.rpc.ErrorInfo", "reason": "ACCESS_TOKEN_SCOPE_INSUFFICIENT"}]}}
    if text == "status:failed":
        return 200, [
            {"event_type": "interaction.created", "interaction": {"status": "in_progress"}},
            {"event_type": "interaction.completed", "interaction": {"status": "failed", "errors": [
                {"message": " Output blocked ", "code": "blocked"}, {"code": 13}]}}]
    if text.startswith("bash:"):
        return 200, [
            {"event_type": "step.start", "index": 0, "step": {"type": "thought", "signature": "c2ln"}},
            {"event_type": "step.stop", "index": 0},
            {"event_type": "step.start", "index": 1, "step": {"type": "function_call", "id": "call-u1", "name": "bash", "arguments": {}}},
            {"event_type": "step.delta", "index": 1, "delta": {"type": "arguments_delta", "arguments": json.dumps({"command": text[5:]})}},
            {"event_type": "step.stop", "index": 1},
            {"event_type": "interaction.completed", "interaction": {"status": "requires_action"}}]
    return 200, [
        {"event_type": "interaction.created", "interaction": {"status": "in_progress"}},
        {"event_type": "step.start", "index": 0, "step": {"type": "thought", "signature": "c2ln", "summary": [{"type": "text", "text": "hmm"}]}},
        {"event_type": "step.stop", "index": 0},
        {"event_type": "step.delta", "index": 1, "delta": {"type": "text", "text": "plain ultra answer"}},
        {"event_type": "interaction.completed", "interaction": {"status": "completed", "usage": {
            "total_input_tokens": 12, "total_output_tokens": 4, "total_thought_tokens": 2, "total_tokens": 18}}}]


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def send(self, status, body, ctype="application/json"):
        data = body.encode() if isinstance(body, str) else body
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        # Google AI Ultra usage (usage/google-ai-ultra.ts): one answer per plan model; flash-lite's spent allowance
        # omits remainingPercentage (proto3 zero), carbon and hydrogen fail (their limits are dropped)
        path, auth = self.path, self.headers.get("Authorization", "")
        if not path.endswith(":getUsagePerUserQuota"):
            return self.send(404, '{"error":{"code":404,"message":"not found"}}')
        if auth != "Bearer ultra-tok":
            return self.send(401, '{"error":{"code":401,"status":"UNAUTHENTICATED"}}')
        model = path.rsplit("/", 1)[-1].split(":")[0]
        if model == "gemini-4-neon":
            return self.send(200, '{"quotaItems":[{"type":"TOKENS","resetTime":"2099-01-01T00:00:00Z","remainingPercentage":62.5}]}')
        if model == "gemini-3.5-flash-lite":
            return self.send(200, '{"quotaItems":[{"type":"REQUESTS","resetTime":"2099-01-01T00:00:00Z"}]}')
        return self.send(503, '{"error":{"code":503,"status":"UNAVAILABLE"}}')

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        path = self.path
        auth = self.headers.get("Authorization", "")
        if LOG:
            try:
                body = json.loads(raw)
            except ValueError:
                body = raw.decode()
            with open(LOG, "a") as f:
                f.write(json.dumps({"path": path, "ua": self.headers.get("User-Agent", ""),
                                    "auth": auth, "body": body}) + "\n")
        if path == "/token":
            form = urllib.parse.parse_qs(raw.decode())
            if form.get("grant_type") != ["urn:ietf:params:oauth:grant-type:jwt-bearer"]:
                return self.send(400, '{"error":"unsupported_grant_type"}')
            segs = form.get("assertion", [""])[0].split(".")
            if len(segs) != 3:
                return self.send(400, '{"error":"invalid_grant"}')
            hdr, claims = b64url_json(segs[0]), b64url_json(segs[1])
            if hdr.get("alg") != "RS256" or claims.get("iss") != "sa@mock.iam.gserviceaccount.com" \
                    or claims.get("exp", 0) - claims.get("iat", 0) != 3600 or not segs[2]:
                return self.send(400, '{"error":"invalid_grant"}')
            return self.send(200, '{"access_token":"ya29.mock-sa","expires_in":3600,"token_type":"Bearer"}')
        req = json.loads(raw)
        if path.endswith("/interactions:createPerUserQuota"):
            if auth != "Bearer ultra-tok":
                return self.send(401, '[{"error":{"code":401,"message":"Request had invalid authentication credentials.","status":"UNAUTHENTICATED"}}]')
            status, out = interaction_events(req)
            if status != 200:
                return self.send(status, json.dumps(out))
            chunks, wrap = out, (lambda c: c)
        # Vertex: ADC (the service-account bearer) or the API key `vx-key`, on the project path or the express one
        elif path.startswith(("/v1beta1/projects/", "/v1beta1/publishers/")) and ":streamGenerateContent" in path:
            if auth != "Bearer ya29.mock-sa" and self.headers.get("x-goog-api-key") != "vx-key":
                return self.send(401, '{"error":{"code":401,"message":"Request had invalid authentication credentials.","status":"UNAUTHENTICATED"}}')
            seg = segment_reply(req.get("contents", []), req.get("continuationToken"))
            parts, finish = seg[:2] if seg else reply_parts(req.get("contents", []), "plain google answer")
            chunks = [{"candidates": [{"content": {"role": "model", "parts": [p]}}]} for p in parts]
            chunks[-1]["candidates"][0]["finishReason"] = finish
            if seg and seg[2]: chunks[-1]["candidates"][0]["continuationToken"] = seg[2]
            chunks[-1]["usageMetadata"] = seg[3] if seg else {"promptTokenCount": 12, "candidatesTokenCount": 4, "totalTokenCount": 16}
            wrap = lambda c: c
        else:
            return self.send(404, '{"error":{"code":404,"message":"not found"}}')
        data = b"".join(b"data: " + json.dumps(wrap(c)).encode() + b"\r\n\r\n" for c in chunks)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        for i in range(0, len(data), 29):
            c = data[i:i + 29]
            self.wfile.write(b"%x\r\n%s\r\n" % (len(c), c))
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
