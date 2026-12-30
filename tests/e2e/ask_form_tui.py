#!/usr/bin/env python3
"""The ask tool's HTML form in the interactive TUI under a pty (omp html-form/dialog.ts).

usage: ask_form_tui.py <omc> <req.jsonl> <scratch dir>
Scenarios, each a fresh `omc --model mock/mock-1 --no-session call:ask:{html}`:
  submit   ↓ Enter picks Blue, End/Backspace edits the prefilled number, Tab reaches Submit, Enter submits
  invalid  a required field left empty is flagged ("1 flagged" and its error) once Submit holds the highlight, and Enter
           still submits it empty (omp b9330f5da9)
  other    typing into a radio group's Other answer replaces the pick
  note     n notes an unchosen option over two lines (Shift+Enter); it is sent marked (not chosen)
  timeout  ask.timeout 2: the countdown title, then the defaults are submitted as a timeout
  cancel   Esc hands the keys to the composer (its hint says typing skips the questions), a second Esc interrupts the
           turn and so cancels the ask
  skip     ↓ Enter picks Blue; Esc, then a typed draft warns in the panel that sending skips the questions; Shift+Tab
           and ↑ hand the keys back and forth; sending the draft skips the ask and the model gets the answers given so
           far (omp 093f499464, 792c2986d5)
  status   the status line's spinner is a question mark while the ask waits
  behind   the ask arrives while /settings is open: the page keeps the keys, Esc closes it and the form gets them back
           (omp 61384081d3, #21522)
  wheel    tui.mouse: wheel notches over a question taller than the card scroll it to its last option without moving the
           highlight, so Enter still answers the first (omp e66fa405da, e889b1ec05)
  deck     a <booldeck>: yes, a note, no, back to change it, a skip; the tally shows and Enter sends the cards
  deckskip sending a draft skips a deck, and the cards swiped so far go along
  yield    features.yieldToAsk: a reply that leaves a decision to the user in prose opens a form, and its answer is the next
           user message (omp d41c2831cd)
Prints "ask form tui ok" or the first failing step."""
import json, os, pty, re, select, sys, time
NOPRED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-predictions.yml")  # composer.predictions off

omc, reqlog, scratch = sys.argv[1:4]
ANSI = re.compile(r"\x1b\[[0-9;?<>=]*[ -/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[PX^_][^\x1b]*\x1b\\|\x1b.")
FORM = ('<form><p>Paint it</p><fieldset><legend>Pick a color</legend>'
        '<label><input type="radio" name="color" value="red" checked> Red</label>'
        '<label><input type="radio" name="color" value="blue"> Blue</label></fieldset>'
        '<label>Coats <input type="number" name="n" value="2" min="1" required></label></form>')
REQUIRED = '<form><label>Your name <input name="who" required placeholder="first last"></label></form>'


def tool_results():
    res = []
    try:
        with open(reqlog) as f:
            for line in f:
                for m in json.loads(line).get("messages", []):
                    if m.get("role") == "tool":
                        c = m.get("content")
                        res.append(c if isinstance(c, str) else json.dumps(c))
    except OSError:
        pass
    return res


def run(name, html, keys, expect_tool=None, expect_screen=None, agent=None, before=None, prompt=None, ready="Submit",
        ignore=None):
    n0 = len(tool_results())
    pid, fd = pty.fork()
    if pid == 0:
        env = dict(os.environ, TERM="xterm-256color", OMC_SKIP_SETUP="1", PI_NO_DESKTOP_NOTIFY="1")
        for k in ("TMUX", "STY", "ZELLIJ", "TERM_PROGRAM"):
            env.pop(k, None)
        if agent:
            env["OMC_CODING_AGENT_DIR"] = agent
        script = prompt if prompt is not None else "call:ask:" + json.dumps({"html": html})
        os.execvpe(omc, [omc, "--config", NOPRED, "--model", "mock/mock-1", "--no-session", script], env)
    raw = b""

    def pump(until, timeout):
        nonlocal raw
        end = time.time() + timeout
        while time.time() < end:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                try:
                    chunk = os.read(fd, 65536)
                except OSError:
                    return False
                if not chunk:
                    return False
                raw += chunk
            if until(ANSI.sub("", raw.decode("utf-8", "replace"))):
                return True
        return False

    def fail(step):
        print(f"{name}: {step}:", ANSI.sub("", raw.decode("utf-8", "replace"))[-1200:])
        try:
            os.kill(pid, 9)
        except OSError:
            pass
        sys.exit(1)

    try:
        if not pump(lambda s: ready in s, 20):
            fail("no " + ready)
        time.sleep(0.5)
        if before and not pump(lambda s: before in s, 10):
            fail("before " + before)
        sent = 0  # the output's length when the last keys went out
        for k in keys:
            if isinstance(k, float):  # a pause
                pump(lambda s: False, k)
                continue
            if isinstance(k, tuple):  # (wait-for-text,) or (text, "new"): only in output after the last keys
                if not pump(lambda s, t=k[0], new=len(k) > 1: t in (
                        ANSI.sub("", raw[sent:].decode("utf-8", "replace")) if new else s), 10):
                    fail("waiting for " + k[0])
                continue
            sent = len(raw)
            os.write(fd, k.encode())
            pump(lambda s: False, 0.25)  # reading: a full pty would hold omc up, and the next key would meet a lone Esc
        if expect_tool is not None:
            end = time.time() + 20
            got = None
            while time.time() < end and got is None:
                pump(lambda s: False, 0.2)
                new = [r for r in tool_results()[n0:] if not (ignore and ignore in r)]
                if new:
                    got = new[0]
            if got is None or expect_tool not in got:
                fail(f"tool result {got!r}, want {expect_tool!r}")
        if expect_screen is not None and not pump(lambda s: expect_screen in s, 15):
            fail("screen " + expect_screen)
    finally:
        try:
            os.write(fd, b"\x04")
            pump(lambda s: False, 1.0)
        except OSError:
            pass
        try:
            os.kill(pid, 9)
        except OSError:
            pass
        os.waitpid(pid, 0)


DOWN, ENTER, TAB, END, BS, ESC = "\x1b[B", "\r", "\t", "\x05", "\x7f", "\x1b"
run("submit", FORM, [DOWN, ENTER, END, BS, "5", TAB, ENTER],
    expect_tool='User answers:\n{\n  "color": "blue",\n  "n": 5\n}')
run("invalid", REQUIRED, [TAB, ("1 flagged",), ("Required",), ENTER],
    expect_tool='User answers:\n{\n  "who": ""\n}')
run("other", FORM, [DOWN, DOWN, "teal", TAB, TAB, ENTER],
    expect_tool='User answers:\n{\n  "color": "teal",\n  "n": 2\n}')
# a note on an option left unchosen is sent too, marked (not chosen); Shift+Enter starts a new line (omp 3739fd078b)
run("note", FORM, [DOWN, "n", ("new line",), "first", "\x1b[13;2u", "second", ENTER, TAB, TAB, ENTER],
    expect_tool="Option notes:\n- Pick a color: Blue [color] (not chosen) \u2014 first")
agent = os.environ.get("OMC_CODING_AGENT_DIR", "")
tagent = os.path.join(scratch, "agent-timeout")
os.makedirs(tagent, exist_ok=True)
with open(os.path.join(agent, "models.yml")) as src, open(os.path.join(tagent, "models.yml"), "w") as dst:
    dst.write(src.read())
with open(os.path.join(tagent, "config.yml"), "w") as f:
    f.write("ask:\n  timeout: 2\n")
run("timeout", FORM, [("Ask \u00b7 2 of 2 answered (2s)",)], agent=tagent,
    expect_tool="No answer before the timeout; submitted the form's current values:\n{\n  \"color\": \"red\",\n  \"n\": 2\n}")
run("cancel", FORM, [ESC, ("answer the questions above, or type here to skip them",), ESC],
    expect_screen="Ask input was cancelled")
UP, BTAB = "\x1b[A", "\x1b[Z"
run("skip", FORM, [DOWN, ENTER, ESC, "go on", ("Sending your message skips these questions \u00b7 \u21e7\u21e5 answers them",),
                   BTAB, ESC, UP, ESC, ENTER],
    expect_tool='Ask interrupted by message. Answers the user gave before it:\n{\n  "color": "blue"\n}')
run("status", FORM, [("\u2753",), ESC, ESC], expect_screen="Ask input was cancelled")
BEHIND = "seq:" + json.dumps([["bash", {"command": "sleep 2"}], ["ask", {"html": FORM}]])
run("behind", FORM, ["/settings", ENTER, ("Settings",), 4.0, ESC, ("Submit",), DOWN, ENTER, END, BS, "5", TAB, ENTER],
    prompt=BEHIND, ready="sleep 2", ignore="exit code",
    expect_tool='User answers:\n{\n  "color": "blue",\n  "n": 5\n}')
magent = os.path.join(scratch, "agent-wheel")
os.makedirs(magent, exist_ok=True)
with open(os.path.join(agent, "models.yml")) as src, open(os.path.join(magent, "models.yml"), "w") as dst:
    dst.write(src.read())
with open(os.path.join(magent, "config.yml"), "w") as f:
    f.write("tui:\n  mouse: true\n")
TALL = ('<form><fieldset><legend>Pick one</legend>' + "".join(
    '<label><input type="radio" name="p" value="%d"> Opt%02d</label>' % (i, i) for i in range(30)) + '</fieldset></form>')
WHEEL = "".join("\x1b[<65;5;%dM" % row for row in range(1, 25))
run("wheel", TALL, [("\u25cb Opt00",), WHEEL, ("\u25cb Opt29", "new"), ENTER], agent=magent, ready="\u25cb Opt00",
    expect_tool='User answers:\n{\n  "p": "0"\n}')
DECK = ('<form><p>Sort them</p><booldeck yes="Fix" no="Ignore">' + "".join(
    '<card name="c%d"><p>Card%d</p><p>more</p></card>' % (i, i) for i in range(3)) + '</booldeck></form>')
RIGHT, LEFT = "\x1b[C", "\x1b[D"
run("deck", DECK, [RIGHT, ("\u2665 Fix", "new"), UP, "why", ENTER, LEFT, DOWN, RIGHT, "s", ("send", "new"), ENTER], ready="Ask \u00b7 1 of 3",
    expect_tool='User answers:\n{\n  "c0": true,\n  "c1": true\n}\nOption notes:\n- Card1: Fix [c1=true] \u2014 why')
run("deckskip", DECK, [RIGHT, ESC, "go on", ("Sending your message skips these questions",), ENTER], ready="Ask \u00b7 1 of 3",
    expect_tool='Ask interrupted by message. Answers the user gave before it:\n{\n  "c0": true\n}')
yagent = os.path.join(scratch, "agent-yield")
os.makedirs(yagent, exist_ok=True)
with open(os.path.join(agent, "models.yml")) as src, open(os.path.join(yagent, "models.yml"), "w") as dst:
    dst.write(src.read())
with open(os.path.join(yagent, "config.yml"), "w") as f:
    f.write("features:\n  yieldToAsk: \"on\"\nmodelRoles:\n  default: mock/mock-1\n  smol: mock/mock-1\n  judge: mock/mock-1\n")
run("yield", None, [DOWN, ENTER, ("Which db? \u2192 SQLite",)], agent=yagent, prompt="say:Postgres or SQLite? Your call. YIELDASK", ready="Which db?",
    expect_screen="Which db? \u2192 SQLite")
with open(reqlog) as f:
    asked = [json.loads(line).get("messages", [])[-1] for line in f]
if not any(m.get("role") == "user" and "Which db? \u2192 SQLite" in json.dumps(m.get("content"), ensure_ascii=False) for m in asked):
    print("yield: the answer never reached the model")
    sys.exit(1)
print("ask form tui ok")
