#!/usr/bin/env python3
"""A prompt sent while a builtin still runs, or right at its reply, is answered: it must not join a run that never takes it.
Usage: rpc_prompt_after_builtin.py <omc>"""
import json, subprocess, sys, threading

p = subprocess.Popen([sys.argv[1], "--model", "mock/mock-1", "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
watchdog = threading.Timer(20, p.kill)
watchdog.start()


def results(ids):
    """prompt_result of each id, in order"""
    got = []
    for line in p.stdout:
        m = json.loads(line)
        if m.get("type") == "prompt_result" and m.get("id") in ids:
            got.append("%s %s" % (m["id"], m["status"]))
            if len(got) == len(ids): return got
    return got + ["and then nothing"]


for n in range(5):  # both lines in one write
    p.stdin.write("".join(json.dumps(c) + "\n" for c in (
        {"id": "b%d" % n, "type": "prompt", "message": "/plan " + ("off" if n % 2 else "on")},
        {"id": "p%d" % n, "type": "prompt", "message": "say:after %d" % n})))
    p.stdin.flush()
    got = results(["p%d" % n])
    if got != ["p%d completed" % n]: sys.exit("round %d: %s" % (n, got))
p.stdin.close()
p.wait(timeout=10)
watchdog.cancel()
print("prompts after a builtin ok")
