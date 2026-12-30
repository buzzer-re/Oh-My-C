#!/usr/bin/env python3
"""Dev-only mock for provider request shaping (tests/e2e/providers_transport.sh). omc reaches it through
OMC_PROVIDER_URL_REWRITE, so each real origin maps to a path prefix here and the logged path shows which URL omc
built. Every request is appended to $MOCK_LOG as {method, path, headers (lower-cased), body}.

Protocols (chosen by path suffix):
  .../chat/completions  OpenAI Chat Completions SSE      .../responses  OpenAI Responses SSE
  .../messages          Anthropic Messages SSE           .../v1/systemone, .../decisions, .../ai/run/<model> (.../workers-ai/run/<model> unwrapped)  native judgments
A user message "bash:<cmd>" gets a bash tool call (chat completions / anthropic), "read:<path>" a read call (anthropic), "call:<tool>:<json args>" any tool
(chat completions), a tool result gets the final text.
.../images/generations, .../images/edits, .../images: a one-image b64_json answer (HTTP 500 when the body mentions
"fail"). An Anthropic request forcing a named tool (tool_choice {type: "tool"}) gets a call to it (think: fixed thoughts).
MOCK_CACHE_TOKENS=<n> reports <n> cache-write tokens on a new Anthropic request and <n> cache-read tokens on a repeated one.
Anthropic "drop:<mode>:<n>:<text>" (the latest user message): the first <n> requests stream <text> and then drop the
connection ("stall": silent for $MOCK_STALL_SECS (60), "close": FIN before the last chunk, "rst": TCP reset); later
requests answer "resumed after drop" (turn recovery checks, tests/e2e/stall.sh).
Anthropic "script:<file>" streams the scripted turns of a JSON file (a list of turns, each a list of blocks
{"thinking": s} / {"text": s} / {"tool": name, "input": {...}}), the turn after as many as already answered, in
8-character deltas with $MOCK_DELAY between them (tests/tui live streaming comparisons).
Anthropic "think:<x>" streams unsigned reasoning before the answer; "refusecot:<x>" is refused (stop_details category
reasoning_extraction, before any output) while an assistant text block replays that reasoning (tests/e2e/refusal.sh);
"refuseon:<model>,<model>:<x>" is refused before any output (category cyber) on every request to a listed model id.
Anthropic requests under a path containing "nostrict" answer a 400 refusing the first strict tool.
Paths under /deny answer 403 to Copilot-Integration-Id copilot-chat (identity fallback test).
OpenAI Responses: "CTX=<n>" in the latest user text reports <n> input tokens; /responses/compact answers 404
(model_not_found) when the request carries "COMPACT404" (the remote speculation latch, tests/e2e/compaction.sh).
MOCK_OPENAI_SCHEMA_CHECK=1 makes .../responses refuse function parameters OpenAI's validator rejects (a lookaround or a
nested character class in a pattern or patternProperties key, oneOf, an object node without properties) with OpenAI's
400 invalid_function_parameters (tests/e2e/provider_wire.sh)."""
import json, os, re, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = os.environ.get("MOCK_LOG")
SEEN = set()
REFUSED = set()  # refuse: prompts already refused once
DROPS = {}  # drop command -> requests dropped so far
CARRIED_THOUGHT = "Private chain of thought."  # think: reasoning; refusecot: refuses a request replaying it as text


def latest_user_text(body):
    for m in reversed(body.get("messages") or []):
        if m.get("role") != "user":
            continue
        c = m.get("content")
        t = c if isinstance(c, str) else "".join(x.get("text", "") for x in c or [] if isinstance(x, dict))
        t = t.rsplit("</system-reminder>", 1)[-1].strip()  # omp prepends the date/cwd reminder to the prompt
        if t and not t.startswith("<system"):
            return t
    return ""


def drop_connection(handler, mode):
    import select, socket, struct, time
    sock = handler.connection
    if mode == "stall":
        end = time.time() + float(os.environ.get("MOCK_STALL_SECS") or 60)
        while time.time() < end:
            r, _, _ = select.select([sock], [], [], 0.2)
            try:
                if r and not sock.recv(1, socket.MSG_PEEK):
                    break
            except OSError:
                break
    elif mode == "rst":
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    else:
        sock.shutdown(socket.SHUT_RDWR)
    handler.close_connection = True
    try:
        sock.close()
    except OSError:
        pass


def openai_unsupported_regex(p):
    """a lookaround group, or an unescaped `[` inside a character class (OpenAI reads it as a nested class)"""
    in_class, i = False, 0
    while i < len(p):
        c = p[i]
        if c == "\\":
            i += 1
        elif in_class:
            if c == "]":
                in_class = False
            elif c == "[":
                return True
        elif c == "[":
            in_class = True
        elif c == "(" and p[i + 1:i + 2] == "?" and (p[i + 2:i + 3] in ("=", "!") or p[i + 2:i + 4] in ("<=", "<!")):
            return True
        i += 1
    return False


def openai_schema_error(node, where="parameters"):
    """the first construct OpenAI's tool-schema validator refuses, or None (literal payloads are not schemas)"""
    if isinstance(node, list):
        return next((e for e in (openai_schema_error(x, where) for x in node) if e), None)
    if not isinstance(node, dict):
        return None
    if isinstance(node.get("pattern"), str) and openai_unsupported_regex(node["pattern"]):
        return "%s: pattern %r is not a supported regular expression" % (where, node["pattern"])
    if "oneOf" in node:
        return "%s: 'oneOf' is not permitted" % where
    t = node.get("type")
    if (t == "object" or (isinstance(t, list) and "object" in t)) and "properties" not in node:
        return "%s: object schema missing properties" % where
    for k in node.get("patternProperties") or {}:
        if openai_unsupported_regex(k):
            return "%s: patternProperties key %r is not a supported regular expression" % (where, k)
    for k, v in node.items():
        if k in ("enum", "const", "default", "examples"):
            continue
        if k in ("properties", "patternProperties", "$defs", "definitions", "dependentSchemas") and isinstance(v, dict):
            err = next((e for e in (openai_schema_error(x, "%s.%s.%s" % (where, k, n)) for n, x in v.items()) if e), None)
        else:
            err = openai_schema_error(v, "%s.%s" % (where, k))
        if err:
            return err
    return None


def text_of(msg):
    c = msg.get("content")
    if isinstance(c, str):
        return c
    out = ""
    for p in c or []:
        if isinstance(p, dict) and p.get("type") in ("text", "input_text") and not p.get("text", "").startswith("<system-reminder>"):
            out += p.get("text", "")
    return out


def last_turn(body):
    msgs = body.get("messages") or body.get("input") or []
    last = msgs[-1] if msgs else {}
    role = last.get("role")
    if role == "tool":
        return "tool", text_of(last)
    if role == "user" and isinstance(last.get("content"), list) and any(
            isinstance(p, dict) and p.get("type") == "tool_result" for p in last["content"]):
        res = [p for p in last["content"] if p.get("type") == "tool_result"][-1]
        c = res.get("content")
        return "tool", c if isinstance(c, str) else "".join(x.get("text", "") for x in c or [])
    return "user", text_of(last)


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

    def sse_start(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

    def chunk(self, data):
        self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data))
        self.wfile.flush()

    def ev(self, obj, event=None):
        s = (f"event: {event}\n" if event else "") + "data: " + json.dumps(obj) + "\n\n"
        self.chunk(s.encode())

    def end(self):
        self.chunk(b"")

    def do_POST(self):
        raw = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        try:
            body = json.loads(raw or b"{}")
        except ValueError:
            body = {}
        path = self.path
        if LOG:
            with open(LOG, "a") as f:
                f.write(json.dumps({"method": "POST", "path": path, "headers": {k.lower(): v for k, v in self.headers.items()},
                                    "body": body}) + "\n")
        path = path.split("?")[0]  # routing ignores query strings (omp's Anthropic client adds ?beta=true)
        if path.startswith("/deny") and self.headers.get("Copilot-Integration-Id") == "copilot-chat":
            return self.reply(403, {"error": {"message": "integration not allowed", "code": "forbidden"}})
        if path.endswith("/decisions") and isinstance(body.get("questions"), list):
            # OpenAI Decisions: questions and answers are arrays
            out = []
            for q in body["questions"]:
                t, name = q.get("type"), q.get("name")
                if t == "predicate":
                    out.append({"type": t, "name": name, "probability": 0.9})
                elif t == "choice":
                    first = q["choices"][0]["value"]
                    out.append({"type": t, "name": name, "choice": first, "probabilities": [{"value": first, "probability": 1}], "confidence": 1})
                else:
                    out.append({"type": t, "name": name, "score": 2, "probabilities": [{"value": 2, "probability": 1}], "confidence": 1})
            return self.reply(200, {"model": body.get("model"), "answers": out, "usage": {"input_tokens": 10, "output_tokens": 2}})
        if path.endswith("/v1/systemone") or path.endswith("/decisions") or "/ai/run/" in path or "/workers-ai/run/" in path:
            answers = {}
            for qid, q in (body.get("questions") or {}).items():
                t = q.get("type")
                if t == "bool" or t == "noul":
                    answers[qid] = {"type": t, t: 0.9}
                elif t == "choice":
                    first = next(iter(q.get("criteria") or {"a": ""}))
                    answers[qid] = {"type": "choice", "choice": first, "probabilities": {first: 1}, "confidence": 1}
                else:
                    answers[qid] = {"type": "score", "score": 2, "probabilities": {"2": 1}, "confidence": 1}
            res = {"model": body.get("model"), "answers": answers, "usage": {"input_tokens": 10, "output_tokens": 2}}
            # a Workers AI proxy route (no account in the path) answers the unwrapped System One body
            wrapped = "/ai/run/" in path and "/workers-ai/run/" not in path
            return self.reply(200, {"result": res, "success": True, "errors": []} if wrapped else res)
        if path.endswith("/images/generations") or path.endswith("/images/edits") or path.endswith("/images"):
            # image generation (openai-images / openrouter-images): one 4x3 PNG, or an error for prompts asking for it
            if "fail" in json.dumps(body):
                return self.reply(500, {"error": {"message": "image backend down"}})
            png = "iVBORw0KGgoAAAANSUhEUgAAAAQAAAADCAIAAAA7ljmRAAAAEElEQVR4nGP4z8AARww4OQD1MQv1NXv7ggAAAABJRU5ErkJggg=="
            return self.reply(200, {"created": 1, "data": [{"b64_json": png}], "usage": {"input_tokens": 12, "output_tokens": 34}})
        if path.endswith("/responses/compact") and "COMPACT404" in json.dumps(body):
            # a compaction endpoint that does not serve the model: a non-retriable rejection
            return self.reply(404, {"error": {"message": "The model mock-r does not exist", "type": "invalid_request_error",
                                              "code": "model_not_found"}})
        if path.endswith("/responses/compact"):
            # OpenAI remote compaction: the retained user turns plus an opaque compaction item
            users = [i for i in body.get("input") or [] if i.get("type") == "message" and i.get("role") == "user"]
            out = users[-1:] + [{"type": "compaction", "id": "cmp_1", "encrypted_content": "ENC:%d" % len(body.get("input") or []),
                                 "internal_chat_message_metadata_passthrough": {"turn_id": "turn_0"}}]
            return self.reply(200, {"id": "resp_c", "object": "response.compaction", "output": out,
                                    "usage": {"input_tokens": 1234, "output_tokens": 56, "total_tokens": 1290,
                                              "input_tokens_details": {"cached_tokens": 1000}}})
        kind, text = last_turn(body)
        if path.endswith("/messages") and body.get("compaction") is not None:
            # Anthropic on-demand compaction: a signed compaction block, stop_reason "compaction"
            self.sse_start()
            self.ev({"type": "message_start", "message": {"id": "m1", "role": "assistant", "model": body.get("model"), "content": [],
                                                          "usage": {"input_tokens": 900, "output_tokens": 0}}}, "message_start")
            self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "compaction", "content": "Native summary of the session.",
                                                                                  "signature": "SIG123"}}, "content_block_start")
            self.ev({"type": "content_block_stop", "index": 0}, "content_block_stop")
            self.ev({"type": "message_delta", "delta": {"stop_reason": "compaction"}, "usage": {"output_tokens": 40}}, "message_delta")
            self.ev({"type": "message_stop"}, "message_stop")
            return self.end()
        if path.endswith("/chat/completions"):
            self.sse_start()
            if kind == "user" and text.startswith(("bash:", "call:")):
                if text.startswith("call:"):
                    name, _, args = text[5:].partition(":")
                else:
                    name, args = "bash", json.dumps({"command": text[5:]})
                tc = {"index": 0, "id": "call_1", "type": "function", "function": {"name": name, "arguments": args}}
                self.ev({"choices": [{"index": 0, "delta": {"tool_calls": [tc]}}]})
                self.ev({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
            else:
                answer = ("Tool said: " + text.strip()) if kind == "tool" else "plain provider answer"
                self.ev({"choices": [{"index": 0, "delta": {"content": answer}}]})
                self.ev({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 5, "completion_tokens": 3}})
            self.chunk(b"data: [DONE]\n\n")
            return self.end()
        if path.endswith("/responses") and any(t.get("type") == "image_generation" for t in body.get("tools") or []):
            # hosted image generation over a Responses carrier: a non-streaming image_generation_call (SSE when asked to stream)
            png = "iVBORw0KGgoAAAANSUhEUgAAAAQAAAADCAIAAAA7ljmRAAAAEElEQVR4nGP4z8AARww4OQD1MQv1NXv7ggAAAABJRU5ErkJggg=="
            tool = body["tools"][0]
            if body.get("stream"):  # the Codex backend streams: the finished items, then a response without them
                self.sse_start()
                self.ev({"type": "response.output_item.done", "item": {"type": "image_generation_call", "result": png, "size": "1024x1024"}})
                self.ev({"type": "response.completed", "response": {"id": "resp_img", "output": [],
                         "tools": [{"type": "image_generation", "model": "gpt-image-codex"}], "usage": {"input_tokens": 7, "output_tokens": 9}}})
                return self.end()
            return self.reply(200, {"id": "resp_img", "output": [
                {"type": "image_generation_call", "result": png, "size": tool.get("size", "1024x1024"), "quality": "high"},
                {"type": "message", "content": [{"type": "output_text", "text": "Here is the image."}]}],
                "tools": [{"type": "image_generation", "model": "gpt-image-2-2026"}], "usage": {"input_tokens": 7, "output_tokens": 9}})
        if path.endswith("/responses") and os.environ.get("MOCK_OPENAI_SCHEMA_CHECK"):
            for i, t in enumerate(body.get("tools") or []):
                err = t.get("type") == "function" and openai_schema_error(t.get("parameters"))
                if err:
                    return self.reply(400, {"error": {"message": "Invalid schema for function '%s': %s." % (t.get("name"), err),
                                                      "type": "invalid_request_error", "param": "tools[%d].parameters" % i,
                                                      "code": "invalid_function_parameters"}})
        if path.endswith("/responses"):
            self.sse_start()
            last = (body.get("input") or [{}])[-1]
            ltext = next((p.get("text", "") for p in reversed(last.get("content") or []) if isinstance(p, dict)), "") if isinstance(last.get("content"), list) else ""
            if ltext.startswith("bash:"):  # the declared name of the bash tool, as the host would return it
                name = next((t["name"] for t in body.get("tools") or [] if t.get("name", "").endswith("bash")), "bash")
                call = {"type": "function_call", "id": "fc_1", "call_id": "call_1", "name": name, "arguments": json.dumps({"command": ltext[5:]})}
                self.ev({"type": "response.created", "response": {"id": "resp_1"}})
                self.ev({"type": "response.output_item.added", "output_index": 0, "item": dict(call, arguments="")})
                self.ev({"type": "response.output_item.done", "output_index": 0, "item": call})
                self.ev({"type": "response.completed", "response": {"id": "resp_1", "status": "completed", "output": [call],
                                                                      "usage": {"input_tokens": 5, "output_tokens": 3}}})
                return self.end()
            item = {"type": "message", "id": "msg_1", "role": "assistant", "status": "in_progress", "content": []}
            self.ev({"type": "response.created", "response": {"id": "resp_1"}})
            self.ev({"type": "response.output_item.added", "output_index": 0, "item": item})
            self.ev({"type": "response.output_text.delta", "output_index": 0, "content_index": 0, "delta": "plain provider answer"})
            done = dict(item, status="completed", content=[{"type": "output_text", "text": "plain provider answer"}])
            self.ev({"type": "response.output_item.done", "output_index": 0, "item": done})
            ctx = re.search(r"CTX=(\d+)", ltext)  # the prompt names the input size the turn reports
            self.ev({"type": "response.completed", "response": {"id": "resp_1", "status": "completed", "output": [done],
                                                                  "usage": {"input_tokens": int(ctx.group(1)) if ctx else 5, "output_tokens": 3}}})
            return self.end()
        dropu = latest_user_text(body)
        if path.endswith("/messages") and dropu.startswith("drop:"):
            _, mode, n, dtext = (dropu.split(":", 3) + ["", "", ""])[:4]
            if DROPS.get(dropu, 0) < int(n or 1):
                DROPS[dropu] = DROPS.get(dropu, 0) + 1
                self.sse_start()
                self.ev({"type": "message_start", "message": {"id": "m1", "role": "assistant", "content": [],
                                                              "usage": {"input_tokens": 5, "output_tokens": 0}}}, "message_start")
                if dtext:
                    self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}, "content_block_start")
                    self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": dtext}}, "content_block_delta")
                return drop_connection(self, mode)
            if kind == "user":
                text = "resumed after drop"
        if path.endswith("/messages") and body.get("speed") == "fast" and dropu.startswith("fastrefuse"):
            # an account without fast mode refuses `speed: "fast"` (anthropic.ts isFastModeUnsupported)
            return self.reply(400, {"type": "error", "error": {"type": "invalid_request_error",
                                    "message": "speed: fast mode is not supported for this account"}})
        if path.endswith("/messages") and "nostrict" in path and any(t.get("strict") for t in body.get("tools") or []):
            # an endpoint without structured outputs refuses strict tools (matchesStrictToolsRejection)
            i = next(i for i, t in enumerate(body["tools"]) if t.get("strict"))
            return self.reply(400, {"type": "error", "error": {"type": "invalid_request_error",
                                    "message": "tools.%d.custom.strict: Extra inputs are not permitted" % i}})
        betas = [b.strip() for b in (self.headers.get("anthropic-beta") or "").split(",") if b.strip()]
        if path.endswith("/messages") and "nobeta" in path and [b for b in betas if b != "oauth-2025-04-20"]:
            # a credential that refuses optional betas names them (rejectedAnthropicBetas)
            named = ", ".join("`%s`" % b for b in betas)
            return self.reply(400, {"type": "error", "error": {"type": "invalid_request_error",
                                    "message": "Unexpected value(s) %s for the `anthropic-beta` header. Please consult our documentation." % named}})
        if path.endswith("/messages") and body.get("stream") is False and body.get("max_tokens") == 0:
            # a prompt-cache pre-warm: usage only, no content (MOCK_PREWARM_400 refuses it like a gateway would)
            if os.environ.get("MOCK_PREWARM_400"):
                return self.reply(400, {"type": "error", "error": {"type": "invalid_request_error", "message": "max_tokens: must be >= 1"}})
            usage = {"input_tokens": 5, "output_tokens": 0}
            cache = int(os.environ.get("MOCK_CACHE_TOKENS", "0"))
            if cache:
                key = json.dumps([body.get("system"), body.get("tools"), body.get("messages")], sort_keys=True)
                usage["cache_read_input_tokens" if key in SEEN else "cache_creation_input_tokens"] = cache
                SEEN.add(key)
            return self.reply(200, {"id": "msg_pw", "type": "message", "role": "assistant", "content": [], "stop_reason": "max_tokens", "usage": usage})
        if path.endswith("/messages"):
            self.sse_start()
            usage = {"input_tokens": 5, "output_tokens": 0}
            cache = int(os.environ.get("MOCK_CACHE_TOKENS", "0"))
            if cache:  # prompt-cache warming: a replayed prefix reads the entry the first request wrote
                key = json.dumps([body.get("system"), body.get("tools"), body.get("messages")], sort_keys=True)
                usage["cache_read_input_tokens" if key in SEEN else "cache_creation_input_tokens"] = cache
                SEEN.add(key)
            self.ev({"type": "message_start", "message": {"id": "m1", "role": "assistant", "content": [], "usage": usage}}, "message_start")
            forced = body.get("tool_choice") or {}
            prompt = latest_user_text(body)
            if prompt.startswith("script:"):
                return self.script_turn(body, prompt[7:].strip())
            if kind == "user" and forced.get("type") == "tool":  # a forced named tool (the think scratchpad)
                args = {"thoughts": "Weighing **one** option.\nThen answering."} if forced.get("name", "").lstrip("_") == "think" else {}
                self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "tool_use", "id": "toolu_f", "name": forced["name"], "input": {}}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "input_json_delta", "partial_json": json.dumps(args)}}, "content_block_delta")
                stop = "tool_use"
            elif kind == "user" and latest_user_text(body).startswith("think:"):
                # unsigned reasoning, as a model that is not Claude writes it, then the answer
                self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "thinking", "thinking": ""}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "thinking_delta", "thinking": CARRIED_THOUGHT}}, "content_block_delta")
                self.ev({"type": "content_block_stop", "index": 0}, "content_block_stop")
                self.ev({"type": "content_block_start", "index": 1, "content_block": {"type": "text", "text": ""}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 1, "delta": {"type": "text_delta", "text": "plain provider answer"}}, "content_block_delta")
                self.ev({"type": "content_block_stop", "index": 1}, "content_block_stop")
                self.ev({"type": "message_delta", "delta": {"stop_reason": "end_turn"}, "usage": {"output_tokens": 3}}, "message_delta")
                self.ev({"type": "message_stop"}, "message_stop")
                return self.end()
            elif kind == "user" and latest_user_text(body).startswith("refusecot:") and any(
                    CARRIED_THOUGHT in (b.get("text") or "") for m in body.get("messages") or [] if m.get("role") == "assistant"
                    for b in (m.get("content") if isinstance(m.get("content"), list) else [])):
                # the classifier refuses a request replaying another model's reasoning as text, before any output
                self.ev({"type": "message_delta", "delta": {"stop_reason": "refusal", "stop_details": {"type": "refusal",
                         "category": "reasoning_extraction", "explanation": "declined"}},
                         "usage": {"output_tokens": 0}}, "message_delta")
                self.ev({"type": "message_stop"}, "message_stop")
                return self.end()
            elif kind == "user" and latest_user_text(body).startswith("refuseon:") and \
                    body.get("model") in latest_user_text(body)[9:].split(":")[0].split(","):
                # the classifier of each listed model refuses the request before any output, every time
                self.ev({"type": "message_delta", "delta": {"stop_reason": "refusal", "stop_details": {"type": "refusal",
                         "category": "cyber", "explanation": "declined by " + body.get("model")}},
                         "usage": {"output_tokens": 0}}, "message_delta")
                self.ev({"type": "message_stop"}, "message_stop")
                return self.end()
            elif kind == "user" and latest_user_text(body).startswith("refuse:") and latest_user_text(body) not in REFUSED:
                # a classifier refusal that stops output already streaming (once per prompt text)
                REFUSED.add(latest_user_text(body))
                self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "partial before refusal"}}, "content_block_delta")
                self.ev({"type": "content_block_stop", "index": 0}, "content_block_stop")
                self.ev({"type": "message_delta", "delta": {"stop_reason": "refusal", "stop_details": {"type": "refusal",
                         "category": "reasoning_extraction", "explanation": "declined", "fallback_credit_token": "fct-1"}},
                         "usage": {"output_tokens": 3}}, "message_delta")
                self.ev({"type": "message_stop"}, "message_stop")
                return self.end()
            elif kind == "user" and text.startswith(("bash:", "read:")):
                tool, args = ("bash", {"command": text[5:]}) if text.startswith("bash:") else ("read", {"path": text[5:]})
                self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "tool_use", "id": "toolu_1", "name": tool, "input": {}}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "input_json_delta", "partial_json": json.dumps(args)}}, "content_block_delta")
                stop = "tool_use"
            else:
                answer = ("Tool said: " + text.strip()) if kind == "tool" else \
                    "resumed after drop" if text == "resumed after drop" else "plain provider answer"
                if "Write a handoff document" in latest_user_text(body):
                    answer = "## Goal\nplain provider answer"  # a handoff document opens with its Goal heading
                self.ev({"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}, "content_block_start")
                self.ev({"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": answer}}, "content_block_delta")
                stop = "end_turn"
            self.ev({"type": "content_block_stop", "index": 0}, "content_block_stop")
            self.ev({"type": "message_delta", "delta": {"stop_reason": stop}, "usage": {"output_tokens": 3}}, "message_delta")
            self.ev({"type": "message_stop"}, "message_stop")
            return self.end()
        return self.reply(404, {"error": {"message": "not found: " + path}})


def script_step(body, prompt):
    """How many assistant turns already answered the prompt (the scripted turn to stream next)."""
    msgs = body.get("messages") or []
    start = 0
    for i, m in enumerate(msgs):
        if m.get("role") == "user" and latest_user_text({"messages": [m]}) == "script:" + prompt:
            start = i
    return sum(1 for m in msgs[start:] if m.get("role") == "assistant")


def _script_turn(self, body, path):
    import time
    turns = json.load(open(path))
    step = script_step(body, path)
    blocks = turns[step] if step < len(turns) else [{"text": "script done"}]
    delay = float(os.environ.get("MOCK_DELAY") or 0)
    stop = "end_turn"
    for i, b in enumerate(blocks):
        if "tool" in b:
            self.ev({"type": "content_block_start", "index": i, "content_block": {"type": "tool_use", "id": "toolu_s%d_%d" % (step, i), "name": b["tool"], "input": {}}}, "content_block_start")
            js = json.dumps(b.get("input", {}))
            pieces, kind = [js[k:k + 12] for k in range(0, len(js), 12)], "input_json_delta"
            stop = "tool_use"
        else:
            kind = "thinking" if "thinking" in b else "text"
            self.ev({"type": "content_block_start", "index": i, "content_block": {"type": kind, kind: ""}}, "content_block_start")
            s = b[kind]
            pieces = [s[k:k + 8] for k in range(0, len(s), 8)]
        for p in pieces:
            if kind == "input_json_delta":
                d = {"type": "input_json_delta", "partial_json": p}
            else:
                d = {"type": kind + "_delta", kind: p}
            self.ev({"type": "content_block_delta", "index": i, "delta": d}, "content_block_delta")
            if delay:
                time.sleep(delay)
        self.ev({"type": "content_block_stop", "index": i}, "content_block_stop")
    self.ev({"type": "message_delta", "delta": {"stop_reason": stop}, "usage": {"output_tokens": 3}}, "message_delta")
    self.ev({"type": "message_stop"}, "message_stop")
    return self.end()


H.script_turn = _script_turn


class S(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        pass  # clients closing kept-alive connections


S(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
