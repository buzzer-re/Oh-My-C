#!/usr/bin/env python3
"""/switch-folder under a pty (tests/e2e/run.sh), omc-only: a session started in folder A is picked from folder B, linked
into B's session list and opened there with a note telling the model it now works in B; the turn after it is written
to the original file. /resume in B lists it as linked from A; deleting it there removes only the link. Back in A, the
same session continues and the model is told it works in A again.
usage: switch_folder_tui.py <omc> <request log> <scratch dir>
Prints "switch folder tui ok" or the first failing step."""
import fcntl, glob, json, os, pty, re, select, signal, struct, subprocess, sys, termios, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, log, scratch = sys.argv[1:4]
scratch = os.path.realpath(scratch)
home = os.path.join(scratch, "home")
agent = os.path.join(home, ".omc", "agent")
work_a, work_b = os.path.join(scratch, "proj-a"), os.path.join(scratch, "proj-b")
for d in (agent, work_a, work_b, os.path.join(scratch, "tmp")):
    os.makedirs(d, exist_ok=True)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1",
           TMPDIR=os.path.join(scratch, "tmp"), OMC_CODING_AGENT_DIR=agent, HOME=home)
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT"):
    env.pop(k, None)
pid = fd = None
out = bytearray()
ANSI = re.compile(rb"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[@-Z\\-_]")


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
    print(f"switch folder tui FAIL {step}: {detail!r}")
    stop()
    sys.exit(1)


def launch(work, *args):
    global pid, fd, out
    stop()
    out = bytearray()
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(work)
        os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", *args], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 200, 0, 0))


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
    """`text` on screen; long notices wrap, so whitespace is ignored on both sides"""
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


def turn_with(marker, since):
    end = time.time() + 15
    while time.time() < end:
        pump(0.1)
        hits = [r for r in requests()[since:] if marker in json.dumps(r.get("messages"))]
        if hits:
            return json.dumps(hits[-1]["messages"])
    return None


def sessions(work):
    return sorted(glob.glob(os.path.join(agent, "sessions", "*" + os.path.basename(work) + "*", "*")))


# folder A: a session of its own
subprocess.run([omc, "--config", NOPRED, "--model", "mock/mock-1", "-p", "say:alpha-session"], env=env, cwd=work_a,
               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
files_a = [p for p in sessions(work_a) if p.endswith(".jsonl")]
if len(files_a) != 1:
    fail("session in A", sessions(work_a))
file_a = files_a[0]

# folder B: pick it, link it, open it here
launch(work_b)
pump(1.5)
submit("/switch-folder")
if not wait_for("Switch Session Folder (all projects)"):
    fail("picker", plain()[-600:])
if not wait_for("say:alpha-session"):
    fail("A's session listed", plain()[-600:])
os.write(fd, b"\r")
if not wait_for("Session linked to this folder"):
    fail("link notice", plain()[-800:])
if not wait_for("This session now works in"):
    fail("folder notice shown", plain()[-800:])
links = [p for p in sessions(work_b) if p.endswith(".link.json")]
if len(links) != 1:
    fail("link file in B", sessions(work_b))
count = len(requests())
submit("say:after-switch")
sent = turn_with("say:after-switch", count)
if not sent or "alpha-session" not in sent or f"This session now works in `{work_b}`" not in sent:
    fail("request after the switch", (sent or "")[:800])
pump(1.0)
stop()
with open(file_a) as f:
    if "after-switch" not in f.read():
        fail("turn written to the original file")

# /resume in B lists it, linked from A; delete removes only the link
launch(work_b)
pump(1.5)
submit("/resume")
if not wait_for("Resume Session (current folder)"):
    fail("resume picker", plain()[-600:])
if not wait_for("linked from"):
    fail("linked row", plain()[-800:])
os.write(fd, b"\x1b[3~")  # delete
if not wait_for("Remove session from this folder?"):
    fail("remove dialog", plain()[-800:])
os.write(fd, b"\r")  # Yes
pump(1.0)
stop()
if any(p.endswith(".link.json") for p in sessions(work_b)):
    fail("link removed", sessions(work_b))
if not os.path.exists(file_a):
    fail("original kept after removing the link")

# back in A: the same session continues, and the model is told it works in A again
count = len(requests())
subprocess.run([omc, "--config", NOPRED, "--model", "mock/mock-1", "-c", "-p", "say:back-in-a"], env=env, cwd=work_a,
               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
sent = turn_with("say:back-in-a", count)
if not sent or "after-switch" not in sent:
    fail("A continues the same session", (sent or "")[:800])
if f"This session now works in `{work_a}`; it last worked in `{work_b}`." not in sent:
    fail("folder notice back in A", sent[-800:])
print("switch folder tui ok")
