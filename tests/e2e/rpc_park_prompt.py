#!/usr/bin/env python3
"""e2e (omp 95575be824): an RPC prompt without streamingBehavior that lands while only a run the agent started streams
(here a background job's delivery, held by the mock's SLOWWAKE) waits for that run and takes the next turn of its own
instead of joining it; an abort while it waits drops it (prompt_result "aborted") and it never reaches the model.
Usage: rpc_park_prompt.py <omc>"""
import json, subprocess, sys, threading, time

p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, text=True)
lock = threading.Lock()
frames = []


def reader():
    for line in p.stdout:
        with lock:
            frames.append(json.loads(line))


threading.Thread(target=reader, daemon=True).start()


def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()


def wait(pred, what, after=-1, timeout=25):
    end = time.time() + timeout
    while time.time() < end:
        with lock:
            for i, f in enumerate(frames):
                if i > after and pred(f): return i
        time.sleep(0.05)
    raise SystemExit("timeout " + what)


def wake_run(pid):
    """a prompt whose background job's delivery starts a slow wake run; returns that run's agent_start index"""
    send({"id": pid, "type": "prompt", "message": 'call:bash:{"command":"sleep 0.3; echo SLOWWAKE","async":true}'})
    i = wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == pid, pid + " result")
    i = wait(lambda f: f.get("type") == "agent_start", pid + " wake", after=i)
    time.sleep(0.5)
    return i


def users(text):
    with lock:
        return [i for i, f in enumerate(frames) if f.get("type") == "message_start" and f["message"].get("role") == "user"
                and text in json.dumps(f["message"].get("content"))]


w = wake_run("p1")
send({"id": "p2", "type": "prompt", "message": "say:second"})
done = wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "p2", "p2 result")
end = wait(lambda f: f.get("type") == "agent_end", "wake end", after=w)
with lock:
    status = frames[done].get("status")
u2 = users("say:second")
print("parked", status, bool(u2) and u2[0] > end)

wake_run("p3")
send({"id": "p4", "type": "prompt", "message": "say:fourth"})
time.sleep(0.3)
send({"id": "a4", "type": "abort"})
k = wait(lambda f: f.get("type") == "prompt_result" and f.get("id") == "p4", "p4 result")
with lock:
    st4 = frames[k].get("status")
time.sleep(1)
print("dropped", st4, not users("say:fourth"))
p.stdin.close()
p.wait(timeout=20)
