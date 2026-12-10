#!/usr/bin/env python3
"""Leftover bash processes in an interactive session (omp db0979e973, c1bd7059c0: only interactive runs remind and reap).
What a bash call leaves running becomes a shell job; a job's subshell that ends leaves `sleep 77 &` and `nohup sleep 78 &`
behind, which no job tracks. Its completion wakes the agent, which gets the reminder when it yields, each root once with
its kind; at session end (Ctrl+D) both are SIGKILLed with their trees, `nohup` included.
usage: leftover_tui.py <omc> <scratch dir> <request log>
Prints the reminder (pids and ages masked) and then "reaped=<&> <nohup>" with each "alive" or "gone"."""
import json, os, pty, re, select, sys, time

omc, scratch, reqlog = sys.argv[1:4]
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off
CMD = ("(sleep 2; sleep 77 & nohup sleep 78 >/dev/null 2>&1 & for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do "
       "ps -o comm= -p $! | grep -q sleep && break; sleep 0.1; done) & echo started")


def reminders():
    out = []
    try:
        rows = [json.loads(l) for l in open(reqlog)]
    except OSError:
        return out
    for r in rows:
        for m in r.get("messages") or []:
            c = m.get("content")
            c = c if isinstance(c, str) else "".join(b.get("text", "") for b in c or [] if isinstance(b, dict))
            if "unregistered background process" in c and c not in out:
                out.append(c)
    return out


def alive(pid):
    try:
        os.kill(pid, 0)
        return "alive"
    except OSError:
        return "gone"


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


try:
    pump(15, lambda: "╰".encode() in out)
    pump(0.5)
    os.write(fd, ("call:bash:" + json.dumps({"command": CMD})).encode())
    pump(0.3)
    os.write(fd, b"\r")
    pump(30, lambda: reminders())
    pump(2.0)
    os.write(fd, b"\x04")
    pump(10)
finally:
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
rem = reminders()
text = rem[0] if rem else "(no reminder)"
pids = [int(p) for p in re.findall(r"pid (\d+) \((?:&|nohup), started", text)]
print(re.sub(r"started [0-9.]+m?s ago", "started T ago", re.sub(r"pid \d+", "pid N", text)))
time.sleep(0.3)
print("reaped=" + " ".join(alive(p) for p in pids))
for p in pids:
    try:
        os.kill(p, 9)
    except OSError:
        pass
