#!/usr/bin/env python3
"""/modelpreset without arguments opens on the preset in use and filters as you type (omp 0c0f19b591): three presets,
the active one (`beta`, matching modelRoles) highlighted at open, `gam` narrowing the list under its search line, and
Enter switching to the match.

usage: modelpreset_tui.py <omc> <scratch dir>
Prints one "<step> ok" line per step, or "<step> FAIL: ..." and exits 1."""
import fcntl, os, pty, re, select, signal, struct, sys, termios, time

omc, scratch = sys.argv[1], sys.argv[2]
ANSI = re.compile(r"\x1b\[[0-9;?<>=:]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[PX^_][\s\S]*?\x1b\\|\x1b.")
agent, work = os.path.join(scratch, "agent"), os.path.join(scratch, "work")
os.makedirs(agent, exist_ok=True)
os.makedirs(work, exist_ok=True)
open(os.path.join(agent, "models.yml"), "w").write("""providers:
  mock:
    baseUrl: http://127.0.0.1:9/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - id: mock-1
      - id: mock-2
""")
open(os.path.join(agent, "config.yml"), "w").write("""setupVersion: 3
startup:
  checkUpdate: false
modelRoles:
  default: mock/mock-1
modelPresets:
  alpha:
    modelRoles:
      default: mock/mock-2
  beta:
    modelRoles:
      default: mock/mock-1
  gamma:
    modelRoles:
      default: mock/mock-2
""")

pid, fd = pty.fork()
if pid == 0:
    env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", COLUMNS="120",
               LINES="40", OMC_CODING_AGENT_DIR=agent, HOME=scratch)
    for k in ("TMUX", "STY", "ZELLIJ", "TERM_PROGRAM", "KITTY_WINDOW_ID"):
        env.pop(k, None)
    os.chdir(work)
    os.execvpe(omc, [omc], env)
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
raw = b""


def finish(code):
    try:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    except OSError:
        pass
    sys.exit(code)


def check(name, ok, detail=""):
    if not ok:
        print(name, "FAIL:", detail[-1500:], flush=True)
        finish(1)
    print(name, "ok", flush=True)


def pump(secs):
    global raw
    end = time.time() + secs
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 1 << 20)
            except OSError:
                return
            if not chunk:
                return
            raw += chunk


def press(keys, secs=0.6):
    start = len(raw)
    os.write(fd, keys.encode())
    pump(secs)
    return ANSI.sub("", raw[start:].decode("utf-8", "replace"))


pump(4)
press("/modelpreset", 0.4)
out = press("\r", 1.5)
check("opens on active", "Switch to model preset" in out and "❯ beta" in out, out)
out = press("gam", 1.0)
check("filters", "(1/1 of 3)  Search: gam" in out and "❯ gamma" in out, out)
out = press("\r", 1.5)
check("switches", 'Switched to preset "gamma"' in out, out)
finish(0)
