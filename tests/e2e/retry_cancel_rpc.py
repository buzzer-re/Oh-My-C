#!/usr/bin/env python3
"""RPC checks for cancelling an automatic retry (omp fbce40a8bf, fdd74723ab): `abort_retry` with no retry open is a
no-op; during the retry wait it ends the saga with auto_retry_end {success: false, finalError: "Retry cancelled"} and
the run ends, so no later success reports a stale attempt count.

  retry_cancel_rpc.py <omc> <agent dir>

Prints "retry cancel ok"; exits non-zero on the first failure."""
import json, os, shutil, subprocess, sys, threading, time

omc, agent = sys.argv[1], sys.argv[2]
os.makedirs(agent, exist_ok=True)
shutil.copy(os.path.join(os.path.dirname(agent), "agent", "models.yml"), os.path.join(agent, "models.yml"))
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write("retry:\n  baseDelayMs: 30000\ncomposer:\n  predictions: false\n")
env = dict(os.environ, OMC_CODING_AGENT_DIR=agent)
p = subprocess.Popen([omc, "--model", "mock/mock-flaky", "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, env=env)
frames = []
lock = threading.Lock()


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


def wait(pred, timeout=20):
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


send({"id": "r0", "type": "abort_retry"})
if not wait(lambda f: f.get("type") == "response" and f.get("id") == "r0"):
    fail("abort_retry response")
send({"id": "p1", "type": "prompt", "message": "say:never"})
if not wait(lambda f: f.get("type") == "auto_retry_start"):
    fail("no auto_retry_start: " + json.dumps(frames[-5:]))
send({"id": "r1", "type": "abort_retry"})
end = wait(lambda f: f.get("type") == "auto_retry_end", timeout=10)
if not end or end.get("success") is not False or end.get("finalError") != "Retry cancelled" or end.get("attempt") != 1:
    fail("auto_retry_end " + json.dumps(end))
if not wait(lambda f: f.get("type") == "agent_end", timeout=10):
    fail("the run did not end")
print("retry cancel ok")
p.stdin.close()
p.wait(timeout=10)
