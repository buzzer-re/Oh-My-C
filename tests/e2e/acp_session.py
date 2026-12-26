#!/usr/bin/env python3
"""ACP e2e (WP-16): drives `omc acp` as an editor client would, with a fake client that advertises fs /
terminal / form-elicitation capabilities, and prints one `ok <check>` line per verified behaviour (or
`FAIL <check>: <detail>`). Usage: acp_session.py <omc> <mock_mcp.py>"""
import signal, json
import os
import time
import select
import subprocess
import sys
import threading

OMC, MOCK_MCP = sys.argv[1], sys.argv[2]
WORK = os.getcwd()


class Client:
    def __init__(self, caps, extra=()):
        self.p = subprocess.Popen([OMC, "acp", "--model", "mock/mock-1", *extra], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL)
        self.buf, self.frames, self.next_id, self.caps = b"", [], 0, caps
        self.buffers, self.terms = {}, {}

    def send(self, o):
        self.p.stdin.write((json.dumps({"jsonrpc": "2.0", **o}) + "\n").encode())
        self.p.stdin.flush()

    def read(self, timeout):
        while b"\n" not in self.buf:
            r, _, _ = select.select([self.p.stdout], [], [], timeout)
            if not r:
                return None
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                return None
            self.buf += chunk
        line, _, self.buf = self.buf.partition(b"\n")
        return json.loads(line)

    def call(self, method, params, settle=0.3):
        self.next_id += 1
        rid = self.next_id
        self.send({"id": rid, "method": method, "params": params})
        got, start = None, len(self.frames)
        while True:
            m = self.read(settle if got else 60)
            if m is None:
                break
            self.frames.append(m)
            if "method" in m and "id" in m:
                self.answer(m)
            elif m.get("id") == rid and "method" not in m:
                got = m
        return got, self.frames[start:]

    def answer(self, m):
        method, p, rid = m["method"], m.get("params") or {}, m["id"]
        res = {}
        if method == "session/request_permission":
            res = {"outcome": {"outcome": "selected", "optionId": "allow_once"}}
        elif method == "fs/read_text_file":
            res = {"content": self.buffers.get(p["path"]) or open(p["path"]).read()}
        elif method == "fs/write_text_file":
            if not getattr(self, "drop_writes", False):  # drop_writes: an editor that only updates its buffer
                # format_writes: an editor whose format-on-save changes the text it saves
                open(p["path"], "w").write(p["content"] + (" (formatted)" if getattr(self, "format_writes", False) else ""))
        elif method == "terminal/create":
            pr = subprocess.run([p["command"], *p.get("args", [])], cwd=p.get("cwd"), capture_output=True, text=True)
            self.terms["t1"] = pr
            res = {"terminalId": "t1"}
        elif method == "terminal/output":
            res = {"output": self.terms["t1"].stdout, "truncated": False}
        elif method == "terminal/wait_for_exit":
            rc = self.terms["t1"].returncode  # killed by a signal: no exit code, the signal's name
            res = {"exitCode": rc, "signal": None} if rc >= 0 else {"exitCode": None, "signal": signal.Signals(-rc).name}
        elif method == "elicitation/create":
            self.elicited = p
            props = p["requestedSchema"]["properties"]
            if "value" in props:  # the plan approval form: approve
                self.send({"id": rid, "result": {"action": "accept", "content": {"value": props["value"]["enum"][0]}}})
                return
            if getattr(self, "fail_elicit", False):  # the client fails the request: a tool error, not a user cancel
                self.send({"id": rid, "error": {"code": -32603, "message": "schema not renderable"}})
                return
            if "card" in props:
                self.send({"id": rid, "result": {"action": "accept", "content": {"card": False, "left": "no boolean"}}})
                return
            res = {"action": "accept", "content": {"color": props["color"]["oneOf"][1]["const"], "n": 5, "bogus": 1}}
        self.send({"id": rid, "result": res})

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=20)


def updates(frames, kind=None):
    us = [f["params"]["update"] for f in frames if f.get("method") == "session/update"]
    return [u for u in us if kind is None or u["sessionUpdate"] == kind]


def check(name, ok, detail=""):
    print(f"ok {name}" if ok else f"FAIL {name}: {detail}")


def texts(frames):
    out = []
    for u in updates(frames):
        for c in u.get("content", []) if isinstance(u.get("content"), list) else []:
            if c.get("type") == "content" and c["content"].get("type") == "text":
                out.append(c["content"]["text"])
        if isinstance(u.get("content"), dict) and u["content"].get("type") == "text":
            out.append(u["content"]["text"])
    return "\n".join(out)


def prompt(c, sid, text):
    return c.call("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": text}]})


c = Client({})
r, _ = c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {
    "fs": {"readTextFile": True, "writeTextFile": True}, "terminal": True}})
res = r["result"]
check("init", res["agentCapabilities"]["sessionCapabilities"] == {"list": {}, "fork": {}, "resume": {}, "close": {}}
      and res["_meta"] == {"steering": {"supported": True}} and res["agentInfo"]["name"] == "omc", res)
r, fr = c.call("session/new", {"cwd": WORK, "mcpServers": []})
sid = r["result"]["sessionId"]
check("configOptions", [o["id"] for o in r["result"]["configOptions"]] == ["mode", "model", "thinking"], r["result"])
kinds = [u["sessionUpdate"] for u in updates(fr)]
check("bootstrap", kinds[:2] == ["available_commands_update", "session_info_update"] and fr[0].get("id") == r["id"], kinds)
open("buf.txt", "w").write("on disk\n")
c.buffers[os.path.join(WORK, "buf.txt")] = "unsaved editor buffer\n"
r, fr = prompt(c, sid, "read:buf.txt")
check("fs read", any(f.get("method") == "fs/read_text_file" for f in fr) and "unsaved editor buffer" in texts(fr), texts(fr))
r, fr = prompt(c, sid, "write:out.txt:bridged write")
check("fs write", any(f.get("method") == "fs/write_text_file" for f in fr) and open("out.txt").read() == "bridged write")
# the reported size is the text the client saved after its format-on-save (omp 1e8267fc2d)
c.format_writes = True
r, fr = prompt(c, sid, "write:fmt.txt:abc")
c.format_writes = False
check("fs write saved bytes", open("fmt.txt").read() == "abc (formatted)" and "Successfully wrote 15 bytes" in texts(fr), texts(fr))
# a write the editor acknowledges but never persists fails instead of reporting success (omp routeWriteThroughBridge)
open("kept.txt", "w").write("old content\n")
c.drop_writes = True
r, fr = prompt(c, sid, "write:kept.txt:new content")
c.drop_writes = False
check("fs write unpersisted", "write through the editor appeared successful but file content did not change on disk: kept.txt"
      in texts(fr) and open("kept.txt").read() == "old content\n", texts(fr))
# an edit's tool locations carry its first changed line (omp 7663f6ec5f)
open("loc.txt", "w").write("a\nb\nc\n")
open("acp-replace.yml", "w").write("edit:\n  mode: replace\n")
ce = Client({}, ("--config", os.path.join(WORK, "acp-replace.yml")))
ce.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
er, _ = ce.call("session/new", {"cwd": WORK, "mcpServers": []})
_, efr = prompt(ce, er["result"]["sessionId"], "call:edit:" + json.dumps({"path": "loc.txt", "old_string": "c", "new_string": "C"}))
locs = [l for u in updates(efr, "tool_call_update") for l in u.get("locations") or []]
check("edit location line", any(l.get("line") == 3 and l.get("path", "").endswith("loc.txt") for l in locs), locs)
ce.close()
r, fr = prompt(c, sid, "bash:echo via-terminal")
terms = [c2 for u in updates(fr, "tool_call_update") for c2 in u.get("content", []) if c2.get("type") == "terminal"]
check("terminal", any(f.get("method") == "terminal/create" for f in fr) and terms and "via-terminal" in texts(fr), texts(fr))
uu = updates(fr, "usage_update")
check("usage_update", uu and uu[-1]["size"] == 100000 and uu[-1]["used"] > 0 and "usage" not in uu[-1], uu)
check("turn usage", r["result"].get("usage", {}).get("totalTokens") == 240, r["result"])
# a client terminal killed by a signal reports 128 + its number (omp fcaf6e36a6)
r, fr = prompt(c, sid, "bash:kill -TERM $$")
check("terminal signal", "[exit code 143]" in texts(fr), texts(fr))
r, _ = c.call("_session/steering", {"sessionId": sid, "prompt": [{"type": "text", "text": "x"}]})
check("steering idle", r["result"] == {"outcome": "promptRequired", "queue": "steering"}, r)
r, fr = c.call("session/set_config_option", {"sessionId": sid, "configId": "mode", "value": "plan"})
check("set_config_option", [u["sessionUpdate"] for u in updates(fr)] == ["current_mode_update", "config_option_update"]
      and r["result"]["configOptions"][0]["currentValue"] == "plan", r)
c.call("session/set_mode", {"sessionId": sid, "modeId": "default"})
r, fr = prompt(c, sid, "fail:400:content_filter blocked")
check("refusal", r["result"]["stopReason"] == "refusal" and "content_filter blocked" in texts(fr), r)
# a terminal provider failure rejects the prompt with a structured error (omp b6c5b030b1)
r, fr = prompt(c, sid, "fail:400:bad request body")
e = r.get("error") or {}
# ... carrying the provider's message after the label (omp fb11c6184b)
check("provider failure", e.get("code") == -32603 and str(e.get("message")).startswith("Internal error: Provider request failed: ")
      and "bad request body" in e["message"] and
      e.get("data", {}).get("provider") == "mock" and e["data"].get("model") == "mock-1" and e["data"].get("httpStatus") == 400, r)
r, _ = c.call("session/fork", {"sessionId": sid, "cwd": WORK, "mcpServers": []})
fid = r["result"]["sessionId"]
r2, _ = c.call("session/close", {"sessionId": fid})
r3, _ = prompt(c, fid, "say:closed")
check("fork close", fid != sid and r2["result"] == {} and r3["error"]["code"] == -32002, (r, r2, r3))
# closing a session cancels its running prompt and rejects the ones queued behind it (omp bc163ce371)
r, _ = c.call("session/fork", {"sessionId": sid, "cwd": WORK, "mcpServers": []})
qid = r["result"]["sessionId"]
for n, text in ((901, "slow:3:late"), (902, "say:queued")):
    c.send({"id": n, "method": "session/prompt", "params": {"sessionId": qid, "prompt": [{"type": "text", "text": text}]}})
time.sleep(0.8)
c.call("session/close", {"sessionId": qid})
got, end = {}, time.time() + 15
for m in c.frames:
    if m.get("id") in (901, 902) and "method" not in m:
        got[m["id"]] = m
while len(got) < 2 and time.time() < end:
    m = c.read(1)
    if m is None:
        continue
    c.frames.append(m)
    if m.get("id") in (901, 902) and "method" not in m:
        got[m["id"]] = m
check("close rejects queued", (got.get(901) or {}).get("result", {}).get("stopReason") == "cancelled"
      and (got.get(902) or {}).get("error", {}).get("code") == -32002, got)
# session/close drops a never-prompted session's file; a prompted one stays loadable (omp d63b6bce27, 16ecbee2f7)
r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
stub = r["result"]["sessionId"]
l1, _ = c.call("session/list", {"cwd": WORK})
c.call("session/close", {"sessionId": stub})
l2, _ = c.call("session/list", {"cwd": WORK})
listed = lambda l, i: any(s["sessionId"] == i for s in l["result"]["sessions"])
check("stub close", not listed(l1, stub) and not listed(l2, stub) and listed(l2, sid), (l1, l2))  # hidden while unprompted (omp #22033)
c.close()

# a client without form elicitation cannot approve a plan: propose is refused and plan mode stays on (omp #11686)
c = Client({})
c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
psid = r["result"]["sessionId"]
c.call("session/set_mode", {"sessionId": psid, "modeId": "plan"})
prompt(c, psid, "call:write:" + json.dumps({"path": "local://retry-plan.md", "content": "# Retry plan\n\n1. Add retry.\n"}))
r, fr = prompt(c, psid, "bash:propose retry")
check("plan no form", "Plan approval needs a client that can show a confirmation form, and this client cannot. Plan mode "
      "stays on. Do not call propose again." in texts(fr) and not updates(fr, "current_mode_update"), texts(fr))
# an unprompted session/new stub is hidden from session/list and deleted on session/close (omp #22033)
r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
esid = r["result"]["sessionId"]
r, _ = c.call("session/list", {"cwd": WORK})
listed = [s["sessionId"] for s in r["result"]["sessions"]]
import glob
stub = [f for f in glob.glob(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "sessions", "*", "*.jsonl")) if esid in f]
c.call("session/close", {"sessionId": esid})
check("empty session", esid not in listed and psid in listed and len(stub) == 1 and not os.path.exists(stub[0]), (listed, stub))
c.close()

# a prompt saved as plain-string content replays as its text (omp 6a9d549749, a14bd2cfe2)
import glob as _glob
sfile = [f for f in _glob.glob(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "sessions", "*", "*.jsonl")) if sid in f][0]
last = json.loads(open(sfile).read().splitlines()[-1])
with open(sfile, "a") as f:
    f.write(json.dumps({"type": "message", "id": "plain001", "parentId": last["id"], "timestamp": last.get("timestamp"),
                        "message": {"role": "user", "content": "a plain saved prompt", "timestamp": 0}}) + "\n")
    # model-only extension entries stay out of the replay; displayed ones replay as user chunks (omp 1d6120d0cc)
    f.write(json.dumps({"type": "custom_message", "id": "hide0001", "parentId": "plain001", "timestamp": last.get("timestamp"),
                        "customType": "ext", "content": "hidden reminder text", "display": False}) + "\n")
    f.write(json.dumps({"type": "custom_message", "id": "show0001", "parentId": "hide0001", "timestamp": last.get("timestamp"),
                        "customType": "ext", "content": "shown extension note", "display": True}) + "\n")
    # displayedNoteContent: a job delivery shows one line per job, a note loses its harness tags (omp 26a3744590)
    f.write(json.dumps({"type": "custom_message", "id": "jobs0001", "parentId": "show0001", "timestamp": last.get("timestamp"),
                        "customType": "async-result", "content": "<system-notice>long job output</system-notice>", "display": False,
                        "details": {"jobs": [{"jobId": "bg_1", "status": "failed", "exitCode": 2, "durationMs": 1500, "label": "make"},
                                             {"jobId": "bg_2", "status": "completed", "label": "sleep 1"}]}}) + "\n")
    f.write(json.dumps({"type": "custom_message", "id": "tags0001", "parentId": "jobs0001", "timestamp": last.get("timestamp"),
                        "customType": "ext", "content": " <system-reminder>\n wrapped note \n</system-reminder>\n", "display": True}) + "\n")
c = Client({})
c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
r, fr = c.call("session/load", {"sessionId": sid, "cwd": WORK, "mcpServers": []})
check("plain replay", any(u.get("content", {}).get("text") == "a plain saved prompt" for u in updates(fr, "user_message_chunk")),
      updates(fr, "user_message_chunk")[-1:])
chunk_texts = [u.get("content", {}).get("text") for u in updates(fr, "user_message_chunk")]
check("hidden replay", "shown extension note" in chunk_texts and "hidden reminder text" not in chunk_texts, chunk_texts[-3:])
check("note replay", "Background job bg_1 failed (exit code 2) after 1.5s: make\nBackground job bg_2 finished: sleep 1" in chunk_texts
      and "wrapped note" in chunk_texts and not any("long job output" in (t or "") for t in chunk_texts), chunk_texts[-3:])
kinds = [u["sessionUpdate"] for u in updates(fr)]
check("load replay", "user_message_chunk" in kinds and "tool_call" in kinds and "tool_call_update" in kinds
      and "configOptions" in r["result"], kinds)
r, fr = c.call("session/resume", {"sessionId": sid, "cwd": WORK})
check("resume", "modes" in r["result"] and "user_message_chunk" not in [u["sessionUpdate"] for u in updates(fr)], r)
# a symlink spelling of the loaded cwd is the same directory (omp 9c8b5a1add); another directory is refused
link = os.path.join(os.environ.get("TMPDIR", "/tmp"), "acp-cwd-link-%d" % os.getpid())
os.symlink(WORK, link)
try:
    r, _ = c.call("session/resume", {"sessionId": sid, "cwd": link})
    r2, _ = c.call("session/resume", {"sessionId": sid, "cwd": os.path.dirname(WORK)})
finally:
    os.unlink(link)
check("symlink cwd", "result" in r and "already loaded for" in json.dumps(r2.get("error")), [r, r2])
c.close()

c = Client({})
c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {"elicitation": {"form": {}}}})
r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": [
    {"name": "mock", "command": sys.executable, "args": ["-I", MOCK_MCP], "env": []}]})
sid = r["result"]["sessionId"]
form = ('<form><p>Paint it</p><fieldset><legend>Pick a color</legend><label><input type="radio" name="color" value="red" checked> Red</label>'
        '<label><input type="radio" name="color" value="blue"> Blue</label></fieldset>'
        '<label>Coats <input type="number" name="n" value="2" min="1" required></label></form>')
r, fr = prompt(c, sid, "call:ask:" + json.dumps({"html": form}))
el = getattr(c, "elicited", {})
want_schema = {"type": "object", "properties": {
    "color": {"type": "string", "title": "Pick a color", "oneOf": [{"const": "red", "title": "Red"}, {"const": "blue", "title": "Blue"}], "default": "red"},
    "color__other": {"type": "string", "title": "Pick a color \u2014 Other", "description": "Your own answer instead"},
    "n": {"type": "number", "title": "Coats", "minimum": 1, "default": 2}}, "required": ["n"]}
check("elicitation", el.get("message") == "Paint it" and el.get("requestedSchema") == want_schema and
      'User answers:\n{\n  "color": "blue",\n  "n": 5\n}' in texts(fr), (el, texts(fr)))
deck = '<form><p>Sort</p><booldeck><card name="card"><p>Keep it?</p><p>It is old.</p></card><card name="left"><p>And this?</p></card></booldeck></form>'
r, fr = prompt(c, sid, "call:ask:" + json.dumps({"html": deck}))
el = getattr(c, "elicited", {})
check("deck elicitation", el.get("message") == "Sort" and el.get("requestedSchema") == {"type": "object", "properties": {
    "card": {"type": "boolean", "title": "Keep it?", "description": "It is old."}, "left": {"type": "boolean", "title": "And this?"}}} and
      'User answers:\n{\n  "card": false\n}' in texts(fr), (el, texts(fr)))
c.fail_elicit = True
r, fr = prompt(c, sid, "call:ask:" + json.dumps({"html": form}))
c.fail_elicit = False
check("elicitation error", "ACP client failed the formDialog elicitation: schema not renderable" in texts(fr) and
      r["result"]["stopReason"] == "end_turn", (r, texts(fr)))
r, fr = prompt(c, sid, "call:mcp__mock_echo_text:" + json.dumps({"text": "via mcp"}))
check("mcp servers", "mcp echo: via mcp" in texts(fr), texts(fr))
# tool-bridge.ts MCPToolDetails: client-declared servers are provider "acp" / "ACP Client"
det = [u["params"]["update"].get("rawOutput", {}).get("details") for u in fr
       if u.get("params", {}).get("update", {}).get("status") == "completed"]
det = det[-1] if det else {}
check("mcp details", det == {"serverName": "mock", "mcpToolName": "echo_text",
                             "rawContent": [{"type": "text", "text": "mcp echo: via mcp"}], "provider": "acp",
                             "providerName": "ACP Client"}, det)
c.close()

# mcp.acpServers (omp 1eac58bdcd): named on-disk servers join the client's in every ACP session; the session's
# allow-list (--only-mcp) still bounds them (omp e5b92959b5)
os.makedirs(os.path.join(WORK, ".omc"), exist_ok=True)
disk_cfg, acp_yml = os.path.join(WORK, ".omc", "mcp.json"), os.path.join(WORK, "acp-mcp.yml")
json.dump({"mcpServers": {"disk": {"command": sys.executable, "args": ["-I", MOCK_MCP]}}}, open(disk_cfg, "w"))
open(acp_yml, "w").write("mcp:\n  acpServers: [disk]\n")
try:
    results = []
    for extra in (["--config", acp_yml], ["--config", acp_yml, "--only-mcp", "other"]):
        c = Client({}, extra)
        c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
        r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
        r, fr = prompt(c, r["result"]["sessionId"], "call:mcp__disk_echo_text:" + json.dumps({"text": "from disk"}))
        results.append(texts(fr))
        c.close()
    check("mcp acp servers", "mcp echo: from disk" in results[0] and "Tool mcp__disk_echo_text not found" in results[1],
          results)
finally:
    os.remove(disk_cfg)
    os.remove(acp_yml)

# plan mode switches to the plan role's model and the previous one returns on exit; an approval inside the turn
# restores it once the turn ends (omp 7bbd0376aa)
plan_yml = os.path.join(WORK, "acp-plan.yml")
open(plan_yml, "w").write("modelRoles:\n  plan: mock/mock-2\n")
try:
    c = Client({}, ["--config", plan_yml])
    c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {"elicitation": {"form": {}}}})
    r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
    psid = r["result"]["sessionId"]
    model = lambda r: next(o["currentValue"] for o in r["result"]["configOptions"] if o["id"] == "model")
    mode = lambda v: c.call("session/set_config_option", {"sessionId": psid, "configId": "mode", "value": v})[0]
    seen = [model(r), model(mode("plan")), model(mode("default")), model(mode("plan"))]
    prompt(c, psid, "call:write:" + json.dumps({"path": "local://role-plan.md", "content": "# Role plan\n\n1. Go.\n"}))
    r, fr = prompt(c, psid, "bash:propose role")
    ups = [u["configOptions"] for u in updates(fr, "config_option_update")]
    last = next(o["currentValue"] for o in ups[-1] if o["id"] == "model") if ups else None
    seen.append(last)
    c.close()
    check("plan role model", seen == ["mock/mock-1", "mock/mock-2", "mock/mock-1", "mock/mock-2", "mock/mock-1"]
          and "Plan approved" in texts(fr), (seen, texts(fr)))
    # a session closed in plan mode reopens in Default on its pre-plan model (omp 672e93fb11)
    c = Client({}, ["--config", plan_yml])
    c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
    r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
    qsid = r["result"]["sessionId"]
    in_plan = model(c.call("session/set_config_option", {"sessionId": qsid, "configId": "mode", "value": "plan"})[0])
    prompt(c, qsid, "say:planning")
    c.close()
    c = Client({}, ["--config", plan_yml])
    c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
    r, _ = c.call("session/load", {"sessionId": qsid, "cwd": WORK, "mcpServers": []})
    modes = r["result"].get("modes", {}).get("currentModeId")
    c.close()
    check("plan reopen", in_plan == "mock/mock-2" and model(r) == "mock/mock-1" and modes in (None, "default"), (in_plan, r))
finally:
    os.remove(plan_yml)

# session/cancel settles the running tool call's card with a terminal `failed` update (omp 124df0f85a)
c = Client({})
c.call("initialize", {"protocolVersion": 1, "clientCapabilities": {}})
r, _ = c.call("session/new", {"cwd": WORK, "mcpServers": []})
csid = r["result"]["sessionId"]
c.next_id += 1
prid = c.next_id
c.send({"id": prid, "method": "session/prompt", "params": {"sessionId": csid, "prompt": [{"type": "text", "text": "bash:sleep 20"}]}})
frames, call_id, cancelled, resp = [], None, False, None
while resp is None:
    m = c.read(30)
    if m is None:
        break
    frames.append(m)
    if "method" in m and "id" in m:
        c.answer(m)
    elif m.get("id") == prid:
        resp = m
    u = (m.get("params") or {}).get("update") or {}
    if u.get("sessionUpdate") == "tool_call" and not cancelled:
        call_id = u["toolCallId"]
        cancelled = True
        c.send({"method": "session/cancel", "params": {"sessionId": csid}})
ends = [u for u in updates(frames, "tool_call_update") if u.get("toolCallId") == call_id and u.get("status") in ("completed", "failed")]
c.close()
check("cancel tool update", call_id and resp and resp["result"]["stopReason"] == "cancelled" and
      [u["status"] for u in ends] == ["failed"] and frames.index(next(f for f in frames if f.get("id") == prid)) >
      max(i for i, f in enumerate(frames) if ((f.get("params") or {}).get("update") or {}).get("status") == "failed"), (call_id, resp, ends))
