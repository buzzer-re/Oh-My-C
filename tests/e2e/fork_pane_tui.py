#!/usr/bin/env python3
"""/fork pane|window|tab (omp CommandController #handleForkTerminalCommand) under a pty, with a fake `tmux` on PATH that
records its argv: inside tmux, `/fork pane` saves the session and runs `tmux split-window … -- env … <omc> … --fork
<session file>`, and this session keeps running; `/fork tab` outside a multiplexer and `/fork bogus` show omp's errors.
usage: fork_pane_tui.py <omc> <scratch dir>
Prints "fork pane ok" or the first failing step."""
import fcntl, glob, os, pty, re, select, shutil, struct, sys, termios, time

omc, scratch = sys.argv[1:3]
omc = os.path.abspath(omc)
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off
ANSI = re.compile(rb"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[@-Z\\-_]")
shutil.rmtree(scratch, ignore_errors=True)
bindir = os.path.join(scratch, "bin")
work = os.path.join(scratch, "work")
sdir = os.path.join(scratch, "sessions")
argvlog = os.path.join(scratch, "tmux.argv")
for d in (bindir, work, sdir):
    os.makedirs(d)
with open(os.path.join(bindir, "tmux"), "w") as f:  # one argv element per line, then the new pane's id
    f.write("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$FAKE_TMUX_LOG\"\npwd > \"$FAKE_TMUX_LOG.cwd\"\necho '%9'\n")
os.chmod(os.path.join(bindir, "tmux"), 0o755)
os.chdir(work)


class Tui:
    def __init__(self, in_tmux, argv=None):
        env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1",
                   FAKE_TMUX_LOG=argvlog, PATH=bindir + ":" + os.environ["PATH"])
        for k in ("TMUX", "TMUX_PANE", "STY", "ZELLIJ", "HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID",
                  "HERDR_WORKSPACE_ID", "HC_TERMINAL_ID", "CMUX_WORKSPACE_ID", "CMUX_SURFACE_ID",
                  "CMUX_REMOTE_TRANSPORT", "WMUX", "WMUX_SURFACE_ID", "ORCA_PANE_KEY", "ORCA_WORKTREE_ID",
                  "XDG_STATE_HOME", "XDG_CACHE_HOME"):
            env.pop(k, None)
        env["XDG_DATA_HOME"] = os.path.join(scratch, "xdg data")
        if in_tmux:
            env.update(TMUX="/tmp/omc-fake-tmux,1,0", TMUX_PANE="%1")
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            if argv:  # the recorded pane command: `env …` resolved through PATH
                os.execvpe(argv[0], argv, env)
            os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--session-dir", sdir, "hello there"],
                      env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 220, 0, 0))  # notices stay on one row
        self.out = bytearray()

    def pump(self, t=0.05):
        end = time.time() + t
        while True:
            r, _, _ = select.select([self.fd], [], [], max(0, end - time.time()))
            if not r:
                return
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return
            if not data:
                return
            self.out.extend(data)

    def text(self, since=0):
        return ANSI.sub(b"", bytes(self.out[since:])).decode("utf-8", "replace")

    def wait(self, needle, timeout=10, since=0):
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.1)
            if needle in self.text(since):
                return True
        return False

    def send(self, s, pause=0.3):
        os.write(self.fd, s.encode())
        self.pump(pause)

    def command(self, line, needle, step):
        mark = len(self.out)
        self.send(line, 0.4)
        self.send("\r", 0.2)
        if not self.wait(needle, 10, mark):
            fail(self, step, self.text(mark)[-800:])

    def close(self):
        os.write(self.fd, b"\x04")
        self.pump(3)
        try:
            os.waitpid(self.pid, 0)
        except ChildProcessError:
            pass


def fail(tui, step, detail=""):
    print(f"fork pane FAIL {step}: {detail!r}")
    try:
        os.kill(tui.pid, 9)
    except OSError:
        pass
    sys.exit(1)


t = Tui(in_tmux=True)
if not t.wait("plain answer", 20):  # the mock's reply to the startup prompt
    fail(t, "startup", t.text()[-500:])
t.pump(1.0)
t.command("/fork bogus", "Usage: /fork [pane|window|tab]", "usage")
t.command("/fork pane", "Opened a fork in tmux (pane); this session continues here.", "launch")
files = glob.glob(os.path.join(sdir, "*.jsonl"))
if len(files) != 1:  # a fork opened elsewhere leaves this session on its file
    fail(t, "session files", files)
try:
    argv = open(argvlog).read().split("\n")[:-1]
    ran_in = open(argvlog + ".cwd").read().strip()
except OSError as e:
    fail(t, "tmux not run", str(e))
agent_dir = os.environ.get("OMC_CODING_AGENT_DIR", "")
head = ["split-window", "-h", "-c", work, "-t", "%1", "-P", "-F", "#{pane_id}", "--", "env", "-u",
        "PI_CODING_AGENT_SESSION_DIR", "-u", "XDG_STATE_HOME", "-u", "XDG_CACHE_HOME"]
if argv[:len(head)] != head or ran_in != work:
    fail(t, "tmux argv head", (argv, ran_in))
rest = argv[len(head):]
if not rest or rest[0] != "OMC_CODING_AGENT_DIR=" + agent_dir or not rest[1].startswith("OMC_CONFIG_DIR=/") or \
        rest[2] != "XDG_DATA_HOME=" + os.path.join(scratch, "xdg data") or not rest[3].startswith("/") or \
        os.path.realpath(rest[3]) != os.path.realpath(omc):
    fail(t, "tmux argv env/exe", rest)
args = rest[4:]
want = ["--session-dir", sdir, "--config", NOPRED, "--model", "mock/mock-1"]
middle = args[len(want):-2]
if args[:len(want)] != want or args[-2:] != ["--fork", os.path.realpath(files[0])] or \
        not (middle == [] or (len(middle) == 2 and middle[0] == "--thinking")):
    fail(t, "child argv", args)
# this session keeps running here
t.command("say:still here", "still here", "session continues")
t.close()

# the pane's command starts omc on a fork of the saved session
os.chdir(ran_in)
c = Tui(in_tmux=False, argv=argv[argv.index("--") + 1:])
if not c.wait("plain answer", 15):  # the forked conversation is on screen
    fail(c, "child startup", c.text()[-500:])
c.pump(1.0)
c.command("say:in the fork", "in the fork", "child prompt")
c.close()
forks = [f for f in glob.glob(os.path.join(sdir, "*.jsonl")) if f != files[0]]
if len(forks) != 1 or "hello there" not in open(forks[0]).read() or "in the fork" not in open(forks[0]).read() or \
        "in the fork" in open(files[0]).read():
    fail(c, "fork session", forks)

t = Tui(in_tmux=False)
if not t.wait("plain answer", 20):
    fail(t, "startup 2", t.text()[-500:])
t.pump(1.0)
t.command("/fork tab", "No terminal multiplexer was detected. Supported window launch providers: Herdr, tmux, Zellij, "
          "CMUX, Orca.", "no multiplexer")
t.close()
shutil.rmtree(scratch, ignore_errors=True)
print("fork pane ok")
