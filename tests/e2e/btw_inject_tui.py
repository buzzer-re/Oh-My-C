#!/usr/bin/env python3
"""/btw steering inject and Ctrl+R over an ask prompt under a pty (tests/e2e/run.sh): with btw.inject on, the side
question carries the instruction, the answer shows its block, Alt+I sends it once, verbatim and unexpanded; with it off
there is no instruction, block or send. Ctrl+R over the ask form opens History and picks into the composer. A pasted
picture goes with a /btw question: the title shows its chip label and the picture draws under the panel.
usage: btw_inject_tui.py <omc> <req.jsonl> <scratch dir>
Prints "btw inject tui ok" or the first failing step."""
import fcntl, json, os, pty, select, signal, struct, sys, termios, time, zlib
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, reqlog, scratch = sys.argv[1:4]
work = os.path.join(scratch, "work")
agent = os.path.join(scratch, "agent")
tmp = os.path.join(scratch, "tmp")
for d in (work, agent, tmp):
    os.makedirs(d, exist_ok=True)
os.chdir(work)
with open(os.path.join(os.environ["OMC_CODING_AGENT_DIR"], "models.yml")) as a, open(os.path.join(agent, "models.yml"), "w") as b:
    b.write(a.read())
config = os.path.join(agent, "config.yml")

env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1", TMPDIR=tmp,
           OMC_CODING_AGENT_DIR=agent)
for k in ("TMUX", "SSH_CONNECTION", "SSH_TTY", "SSH_CLIENT", "TERM_PROGRAM"):
    env.pop(k, None)
pid = fd = None
out = bytearray()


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
    print(f"btw inject tui FAIL {step}: {detail!r}")
    stop()
    sys.exit(1)


def launch(inject):
    global pid, fd, out
    stop()
    with open(config, "w") as f:
        f.write("btw:\n  inject: %s\n" % ("true" if inject else "false"))
    out = bytearray()
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--no-session"], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 160, 0, 0))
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


def wait_out(needle, timeout=15, mark=0):
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if needle.encode() in out[mark:]:
            return True
    return False


def command(text):
    os.write(fd, text.encode())
    pump(0.3)
    os.write(fd, b"\r")


def requests():
    res = []
    try:
        with open(reqlog) as f:
            for line in f:
                res.append(json.loads(line))
    except OSError:
        pass
    return res


def user_texts(req):
    texts = []
    for m in req.get("messages", []):
        if m.get("role") != "user":
            continue
        c = m.get("content")
        texts.append(c if isinstance(c, str) else "".join(p.get("text", "") for p in c if isinstance(p, dict)))
    return texts


def sent_count(text):
    """requests whose last user message ends in `text` (the first turn carries a system-reminder prefix)"""
    return sum(1 for r in requests() if user_texts(r) and user_texts(r)[-1].endswith(text))


def wait_sent(text, n=1, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        pump(0.1)
        if sent_count(text) >= n:
            return True
    return False


# ---- on: instruction, block, one verbatim send
launch(True)
start = len(requests())
command("/btw slow:0:Try this <inject>say:INJ-OK</inject>")
if not wait_out("Send as steer"):
    fail("block label", out[-800:])
if not wait_out("to steer"):
    fail("footer hint", out[-800:])
side = [r for r in requests()[start:] if any("<btw>" in t for t in user_texts(r))]
if not side or "Steer decision:" not in user_texts(side[-1])[-1] or "after a brief answer" not in user_texts(side[-1])[-1]:
    fail("instruction", side[-1:] or "no side request")
mark = len(out)
os.write(fd, b"\x1bi")
if not wait_sent("say:INJ-OK"):
    fail("send", out[-800:])
if not wait_out("Sent to main", 10, mark):
    fail("sent label", out[mark:][-800:])
if not wait_out("INJ-OK", 10, mark):
    fail("reply", out[mark:][-800:])
os.write(fd, b"\x1bi")  # once per answer
pump(1.5)
if sent_count("say:INJ-OK") != 1:
    fail("sent twice", sent_count("say:INJ-OK"))

# model-written text never runs as a command
mark = len(out)
command("/btw slow:0:<inject>/session</inject>")
if not wait_out("to steer", 15, mark):
    fail("second block", out[mark:][-800:])
os.write(fd, b"\x1bi")
if not wait_sent("/session"):
    fail("slash text stays literal", out[mark:][-800:])

# an unclosed block in a finished answer stays plain text and cannot be sent
mark = len(out)
command("/btw slow:0:Note <inject>never closed")
if not wait_out("to close", 15, mark):
    fail("unclosed", out[mark:][-800:])
pump(0.5)
if b"to steer" in out[mark:]:
    fail("unclosed block key", out[mark:][-800:])
os.write(fd, b"\x1bi")
pump(1.0)
if any(user_texts(r) and user_texts(r)[-1].endswith("never closed") for r in requests()):
    fail("unclosed send")

# ---- off: no instruction, no block, no send
launch(False)
start = len(requests())
mark = len(out)
command("/btw slow:0:Off <inject>say:OFF-SENT</inject>")
if not wait_out("to close", 15, mark):
    fail("off answer", out[mark:][-800:])
pump(0.5)
side = [r for r in requests()[start:] if any("<btw>" in t for t in user_texts(r))]
if not side or "Steer decision:" in user_texts(side[-1])[-1]:
    fail("off instruction", side[-1:] or "no side request")
if b"Send as steer" in out[mark:] or b"to steer" in out[mark:]:
    fail("off block", out[mark:][-800:])
os.write(fd, b"\x1bi")
pump(1.0)
if sent_count("say:OFF-SENT"):
    fail("off send")
os.write(fd, b"\x1b")  # close the panel
pump(0.3)

# ---- `? question`: the /btw shortcut runs as /btw (omp c910e91258)
start = len(requests())
mark = len(out)
command("? slow:0:Shortcut answer")
if not wait_out("to close", 15, mark):
    fail("shortcut answer", out[mark:][-800:])
side = [r for r in requests()[start:] if any("<btw>" in t for t in user_texts(r))]
if not side or "Shortcut answer" not in user_texts(side[-1])[-1]:
    fail("shortcut side request", side[-1:] or "no side request")
os.write(fd, b"\x1b")
pump(0.3)
# a draft starting with `??` is an ordinary prompt, not the shortcut (omp 732c594b57)
start = len(requests())
command("?? double question")
if not wait_sent("?? double question"):
    fail("double question prompt", out[-800:])
if any("<btw>" in t for r in requests()[start:] for t in user_texts(r)):
    fail("double question opened /btw")
pump(1.0)
# the queue shorthand: a bare `=>` opens the body on the next line under a dim `Queueing ➤` header (omp ac9a5c08b7)
mark = len(out)
os.write(fd, b"=>")
if not wait_out("Queueing", 5, mark):
    fail("queue header", out[mark:][-800:])
os.write(fd, b"\x03")  # clear the draft
pump(0.5)

# ---- Ctrl+R over the ask form: History opens over it and the pick lands in the composer (the form has no prompt
# editor of its own); closing History brings the form back
mark = len(out)
command("say:HISTORY-ENTRY")
if not wait_out("HISTORY-ENTRY", 15, mark):
    fail("history entry", out[mark:][-800:])
pump(0.5)
mark = len(out)
command("call:ask:" + json.dumps({"html": '<form><p>Pick one</p><label><input type="radio" name="q1" value="a"> Aa</label>'
                                           '<label><input type="radio" name="q1" value="b"> Bb</label></form>'}))
if not wait_out("Pick one", 15, mark):
    fail("ask", out[mark:][-800:])
pump(0.8)
mark = len(out)
os.write(fd, b"\x12")
if not wait_out("History", 5, mark):
    fail("history over the form", out[mark:][-800:])
pump(0.3)
os.write(fd, b"HISTORY")
pump(0.8)
mark = len(out)
os.write(fd, b"\r")
if not wait_out("Pick one", 5, mark):
    fail("form back after history", out[mark:][-800:])
pump(0.5)
os.write(fd, b"\x1b")  # cancel the form; the composer holds the pick
pump(1.0)
os.write(fd, b"\r")
if not wait_sent("say:HISTORY-ENTRY", 2):
    fail("history pick in the composer", out[-800:])

stop()

# ---- a picture pasted into the draft goes with the /btw question: the title shows its chip, not the marker, and the
# picture draws under the panel; the side request carries it (omp 379e914352, aa40d79cf1, a1473a2bc7)
def png(w, h):
    raw = b"".join(b"\x00" + bytes(v for x in range(w) for v in (x * 5 % 256, y * 10 % 256, 128)) for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + \
        chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")


pic = os.path.join(work, "pic.png")
with open(pic, "wb") as f:
    f.write(png(48, 24))
env["PI_FORCE_IMAGE_PROTOCOL"] = "kitty"
models = os.path.join(agent, "models.yml")  # mock-1 takes pictures here, so the request keeps them
with open(models) as f:
    m = f.read()
with open(models, "w") as f:
    f.write(m.replace("      - id: mock-1\n", "      - id: mock-1\n        input: [text, image]\n", 1))
launch(False)
start = len(requests())
os.write(fd, b"/btw what is in ")
pump(0.3)
os.write(fd, ("\x1b[200~" + pic + "\x1b[201~").encode())
pump(1.0)
mark = len(out)
os.write(fd, b"\r")
if not wait_out("/btw what is in \U0001f4f7 #1", 10, mark):
    fail("picture label in the title", out[mark:][-800:])
if not wait_out("\x1b_Ga=t", 10, mark):
    fail("picture under the panel", out[mark:][-800:])
end = time.time() + 10
side = None
while time.time() < end and side is None:
    pump(0.1)
    for r in requests()[start:]:
        for m in r.get("messages", []):
            parts = m.get("content") if m.get("role") == "user" else None
            if isinstance(parts, list) and any(isinstance(x, dict) and x.get("type") == "image_url" for x in parts):
                side = r
if not side:
    fail("side request carries the picture", [user_texts(r) for r in requests()[start:]])
stop()
print("btw inject tui ok")
