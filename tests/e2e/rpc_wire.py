#!/usr/bin/env python3
"""RPC wire-format e2e checks (omp modes/rpc parity): ready / negotiate_protocol, v2 rpc_chunk framing and the v1
transport-limit error, messageId stamping and the "delta" projection, session events (model_changed, queue_update,
available_commands_update), response shapes (set_model, get_entries since, get_messages_page cursor, get_state,
session changes, login errors), async `bash` + `abort_bash`, the ask tool and tool approvals over
extension_ui_request / extension_ui_response (`--mode rpc-ui`). Prints "rpc wire ok" or the failed checks.
  rpc_wire.py <omc binary>"""
import base64, json, os, subprocess, sys, threading, time

B = sys.argv[1]
fails = []


class Rpc:
    def __init__(self, *args, persist=False):
        self.p = subprocess.Popen([B, "--model", "mock/mock-1", *([] if persist else ["--no-session"]), *args], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.frames, self.lock, self.ui = [], threading.Lock(), []
        self.raw = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.raw.append(len(line))
            m = json.loads(line)
            if m.get("type") == "extension_ui_request" and m.get("method") in ("select", "editor", "input", "ask", "form") and self.ui:
                a = dict(self.ui.pop(0))
                a.update(type="extension_ui_response", id=m["id"])
                self.send(a)
            with self.lock:
                self.frames.append(m)

    def send(self, o):
        self.p.stdin.write((json.dumps(o) + "\n").encode())
        self.p.stdin.flush()

    def wait(self, pred, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                for f in self.frames:
                    if pred(f): return f
            time.sleep(0.02)
        return None

    def call(self, o, timeout=20):
        self.send(o)
        return self.wait(lambda f: f.get("type") == "response" and f.get("id") == o["id"], timeout)

    def prompt(self, pid, msg):
        self.send({"id": pid, "type": "prompt", "message": msg})
        return self.wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == pid, 30)

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=15)
        except Exception:
            self.p.kill()


def check(name, cond, info=""):
    if not cond: fails.append(f"{name}: {str(info)[:400]}")


r = Rpc("--mode", "rpc-ui")
ready = r.wait(lambda f: f.get("type") == "ready")
check("ready", ready == {"type": "ready", "protocolVersion": 1, "supportedProtocolVersions": [1, 2],
                         "maxFrameBytes": 1048576, "maxReassembledFrameBytes": 67108864,
                         "supportsBashExcludeFromContext": True}, ready)
x = r.call({"id": "bx", "type": "bash", "command": "echo x", "excludeFromContext": None})
check("bash exclude type", x and x.get("error") == "excludeFromContext must be a boolean", x)
check("startup commands", r.wait(lambda f: f.get("type") == "available_commands_update"), "no available_commands_update")
x = r.call({"id": "n1", "type": "negotiate_protocol", "protocolVersion": 1})
check("negotiate v1", x and x.get("error") == "Unsupported RPC protocol version: 1", x)
x = r.call({"id": "u", "type": "bogus"})
check("unknown", x and x.get("error") == "Unknown command: bogus", x)

# message lifecycle: one messageId per message, partial snapshots, turn_start before the input message
res = r.prompt("p1", "say:hello world")
with r.lock:
    fr = list(r.frames)
ts = next(i for i, f in enumerate(fr) if f.get("type") == "turn_start")
us = next(i for i, f in enumerate(fr) if f.get("type") == "message_start" and f["message"]["role"] == "user")
check("turn_start first", ts < us, (ts, us))
am = [f for f in fr if f.get("type", "").startswith("message_") and f["message"].get("role") == "assistant"]
ids = {f.get("messageId") for f in am}
check("messageId", len(ids) == 1 and all(i and i.startswith("msg-") for i in ids), ids)
up = [f for f in am if f["type"] == "message_update"]
check("partial", up and all("partial" in f["assistantMessageEvent"] for f in up), up[:1])
check("prompt_result", res and res.get("status") == "completed" and res.get("agentInvoked") is True, res)

# delta projection
x = r.call({"id": "ef", "type": "set_event_filter", "events": None, "messageUpdates": "delta"})
check("filter", x and x["data"] == {"events": None, "messageUpdates": "delta"}, x)
n0 = len(r.frames)
r.prompt("p2", "say:delta run")
with r.lock:
    up = [f for f in r.frames[n0:] if f.get("type") == "message_update"]
check("delta message", up and all(f["message"] == {"role": "assistant"} for f in up), up[:1])
check("delta partial", all("partial" not in f["assistantMessageEvent"] for f in up), up[:1])
st = [f for f in up if f["assistantMessageEvent"]["type"] == "text_start"]
check("delta block", st and st[0]["assistantMessageEvent"].get("block") == {"type": "text", "text": ""}, st[:1])
r.call({"id": "ef2", "type": "set_event_filter", "events": None})
x = r.call({"id": "ef3", "type": "set_event_filter", "events": "x"})
check("filter invalid", x and x.get("error") == "events must be null or an array of non-empty event type strings", x)

# model
x = r.call({"id": "m", "type": "set_model", "provider": "mock", "modelId": "mock-2"})
check("set_model", x and x["data"].get("id") == "mock-2" and x["data"].get("provider") == "mock", x)
check("model_changed", r.wait(lambda f: f.get("type") == "model_changed", 2), "no model_changed")
x = r.call({"id": "m2", "type": "set_model", "provider": "mock", "modelId": "nope"})
check("set_model missing", x and x.get("error") == "Model not found: mock/nope", x)

# entries / paging / state
x = r.call({"id": "e1", "type": "get_entries"})
ents = x["data"]["entries"] if x else []
check("entries leafId", x and "leafId" in x["data"], x)
x = r.call({"id": "e2", "type": "get_entries", "since": ents[0]["id"] if ents else "?"})
check("entries since", x and len(x["data"]["entries"]) == len(ents) - 1, x)
x = r.call({"id": "e3", "type": "get_entries", "since": "nope"})
check("entries unknown", x and x.get("code") == "unknown_since" and x.get("error") == "Unknown entries cursor: nope", x)
x = r.call({"id": "g1", "type": "get_messages_page", "limit": 1})
d = x["data"] if x else {}
check("page 1", d.get("totalMessages") == 4 and len(d.get("messages", [])) == 1 and d.get("nextCursor"), d)
x = r.call({"id": "g2", "type": "get_messages_page", "cursor": d.get("nextCursor", ""), "limit": 256})
d2 = x["data"] if x else {}
check("page 2", len(d2.get("messages", [])) == 3 and "nextCursor" not in d2, d2)
x = r.call({"id": "g3", "type": "get_messages_page", "cursor": "%%"})
check("page bad cursor", x and x.get("error") == "Invalid RPC message cursor", x)
x = r.call({"id": "s", "type": "get_state"})
s = x["data"] if x else {}
for k in ("queuedMessages", "isSettled", "contextUsage", "autoCompactionEnabled", "dumpTools", "systemPrompt", "todoPhases"):
    check("state " + k, k in s, list(s))
# capabilities omc reports truthfully (omp d88a999fe3, 96c936d953, 097b12b3f6, 02a5de0497): the mock host never
# receives Fast, no computer use, no dictation, the advisor off with an empty roster
caps = {k: s.get(k) for k in ("planModeEnabled", "fastModeSupported", "extendedContextEnabled", "computerActive",
                              "dictationAvailable", "advisorEnabled", "advisors")}
check("state capabilities", caps == {"planModeEnabled": False, "fastModeSupported": False, "extendedContextEnabled": False,
                                     "computerActive": False, "dictationAvailable": False, "advisorEnabled": False,
                                     "advisors": []}, caps)
ev = [t for t in s.get("dumpTools", []) if t.get("name") == "eval"]
check("state dumpTools examples", ev and ev[0].get("examples", [{}])[0].get("call", {}).get("code") == '%load "scripts/my setup.py"'
      and all("examples" not in t for t in s.get("dumpTools", []) if t.get("name") == "glob"), ev)
x = r.call({"id": "ss", "type": "get_session_stats"})
check("stats", x and set(x["data"].get("tokens", {})) == {"input", "output", "reasoning", "cacheRead", "cacheWrite", "total"}, x)
# a user `bash` run is a bashExecution message in omp's agent state, not a user message (session-stats.ts)
r.call({"id": "sb", "type": "bash", "command": "echo counted"}, 10)
y = r.call({"id": "ss2", "type": "get_session_stats"})
check("stats bash not user", x and y and y["data"]["userMessages"] == x["data"]["userMessages"]
      and y["data"]["totalMessages"] == x["data"]["totalMessages"] + 1, (x and x["data"], y and y["data"]))
x = r.call({"id": "sn", "type": "set_session_name", "name": " "})
check("session name", x and x.get("error") == "Session name cannot be empty", x)

# async bash: abort_bash overtakes a running command
t0 = time.time()
r.send({"id": "b", "type": "bash", "command": "sleep 10; echo late"})
time.sleep(0.5)
a = r.call({"id": "ab", "type": "abort_bash"}, 5)
x = r.wait(lambda f: f.get("type") == "response" and f.get("id") == "b", 8)
check("abort_bash", a and x and x["data"].get("cancelled") is True and time.time() - t0 < 6, x)

# queue_update while a run streams
r.send({"id": "q", "type": "prompt", "message": "slow:1.5:x"})
r.wait(lambda f: f.get("type") == "agent_start" and True, 5)
time.sleep(0.3)
r.call({"id": "fu", "type": "follow_up", "message": "later"})
qu = r.wait(lambda f: f.get("type") == "queue_update" and f.get("followUp") == ["later"], 5)
check("queue_update", qu and qu.get("liveSteered") == 0, qu)
r.wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "q", 30)
r.wait(lambda f: f.get("type") == "queue_update" and f.get("followUp") == [], 10)

# ask: the RPC host gets the whole HTML form as one `form` request, without opting in, and answers with its data
# (omp b1470da89c, 6de8e8863a); the data is checked per field (omp 28faee2951, 92ee4063a9, bf12deaaee, 4d0ef0ea82,
# e5ecf66816, 25b43b43e8, 2506c20d5d, f62c96ef69)
FORM1 = ('<form><p>Pick one</p><label><input type="radio" name="q1" value="a"> A</label>'
         '<label><input type="radio" name="q1" value="b" checked> B</label>'
         '<label>Name <input name="n" placeholder="you"></label><label>Notes <textarea name="t">draft</textarea></label></form>')
r.ui += [{"data": {"q1": "b", "n": "Zed", "t": "final"}}]
n0 = len(r.frames)
r.prompt("a1", "call:ask:" + json.dumps({"html": FORM1}))
te = r.wait(lambda f: f.get("type") == "tool_execution_end" and f.get("toolName") == "ask")
with r.lock:
    fr = next((f for f in r.frames[n0:] if f.get("method") == "form"), None)
    others = [f for f in r.frames[n0:] if f.get("method") in ("select", "input", "editor")]
check("ask form", fr and fr["html"] == FORM1 and "timeout" not in fr and not others, (fr, others))
check("ask answer", te and te["result"]["content"][0]["text"] == 'User answers:\n{\n  "q1": "b",\n  "n": "Zed",\n  "t": "final"\n}' and
      te["result"]["details"] == {"answers": [{"name": "q1", "question": "Pick one", "answer": "B"},
                                              {"name": "n", "question": "Name", "answer": "Zed"},
                                              {"name": "t", "question": "Notes", "answer": "final"}]}, te)
# set_ask_dialog only governs extension askDialog calls; a group of 2+ options takes one "Other" string
x = r.call({"id": "ad", "type": "set_ask_dialog", "enabled": True})
check("set_ask_dialog", x and x["data"] == {"enabled": True}, x)
FORM2 = ('<form><p>Q</p><label><input type="checkbox" name="c" value="x" checked> X</label>'
         '<label><input type="checkbox" name="c" value="y"> Y</label></form>')


def ask_with(pid, html, reply):
    r.ui = [reply]
    n0 = len(r.frames)
    r.prompt(pid, "call:ask:" + json.dumps({"html": html}))
    with r.lock:
        te = next((f for f in r.frames[n0:] if f.get("type") == "tool_execution_end" and f.get("toolName") == "ask"), None)
        ask = next((f for f in r.frames[n0:] if f.get("method") == "ask"), None)
    return te, ask


# a fieldset whose radios each carry their own name is refused before the host sees it (omp a1ba8e0793, 9e76ee47b6);
# radios sharing a name, a lone radio and separate fieldsets are asked as usual
SPLIT = ('<form><fieldset><legend>Sharing</legend><label><input type="radio" name="shared_sources" value="common" checked>'
         ' Common location only</label><label><input type="radio" name="personal_auto"> Include personal installations</label>'
         '</fieldset></form>')
r.ui = [{"data": {}}]
n0 = len(r.frames)
r.prompt("a1s", "call:ask:" + json.dumps({"html": SPLIT}))
te = r.wait(lambda f: f.get("type") == "tool_execution_end" and f.get("toolName") == "ask" and r.frames.index(f) >= n0)
with r.lock:
    fr = next((f for f in r.frames[n0:] if f.get("method") == "form"), None)
check("ask split radios", fr is None and te and not te["isError"] and te["result"]["details"] == {"answers": []} and
      te["result"]["content"][0]["text"].startswith("Error: a <fieldset> holds radios that each carry a different `name`, so each is"
                                                    " a group of its own:\n- <fieldset> \"Sharing\": shared_sources, personal_auto\n\n"
                                                    "A preselected radio of one group is submitted together with the user's pick"), te)
LONE = ('<form><fieldset><legend>Sharing</legend><label><input type="radio" name="personal_auto"> Include personal installations'
        '</label></fieldset><fieldset><legend>Other</legend><label><input type="radio" name="shared_sources" value="common">'
        ' Common</label></fieldset></form>')
te, _ = ask_with("a1t", LONE, {"data": {"personal_auto": "on"}})
check("ask lone radios", te and not te["isError"] and te["result"]["content"][0]["text"].startswith("User answers:"), te)
te, ask = ask_with("a2", FORM2, {"data": {"c": ["x", "teal"]}})
check("ask other", ask is None and te and te["result"]["content"][0]["text"] == 'User answers:\n{\n  "c": [\n    "x",\n    "teal"\n  ]\n}', te)
x = r.call({"id": "ad2", "type": "set_ask_dialog", "enabled": False})
# an omitted array choice gives an empty array; an unknown name, a wrong shape or a disabled option fails the call
te, _ = ask_with("a3", FORM2, {"data": {}})
check("ask omitted array", te and '"c": []' in te["result"]["content"][0]["text"], te)
te, _ = ask_with("a4", FORM2, {"data": {"bogus": "x"}})
check("ask unknown field", te and te["isError"] and te["result"]["content"][0]["text"] == 'Form dialog data carries unknown field "bogus"', te)
te, _ = ask_with("a5", FORM2, {"data": {"c": "x"}})
check("ask wrong shape", te and te["isError"] and te["result"]["content"][0]["text"] == 'Form field "c" must carry an array of strings', te)
FORM3 = ('<form><select name="s"><option value="a" disabled>A</option><option value="b">B</option></select>'
         '<input type="number" name="k" min="1" required><input type="hidden" name="h" value="keep"></form>')
te, _ = ask_with("a6", FORM3, {"data": {"s": "a", "k": 2}})
check("ask disabled option", te and te["isError"] and te["result"]["content"][0]["text"] == 'Form field "s" carries disabled option "a"', te)
te, _ = ask_with("a7", FORM3, {"data": {"s": "b", "k": 0, "h": "echo"}})
# rules such as min/required are hints: an answer breaking them is accepted (omp b9330f5da9)
check("ask constraint", te and not te["isError"] and '"k": 0' in te["result"]["content"][0]["text"], te)
te, _ = ask_with("a8", FORM3, {"data": {"s": "b", "k": 3, "h": "echo"}})
check("ask number + hidden", te and not te["isError"] and '"k": 3' in te["result"]["content"][0]["text"] and
      '"h": "keep"' in te["result"]["content"][0]["text"], te)
# a <booldeck> card answers true or false; a skipped one is left out
DECK = '<form><booldeck yes="Fix"><card name="a"><p>A?</p></card><card name="b"><p>B?</p></card></booldeck></form>'
te, _ = ask_with("d1", DECK, {"data": {"b": False}})
check("ask deck", te and te["result"]["content"][0]["text"] == 'User answers:\n{\n  "b": false\n}' and
      te["result"]["details"]["answers"] == [{"name": "a", "question": "A?", "answer": ""}, {"name": "b", "question": "B?", "answer": "No"}], te)
te, _ = ask_with("d2", DECK, {"data": {"a": "yes"}})
check("ask deck shape", te and te["isError"] and te["result"]["content"][0]["text"] == 'Form card "a" must carry true or false', te)
# a host timeout submits the form's defaults
te, _ = ask_with("a9", FORM1, {"cancelled": True, "timedOut": True})
check("ask timed out", te and te["result"]["details"].get("timedOut") is True and '"q1": "b"' in te["result"]["content"][0]["text"], te)
# a message the user steers in while the form waits closes it without cancelling the turn (ask.ts userSteering): the
# host gets a `cancel` for the request and the model "Ask interrupted by message"
n0 = len(r.frames)
r.send({"id": "a10", "type": "prompt", "message": "call:ask:" + json.dumps({"html": FORM2})})
fr = r.wait(lambda f: f.get("method") == "form" and r.frames.index(f) >= n0)
if fr:
    r.send({"id": "st1", "type": "steer", "message": "skip it"})
te = r.wait(lambda f: f.get("type") == "tool_execution_end" and f.get("toolName") == "ask" and r.frames.index(f) >= n0)
cancel = r.wait(lambda f: f.get("method") == "cancel" and fr and f.get("targetId") == fr.get("id"), 5)
check("ask steered", fr and te and te["isError"] and te["result"]["content"][0]["text"] == "Ask interrupted by message" and cancel,
      (te, cancel))
r.wait(lambda f: f.get("type") == "agent_end" and r.frames.index(f) >= n0, 30)

# resume (the `.`/`c` continue) and abort_and_deliver_queue (empty Enter) for remote clients (omp 82e8e939a7)
x = r.call({"id": "adq", "type": "abort_and_deliver_queue"})
check("abort_and_deliver_queue idle", x and x.get("success") and x["data"] == {"aborted": False}, x)
n0 = len(r.frames)
x = r.call({"id": "rs", "type": "resume"})
end = r.wait(lambda f: f.get("type") == "agent_end" and r.frames.index(f) >= n0, 30)
with r.lock:
    pr = [f for f in r.frames[n0:] if f.get("type") == "prompt_result"]
check("resume", x and x.get("success") and "error" not in x and end is not None and not pr, (x, pr))
# remote model controls (omp 4189e22bea, 7329ff9cc0): get_model_picker, get_state's selectors, set_model role/level
x = r.call({"id": "mp", "type": "get_model_picker"})
rows = x and x.get("data", {}).get("rows") or []
cur = [row for row in rows if row.get("current")]
check("model picker", x and x.get("success") and x["data"]["total"] >= len(rows) > 0 and isinstance(x["data"]["recent"], int) and
      len(cur) == 1 and cur[0]["provider"] == "mock" and cur[0]["name"], (x and x.get("data", {}).get("total"), x and x.get("data", {}).get("recent"), cur))
x = r.call({"id": "mp2", "type": "get_model_picker", "query": "mock/think", "limit": 1})
rows = x and x.get("data", {}).get("rows") or []
check("model picker query", len(rows) == 1 and rows[0]["id"] == "mock-think" and rows[0]["thinking"][:2] == ["auto", "off"] and
      rows[0]["thinkingLevel"] in rows[0]["thinking"], x)
x = r.call({"id": "mp3", "type": "get_model_picker", "limit": 0})
check("model picker limit", x and x.get("success") is False and x.get("error") == "`limit` must be a positive integer.", x)
x = r.call({"id": "sm", "type": "set_model", "provider": "mock", "modelId": "mock-think", "thinkingLevel": "auto"})
st = r.call({"id": "gs2", "type": "get_state"})
check("set_model level", x and x.get("success") and st and st["data"]["configuredThinkingLevel"] == "auto" and
      st["data"]["thinkingLevels"] == ["off", "auto", "low", "medium", "high", "xhigh"], st)
x = r.call({"id": "sm2", "type": "set_model", "provider": "mock", "modelId": "mock-1"})

# session change shapes
n0 = len(r.frames)
x = r.call({"id": "ns", "type": "new_session"})
check("new_session", x and x["data"] == {"cancelled": False}, x)
x = r.call({"id": "rs2", "type": "resume"})
check("resume nothing", x and x.get("success") is False and x.get("error") == "Nothing to resume", x)
x = r.call({"id": "lg", "type": "login", "providerId": "nope"})
check("login unknown", x and x.get("error") == "Unknown OAuth provider: nope", x)
# the login-warning acceptance reaches RPC hosts as a plain input before any auth URL (omp 39f9483f66); "no" cancels
r.ui.append({"value": "no"})
x = r.call({"id": "lw", "type": "login", "providerId": "antigravity-cli"})
risk = r.wait(lambda f: f.get("type") == "extension_ui_request" and f.get("method") == "input" and "use at your own risk" in f.get("title", ""))
check("login risk prompt", risk and x and x.get("error") == "Login cancelled", (risk, x))

# transport limits: v1 replaces an oversized response with an error, v2 chunks it
big = [{"name": "p", "tasks": [{"content": "x" * 1200000, "status": "pending"}]}]
x = r.call({"id": "big1", "type": "set_todos", "phases": big})
check("v1 limit", x and x.get("error") == "RPC response exceeded the transport limit", x)
x = r.call({"id": "n2", "type": "negotiate_protocol", "protocolVersion": 2})
check("negotiate v2", x and x["data"] == {"protocolVersion": 2}, x)
r.send({"id": "big2", "type": "set_todos", "phases": big})
# set_todos reports the list as a todo_updated event first (omp 664faef090): the response is the last chunked frame
chunks = []
end = time.time() + 10
while time.time() < end:
    with r.lock:
        all_chunks = [f for f in r.frames if f.get("type") == "rpc_chunk"]
    ids = list(dict.fromkeys(c["chunkId"] for c in all_chunks))
    chunks = [c for c in all_chunks if ids and c["chunkId"] == ids[-1]]
    if len(ids) >= 2 and len(chunks) == chunks[0]["count"]: break
    time.sleep(0.05)
ok = bool(chunks) and len(chunks) == chunks[0]["count"]
if ok:
    data = b"".join(base64.b64decode(c["data"]) for c in sorted(chunks, key=lambda c: c["index"]))
    whole = json.loads(data)
    ok = whole.get("id") == "big2" and whole.get("success") is True and len(data) == chunks[0]["byteLength"]
check("v2 chunks", ok and max(r.raw) <= 1048576, [{k: v for k, v in c.items() if k != "data"} for c in chunks])
r.close()

# tool approval over a select dialog (approvalMode always-ask)
r = Rpc("--mode", "rpc", "--approval-mode", "always-ask")
r.ui += [{"value": "Deny"}]
r.prompt("ap", "bash:echo approved")
sel = r.wait(lambda f: f.get("type") == "extension_ui_request" and f.get("method") == "select")
check("approval select", sel and sel["title"] == "Allow tool: bash\nCommand: echo approved" and
      sel["options"] == ["Approve", "Approve bash for this session", "Deny"] and sel.get("approval") is True, sel)
te = r.wait(lambda f: f.get("type") == "tool_execution_end")
check("approval deny", te and te["isError"] and te["result"]["content"][0]["text"] == "Tool call denied by user: bash", te)
# the select names the gated call, the id on its tool_execution_start (omp 22751f18ff)
check("approval call id", sel and te and sel.get("toolCallId") == te["toolCallId"] and "parentToolCallId" not in sel, sel)
r.close()

# caller-chosen session ids (omp cfc5049394, 50b572fc50, 4941cfd7c0): new_session / open_session start one under the id,
# switch_session and open_session find it as `--resume <id>` does
SID, SID2 = "0199aaaa-bbbb-7ccc-8ddd-0000000000aa", "0199aaaa-bbbb-7ccc-8ddd-0000000000bb"
r = Rpc("--mode", "rpc", persist=True)
x = r.call({"id": "ni", "type": "new_session", "sessionId": "Bad"})
check("new_session bad id", x and x.get("error") == 'Session id "Bad" is not a lowercase UUID.', x)
x = r.call({"id": "ni2", "type": "new_session", "sessionId": SID})
st = r.call({"id": "gs3", "type": "get_state"})
check("new_session id", x and x.get("success") and st["data"]["sessionId"] == SID, (x, st))
r.prompt("sp", "say:kept")
x = r.call({"id": "os", "type": "open_session", "sessionId": SID2})
check("open_session fresh id", x and x["data"]["sessionId"] == SID2 and x["data"]["resumed"] is False, x)
# local handoff over RPC (omp b7aff280f1, f688fe07a3): no recorded task answers null
x = r.call({"id": "lh0", "type": "handoff", "local": True})
check("local handoff no task", x and x.get("success") and "data" in x and x["data"] is None, x)
x = r.call({"id": "sw", "type": "switch_session", "sessionId": SID})
st = r.call({"id": "gs4", "type": "get_state"})
check("switch_session id", x and x.get("success") and st["data"]["sessionId"] == SID, (x, st))
x = r.call({"id": "sw2", "type": "switch_session", "sessionId": SID, "sessionPath": "x"})
check("switch_session both", x and x.get("error") == "Give sessionPath or sessionId, not both", x)
x = r.call({"id": "os2", "type": "open_session", "sessionId": SID})
check("open_session open id", x and x["data"]["sessionId"] == SID and x["data"]["resumed"] is True, x)
x = r.call({"id": "ni3", "type": "new_session", "sessionId": SID})
check("new_session taken id", x and x.get("error") == f"Session id {SID} is already in use.", x)
# a prompt queued into a live run whose message the host takes back reports aborted after the removal (omp 82eaf9d48f)
r.send({"id": "long", "type": "prompt", "message": "bash:sleep 2"})
r.wait(lambda f: f.get("type") == "tool_execution_start")
# the local handoff runs while a response streams, briefs the session file and refuses instructions
x = r.call({"id": "lh1", "type": "handoff", "local": True})
saved = x and x.get("success") and (x.get("data") or {}).get("savedPath")
check("local handoff while streaming", saved and os.path.isfile(saved) and "say:kept" in open(saved).read(), x)
x = r.call({"id": "lh2", "type": "handoff", "local": True, "customInstructions": "focus"})
check("local handoff instructions", x and x.get("error") == "Local handoff does not take custom instructions", x)
x = r.call({"id": "q1", "type": "prompt", "message": "queued-and-removed", "streamingBehavior": "steer"})
rm = r.call({"id": "rm", "type": "remove_queued_message", "message": "queued-and-removed", "queue": "steering"})
pr = r.wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "q1")
check("removed queued prompt", rm and rm["data"]["removed"] is True and pr and pr["status"] == "aborted" and pr["agentInvoked"] is True
      and r.frames.index(pr) > r.frames.index(rm), (rm, pr))
r.wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "long")
r.close()

print("rpc wire ok" if not fails else "\n".join(fails))
