#!/usr/bin/env python3
"""A same-session reload keeps the session's ownership lease (omp 817aae606f, 634b47a997): `omc --mode rpc` answers a
prompt, reloads its own session with switch_session, and another process still cannot claim the session's lease
(<agent>/run/session-owners/<id>) until omc exits. A switch to a missing file fails and keeps the lease too.
usage: rpc_reload_lease.py <omc> <agent dir>
Prints "reload lease kept=True failed-switch kept=True released=True" or what differed."""
import fcntl, json, os, subprocess, sys, threading, time

omc, agent = sys.argv[1:3]
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True)
msgs = []
cv = threading.Condition()


def reader():
    for line in p.stdout:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        with cv:
            msgs.append(m)
            cv.notify_all()


threading.Thread(target=reader, daemon=True).start()


def send(cmd, want, t=20):
    with cv:
        start = len(msgs)
    p.stdin.write(json.dumps(cmd) + "\n")
    p.stdin.flush()
    end = time.time() + t
    with cv:
        while time.time() < end:
            for m in msgs[start:]:
                if want(m):
                    return m
            cv.wait(0.2)
    return None


def held(sid):
    path = os.path.join(agent, "run", "session-owners", sid)
    try:
        fd = os.open(path, os.O_RDWR)
    except OSError:
        return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(fd, fcntl.LOCK_UN)
        return False
    except OSError:
        return True
    finally:
        os.close(fd)


send({"id": "1", "type": "prompt", "message": "say:lease"}, lambda m: m.get("type") == "agent_end")
st = send({"id": "2", "type": "get_state"}, lambda m: m.get("type") == "response" and m.get("id") == "2")
data = (st or {}).get("data") or {}
sid, sf = data.get("sessionId"), data.get("sessionFile")
if not sid or not sf:
    print("no session state: %r" % st)
    p.kill()
    sys.exit(1)
send({"id": "3", "type": "switch_session", "sessionPath": sf}, lambda m: m.get("type") == "response" and m.get("id") == "3")
kept = held(sid)
send({"id": "4", "type": "switch_session", "sessionPath": sf + ".missing.jsonl"},
     lambda m: m.get("type") == "response" and m.get("id") == "4")
failed_kept = held(sid)
p.stdin.close()
try:
    p.wait(10)
except subprocess.TimeoutExpired:
    p.kill()
print("reload lease kept=%s failed-switch kept=%s released=%s" % (kept, failed_kept, not held(sid)))
