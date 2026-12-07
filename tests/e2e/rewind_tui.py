#!/usr/bin/env python3
"""Esc Esc / /branch rewinds by branching into a new session file (omp c1ae78e924): two prompts under a pty, /branch,
Up and Enter on the last prompt; the old session file stays unchanged, a new one holds only the first turn, the draft is the
picked prompt and the notice says "Rewound 1 turn in a new session". A pick while a turn runs stops it first. Also: a failed todo call shows omp's "Todo update failed" warning.
The rewound session's header records the rewind (forkTrigger, forkedAt, branchOf; omp dbafb047bc) and /resume folds the
three sessions into one family row that Alt+E unfolds into its conversation tree and folds back.
usage: rewind_tui.py <omc> <scratch dir>   prints "rewind tui ok" or the first failing step"""
import glob, json, os, re, pty, select, signal, struct, fcntl, sys, termios, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, scratch = sys.argv[1:3]
agent = os.path.join(scratch, "agent")
work = os.path.join(scratch, "work")
for d in (agent, work):
    os.makedirs(d, exist_ok=True)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
os.chdir(work)
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", OMC_CODING_AGENT_DIR=agent)
for k in ("TMUX", "TERM_PROGRAM"):
    env.pop(k, None)
pid, fd = pty.fork()
if pid == 0:
    os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1"], env)
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 140, 0, 0))
out = bytearray()


def pump(t):
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], max(0, end - time.time()))
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                return
            if not data:
                return
            out.extend(data)


ANSI = re.compile(rb"\x1b(\[[0-9;?<>=]*[ -/]*[@-~]|\][^\x07\x1b]*(\x07|\x1b\\)|[@-_])")


def wait_out(needle, timeout=15, mark=0):
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if needle.encode() in ANSI.sub(b"", bytes(out[mark:])):
            return True
    return False


def fail(step, detail=""):
    if isinstance(detail, (bytes, bytearray)):
        detail = ANSI.sub(b"", bytes(detail))[-400:]
    print(f"rewind tui FAIL {step}: {detail!r}")
    if os.environ.get("REWIND_DUMP"):
        open(os.environ["REWIND_DUMP"], "wb").write(bytes(out))
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    sys.exit(1)


def sessions():
    res = {}
    for f in glob.glob(os.path.join(agent, "sessions", "*", "*.jsonl")):
        with open(f) as h:
            res[f] = [json.loads(l) for l in h if l.strip()]
    return res


def prompts(entries):
    t = []
    for e in entries:
        m = e.get("message") or {}
        if e.get("type") == "message" and m.get("role") == "user":
            c = m.get("content")
            t.append(c if isinstance(c, str) else "".join(b.get("text", "") for b in c if b.get("type") == "text"))
    return t


def send(text):
    os.write(fd, text.encode())
    pump(0.3)
    os.write(fd, b"\r")


try:
    if not wait_out("╰"):
        fail("start", out[-400:])
    pump(0.5)
    send("say:FIRST-REPLY")
    if not wait_out("FIRST-REPLY"):
        fail("first reply", out[-400:])
    pump(0.5)
    mark = len(out)
    send("say:SECOND-REPLY")
    if not wait_out("SECOND-REPLY", 15, mark):
        fail("second reply", out[mark:][-400:])
    pump(1.0)
    before = sessions()
    if len(before) != 1:
        fail("one session file", list(before))
    src, src_entries = next(iter(before.items()))
    mark = len(out)
    send("/branch")
    pump(1.5)
    os.write(fd, b"\x1b[A")  # from the preselected last reply up to its prompt
    pump(0.5)
    os.write(fd, b"\r")
    if not wait_out("Rewound 1 turn in a new session", 10, mark):
        fail("notice", out[mark:][-600:])
    pump(0.5)
    after = sessions()
    if after.get(src) != src_entries:
        fail("source unchanged", prompts(after.get(src, [])))
    new = [f for f in after if f != src]
    if len(new) != 1 or prompts(after[new[0]]) != ["say:FIRST-REPLY"]:
        fail("new session", {f: prompts(e) for f, e in after.items()})
    src_id = next(e for e in src_entries if e.get("type") == "session")["id"]
    head = next(e for e in after[new[0]] if e.get("type") == "session")
    kept = [e["id"] for e in after[new[0]] if e.get("type") != "session" and e.get("id")]
    if (head.get("parentSession"), head.get("forkTrigger"), head.get("branchOf"), head.get("forkedAt")) != (
            src_id, "rewind", src_id, kept[-1] if kept else None):
        fail("rewind header", head)
    # the draft holds the picked prompt: Enter sends it again in the new session
    mark = len(out)
    os.write(fd, b"\r")
    end = time.time() + 15
    while time.time() < end and prompts(sessions().get(new[0], [])) != ["say:FIRST-REPLY", "say:SECOND-REPLY"]:
        pump(0.2)
    if prompts(sessions().get(new[0], [])) != ["say:FIRST-REPLY", "say:SECOND-REPLY"]:
        fail("draft resent", prompts(sessions().get(new[0], [])))
    pump(1.0)
    # a pick while a turn runs stops it first, then branches
    mark = len(out)
    send("slow:4:LATE-REPLY")
    pump(1.2)
    send("/branch")
    pump(1.5)
    os.write(fd, b"\x1b[A")
    pump(0.5)
    os.write(fd, b"\r")
    if not wait_out("in a new session", 15, mark):
        fail("busy rewind", out[mark:][-600:])
    # a failed todo call warns under the card (event-controller "Todo update failed")
    pump(1.0)
    os.write(fd, b"\x03")  # the rewind left the picked prompt in the draft: clear it
    pump(0.5)
    mark = len(out)
    send('call:todo:{"ops":[{"list":[]}]}')
    if not wait_out("Warning: Todo update failed: ", 15, mark):
        fail("todo warning", out[mark:][-600:])
    # /resume folds the rewound sessions into one family; Alt+E unfolds it under its heading and folds it back
    os.write(fd, b"\x03")
    pump(0.5)
    mark = len(out)
    send("/resume")
    if not wait_out("3 branches \u00b7 latest just now", 10, mark) or not wait_out("show forks", 5, mark):
        fail("folded family", out[mark:])
    mark = len(out)
    os.write(fd, b"\x1be")
    if not wait_out("fold forks", 10, mark):
        fail("unfold", out[mark:])
    pump(0.5)
    # the tree under the heading (kept from the folded row's place): its splits hollow, the branches by their prompts
    screen = ANSI.sub(b"", bytes(out[mark:])).decode("utf-8", "replace")
    if "\u25cb\u2500\u256e after \u201csay:FIRST-REPLY\u201d" not in screen or "slow:4:LATE-REPLY \u2442 rewind" not in screen:
        fail("family tree", out[mark:])
    mark = len(out)
    os.write(fd, b"\x1be")
    if not wait_out("show forks", 10, mark):
        fail("fold", out[mark:])
    os.write(fd, b"\x1b")
    pump(0.5)
    print("rewind tui ok")
finally:
    try:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    except OSError:
        pass
