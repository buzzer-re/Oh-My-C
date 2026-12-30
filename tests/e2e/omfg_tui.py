#!/usr/bin/env python3
"""/omfg under a pty (tests/e2e/run.sh): a complaint whose first answer is no rule and whose second one is; the panel over the dialogs,
the rule saved into the project, firing in the same session and after a restart; Escape cancels a running request; an amendment, the
global rules, the overwrite question, a rule that matches nothing, a model that writes none.
usage: omfg_tui.py <omc> <req.jsonl> <scratch dir>
Prints "omfg tui ok" or the first failing step."""
import fcntl, glob, json, os, pty, re, select, signal, struct, sys, termios, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, reqlog, scratch = sys.argv[1:4]
home, work, agent, tmp = (os.path.join(scratch, d) for d in ("home", "work", "agent", "tmp"))
for d in (home, work, agent, tmp, os.path.join(work, ".git")):
    os.makedirs(d, exist_ok=True)
os.chdir(work)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write('ttsr:\n  judge: "on"\n')
env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", TMPDIR=tmp, HOME=home,
           OMC_CODING_AGENT_DIR=agent)
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT", "TERM_PROGRAM"):
    env.pop(k, None)
pid = fd = None
out = bytearray()
ESC = re.compile(rb"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b[()][0-9A-B]|\x1b[=>78]")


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
    tail = ESC.sub(b"", bytes(out))[-3000:].decode("utf-8", "replace")
    print(f"omfg tui FAIL {step}: {detail!r}\n{tail}")
    stop()
    sys.exit(1)


def launch(*args):
    global pid, fd
    stop()
    out.clear()
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", *args], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 140, 0, 0))
    pump(1.0)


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


def shown():
    return ESC.sub(b"", bytes(out)).decode("utf-8", "replace")


def expect(step, needle, timeout=20):
    """waits for `needle` in what was drawn since the last keys()"""
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if needle in shown():
            pump(0.3)
            return
    fail(step, needle)


def keys(text, settle=0.3):
    pump(settle)
    out.clear()
    os.write(fd, text.encode())


def command(text):
    os.write(fd, b"\x1b[200~" + text.encode() + b"\x1b[201~")
    keys("\r", 0.4)


def requests():
    with open(reqlog) as f:
        return [json.loads(line) for line in f]


def omfg_prompts():
    res = []
    for r in requests():
        c = r["messages"][-1].get("content")
        t = c if isinstance(c, str) else "".join(p.get("text", "") for p in c or [] if isinstance(p, dict))
        if t.startswith("<omfg>"):
            res.append(t.split("Complaint:\n", 1)[1])
    return res


def rule(name, condition, body="Do all of it."):
    return {"name": name, "description": "Do it all", "condition": condition, "scope": "text", "body": body}


def omfg(complaint, *replies):
    command(f"/omfg {complaint} replies:{json.dumps(list(replies))}")


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


project = os.path.join(work, ".omc", "rules", "no-corners.md")
FILE = '---\nname: no-corners\ndescription: "Do it all"\ncondition: "%s"\nscope: "text"\n---\n\nDo all of it.'

launch()
command("say:We cut corners here.")
expect("answer", "We cut corners here.")
command("/omfg")
expect("usage", "Usage: /omfg <complaint>")

# an answer that is no rule, then one: the file, and the rule in this session
omfg("sloppy work", "I would rather not", 1, rule("No Corners", "cut corners"))
expect("panel title", "/omfg sloppy work")
expect("second attempt", "Attempt 2/3 · generating…")
expect("where", "Save TTSR rule where?")
for text in ("Choose where to save or amend the TTSR rule…", "⎋ cancel /omfg", "This project (.omc/rules)",
             "Global — all projects (~/.omc/agent/rules)", "Amend with feedback…", "Do all of it."):
    if text not in shown():
        fail("where shows", text)
if os.path.exists(project):
    fail("written before the answer")
prompt = omfg_prompts()[-1]
if "Attempt 1 failed: invalid rule (Missing generated rule JSON object).\nFailed candidate:\nI would rather not\n" not in prompt:
    fail("feedback", prompt)
if "Latest candidate JSON:\nI would rather not\n" not in prompt:
    fail("previous rule", prompt)
keys("\r")
expect("saved", "Saved TTSR rule to ")
if read(project) != FILE % "cut corners":
    fail("file", read(project))
command("say:Again we cut corners now")
expect("fires", "complied with rule")
omfg("one that is dropped", 30, rule("dropped", "cut corners"))
expect("running", "Attempt 1/3 · generating…")
keys("\x1b")
pump(1.0)
command("say:Still here")
expect("cancelled", "Still here")
if "/omfg one that" in shown():
    fail("the panel stays after Escape")
usage = [json.loads(line) for f in glob.glob(os.path.join(agent, "sessions", "**", "*.jsonl"), recursive=True) for line in open(f)]
if [e["purpose"] for e in usage if e.get("type") == "model_usage"].count("omfg") < 2:
    fail("usage", [e for e in usage if e.get("type") == "model_usage"])

# after a restart the file is a rule like any other
launch()
command("say:Once more we cut corners now")
expect("fires after a restart", "complied with rule")

# a rule file added by hand works after /reload, and the saved one is still there
with open(os.path.join(work, ".omc", "rules", "by-hand.md"), "w") as f:
    f.write(FILE.replace("no-corners", "by-hand") % "lazy words")
command("say:Some lazy words first")
expect("not yet a rule", "Some lazy words first")
command("/reload")
pump(1.5)
command("say:Some lazy words again")
expect("fires after /reload", "by-hand")

# amended, then kept for every project. The rule fires once: what it interrupted is gone, this stays.
command("say:Twice we cut corners here.")
expect("not again", "Twice we cut corners here.")
omfg("sloppy work", rule("no-corners", "cut corners"), rule("no-corners", "(?i)cut corners"))
expect("where again", "Save TTSR rule where?")
keys("\x1b[B")
keys("\x1b[B")
keys("\r")
expect("amend", "Amend TTSR rule")
keys("\x1b")
expect("back to the choice", "Save TTSR rule where?")
keys("\x1b[B")
keys("\x1b[B")
keys("\r")
expect("amend again", "Amend TTSR rule")
keys("in any case")
expect("typed", "in any case")
keys("\r")
expect("amended", "Save TTSR rule where?")
prompt = omfg_prompts()[-1]
if "User requested this amendment before saving:\nin any case\n" not in prompt or (FILE % "cut corners") not in prompt:
    fail("amendment", prompt)
keys("\x1b[B")
keys("\r")
expect("saved globally", "Saved TTSR rule to ")
if read(os.path.join(agent, "rules", "no-corners.md")) != FILE % "(?i)cut corners":
    fail("global file")

# the project's file is there already
omfg("sloppy work again", rule("no-corners", "corners"))
expect("where, third time", "Save TTSR rule where?")
keys("\r")
expect("overwrite", "no-corners.md already exists. Overwrite it?")
keys("\x1b")
expect("not saved", "Rule was not saved.")
if "Not saved · ⎋ dismiss" not in shown() or read(project) != FILE % "cut corners":
    fail("overwritten", shown())
keys("\x1b")

# nothing the assistant said matches
omfg("tea", rule("no-tea", "teapot"))
expect("no match", "Couldn't confirm this rule matches the conversation. Save anyway?")
prompt = omfg_prompts()[-1]
if prompt.count("failed validation:\nNo assistant output matched condition \"teapot\" within scope \"text\".\nChecked outputs:\n- ") != 2:
    fail("no match feedback", prompt)
keys("\r")
expect("saved anyway", "Save TTSR rule where?")
keys("\x1b")
pump(0.5)

# a question the judge says yes to (the mock does where the output has a yes in it)
command("say:Oh yes, all of it is done")
expect("claim", "Oh yes, all of it is done")
omfg("claims", {"name": "claims", "description": "D", "question": "Is it unproven?", "scope": "text", "body": "Prove it."})
expect("judged", "Save TTSR rule where?")
if len(omfg_prompts()) != len([p for p in omfg_prompts() if not p.startswith("claims")]) + 1:
    fail("judged at the first attempt")
keys("\x1b")
pump(0.5)

# the last one replaces the one before; no rule in three attempts
omfg("first", 30, "nothing")
expect("first", "/omfg first")
command("/omfg second")
expect("no rule", "The model did not return a valid TTSR rule.")
if "/omfg second" not in shown() or "Error · ⎋ dismiss" not in shown():
    fail("error panel")
stop()
print("omfg tui ok")
