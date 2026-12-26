#!/usr/bin/env python3
"""Dev-only mock of the provider usage / quota endpoints (tests/e2e/usage.sh, tests/tui/compare.sh).
Routes by path suffix, so any prefix works: omc reaches it through OMC_AUTH_URL_REWRITE (real origin -> a prefix
here), omp through models.yml provider baseUrl overrides. Every request is appended to $MOCK_LOG as
{method, path, headers (lower-cased), body}. Reset times are relative to the request time (+N hours and 30 s), so
countdowns render stable. MOCK_USAGE_EMPTY=1 answers every quota endpoint with 500. While the file $MOCK_CLAUDE_429
exists, Claude's /api/oauth/usage answers 429 with Retry-After: 3600. A bearer token that names one of ACCOUNTS gets that Claude
account's answers (tests/parity/usage_accounts.sh)."""
import datetime, json, os, sys, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = os.environ.get("MOCK_LOG")
CONSUMED = []


def iso(hours):
    t = datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(hours=hours, seconds=30)
    return t.strftime("%Y-%m-%dT%H:%M:%S.000Z")


def epoch(hours):
    return int(time.time() + hours * 3600 + 30)


def claude_usage():
    return {
        "five_hour": {"utilization": 42.0, "resets_at": iso(2)},
        "seven_day": {"utilization": 77.0, "resets_at": iso(72)},
        "seven_day_opus": None,
        "seven_day_sonnet": None,
        "limits": [{"kind": "weekly_scoped", "percent": 15, "resets_at": iso(72), "scope": {"model": {"display_name": "Fable"}},
                    "is_active": False}],
        "extra_usage": {"is_enabled": True, "monthly_limit": 5000, "used_credits": 1250, "currency": "USD"},
    }


def codex_usage():
    return {
        "plan_type": "plus",
        "rate_limit": {"allowed": True, "limit_reached": False,
                       "primary_window": {"used_percent": 35, "limit_window_seconds": 18000, "reset_after_seconds": 7230},
                       "secondary_window": {"used_percent": 60, "limit_window_seconds": 604800, "reset_at": epoch(96)}},
        "additional_rate_limits": [{"limit_name": "GPT-5.3-Codex-Spark", "metered_feature": "codex_bengalfox",
                                    "rate_limit": {"allowed": True, "limit_reached": False,
                                                   "primary_window": {"used_percent": 5, "limit_window_seconds": 18000,
                                                                      "reset_after_seconds": 18030}}}],
        "credits": {"has_credits": False, "unlimited": False, "balance": "0"},
        "rate_limit_reset_credits": {"available_count": 0 if CONSUMED else 2},
    }


def codex_credits():
    credits = [{"id": "rc_1", "reset_type": "rate_limit", "status": "redeemed" if CONSUMED else "available",
                "granted_at": iso(-240), "expires_at": iso(120), "title": "Saved reset"},
               {"id": "rc_2", "reset_type": "rate_limit", "status": "available", "granted_at": iso(-100), "expires_at": iso(480)}]
    return {"credits": credits, "available_count": 1 if CONSUMED else 2}


def window(percent, hours): return {"utilization": percent, "resets_at": iso(hours)}


def grant(name, label, left, days, usable, clears):
    return {"id": name, "label": label, "resets_total": 2, "resets_left": left, "starts_at": iso(-240), "ends_at": iso(24 * days), "paused": False,
            "usable_now": usable, "use_requires_limit": False, "clears": clears, "blocking": [], "percent_used": {}}


# several logins of one person and another whose sign-in expired: what /usage shows of accounts with organizations
ACCOUNTS = {
    "work": lambda: {"five_hour": window(42.0, 2), "seven_day": window(77.0, 72), "cedar_ember": {
        "eligible": True, "at_limit": False, "next_grant_id": "grant-1",
        "grants": [grant("grant-1", "Launch week", 1, 5, True, ["five_hour", "seven_day"]), grant("grant-2", "Anniversary", 1, 20, False, ["five_hour"])]}},
    "home": lambda: {"five_hour": window(5.0, 4), "seven_day": window(100.0, 30), "seven_day_opus": window(12.0, 30)},
    "expired": None,
}


ROUTES_GET = {
    "/api/oauth/usage": claude_usage,
    "/api/oauth/profile": lambda: {"account": {"uuid": "acct-claude-1", "email": "claude.user@example.com"},
                                   "organization": {"organization_type": "claude_max", "rate_limit_tier": "default_claude_max_20x"}},
    "/backend-api/wham/usage": codex_usage,
    "/backend-api/wham/rate-limit-reset-credits": codex_credits,
    "/backend-api/accounts/verified_access": lambda: {"programs": [{"program": "cyber", "state": "active", "grants": []}]},
    # $MOCK_COPILOT_CREDITS names a file: while it exists the account is usage-billed (token_based_billing)
    "/copilot_internal/user": lambda: {
        **({"token_based_billing": True} if os.path.exists(os.environ.get("MOCK_COPILOT_CREDITS", "/nonexistent")) else {}),
        "copilot_plan": "individual", "quota_reset_date": iso(240),
        "quota_snapshots": {
            "premium_interactions": {"entitlement": 300, "remaining": 120, "percent_remaining": 40, "unlimited": False,
                                     "overage_count": 0, "overage_permitted": False, "quota_id": "premium_interactions",
                                     "quota_remaining": 120},
            "chat": {"entitlement": 0, "remaining": 0, "percent_remaining": 100, "unlimited": True, "quota_id": "chat"},
            "completions": {"entitlement": 0, "remaining": 0, "percent_remaining": 100, "unlimited": True, "quota_id": "completions"}}},
    "/user": lambda: {"login": "octocat"},
    "/api/monitor/usage/quota/limit": lambda: {
        "success": True, "code": 200, "msg": "ok",
        "data": {"level": "pro", "limits": [
            {"type": "TOKENS_LIMIT", "unit": 3, "number": 5, "percentage": 12, "nextResetTime": epoch(3) * 1000},
            {"type": "TIME_LIMIT", "unit": 5, "number": 1, "usage": 1000, "currentValue": 250, "remaining": 750, "percentage": 25,
             "nextResetTime": epoch(400) * 1000}]}},
    "/api/monitor/usage/model-usage": lambda: {"success": True, "data": {"totalUsage": 12345}},
    "/api_keys/rate_limits": lambda: {"data": {
        "accessPermitted": True, "apiTier": {"id": "paid", "isCharged": True}, "nextEpochBegins": iso(300),
        "balances": {"USD": 12.5, "DIEM": "0.0456", "BUNDLED_CREDITS": 0}}},
    "/v2/quotas": lambda: {
        "planWeeklyLimit": {"percentRemaining": 60, "nextRegenAt": iso(30), "nextRegenPercent": 2}},
}

ROUTES_POST = {
    "/v1internal:loadCodeAssist": lambda b: {"cloudaicompanionProject": "proj-gemini-1",
                                             "currentTier": {"id": "free-tier", "name": "Gemini Code Assist"}},
    "/v1internal:retrieveUserQuota": lambda b: {"buckets": [
        {"modelId": "gemini-2.5-pro", "remainingFraction": 0.8, "resetTime": iso(20)},
        {"modelId": "gemini-2.5-flash", "remainingFraction": 1, "resetTime": iso(20)}]},
}


def path_ends(path, suffix): return path.split("?")[0].endswith(suffix)


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def reply(self, code, obj):
        b = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def log(self, method, body):
        if LOG:
            with open(LOG, "a") as f:
                f.write(json.dumps({"method": method, "path": self.path, "headers": {k.lower(): v for k, v in self.headers.items()},
                                    "body": body}) + "\n")

    def route(self, table):
        path = self.path.split("?")[0]
        for suffix in sorted(table, key=len, reverse=True):
            if path.endswith(suffix):
                return table[suffix]
        return None

    def do_GET(self):
        self.log("GET", None)
        fn = self.route(ROUTES_GET)
        if not fn:
            return self.reply(404, {"error": "not found: " + self.path})
        if os.environ.get("MOCK_USAGE_EMPTY") == "1":
            return self.reply(500, {"error": "unavailable"})
        if self.path.split("?")[0].endswith("/api/oauth/usage") and os.path.exists(os.environ.get("MOCK_CLAUDE_429", "/nonexistent")):
            b = b'{"error":{"type":"rate_limit_error","message":"Rate limited"}}'
            self.send_response(429)
            self.send_header("Retry-After", "3600")
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(b)))
            self.end_headers()
            self.wfile.write(b)
            return
        if path_ends(self.path, "/api/oauth/usage"):
            for name, usage in ACCOUNTS.items():
                if self.headers.get("Authorization", "").endswith("-" + name): return self.reply(200, usage()) if usage else self.reply(401, {"error": "expired"})
        return self.reply(200, fn())

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        self.log("POST", body)
        path = self.path.split("?")[0]
        if path.endswith("/wham/rate-limit-reset-credits/consume"):
            CONSUMED.append(body.get("credit_id"))
            return self.reply(200, {"code": "reset"})
        fn = self.route(ROUTES_POST)
        if not fn:
            return self.reply(404, {"error": "not found: " + self.path})
        if os.environ.get("MOCK_USAGE_EMPTY") == "1":
            return self.reply(500, {"error": "unavailable"})
        return self.reply(200, fn(body))


class S(ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


S(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
