#!/usr/bin/env python3
"""Run prompts one after another in an interactive omc session (under a pty) and print each turn's tool results.
Only an interactive host manages services through `o2ctl services` and tracks leftovers (omp c1bd7059c0), so checks
of those drive the TUI. Each prompt is submitted once the previous turn's final answer reached the mock; the session
ends with Ctrl+D.
usage: tui_calls.py <omc> <scratch dir> <request log> <prompt>...
Prints the tool result texts of every turn, one block per tool result, separated by "--"."""
import json, os, pty, select, sys, time

omc, scratch, reqlog = sys.argv[1:4]
prompts = sys.argv[4:]
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off


def requests():
    try:
        return [json.loads(l) for l in open(reqlog)]
    except (OSError, ValueError):
        return []


def text(c):
    return c if isinstance(c, str) else "".join(b.get("text", "") for b in c or [] if isinstance(b, dict))


sdir = os.path.join(scratch, "sessions")
os.makedirs(sdir, exist_ok=True)
open(reqlog, "w").close()
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1")
env.pop("TMUX", None)
pid, fd = pty.fork()
if pid == 0:
    os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--session-dir", sdir], env)
out = bytearray()


def pump(t, until=None):
    end = time.time() + t
    while time.time() < end:
        if until and until():
            return
        r, _, _ = select.select([fd], [], [], min(0.2, max(0, end - time.time())))
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                return
            if not data:
                return
            out.extend(data)


def answered(n):
    """the request that follows the n-th prompt's tool result went out"""
    rs = requests()
    return sum(1 for r in rs if r.get("messages") and r["messages"][-1].get("role") == "tool") >= n


try:
    pump(15, lambda: "╰".encode() in out)
    pump(0.5)
    for i, p in enumerate(prompts, 1):
        os.write(fd, p.encode())
        pump(0.3)
        os.write(fd, b"\r")
        pump(30, lambda: answered(i))
        pump(1.0)
    os.write(fd, b"\x04")
    pump(10)
finally:
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
rs = requests()
last = max(rs, key=lambda r: len(r.get("messages") or []), default={})
print("\n--\n".join(text(m.get("content")) for m in last.get("messages") or [] if m.get("role") == "tool"))
