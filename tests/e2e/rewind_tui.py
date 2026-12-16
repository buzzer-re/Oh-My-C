#!/usr/bin/env python3
"""Esc Esc / /branch rewinds in place (omp cdd6f0de72): two prompts under a pty, /branch, Up and Enter on the last
prompt; the session file stays the only one and keeps both turns, the draft is the picked prompt (no status: omp
fe49390e2d dropped the "Rewound N turns" toast), and Enter sends the draft again as a sibling branch of the old turn. A pick while a turn runs stops it
first. Also: a failed todo call shows omp's "Todo update failed" warning, Esc on a turn not answered yet withdraws it
(its prompt back in the draft), and /resume folds automatic (rewind) forks
into one family row that Alt+E unfolds into its conversation tree and folds back.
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
    if not wait_out("say:SECOND-REPLY", 10, mark):  # the picked prompt is back in the draft
        fail("draft", out[mark:][-600:])
    pump(0.5)
    # the move stays in this session file, which keeps both turns
    after = sessions()
    if list(after) != [src] or prompts(after[src]) != ["say:FIRST-REPLY", "say:SECOND-REPLY"]:
        fail("same session", {f: prompts(e) for f, e in after.items()})
    first_prompt = [e for e in src_entries if e.get("type") == "message" and e["message"].get("role") == "user"]
    second_parent = first_prompt[1]["parentId"]
    # the draft holds the picked prompt: Enter sends it again as a sibling branch of the old turn
    mark = len(out)
    os.write(fd, b"\r")
    want = ["say:FIRST-REPLY", "say:SECOND-REPLY", "say:SECOND-REPLY"]
    end = time.time() + 15
    while time.time() < end and prompts(sessions().get(src, [])) != want:
        pump(0.2)
    users = [e for e in sessions().get(src, []) if e.get("type") == "message" and e["message"].get("role") == "user"]
    if [prompts([e])[0] for e in users] != want or users[2]["parentId"] != second_parent:
        fail("draft resent", prompts(sessions().get(src, [])))
    pump(1.0)
    # a pick while a turn runs stops it first, then rewinds
    mark = len(out)
    send("slow:4:LATE-REPLY")
    pump(1.2)
    send("/branch")
    pump(1.5)
    os.write(fd, b"\x1b[A")
    pump(0.5)
    picked = len(out)
    os.write(fd, b"\r")
    if not wait_out("say:FIRST-REPLY", 15, picked):  # the rewind repaints the transcript up to the picked reply
        fail("busy rewind", out[mark:][-600:])
    if len(sessions()) != 1:
        fail("busy rewind in place", list(sessions()))

    def late_turn():
        cur = sessions()[src]
        late = next((e for e in cur if prompts([e]) == ["slow:4:LATE-REPLY"]), None)
        ans = next((e for e in cur if late and e.get("parentId") == late["id"]), None)
        return late, ans

    end = time.time() + 10
    while time.time() < end and not late_turn()[1]:
        pump(0.2)
    late, late_ans = late_turn()
    # the running turn was stopped before it answered: its reply is an aborted, empty one
    if not late_ans or late_ans["message"].get("stopReason") != "aborted" or "LATE-REPLY" in json.dumps(
            late_ans["message"].get("content")):
        fail("busy rewind stopped the turn", late_ans)
    if "slow:4:LATE-REPLY" in ANSI.sub(b"", bytes(out[picked:])).decode("utf-8", "replace"):
        fail("busy rewind dropped the stopped turn", out[picked:][-600:])
    # a failed todo call warns under the card (event-controller "Todo update failed")
    pump(1.0)
    os.write(fd, b"\x03")  # clear the editor
    pump(0.5)
    mark = len(out)
    send('call:todo:{"ops":[{"list":[]}]}')
    if not wait_out("Warning: Todo update failed: ", 15, mark):
        fail("todo warning", out[mark:][-600:])
    # the next prompt continues from the picked reply, not from the stopped turn
    todo = next((e for e in sessions()[src] if prompts([e]) == ['call:todo:{"ops":[{"list":[]}]}']), None)
    if not todo or todo["parentId"] != late["parentId"]:
        fail("busy rewind moved the leaf", (todo, late["parentId"]))
    # Esc on a turn the model has not answered yet withdraws it: the prompt comes back to the editor (omp e8186378a5)
    pump(1.0)
    send("slow:6:NEVER-ANSWERED")
    pump(1.5)
    mark = len(out)
    os.write(fd, b"\x1b")
    if not wait_out("slow:6:NEVER-ANSWERED", 10, mark):
        fail("withdrawn prompt back in the draft", out[mark:][-600:])
    pump(1.0)
    if "NEVER-ANSWERED" in ANSI.sub(b"", bytes(out[mark:])).decode("utf-8", "replace").replace("slow:6:NEVER-ANSWERED", ""):
        fail("withdrawn turn answered", out[mark:][-600:])
    # /resume folds forked sessions into one family; Alt+E unfolds it under its heading and folds it back
    os.write(fd, b"\x03")
    pump(0.5)
    # rewinds no longer make forks: two automatic (rewind) forks off the first reply, as an older omc or RPC `branch`
    # left them, make the family
    cur = sessions()[src]
    head = next(e for e in cur if e.get("type") == "session")
    reply = next(e for e in cur if e.get("type") == "message" and e["message"].get("role") == "assistant")
    for n, prompt in enumerate(("say:BRANCH-A", "say:BRANCH-B")):
        fid = "0193e4f0-0000-7000-8000-00000000000%d" % n
        byid = {e.get("id"): e for e in cur}
        path, at = [], reply["id"]
        while at:
            path.append(byid[at])
            at = byid[at].get("parentId")
        h = dict(head, id=fid, parentSession=head["id"], forkTrigger="rewind", branchOf=head["id"], forkedAt=reply["id"])
        ts = reply.get("timestamp")
        u = {"type": "message", "id": "b%07d" % n, "parentId": reply["id"], "timestamp": ts,
             "message": {"role": "user", "content": [{"type": "text", "text": prompt}], "timestamp": 0}}
        with open(os.path.join(os.path.dirname(src), "2026-01-01T00-00-0%dZ_%s.jsonl" % (n, fid)), "w") as f:
            for e in [h] + path[::-1] + [u]:
                f.write(json.dumps(e) + "\n")
    mark = len(out)
    send("/resume")
    if not wait_out("3 branches \u00b7 latest just now", 10, mark) or not wait_out("show forks", 5, mark):
        fail("folded family", out[mark:])
    mark = len(out)
    os.write(fd, b"\x1be")
    if not wait_out("fold forks", 10, mark):
        fail("unfold", out[mark:])
    pump(0.5)
    # the tree under the heading (kept from the folded row's place): the split after the first reply, the branches by
    # their prompts
    screen = ANSI.sub(b"", bytes(out[mark:])).decode("utf-8", "replace")
    if "after \u201csay:FIRST-REPLY\u201d" not in screen or "say:BRANCH-B \u2442 rewind" not in screen:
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
