#!/usr/bin/env python3
"""RPC predict_prompt e2e: after a run, the user's likely next message comes back as {prediction} (null when the model
makes no guess); it is never part of the conversation, it does not run while the agent works, and a new prompt cancels it.
Prints "predict ok" when every check passes, else the first failure."""
import json, subprocess, sys, threading, time

p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
frames, lock = [], threading.Lock()


def reader():
    for line in p.stdout:
        with lock:
            frames.append(json.loads(line))


threading.Thread(target=reader, daemon=True).start()


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def wait_for(pred, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        with lock:
            for f in frames:
                if pred(f):
                    return f
        time.sleep(0.05)
    return None


def response(id_):
    return wait_for(lambda f: f.get("type") == "response" and f.get("id") == id_)


def prompt(id_, message):
    with lock:
        n = sum(f.get("type") == "prompt_result" for f in frames)
    send({"id": id_, "type": "prompt", "message": message})
    if not wait_for(lambda f: sum(x.get("type") == "prompt_result" for x in frames) > n):
        fail(f"prompt {id_} did not finish")


def fail(msg):
    print("FAIL", msg)
    p.kill()
    sys.exit(1)


prompt("p1", "say:hello predict")
send({"id": "x1", "type": "predict_prompt"})
r = response("x1")
if not r or not r["success"] or r["data"] != {"prediction": "PREDICTED-NEXT"}:
    fail(f"prediction {r}")

send({"id": "m1", "type": "get_messages"})
r = response("m1")
if not r or "PREDICTED" in json.dumps(r) or "composer-prediction" in json.dumps(r):
    fail("the prediction is in the conversation")

# while the agent works there is nothing to predict yet
send({"id": "p2", "type": "prompt", "message": "slow:2:working SLOWPREDICT"})
if not wait_for(lambda f: sum(x.get("type") == "agent_start" for x in frames) > 1):
    fail("the second run did not start")
send({"id": "x2", "type": "predict_prompt"})
r = response("x2")
if not r or r["success"] or "working" not in r["error"]:
    fail(f"prediction during a run {r}")
if not wait_for(lambda f: sum(x.get("type") == "prompt_result" for x in frames) > 1):
    fail("the second run did not finish")

# a new prompt cancels the one in flight (SLOWPREDICT: the mock takes 3 s for it)
send({"id": "x3", "type": "predict_prompt"})
send({"id": "p3", "type": "prompt", "message": "say:moving on"})
r = response("x3")
if not r or not r["success"] or r["data"] != {"prediction": None}:
    fail(f"cancelled prediction {r}")
if not wait_for(lambda f: sum(x.get("type") == "prompt_result" for x in frames) > 2):
    fail("the prompt after a cancelled prediction did not finish")

# a newer request replaces one that is still running
prompt("p4", "say:again SLOWPREDICT")
send({"id": "x4", "type": "predict_prompt"})
prompt("p5", "say:once more")
send({"id": "x5", "type": "predict_prompt"})
send({"id": "x6", "type": "predict_prompt"})
for id_, want in (("x4", None), ("x5", None), ("x6", "PREDICTED-NEXT")):
    r = response(id_)
    if not r or not r["success"] or r["data"] != {"prediction": want}:
        fail(f"replaced prediction {id_} {r}")

# closing the session with one in flight ends cleanly
prompt("p6", "say:last SLOWPREDICT")
send({"id": "x7", "type": "predict_prompt"})
p.stdin.close()
if p.wait(15) != 0:
    fail(f"exit {p.returncode}")
print("predict ok")
