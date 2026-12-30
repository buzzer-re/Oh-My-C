#!/usr/bin/env python3
"""e2e (omp 3308f53110): task.maxIdleAgents parks the finished subagents idle longest past the cap; a message to a
parked agent revives it. Usage: rpc_idle_cap.py <omc> <agent dir>; prints "idle cap ok"."""
import json, os, shutil, subprocess, sys, threading, time

omc, agent = sys.argv[1], sys.argv[2]
os.makedirs(agent, exist_ok=True)
shutil.copy(os.path.join(os.path.dirname(agent), "agent", "models.yml"), os.path.join(agent, "models.yml"))
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write("task:\n  maxIdleAgents: 1\n")
env = dict(os.environ, OMC_CODING_AGENT_DIR=agent)
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True, env=env)
lock = threading.Lock()
frames = []


def reader():
    for line in p.stdout:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        with lock:
            frames.append(m)


threading.Thread(target=reader, daemon=True).start()


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def wait(pred, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        with lock:
            for f in frames:
                if pred(f):
                    return f
        time.sleep(0.05)
    return None


def fail(msg):
    print("FAIL", msg)
    p.kill()
    sys.exit(1)


send({"id": "l1", "type": "set_subagent_subscription", "level": "events"})
task = "call:task:" + json.dumps({"context": "ctx", "tasks": [{"task": "say:first"}, {"task": "say:second"}]})
send({"id": "p1", "type": "prompt", "message": task})
if not wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "p1", 60):
    fail("task run did not finish")
end = time.time() + 20
while True:  # they run in the background: the reply can end before they report
    with lock:
        ids = sorted({f["payload"]["id"] for f in frames if f.get("type") == "subagent_lifecycle"})
    if len(ids) == 2 or time.time() > end:
        break
    time.sleep(0.05)
if len(ids) != 2:
    fail("ids " + json.dumps(ids))
# one of the two was parked past the cap of 1: messaging either reaches a live session again
for n, aid in enumerate(ids):
    rid = "m%d" % n
    n0 = len(frames)
    send({"id": rid, "type": "prompt", "message": "call:write:" + json.dumps({"path": "agent://" + aid, "content": "say:back"})})
    if not wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == rid, 60):
        fail("message run did not finish")
    with lock:
        text = json.dumps(frames[n0:])
    if "no live session" in text:
        fail("parked agent not revived: " + aid)
print("idle cap ok")
p.stdin.close()
p.wait(timeout=10)
