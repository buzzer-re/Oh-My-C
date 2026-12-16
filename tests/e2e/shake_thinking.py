#!/usr/bin/env python3
"""e2e (omp 276b053c4c): /shake elide drops an older turn's thinking whole (no placeholder), keeps the protected tail's,
and saves the reasoning to the shake artifact.

  shake_thinking.py <omc> <scratch dir>

Prints the /shake summary, then "old <thinking kept> <text kept>", "tail <thinking kept>" (in the model's view),
"transcript <the session file still holds the reasoning>", "artifact <has reasoning>"."""
import glob, json, os, subprocess, sys, time

omc, scratch = sys.argv[1:3]
os.makedirs(scratch, exist_ok=True)
stamp = "2026-11-20T10:00:00.000Z"
usage = {"input": 1, "output": 1, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 2,
         "cost": {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0, "total": 0}}


def user(i, parent, text):
    return {"type": "message", "id": i, "parentId": parent, "timestamp": stamp,
            "message": {"role": "user", "content": [{"type": "text", "text": text}], "attribution": "user", "timestamp": 1}}


def assistant(i, parent, thinking, text):
    return {"type": "message", "id": i, "parentId": parent, "timestamp": stamp,
            "message": {"role": "assistant", "content": [{"type": "thinking", "thinking": thinking, "thinkingSignature": "sig"},
                                                        {"type": "text", "text": text}],
                        "api": "anthropic-messages", "provider": "mock", "model": "mock-1", "usage": usage, "stopReason": "stop",
                        "timestamp": 2}}


path = os.path.join(scratch, "shake.jsonl")
rows = [{"type": "session", "version": 3, "id": "01a2108f-65d0-7852-9205-11d17a1ea529", "timestamp": stamp, "cwd": scratch},
        user("e1", None, "first question"),
        assistant("e2", "e1", "OLDREASON " * 600, "first answer"),
        user("e3", "e2", "second question " + "filler words here " * 1500),
        assistant("e4", "e3", "TAILREASON", "second answer")]
with open(path, "w") as f:
    f.write("".join(json.dumps(r) + "\n" for r in rows))
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc", "--session", path], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
p.stdin.write(json.dumps({"id": "s", "type": "prompt", "message": "/shake"}) + "\n")
p.stdin.flush()
summary = None
end = time.time() + 20
while time.time() < end and summary is None:
    line = p.stdout.readline()
    if not line:
        break
    try:
        f = json.loads(line)
    except ValueError:
        continue
    if f.get("type") == "command_output":
        summary = f.get("text") or f.get("output") or json.dumps(f)
p.stdin.close()
p.wait(timeout=10)
print(summary)
ents = {e.get("id"): e for e in (json.loads(l) for l in open(path) if l.strip())}
# the pass is a shake-delta entry editing only the model's view (omp 7a1e40092d); the transcript keeps the reasoning
ops = [o for e in ents.values() if e.get("customType") == "shake-delta-v1" for o in e["data"]["ops"]]
dropped = {(o["kind"], o["entryId"]) for o in ops}
print("old", ("thinking", "e2") not in dropped, not any(o["entryId"] == "e2" and o["kind"] != "thinking" for o in ops))
print("tail", not any(o["entryId"] == "e4" for o in ops))
print("transcript", any(b["type"] == "thinking" for b in ents["e2"]["message"]["content"]))
arts = glob.glob(os.path.join(scratch, "shake", "local", "*.log"))  # the session's artifacts dir
print("artifact", any("OLDREASON" in open(a).read() for a in arts))
