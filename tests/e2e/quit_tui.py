#!/usr/bin/env python3
"""The TUI's quit lines (omp InteractiveMode.shutdown): Ctrl+D closes silently (no `Closing session…` status since
omp fff5380c94), then, once the
terminal is back, `\\nResume this session with\\n<app> --resume <id>\\n` (dim) for a session on disk; SIGTERM prints
postmortem's `[Stopped by SIGTERM]` recovery hints instead.
usage: quit_tui.py <omc> <scratch dir>
Prints "quit tui ok" or the first failing step."""
import glob, os, pty, re, select, signal, sys, time

omc, scratch = sys.argv[1:3]
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off
ANSI = re.compile(rb"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[@-Z\\-_]")


def session(mode):
    sdir = os.path.join(scratch, mode)
    os.makedirs(sdir, exist_ok=True)
    env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1")
    env.pop("TMUX", None)
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--session-dir", sdir], env)
    out = bytearray()

    def pump(t, until=None):
        end = time.time() + t
        while time.time() < end:
            if until and until in out:
                return
            r, _, _ = select.select([fd], [], [], max(0, end - time.time()))
            if r:
                try:
                    data = os.read(fd, 65536)
                except OSError:
                    return
                if not data:
                    return
                out.extend(data)

    try:
        pump(15, "╰".encode())
        pump(0.5)
        os.write(fd, b"hello there")  # the mock answers "plain answer"
        pump(0.3)
        os.write(fd, b"\r")
        pump(15, b"plain answer")
        pump(1.0)
        if mode == "quit":
            os.write(fd, b"\x04")
        else:
            os.kill(pid, signal.SIGTERM)
        pump(10)
    finally:
        try:
            _, st = os.waitpid(pid, 0)
        except ChildProcessError:
            st = 0
    f = glob.glob(os.path.join(sdir, "*.jsonl"))
    sid = os.path.basename(f[0]).split("_", 1)[1][:-6] if f else "?"
    return ANSI.sub(b"", bytes(out)).decode("utf-8", "replace").replace("\r", ""), sid, st


text, sid, st = session("quit")
if "Closing session…" in text or f"\nResume this session with\nomc --resume {sid}\n" not in text or "Session saved" in text:
    print("FAIL quit:", repr(text[-600:]))
    sys.exit(1)
text, sid, st = session("term")
if f"[Stopped by SIGTERM]\n[Recovery]\n  Main: omc --resume {sid}\n" not in text or "Resume this session with" in text or \
        os.WEXITSTATUS(st) != 143:
    print("FAIL sigterm:", os.WEXITSTATUS(st), repr(text[-600:]))
    sys.exit(1)
print("quit tui ok")
