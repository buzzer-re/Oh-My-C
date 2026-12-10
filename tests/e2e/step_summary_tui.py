#!/usr/bin/env python3
"""e2e: step captions (display.stepSummaries, omp step-summary/step-summarizer.ts). A step that called tools gets one
plain-English caption (`› …`) above its usage row from one `tiny`-role request carrying the step's digest (its text,
each call with its intent and result, never the user's request); the reply is saved as a `step-summary` model_usage
entry on the step, and a resumed transcript draws the caption again from it. The answer step and a step of reads
(folded into its read group in omp) get none; with the setting off a rebuild draws none.
Usage: step_summary_tui.py <omc> <mock request log> <models.yml> <dir>
Prints "step summary ok" or the failing steps."""
import fcntl, glob, json, os, pty, select, shutil, signal, struct, sys, termios, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, reqlog, models, root = sys.argv[1:5]
work = os.path.join(root, "work")
agent = os.path.join(root, "agent")
os.makedirs(work, exist_ok=True)
os.makedirs(agent, exist_ok=True)
shutil.copy(models, os.path.join(agent, "models.yml"))
with open(os.path.join(work, "notes.txt"), "w") as f:
    f.write("alpha\nbeta\n")
fails = []
CAPTION = "Listed the files in src/"


def check(name, cond, detail=""):
    if not cond:
        fails.append(name)
        print("FAIL", name, str(detail)[-800:])


def config(on):
    with open(os.path.join(agent, "config.yml"), "w") as f:
        f.write("display:\n  showTokenUsage: true\n  stepSummaries: %s\nmodelRoles:\n  tiny: mock/mock-1\n" % ("true" if on else "false"))


env = dict(os.environ, HOME=root, OMC_CODING_AGENT_DIR=agent, MOCK_KEY="x", OMC_NO_TITLE="1", OMC_NO_LOCAL_DISCOVERY="1",
           TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1")
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT"):
    env.pop(k, None)


class Tui:
    def __init__(self, args):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(work)
            os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1"] + args, env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 160, 0, 0))
        self.buf = bytearray()

    def pump(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try:
                    self.buf.extend(os.read(self.fd, 65536))
                except OSError:
                    return

    def wait_for(self, text, seconds=20):
        end = time.time() + seconds
        while time.time() < end:
            if text.encode() in self.buf:
                return True
            self.pump(0.2)
        return False

    def send(self, line):
        os.write(self.fd, line.encode())
        self.pump(0.3)
        os.write(self.fd, b"\r")

    def close(self):
        try:
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
        except OSError:
            pass


def caption_requests():
    out = []
    for line in open(reqlog) if os.path.exists(reqlog) else []:
        r = json.loads(line)
        msgs = r.get("messages", [])
        if msgs and msgs[0].get("role") in ("system", "developer") and "You caption one step of a coding agent's work" in json.dumps(msgs[0].get("content")):
            out.append(r)
    return out


def text(m):
    c = m.get("content")
    return c if isinstance(c, str) else "".join(p.get("text", "") for p in c or [] if isinstance(p, dict))


prompt = "calls:" + json.dumps([["bash", {"command": "cat notes.txt", "i": "Show the notes"}, "Checking the notes"],
                                 ["read", {"path": "notes.txt"}]])
config(True)
before = len(caption_requests())
t = Tui([])
try:
    t.pump(1.5)
    t.send(prompt)
    check("answer", t.wait_for("script done"), bytes(t.buf)[-600:])
    check("live caption", t.wait_for(CAPTION), bytes(t.buf)[-1200:])
    check("caption marker", "\u203a ".encode() in t.buf)
    t.pump(1)
finally:
    t.close()

reqs = caption_requests()[before:]
check("one caption request (the read step and the answer step get none)", len(reqs) == 1, len(reqs))
if reqs:
    r = reqs[0]
    user = text(r["messages"][-1])
    check("digest", "## assistant\n\nChecking the notes\n// Show the notes\n\u2192 bash(cat notes.txt) \u21d2 ok" in user and "Tool result:\n```text\n" in user and "beta" in user, user)
    check("digest leaves out the request", "calls:" not in user, user)
    check("caption max tokens", r.get("max_tokens") == 512 or r.get("max_completion_tokens") == 512, {k: v for k, v in r.items() if "max" in k})
    check("caption temperature", r.get("temperature") == 0, r.get("temperature"))
    check("no tools", not r.get("tools"))

files = sorted(glob.glob(os.path.join(agent, "**", "*.jsonl"), recursive=True), key=os.path.getmtime)
entries = [json.loads(l) for l in open(files[-1])] if files else []
usage = [e for e in entries if e.get("type") == "model_usage" and e.get("purpose") == "step-summary"]
check("caption journaled", len(usage) == 1, usage)
if usage:
    u = usage[0]
    by_id = {e.get("id"): e for e in entries}
    parent = by_id.get(u.get("parentId"), {})
    check("journal role", u.get("role") == "tiny", u)
    check("journal keeps the reply, never the digest", u.get("completion") == {"reply": "- **Listed** the files in `src/`.\nExtra"}, u.get("completion"))
    check("attached to the step", parent.get("type") == "message" and parent["message"].get("role") == "toolResult", parent)

# a resumed transcript draws the caption from the journal
t = Tui(["--continue"])
try:
    check("caption on resume", t.wait_for(CAPTION), bytes(t.buf)[-1200:])
finally:
    t.close()
config(False)
t = Tui(["--continue"])
try:
    check("resume drew the transcript", t.wait_for("script done"), bytes(t.buf)[-600:])
    t.pump(1)
    check("no caption with the setting off", CAPTION.encode() not in t.buf)
finally:
    t.close()
check("no request on resume", len(caption_requests()) == before + 1)

print("step summary ok" if not fails else "step summary FAILED: " + ", ".join(fails))
sys.exit(1 if fails else 0)
