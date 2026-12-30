#!/usr/bin/env python3
"""Drive the consent question for tool calls written as text under a pty (omp text-tool-call-consent.ts).

usage: text_tools_tui.py <omc> <prompt> <keys> <expect>
Starts `omc --model mock/mock-1 --no-session <prompt>`, whose reply holds an edit payload, waits for the question, sends
<keys> (escapes decoded) one key at a time, then waits for <expect> in what follows. The login in the agent directory is about
to end, so its warning has to be on the screen by then too."""
import os
import pty
import re
import select
import sys
import time

omc, prompt, keys, expect = sys.argv[1], sys.argv[2], sys.argv[3].split(","), sys.argv[4]
ANSI = re.compile(r"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[PX^_][^\x1b]*\x1b\\|\x1b.")
ASK = "Dangerously enable in-band text tool calls?"
pid, fd = pty.fork()
if pid == 0:
    env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", COLUMNS="160", LINES="50")
    for k in ("TMUX", "STY", "ZELLIJ", "TERM_PROGRAM"):
        env.pop(k, None)
    os.execvpe(omc, [omc, "--model", "mock/mock-1", "--no-session", prompt], env)
raw = b""


def text(): return ANSI.sub("", raw.decode("utf-8", "replace"))


def pump(until, timeout):
    global raw
    end = time.time() + timeout
    while time.time() < end:
        if select.select([fd], [], [], 0.1)[0]:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                return False
            if not chunk: return False
            raw += chunk
        if until(text()): return True
    return False


try:
    if not pump(lambda s: ASK in s and "Keep off" in s, 20):
        print("no question:", text()[-900:])
        sys.exit(1)
    login = "Anthropic login" in text()
    mark = len(text())
    for key in keys:
        time.sleep(0.8)
        os.write(fd, key.encode().decode("unicode_escape").encode())
        pump(lambda s: False, 0.3)
    ok = pump(lambda s: expect in s[mark:], 20)
    print("text tools ok" if ok and login else "text tools FAIL login=%s: %s" % (login, text()[mark:][-900:]))
finally:
    try:
        os.write(fd, b"\x04")
        pump(lambda s: False, 1.0)
    except OSError:
        pass
    try:
        os.kill(pid, 9)
    except OSError:
        pass
    os.waitpid(pid, 0)
