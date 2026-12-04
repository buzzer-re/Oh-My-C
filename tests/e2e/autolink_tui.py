#!/usr/bin/env python3
"""Bare autolinks in assistant markdown under a pty (tests/e2e/run.sh): e-mail addresses such as git@host become
links (marked's url step), a www. URL holding an "@" is an address (no URL suffix), and a scheme glued to a word stays
text (omp's omp-autolink-boundary extension).
usage: autolink_tui.py <omc> <scratch dir>
Prints "autolink tui ok" or the first failing step."""
import json, os, pty, re, select, signal, sys, time

NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off
omc, scratch = sys.argv[1:3]
os.makedirs(scratch, exist_ok=True)
os.chdir(scratch)
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", OMC_NO_TITLE="1")
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT", "TERM_PROGRAM", "WT_SESSION", "KITTY_WINDOW_ID"):
    env.pop(k, None)
answer = "Clone git@gitlab.example.com:grp/p.git, see www.ex.com/a@b.io or foohttps://a.io/x then DONE-MARK"
pid, fd = pty.fork()
if pid == 0:
    os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--no-session"], env)
out = bytearray()


def pump(t):
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], max(0, end - time.time()))
        if not r:
            return
        try:
            data = os.read(fd, 65536)
        except OSError:
            return
        if not data:
            return
        out.extend(data)


def fail(step, detail=""):
    print(f"autolink tui FAIL {step}: {detail!r}")
    try:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    except OSError:
        pass
    sys.exit(1)


def wait_count(needle, n, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if out.count(needle) >= n:
            return True
    return False


if not wait_count(b"Tip: ", 1):
    fail("start", out[-500:])
mark = len(out)
os.write(fd, ("chunks:" + json.dumps([answer])).encode())
pump(0.3)
os.write(fd, b"\r")
# the prompt echo shows DONE-MARK once, the answer a second time
if not wait_count(b"DONE-MARK", 2):
    fail("answer", out[-800:])
pump(0.5)
seg = bytes(out[mark:])
tail = seg[seg.rfind(b"Clone "):]
plain = re.sub(rb"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b\[[0-9;?]*[A-Za-z]", b"", tail)
if b"git@gitlab.example.com" not in plain:
    fail("text", plain[:300])
# a link: underlined (SGR 4) or an OSC 8 mailto: hyperlink right before the address
if not re.search(rb"(\x1b\[4m(\x1b\[[0-9;]*m)*|\x1b\]8;;mailto:git@gitlab\.example\.com\x07)git@gitlab\.example\.com", tail):
    fail("mail link", tail[:400])
if b"(http://www.ex.com/a@b.io)" in plain:
    fail("www address suffix", plain[:300])
if re.search(rb"\x1b\[4m(\x1b\[[0-9;]*m)*https://a\.io", tail) or b"8;;https://a.io" in tail:
    fail("glued scheme linked", tail[:400])
os.kill(pid, signal.SIGKILL)
os.waitpid(pid, 0)
print("autolink tui ok")
