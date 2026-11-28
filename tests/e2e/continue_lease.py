#!/usr/bin/env python3
"""`--continue` resumes the newest session no other running process writes (omp 6dbf727b49): session A ends, session
B stays open in a running RPC process; `-c` continues A. Once B's process exits, `-c` continues B.
usage: continue_lease.py <omc> <req.jsonl> <scratch dir>   prints "continue lease ok" or the first failing step"""
import glob, json, os, subprocess, sys, time

omc, reqlog, scratch = sys.argv[1:4]
agent = os.path.join(scratch, "agent")
work = os.path.join(scratch, "work")
for d in (agent, work):
    os.makedirs(d, exist_ok=True)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
env = dict(os.environ, OMC_CODING_AGENT_DIR=agent)


def user_texts():
    with open(reqlog) as f:
        last = [json.loads(l) for l in f][-1]
    out = []
    for m in last.get("messages", []):
        if m.get("role") == "user":
            c = m.get("content")
            out.append(c if isinstance(c, str) else "".join(p.get("text", "") for p in c if isinstance(p, dict)))
    return out


def run(*args):
    subprocess.run([omc, "--model", "mock/mock-1", *args], cwd=work, env=env, stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)


def fail(step, detail=""):
    print(f"continue lease FAIL {step}: {detail!r}")
    sys.exit(1)


run("-p", "say:A-ONE")
time.sleep(1.1)  # B's file is the newer one
rpc = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc"], cwd=work, env=env, stdin=subprocess.PIPE,
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
try:
    rpc.stdin.write(json.dumps({"id": "1", "type": "prompt", "message": "say:B-ONE"}) + "\n")
    rpc.stdin.flush()
    end = time.time() + 20
    while time.time() < end:
        line = rpc.stdout.readline()
        if not line:
            break
        try:
            if json.loads(line).get("type") == "agent_end":
                break
        except ValueError:
            pass
    time.sleep(0.5)
    run("-c", "-p", "say:C-ONE")
    t = user_texts()
    if not any("A-ONE" in x for x in t) or any("B-ONE" in x for x in t):
        fail("continued the open session", t)
finally:
    rpc.stdin.close()
    try:
        rpc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        rpc.kill()
        rpc.wait()
# C made A the newest file again: make B the newest, now that nobody writes it
for f in glob.glob(os.path.join(agent, "sessions", "*", "*.jsonl")):
    if "B-ONE" in open(f).read():
        os.utime(f, (time.time() + 5, time.time() + 5))
run("-c", "-p", "say:D-ONE")
t = user_texts()
if not any("B-ONE" in x for x in t):
    fail("continued B after its process exited", t)
print("continue lease ok")
