#!/usr/bin/env python3
"""CLI prompt files over RPC (tests/e2e/run.sh; omp 2bddecdb0b): `--system-prompt-template` and
`--append-system-prompt` files are read again on every prompt rebuild, so `/reload` applies an edit; a file that turns
unreadable (deleted) or, for the template, empty keeps its last loaded text instead of being sent as literal text.
  prompt_files_rpc.py <binary> <mock request log> <scratch dir>"""
import json, os, subprocess, sys, threading, time

binary, log, d = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(d, exist_ok=True)
tpl, app = os.path.join(d, "tpl.md"), os.path.join(d, "append.md")


def put(path, text):
    with open(path, "w") as f:
        f.write(text)


put(tpl, "TPL ONE for {{ cwd }}\n")
put(app, "APPEND ONE\n")
p = subprocess.Popen([binary, "--mode", "rpc", "--model", "mock/mock-1", "--no-session", "--system-prompt-template", tpl,
                      "--append-system-prompt", app], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True)
st = {"running": False, "last": time.time(), "resp": set()}
lock = threading.Lock()
outputs = []


def reader():
    for line in p.stdout:
        try:
            m = json.loads(line)
        except ValueError:
            continue
        with lock:
            st["last"] = time.time()
            t = m.get("type")
            if t == "agent_start":
                st["running"] = True
            elif t == "agent_end":
                st["running"] = False
            elif t == "response":
                st["resp"].add(m.get("id"))
            elif t == "command_output":
                outputs.append(m.get("text", ""))


threading.Thread(target=reader, daemon=True).start()
n = 0


def send(message):
    global n
    n += 1
    cid = "c%d" % n
    p.stdin.write(json.dumps({"id": cid, "type": "prompt", "message": message}) + "\n")
    p.stdin.flush()
    deadline = time.time() + 30
    while time.time() < deadline:
        time.sleep(0.05)
        with lock:
            if cid in st["resp"] and not st["running"] and time.time() - st["last"] > 0.5:
                return


def system():
    reqs = [json.loads(l) for l in open(log)]
    return json.dumps(reqs[-1]["messages"][0])


send("say:one")
s1 = system()
put(tpl, "TPL TWO for {{ cwd }}\n")
put(app, "APPEND TWO\n")
send("/reload")
send("say:two")
s2 = system()
os.unlink(app)
put(tpl, "  \n")
send("/reload")
send("say:three")
s3 = system()
p.stdin.close()
p.wait(timeout=10)
print("first", "TPL ONE" in s1 and "APPEND ONE" in s1)
print("reloaded", "TPL TWO" in s2 and "APPEND TWO" in s2 and "ONE" not in s2)
print("kept", "TPL TWO" in s3 and "APPEND TWO" in s3 and app not in s3)
print("outputs", " | ".join(outputs))
