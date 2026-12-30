#!/usr/bin/env python3
"""The @ mention palette, the startup clear and the fullscreen find bar under a pty (tests/e2e/run.sh).
In a git repository with a few files: the first frame erases the display; `@` shows the scope bar; Tab enters Files,
then Models (`@m:`); Backspace leaves the scope; `@sr` lists the src directory and Enter completes it; `#12` offers the
synthetic PR / Issue rows; `@git:` lists the branch. Then a fullscreen session: Alt+/ opens the find bar, a query
counts its match, Esc closes it.
usage: mentions_tui.py <omc> <scratch dir>
Prints "mentions tui ok" or the first failing step."""
import fcntl, os, pty, re, select, signal, struct, subprocess, sys, termios, time

omc, scratch = sys.argv[1:3]
work = os.path.join(scratch, "work")
agent = os.path.join(scratch, "agent")
tmp = os.path.join(scratch, "tmp")
for d in (work, agent, tmp, os.path.join(work, "src")):
    os.makedirs(d, exist_ok=True)
for name, text in (("README.md", "hi\n"), ("src/main.c", "int main(void) { return 0; }\n")):
    with open(os.path.join(work, name), "w") as f:
        f.write(text)
git = ["git", "-c", "user.email=t@t", "-c", "user.name=t"]
subprocess.run(git + ["init", "-q", "-b", "main", "."], cwd=work, check=True)
subprocess.run(git + ["add", "-A"], cwd=work, check=True)
subprocess.run(git + ["commit", "-q", "-m", "first commit"], cwd=work, check=True)
os.chdir(work)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
config = os.path.join(agent, "config.yml")

env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", TMPDIR=tmp,
           OMC_CODING_AGENT_DIR=agent, GIT_CEILING_DIRECTORIES=scratch)
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT", "GH_TOKEN", "GITHUB_TOKEN"):
    env.pop(k, None)
pid = fd = None
out = bytearray()
ANSI = re.compile(rb"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[@-_]")


def stop():
    if pid:
        try:
            os.kill(pid, signal.SIGKILL)
            os.waitpid(pid, 0)
        except OSError:
            pass


def fail(step, detail=b""):
    print(f"mentions tui FAIL {step}: {ANSI.sub(b'', bytes(detail))[-600:]!r}")
    stop()
    sys.exit(1)


def launch(cfg):
    global pid, fd, out
    stop()
    with open(config, "w") as f:
        f.write("modelRoles:\n  default: mock/mock-1\nsetupVersion: 3\n" + cfg)
    out = bytearray()
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(omc, [omc, "--model", "mock/mock-1", "--no-session"], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))


def pump(t):
    end = time.time() + t
    while True:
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


def plain():
    return ANSI.sub(b"", bytes(out)).decode("utf-8", "replace")


def wait_plain(needle, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if needle in plain():
            return True
    return False


def keys(data, settle=0.4):
    global out
    out = bytearray()
    for ch in data:
        os.write(fd, ch.encode() if isinstance(ch, str) else ch)
        pump(0.08)
    pump(settle)


launch("")
if not wait_plain("mock-1", 15):
    fail("start", out)
if b"\x1b[H\x1b[2J\x1b[3J" not in out:
    fail("startup clear", out[:200])
keys("@", 1.0)
if "Files" not in plain() or "Models" not in plain() or "SSH" not in plain():
    fail("scope bar", out)
keys(["\t"])
keys(["\t"])
if "@m:" not in plain() or "mock/mock-1" not in plain():
    fail("models scope", out)
keys(["\x7f"])  # Backspace leaves the scope
keys(["\x7f"])
keys("@sr", 1.0)
if "src/" not in plain():
    fail("src listing", out)
keys(["\r"], 1.0)
if "main.c" not in plain():
    fail("directory reopens", out)
keys(["\x1b"])
keys(["\x15"])  # Ctrl+U: clear the line
keys("#12", 1.0)
if "PR #12" not in plain() or "Issue #12" not in plain():
    fail("github synthetic rows", out)
keys(["\x1b"])
keys(["\x15"])
keys("@git:", 1.5)
if "main" not in plain() or "first commit" not in plain():
    fail("git refs", out)
keys(["\x1b"])
stop()

launch("")
if not wait_plain("mock-1", 15):
    fail("media start", out)
# the media prelude leads the integrations; sending its mention switches it on, or says that no image model can run
keys("@int:medi", 1.0)
if "Media generation" not in plain() or "Generate and edit images" not in plain():
    fail("media prelude", out)
keys(["\r"])
keys("please")
keys(["\r"], 1.0)
if not wait_plain("Media generation is unavailable in this session."):
    fail("media mention", out)
stop()

launch("tui:\n  screen: fullscreen\n")
if not wait_plain("mock-1", 15):
    fail("fullscreen start", out)
keys("hello mentions")
keys(["\r"])
if not wait_plain("plain answer", 15):
    fail("fullscreen answer", out)
keys(["\x1b/"], 0.8)  # Alt+/
if "Find:" not in plain():
    fail("find bar", out)
keys("answer", 0.8)
if "1/1" not in plain():
    fail("find count", out)
keys(["\x1b"], 0.8)
stop()
print("mentions tui ok")
