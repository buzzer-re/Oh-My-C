#!/usr/bin/env python3
"""/export-transcript and /import-transcript under a pty (tests/e2e/run.sh), omc-only: machine A (its own HOME, agent
dir and project) exports a session; machine B imports it, lands in it with A's folders rewritten to its own, and its
next request carries the rewritten conversation. A session file is refused as a transcript.
usage: transcript_tui.py <omc> <request log> <scratch dir>
Prints "transcript tui ok" or the first failing step."""
import fcntl, glob, json, os, pty, re, select, signal, struct, subprocess, sys, termios, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, log, scratch = sys.argv[1:4]
scratch = os.path.realpath(scratch)
models = os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")
pid = fd = None
out = bytearray()
ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[@-Z\\-_]")


def machine(name, project):
    home = os.path.join(scratch, name)
    work = os.path.join(home, project)
    agent = os.path.join(home, ".omc", "agent")
    tmp = os.path.join(home, "tmp")
    for d in (work, agent, tmp):
        os.makedirs(d, exist_ok=True)
    with open(models) as a, open(os.path.join(agent, "models.yml"), "w") as b:
        b.write(a.read())
    env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", TMPDIR=tmp,
               OMC_CODING_AGENT_DIR=agent, HOME=home)
    for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT"):
        env.pop(k, None)
    return work, agent, env


def stop():
    global pid
    if pid:
        try:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
        except OSError:
            pass
        pid = None


def fail(step, detail=""):
    print(f"transcript tui FAIL {step}: {detail!r}")
    stop()
    sys.exit(1)


def launch(work, env, *args):
    global pid, fd, out
    stop()
    out = bytearray()
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(work)
        os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", *args], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 220, 0, 0))


def pump(t):
    end = time.time() + t
    while True:
        left = end - time.time()
        if left <= 0:
            return
        r, _, _ = select.select([fd], [], [], left)
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                return
            if not data:
                return
            out.extend(data)
            if b"\x1b[c" in data:
                os.write(fd, b"\x1b[?62c")


def plain():
    return ANSI.sub(b"", bytes(out)).decode("utf-8", "replace")


def wait_for(text, t=10):
    """`text` on screen; notices with long paths wrap, so whitespace is ignored on both sides"""
    want = re.sub(r"\s+", "", text)
    end = time.time() + t
    while time.time() < end:
        pump(0.1)
        if want in re.sub(r"\s+", "", plain()):
            return True
    return False


def submit(text):
    os.write(fd, text.encode())
    pump(0.3)
    os.write(fd, b"\r")


def requests():
    if not os.path.exists(log):
        return []
    with open(log) as f:
        return [json.loads(line) for line in f if line.strip()]


# machine A: a session that names its project folder
work_a, agent_a, env_a = machine("alice", "proj")
note = os.path.join(work_a, "notes.md")
subprocess.run([omc, "--config", NOPRED, "--model", "mock/mock-1", "-p", f"say:read {note} first"], env=env_a, cwd=work_a,
               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
transcript = os.path.join(scratch, "moved.jsonl")
launch(work_a, env_a, "--continue")
if not wait_for(f"read {note} first"):
    fail("session A", plain()[-400:])
submit(f"/export-transcript {transcript}")
if not wait_for("Transcript exported to: " + transcript):
    fail("export notice", plain()[-400:])
stop()
with open(transcript) as f:
    lines = [json.loads(line) for line in f if line.strip()]
if lines[0].get("type") != "omc-transcript" or lines[0].get("cwd") != work_a or lines[1].get("type") != "session":
    fail("transcript head", lines[:2])

# machine B: another home and project
work_b, agent_b, env_b = machine("bob", "work")
launch(work_b, env_b)
pump(1.0)
session_a = glob.glob(os.path.join(agent_a, "sessions", "**", "*.jsonl"), recursive=True)[0]
submit(f"/import-transcript {session_a}")
if not wait_for("is not an omc transcript"):
    fail("session file refused", plain()[-400:])
submit(f"/import-transcript {transcript}")
if not wait_for("folder references now point to " + work_b):
    fail("import notice", plain()[-600:])
if not wait_for("first"):
    fail("imported conversation shown", plain()[-600:])
count = len(requests())
submit("say:continued")
turn = []  # the conversation's request (side requests such as dialect probes may come first)
end = time.time() + 15
while time.time() < end and not turn:
    pump(0.1)
    turn = [r for r in requests()[count:] if "say:continued" in json.dumps(r.get("messages"))]
if not turn:
    fail("request after import", plain()[-400:])
sent = json.dumps(turn[-1]["messages"])
moved = os.path.join(work_b, "notes.md")
if moved not in sent or work_a in sent or "alice" in sent:
    fail("rewritten request", sent[:600])
stop()
files = glob.glob(os.path.join(agent_b, "sessions", "**", "*.jsonl"), recursive=True)
heads = []
for p in files:
    with open(p) as f:
        heads += [h for h in map(json.loads, filter(str.strip, f)) if h.get("type") == "session"][:1]
if not any(h.get("cwd") == work_b for h in heads):
    fail("session B file", heads)
print("transcript tui ok")
