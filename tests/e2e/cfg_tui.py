#!/usr/bin/env python3
"""cfg:// record writes in an interactive session (writes need an approval UI): each prompt runs one tool call; prints
each call's tool result, in order. Prompts that would ask the user are not used: the checks cover the paths decided
before asking (omp 0fa75dd93f, a0b7c099a6).
usage: cfg_tui.py <omc> <scratch dir> <request log> <prompt>..."""
import json, os, pty, select, sys, time

omc, scratch, reqlog = sys.argv[1:4]
prompts = sys.argv[4:]
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")


def results():
    best = []
    try:
        for line in open(reqlog):
            r = json.loads(line)
            msgs = [m for m in r.get("messages") or [] if m.get("role") == "tool"]
            if len(msgs) >= len(best):
                best = msgs
    except OSError:
        pass
    return ["".join(p.get("text", "") for p in m["content"]) if not isinstance(m["content"], str) else m["content"] for m in best]


open(reqlog, "w").close()
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1")
env.pop("TMUX", None)
pid, fd = pty.fork()
if pid == 0:
    os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--no-session"], env)
out = bytearray()


def pump(t, until=None):
    end = time.time() + t
    while time.time() < end:
        if until and until():
            return
        r, _, _ = select.select([fd], [], [], 0.2)
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                return
            if not data:
                return
            out.extend(data)


try:
    pump(15, lambda: "╰".encode() in out)
    pump(0.5)
    for i, p in enumerate(prompts):
        os.write(fd, p.encode())
        pump(0.3)
        os.write(fd, b"\r")
        pump(20, lambda: len(results()) > i)
        pump(1.0)
    os.write(fd, b"\x04")
    pump(10)
finally:
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
print("\n----\n".join(results()))
