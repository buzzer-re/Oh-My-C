#!/usr/bin/env python3
"""RPC /loop and /goal (omp rpc-loop.ts, rpc-goal.ts): get_available_commands lists them; `/loop 2 <prompt>` sends the
prompt and re-sends it twice, reporting loop_updated frames and the limit notice (source "loop"); `/loop off`;
abort pauses; `/goal <objective>` creates the goal and runs the objective; show / budget (suffixes refused) / drop.
Prints "loop goal ok" or the first failure."""
import json, subprocess, sys, threading, time

omc = sys.argv[1]
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
frames, lock = [], threading.Lock()


def reader():
    for line in p.stdout:
        with lock:
            frames.append(json.loads(line))


threading.Thread(target=reader, daemon=True).start()


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def wait_for(pred, timeout=20, start=0):
    end = time.time() + timeout
    while time.time() < end:
        with lock:
            for f in frames[start:]:
                if pred(f):
                    return f
        time.sleep(0.05)
    return None


def fail(msg):
    print("FAIL", msg)
    p.kill()
    sys.exit(1)


def call(o):
    mark = len(frames)
    send(o)
    r = wait_for(lambda f: f.get("type") == "response" and f.get("id") == o["id"], start=mark)
    if not r:
        fail("no response to %s" % o)
    return r, mark


def outputs(start):
    with lock:
        return [f.get("text") for f in frames[start:] if f.get("type") == "command_output"]


def user_texts(start=0):
    with lock:
        out = []
        for f in frames[start:]:
            if f.get("type") == "message_start" and f["message"].get("role") == "user":
                c = f["message"]["content"]
                out.append(c if isinstance(c, str) else "".join(b.get("text", "") for b in c))
        return out


r, _ = call({"id": "ac", "type": "get_available_commands"})
names = [c["name"] for c in r["data"]["commands"]]
if not all(n in names for n in ("loop", "goal", "guided-goal")):
    fail("available commands: %s" % names)

# /loop 2 <prompt>: the prompt and two repeats, then the limit ends the loop
r, mark = call({"id": "l1", "type": "prompt", "message": "/loop 2 loop-go"})
if not wait_for(lambda f: f.get("type") == "notice" and f.get("source") == "loop", start=mark, timeout=30):
    fail("no loop notice: %s" % frames[mark:][-6:])
notice = wait_for(lambda f: f.get("type") == "notice" and f.get("source") == "loop", start=mark)
if notice["message"] != "Loop limit reached. Loop mode disabled.":
    fail("limit notice: %s" % notice)
sent = [t for t in user_texts(mark) if t.endswith("loop-go")]
if len(sent) != 3:
    fail("loop prompts sent %d times: %s" % (len(sent), user_texts(mark)))
if "Loop mode enabled." not in outputs(mark):
    fail("enable output: %s" % outputs(mark))
states = [f["loop"] for f in frames[mark:] if f.get("type") == "loop_updated"]
if not states or states[0] != {"state": "waiting", "limit": {"kind": "iterations", "initial": 2, "remaining": 2}} or states[-1] is not None:
    fail("loop_updated: %s" % states)
if not any(s and s.get("state") == "running" and s["limit"]["remaining"] == 0 for s in states):
    fail("running state: %s" % states)
time.sleep(0.5)
r, _ = call({"id": "st", "type": "get_state"})
if r["data"].get("loop", "absent") is not None:
    fail("get_state.loop: %s" % r["data"].get("loop"))

# what the app shows of the session: presets, where compaction runs, and the /context numbers (omp e2bb32ccda, 9ca01c22bb)
if r["data"].get("modelPresets") != {"names": [], "active": None} or "compactionBoundaries" not in r["data"]:
    fail("get_state presets, boundaries: %s" % {k: r["data"].get(k, "absent") for k in ("modelPresets", "compactionBoundaries")})
used = r["data"]["contextUsage"]["tokens"]
r, _ = call({"id": "cb", "type": "get_context_breakdown"})
b = r.get("data") or {}
if (b.get("usedTokens") != used or sum(c["tokens"] for c in b.get("categories", [])) != used or [c["id"] for c in b["categories"]][:3] != ["system-prompt", "instruction-files", "skills"]
        or b["usedTokens"] + b["autoCompactBufferTokens"] + b["freeTokens"] != b["contextWindow"] or not b.get("thresholdTokens")):
    fail("get_context_breakdown: %s" % r)

# a bare /loop waits for the next prompt; /loop off ends it
r, mark = call({"id": "l2", "type": "prompt", "message": "/loop"})
time.sleep(0.5)
r, _ = call({"id": "st2", "type": "get_state"})
if r["data"].get("loop") != {"state": "waiting"}:
    fail("waiting state: %s" % r["data"].get("loop"))
r, mark = call({"id": "l3", "type": "prompt", "message": "/loop off"})
time.sleep(0.5)
if "Loop mode disabled." not in outputs(mark):
    fail("off output: %s" % outputs(mark))

# /goal
r, mark = call({"id": "g0", "type": "prompt", "message": "/goal budget 12k"})
time.sleep(0.5)
if "No active goal." not in outputs(mark):
    fail("budget without goal: %s" % outputs(mark))
r, mark = call({"id": "g1", "type": "prompt", "message": "/goal ship the release"})
if not wait_for(lambda f: f.get("type") == "prompt_result", start=mark):
    fail("goal first turn")
if "ship the release" not in user_texts(mark):
    fail("goal first turn prompt: %s" % user_texts(mark))
r, mark = call({"id": "g2", "type": "prompt", "message": "/goal budget 12k"})
time.sleep(0.5)
if "Goal budget must be a positive integer or `off`." not in outputs(mark):
    fail("suffixed budget: %s" % outputs(mark))
r, mark = call({"id": "g3", "type": "prompt", "message": "/goal show"})
time.sleep(0.5)
shown = outputs(mark)
if not shown or not shown[-1].startswith("Objective: ship the release\nStatus: active\nTokens: "):
    fail("show: %s" % shown)
r, mark = call({"id": "g4", "type": "prompt", "message": "/goal drop"})
time.sleep(0.5)
if "Goal dropped." not in outputs(mark):
    fail("drop: %s" % outputs(mark))

# /session info over RPC: no Title row while the session is unnamed (omp 046c1f62a0)
r, mark = call({"id": "s1", "type": "prompt", "message": "/session info"})
time.sleep(0.5)
info = outputs(mark)
if not info or not info[-1].startswith("Session: ") or "\nTitle: " in info[-1] or "\nCWD: " not in info[-1] \
        or "\nFast tier: " not in info[-1]:
    fail("unnamed session info: %s" % info)
r, mark = call({"id": "s2", "type": "prompt", "message": "/rename Release work"})
time.sleep(0.5)
r, mark = call({"id": "s3", "type": "prompt", "message": "/session"})
time.sleep(0.5)
info = outputs(mark)
if not info or "\nTitle: Release work\nCWD: " not in info[-1]:
    fail("named session info: %s" % info)
p.stdin.close()
p.wait(timeout=10)
print("loop goal ok")
