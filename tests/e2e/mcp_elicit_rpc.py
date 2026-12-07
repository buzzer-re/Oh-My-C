#!/usr/bin/env python3
"""MCP form elicitation over `--mode rpc-ui` (omp mcp/elicitation.ts): a 2026-07-28 server's `elicitation/create` ask
reaches the host as one `form` request drawn from the requested schema (the message's Markdown as emphasis, a legacy
enum labelled by its enumNames); an answer that breaks the schema reopens the form with the problem and the draft,
and the accepted content goes back typed as the schema declares. Prints "ok mcp elicit" or the failed checks.
  mcp_elicit_rpc.py <omc>   (OMC_CODING_AGENT_DIR's mcp.json names tests/e2e/mock_mcp.py --modern as "modern")"""
import json, subprocess, sys, threading, time

B = sys.argv[1]
p = subprocess.Popen([B, "--model", "mock/mock-1", "--no-session", "--mode", "rpc-ui"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
frames, forms, lock = [], [], threading.Lock()
replies = [{"data": {"color": "", "count": "0"}}, {"data": {"color": "blue", "count": "2"}}]
fails = []


def send(o):
    p.stdin.write((json.dumps(o) + "\n").encode())
    p.stdin.flush()


def read():
    for line in p.stdout:
        m = json.loads(line)
        if m.get("type") == "extension_ui_request" and m.get("method") == "form":
            forms.append(m.get("html", ""))
            a = dict(replies.pop(0) if replies else {"cancelled": True})
            a.update(type="extension_ui_response", id=m["id"])
            send(a)
        with lock:
            frames.append(m)


def wait(pred, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        with lock:
            for f in frames:
                if pred(f): return f
        time.sleep(0.02)
    return None


def check(name, cond, info=""):
    if not cond: fails.append(f"{name}: {str(info)[:600]}")


threading.Thread(target=read, daemon=True).start()
wait(lambda f: f.get("type") == "ready")
send({"id": "p1", "type": "prompt", "message": 'call:mcp__modern_echo_text:{"text":"elicit"}'})
te = wait(lambda f: f.get("type") == "tool_execution_end" and f.get("toolName") == "mcp__modern_echo_text")
check("two forms", len(forms) == 2, forms)
first = forms[0] if forms else ""
check("form", "<p><strong>modern</strong> asks:</p>" in first and "<p>Pick <strong>one</strong> colour</p>" in first and
      '<option value="blue">Blue</option>' in first and 'type="number" min="1"' in first, first)
second = forms[1] if len(forms) > 1 else ""
check("reopened", "<p><strong>Please fix:</strong> color: Required</p>" in second and 'value="0"' in second, second)
text = te and te["result"]["content"][0]["text"]
check("accepted", text == 'elicited {"action": "accept", "content": {"color": "blue", "count": 2}}', te)
try:
    p.stdin.close()
    p.wait(timeout=15)
except Exception:
    p.kill()
print("ok mcp elicit" if not fails else "\n".join(fails))
