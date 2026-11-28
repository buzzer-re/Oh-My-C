#!/usr/bin/env python3
"""Dev-only e2e: interrupting with queued input backgrounds a running bash instead of cancelling it, also with
interruptMode "wait" (omp 79ed8f2d32, d514f0660c). Drives `<omc> --mode rpc --no-session` against the mock model from
tests/e2e/run.sh: a `sleep 3` bash call, a queued follow-up, then
  deliver: abort_and_deliver_queue (the TUI's empty Enter) -> the bash call backgrounds itself
  restore: abort_and_restore_queue (Esc returning the input) -> the bash call backgrounds itself
  plain:   abort with nothing queued -> the bash call is cancelled
Prints one summary line per scenario.
  detach_rpc.py <omc>"""
import json, subprocess, sys, threading, time

B = sys.argv[1]


def scenario(kind):
    p = subprocess.Popen([B, "--mode", "rpc", "--no-session"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True)
    frames, ended = [], threading.Event()

    def reader():
        for line in p.stdout:
            try:
                m = json.loads(line)
            except ValueError:
                continue
            frames.append(m)
            if m.get("type") == "tool_execution_end" and m.get("toolName") == "bash":
                ended.set()
        ended.set()

    threading.Thread(target=reader, daemon=True).start()

    def send(o):
        p.stdin.write(json.dumps(o) + "\n")
        p.stdin.flush()

    send({"id": "m", "type": "set_interrupt_mode", "mode": "wait"})
    send({"id": "1", "type": "prompt", "message": "bash:sleep 3; echo slow-done"})
    time.sleep(1.0)
    if kind != "plain":
        send({"id": "f", "type": "follow_up", "message": "say:after"})
        time.sleep(0.3)
    send({"id": "a", "type": {"deliver": "abort_and_deliver_queue", "restore": "abort_and_restore_queue", "plain": "abort"}[kind]})
    ended.wait(20)
    time.sleep(0.5)
    try:
        p.stdin.close()
    except BrokenPipeError:
        pass
    try:
        p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
    end = next((f for f in frames if f.get("type") == "tool_execution_end" and f.get("toolName") == "bash"), None)
    text = "".join(c.get("text", "") for c in ((end or {}).get("result") or {}).get("content") or [])
    bg = "Backgrounded early to handle an incoming message" in text
    print("%s backgrounded=%s" % (kind, bg))


for k in ("deliver", "restore", "plain"):
    scenario(k)
