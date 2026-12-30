#!/usr/bin/env python3
"""omc drawn natively, under the fake Tern (mock_tern.py): starts and fallbacks, a whole session, losses, handing the
terminal over, and every way out. After each case the shell must have its terminal back as it was, nothing of a TSP reply may
wait in its input, and the fake Tern must have seen no protocol error or warning.
usage: native_tui.py <omc> <models.yml> <scratch dir> [case...]     cases run three at a time, each in a process of its own
Prints "native ok (N cases)" or what failed."""
import base64, hashlib, json, os, re, shutil, signal, struct, subprocess, sys, termios, time, urllib.request, zlib, socket

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mock_tern import MockTern, tern_env

HERE = os.path.dirname(os.path.abspath(__file__))
OMC, MODELS, SCRATCH = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3])
CONFIG = "modelRoles:\n  default: mock/mock-1\nstartup:\n  checkUpdate: false\ncomposer:\n  predictions: false\nrecap:\n  enabled: false\n"
# the shell omc was started from: how the terminal looks once it has it back, and what is left in its input
SHELL = ('ulimit -c 0; before=$(stty -g); "$@"; rc=$?; [ "$(stty -g)" = "$before" ] && tty=same || tty="$(stty -a)"; '
         'left=; IFS= read -r -s -t 0.4 -d "" left; printf "\\nshell rc=%s tty=%s left=[%q]\\n" "$rc" "$tty" "$left"')
CASES = {}


class Failed(Exception):
    pass


def case(fn):
    if fn.__name__ in CASES: sys.exit("two cases are named %s" % fn.__name__)
    CASES[fn.__name__] = fn
    return fn


def u16(s): return len(s.encode("utf-16-le")) // 2


def png(w, h):
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress((b"\0" + b"\x20\x80\xc0" * w) * h)) + chunk(b"IEND", b""))


class Run:
    """omc in a fresh home, agent and work directory, started from a shell"""

    def __init__(self, name, *args, config="setupVersion: 3\n", env=None, tern=True, again=None, marker=None, program=OMC, **mock):
        self.dir = os.path.join(SCRATCH, name)
        if not again:
            shutil.rmtree(self.dir, ignore_errors=True)
            for d in ("home", "agent", "tmp", "work/.git"): os.makedirs(os.path.join(self.dir, d))
            with open(MODELS) as f, open(self.path("agent/models.yml"), "w") as g:
                g.write(f.read().replace("- id: mock-1\n", "- id: mock-1\n        input: [text, image]\n", 1))
            with open(self.path("agent/config.yml"), "w") as f: f.write(CONFIG + config)
            if marker:
                with open(self.path("agent/last-changelog-version"), "w") as f: f.write(marker)
        e = tern_env()
        if not tern: e.update(TERM="xterm-256color", TERM_PROGRAM="other")
        if not tern: e.pop("KITTY_WINDOW_ID")
        e.update(HOME=self.path("home"), OMC_CODING_AGENT_DIR=self.path("agent"), TMPDIR=self.path("tmp"), PI_NO_DESKTOP_NOTIFY="1", LANG="C.UTF-8",
                 OMC_LOG=self.path("omc.log"), OMC_DEBUG="1", OMC_NO_UPDATE_CHECK="1", OMC_NO_TITLE="1", OMC_NO_LOCAL_DISCOVERY="1")
        for k in ("OMC_SKIP_SETUP", "OMP_SKIP_SETUP", "VISUAL", "EDITOR", "PI_SYMBOL_PRESET"): e.pop(k, None)
        e.update(env or {})
        self.t = MockTern(["bash", "--norc", "-c", SHELL, "sh", program, *args], e, self.path("work"), **mock)

    def path(self, p): return os.path.join(self.dir, p)

    def do(self, *steps):
        for s in steps:
            error = self.t.step(s)
            if error: raise Failed("%s\n   screen: %r\n   last: %s" % (error, self.text()[-300:], json.dumps(self.t.messages[-3:])[:600]))

    def ready(self): self.do({"wait": {"surface": True, "node": {"k": "editor"}, "idle": 0.3}})

    def field(self):
        """the prompt's `editor` node: its props"""
        found = self.t.find({"k": "editor"})
        self.expect(found, "no prompt field")
        return found[1]["p"]

    def draft(self): return self.field()["text"]

    def edit(self, start, end, text, cursor=None):
        """an edit Tern makes in the field: offsets are UTF-16, negative ones count from the end"""
        now = u16(self.draft())
        start, end = start + now if start < 0 else start, now if end is None else end
        self.do({"event": {"ev": "edit", "from": start, "to": end, "text": text, "cursor": start + u16(text) if cursor is None else cursor, "len": now},
                 "node": {"k": "editor"}}, {"sleep": 0.15})

    def say(self, text, shows, **more):
        self.do({"paste": text}, {"wait": {"text": text.split("\n")[0][:20]}}, {"key": "enter"})
        if text[0] != "/":  # a running turn sends nothing: quiet is not done
            self.do({"wait": {"node": {"k": "editor", "text": ""}}}, {"wait": {"no_node": {"role": "omp.composer.stop"}}, "timeout": 30})
        self.do({"wait": dict({"text": shows, "idle": 0.7}, **more), "timeout": 30})

    def text(self):
        """what went to the grid, without escape sequences"""
        s = self.t.grid.decode("utf-8", "replace")
        s = re.sub(r"\x1b[\]P_^X].*?(?:\x1b\\|\a)", "", s, flags=re.S)
        return re.sub(r"\x1b(?:\[[0-?]*[ -/]*[@-~]|[ -/]*[0-~])", "", s)

    def requests(self):
        log = os.environ.get("MOCK_LOG")
        return sum(1 for _ in open(log)) if log and os.path.exists(log) else -1

    def sent(self, verb): return [m["body"] for m in self.t.messages if m["dir"] == "out" and m["verb"] == verb]

    def expect(self, ok, what):
        if not ok: raise Failed("%s\n   screen: %r" % (what, self.text()[-400:]))

    def region(self, name):
        s = next((s for s in self.t.surfaces if s.open and s.mode == "inline"), None)
        return [s.doc.nodes[i] for i in s.doc.nodes[name]["c"]] if s and name in s.doc.nodes else []

    def inside(self, name):
        """every node of a region, a parent before its children"""
        s = next((s for s in self.t.surfaces if s.open and s.mode == "inline"), None)
        walk = lambda i: [s.doc.nodes[i]] + [n for c in s.doc.nodes[i]["c"] for n in walk(c)]
        return walk(name)[1:] if s and name in s.doc.nodes else []

    def asks(self, text):
        """the approval dialog itself (not a card above it) shows `text`, and takes an approval: it does not in its first half second"""
        def shown():
            found = self.t.find({"role": "omp.approval"})
            return found and text in json.dumps(found[0].doc.tree(found[1]["id"]))
        end = time.time() + 20
        while not shown() and time.time() < end: self.t.pump(0.02)
        self.expect(shown(), "no approval of %r" % text)
        self.do({"sleep": 0.7})

    def ops(self, frame):
        """what the frames from `frame` on changed"""
        return [o for f in self.sent("f")[frame:] for o in f["ops"]]

    def handed_back(self, modes_only=False):
        """the terminal modes omc set are off again"""
        on = [m for m in ("1000", "1002", "1003", "1004", "1006", "1049", "2004", "2026", "2048") if self.t.modes.get(m)]
        self.expect(not on and self.t.modes.get("25") is not False and len(self.t.kitty) == 1,
                    "modes left on: %s cursor %s keyboard %s" % (on, self.t.modes.get("25"), self.t.kitty))
        self.expect(self.t.live() is None, "a surface is still open")

    def end(self, rc=0, native=True, tolerate=()):
        """waits for the shell and checks what it got back"""
        self.do({"wait": {"output": "shell rc="}, "timeout": 25})
        self.t.wait({"exit": True}, 10)
        self.t.finish()
        self.handed_back()
        tail = self.text()[self.text().rindex("shell rc="):]
        self.expect(re.match(r"shell rc=%s tty=same left=\[''\]" % rc, tail), "the shell got %r" % tail)
        errors = [e for e in self.t.errors if not any(x in e["msg"] for x in tolerate)]
        warnings = self.t.warnings + [{"msg": "no upload of blob " + b} for b in self.t.missing_blobs()]
        self.expect(not errors and not warnings, "protocol: %s %s" % (errors[:3], warnings[:3]))
        standing(self)
        if native:  # not one cell was drawn
            drawn = self.text()[:self.text().rindex("shell rc=")]
            drawn = re.sub(r"Resume this session with\s+omc --resume \S+", "", drawn).strip(" \r\n\a")  # the bell may ring
            self.expect(not drawn, "native, but the grid got %r" % drawn[:300])

    def quit(self, **how):
        self.do({"key": "ctrl+c"}, {"sleep": 0.15}, {"key": "ctrl+c"})
        self.end(**how)


# ---------- a session ----------

@case
def session():
    r = Run("session")
    with open(r.path("work/shot.png"), "wb") as f: f.write(png(40, 20))
    r.ready()
    o = r.sent("o")
    r.expect(o == [{"id": "s:1", "mode": "inline", "title": "omp", "role": "omp.session"}], "opened %s" % o)
    main = r.region("main")
    r.expect([n["k"] for n in main] == ["spacer", "card", "spacer"] and main[1]["p"]["role"] == "omp.welcome", "no welcome: %s" % main)
    # an answer with thinking, then tool calls: each block settles once it is final
    r.say("think:Weigh it.|Here is **bold** text.\n\n- one\n- two", "two")
    r.expect(r.t.holds({"text": "Weigh it."}), "no thinking")
    r.say("seq:" + json.dumps([["bash", {"command": "echo from-$((40+2))"}], ["read", {"path": "shot.png"}]]), "from-42", node={"k": "image"})
    s = r.t.live()
    blocks = [n["id"] in s.doc.settled for n in r.region("main") if not n["p"].get("hidden")]
    r.expect(blocks[3:] and all(blocks), "unsettled blocks: %s of %s" % (s.doc.settled, s.doc.nodes["main"]["c"]))
    image = next(n for n in s.doc.nodes.values() if n["k"] == "image" and "blob" in n["p"])  # not the welcome's logo
    r.expect(image["p"].get("w") and image["p"]["w"] == 2 * image["p"]["h"] and r.t.blobs[image["p"]["blob"]]["mime"].startswith("image/"), "image %s" % image)
    r.expect(all(n["p"].get("cols") <= (120 if place == "dock" else 100) for place in ("main", "dock") for n in r.inside(place) if n["k"] == "rows" and n["p"].get("lines")),
             "a canvas wider than its place")
    # the prompt is a field that has the focus: Tern draws its caret
    r.do({"keys": "draft"}, {"wait": {"node": {"k": "editor", "text": "draft", "cursor": 5}}})
    r.expect(s.doc.focus == r.t.find({"k": "editor"})[1]["id"], "the focus is on %s" % s.doc.focus)
    r.do({"key": "ctrl+u"}, {"wait": {"node": {"k": "editor", "text": ""}}})
    # a page is a screen surface of its own, a sheet an overlay in the layer; both close again
    r.do({"key": "escape"}, {"sleep": 0.05}, {"key": "escape"}, {"wait": {"node": {"role": "omp.rewind.bar"}, "idle": 0.4}})
    r.expect(r.t.live().mode == "screen" and not r.region("layer"), "the rewind page: %s" % r.t.live().dump())
    r.do({"sleep": 0.3}, {"key": "escape"}, {"wait": {"surface": "s:1", "idle": 0.3}})
    r.expect(r.t.live().mode == "inline", "the page is still up")
    r.do({"key": "alt+p"}, {"wait": {"text": "mock-2", "idle": 0.3, "node": {"k": "picker", "anchor": "composer"}}})
    r.do({"key": "escape"}, {"wait": {"no_node": {"k": "picker"}, "idle": 0.3}})
    # a width change is the terminal's affair: the transcript has no rows cut to a width, and is not sent again
    r.expect(not [n for n in r.region("main") if n["k"] == "rows"], "a canvas in main: %s" % r.region("main"))
    frames = len(r.sent("f"))
    r.do({"resize": [70, 30]}, {"sleep": 0.3}, {"wait": {"idle": 0.4}})
    r.expect("omp.assistant" not in json.dumps(r.sent("f")[frames:]), "the transcript was sent again: %s" % r.sent("f")[frames:])
    r.say("say:after the resize", "after the resize")
    titles = re.findall(r"\x1b\]0;(.*?)\x1b\\", r.t.grid.decode())
    r.expect(titles and all("π" not in x for x in titles), "titles %s" % titles)
    r.quit()


def asked(r):
    """what this session's last request asks: the last text of its last user message (the cases share a log)"""
    mine, end = [], time.time() + 5
    while not mine and time.time() < end:  # a quiet terminal does not mean that the request is out
        r.t.pump(0.05)
        with open(os.environ["MOCK_LOG"]) as f: mine = [l for l in f if r.path("work") in l and l.endswith("\n")]
    last = json.loads(mine[-1])
    content = [m["content"] for m in last.get("body", last)["messages"] if m["role"] == "user"][-1]
    return content if isinstance(content, str) else [p["text"] for p in content if p["type"] == "text"][-1]


def act(what, where, n=0, **more):
    """a click or menu pick of `what` on the n-th node that matches"""
    return {"event": dict({"ev": "action", "act": what}, **more), "node": where}


def lines(r, place): return [l for n in r.inside(place) for l in n["p"].get("lines", [])]


def plain(line): return re.sub(r"\x1b\[[0-9;]*m", "", line)


def roles(r): return [n["p"].get("role") or n["k"] for n in r.region("main")]


FIELD = {"k": "editor"}
FAMILY = "\U0001F469\u200D\U0001F680"  # one character of 5 UTF-16 units
LONG = "\n".join("line %d" % i for i in range(14))


def same_result(by_keys):
    """one draft made twice, with Tern's events alone and with raw keys alone: the same text and caret after every step"""
    r = Run("composer_keys" if by_keys else "composer_events")
    r.ready()

    def at(text, cursor):
        r.do({"wait": {"node": dict(FIELD, text=text, cursor=cursor)}, "timeout": 5})

    def step(keys, edits, text, cursor):
        if by_keys: r.do(*[s for k in keys for s in (k, {"sleep": 0.03})])
        else:
            for e in edits: r.edit(*e) if isinstance(e, tuple) else r.do(e, {"sleep": 0.1})
        at(text, cursor)
    key = lambda name, n=1: [{"key": name}] * n
    start = "say:e\u0301t %s ok" % FAMILY
    step([{"keys": start}], [(0, 0, start)], start, 16)
    # a character is deleted and passed over whole
    step(key("left", 3), [(16, 16, "", 13)], start, 13)
    step(key("backspace"), [(8, 13, "")], "say:e\u0301t  ok", 8)
    step(key("left", 2) + key("backspace"), [(6, 6, "", 6), (4, 6, "")], "say:t  ok", 4)
    step(key("ctrl+-", 1), [{"event": {"ev": "undo"}, "node": FIELD}], "say:e\u0301t  ok", 6)
    # typing takes the selection's place
    step(key("home") + key("shift+right", 3) + [{"keys": "S"}], [(3, 3, "", 3), (0, 3, "S")], "S:e\u0301t  ok", 1)
    step(key("ctrl+-"), [{"event": {"ev": "undo"}, "node": FIELD}], "say:e\u0301t  ok", 3)
    step(key("end") + [{"key": "shift+enter"}, {"paste": "a\r\nb\rc"}], [(11, 11, "\n"), (12, 12, "a\r\nb\rc")], "say:e\u0301t  ok\na\nb\nc", 17)
    # a pasted text is one character: into it, the whole goes
    r.do({"paste": LONG}, {"wait": {"node": {"role": "omp.composer.chip", "kind": "paste"}}})
    chip = r.draft()[17:]
    r.expect(len(chip) == 5 and chip.endswith("#1 "), "no chip: %r" % r.draft())
    step(key("backspace", 2), [(21, 22, ""), (20, 21, "")] , "say:e\u0301t  ok\na\nb\nc", 17)
    r.expect(not r.t.find({"role": "omp.composer.chip"}), "the card of a deleted chip")
    step(key("ctrl+-"), [{"event": {"ev": "undo"}, "node": FIELD}], "say:e\u0301t  ok\na\nb\nc" + chip[:-1], 21)
    # sent with what the chip stands for
    if by_keys: r.do({"key": "enter"})
    else: r.do({"event": {"ev": "send", "text": r.draft()}, "node": FIELD})
    r.do({"wait": {"node": dict(FIELD, text="", cursor=0), "text": "ok", "idle": 0.7}})
    r.expect(asked(r) == "say:e\u0301t  ok\na\nb\nc" + LONG, "sent %r" % asked(r))
    # Stop, by its button or its key
    r.do({"paste": "bash:sleep 20"}, {"sleep": 0.2}, act("submit", {"role": "omp.composer.send"}) if not by_keys else {"key": "enter"},
         {"wait": {"node": {"role": "omp.composer.stop"}, "text": "sleep 20"}}, {"wait": {"node": {"k": "tool", "status": "running"}}})
    r.do({"key": "escape"} if by_keys else act("interrupt", {"role": "omp.composer.stop"}), {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 8})
    r.quit()


@case
def composer_events(): same_result(False)


@case
def composer_keys(): same_result(True)


@case
def composer_traffic():
    """a keystroke is a small delta; typing goes on while frames are not acknowledged; edits of an old text and late sends"""
    r = Run("composer_traffic")
    r.ready()
    r.do({"keys": "say:traffi"}, {"wait": {"node": dict(FIELD, text="say:traffi"), "idle": 0.4}})
    frames = len(r.sent("f"))
    r.do({"keys": "c"}, {"wait": {"node": dict(FIELD, text="say:traffic"), "idle": 0.4}})
    new = r.sent("f")[frames:]
    field = r.t.find(FIELD)[1]["id"]
    r.expect(len(new) == 1 and sorted(op[0] for op in new[0]["ops"]) == ["set", "text"] and all(op[1] == field for op in new[0]["ops"]) and
             len(json.dumps(new)) < 200, "one key sent %s" % json.dumps(new)[:500])
    # keys and an edit in one go, nothing acknowledged: in order, none lost. The edit is made on what Tern expects the text to be
    r.do({"ack": False})
    typed = "abcdefghijklmnopqrstuvwxyz"
    for c in typed[:20]: r.t.step({"keys": c})
    r.t.step({"event": {"ev": "edit", "from": 0, "to": 4, "text": "SAY:", "cursor": 31, "len": 31}, "node": FIELD})
    for c in typed[20:]: r.t.step({"keys": c})
    r.do({"sleep": 0.3})
    # what echoes input may go out ahead of the acknowledgements, up to two frames
    r.expect(len([w for w in r.t.warnings if "without a credit" in w["msg"]]) <= 2, "%s" % r.t.warnings)
    r.t.warnings = [w for w in r.t.warnings if "without a credit" not in w["msg"]]
    r.do({"ack": True}, {"wait": {"node": dict(FIELD, text="SAY:traffic" + typed, cursor=37)}})
    # an edit of a text the draft no longer is does nothing
    r.do({"event": {"ev": "edit", "from": 0, "to": 5, "text": "", "cursor": 0, "len": 5}, "node": FIELD}, {"sleep": 0.3})
    r.expect(r.draft() == "SAY:traffic" + typed, "a stale edit was taken: %r" % r.draft())
    # a send brings its own text, whatever reached the program before
    r.do({"key": "ctrl+u"}, {"wait": {"node": dict(FIELD, text="")}}, {"keys": "say:unfin"}, {"wait": {"node": dict(FIELD, text="say:unfin")}},
         {"event": {"ev": "send", "text": "say:finished"}, "node": FIELD}, {"wait": {"node": dict(FIELD, text=""), "text": "finished", "idle": 0.7}})
    r.expect(asked(r) == "say:finished", "sent %s" % asked(r))
    r.do({"key": "up"}, {"wait": {"node": dict(FIELD, text="say:finished")}}, {"key": "up"}, {"wait": {"node": dict(FIELD, text="say:unfin")}})
    # an address of the wrong kind of text: a surrogate half rounds to its character
    r.do({"key": "ctrl+u"}, {"keys": "\U0001F600x"}, {"wait": {"node": dict(FIELD, text="\U0001F600x", cursor=3)}})
    r.edit(1, 1, "", 1)
    r.edit(1, 2, "")
    r.do({"wait": {"node": dict(FIELD, text="x", cursor=0)}})
    r.do({"key": "ctrl+u"}, {"key": "ctrl+k"})
    r.quit()


@case
def composer_shell():
    """a shell draft's sigil is a chip; the caret stays behind it and Backspace there takes it away"""
    r = Run("composer_shell")
    r.ready()
    r.do({"keys": "!echo hi"}, {"wait": {"node": {"k": "col", "role": "omp.editor.bash"}}})
    r.expect(r.t.find({"role": "omp.composer.mode"}) and r.field()["decor"] == [{"from": 0, "to": 1, "s": "hide"}] and r.field()["lang"] == "bash", "%s" % r.field())
    r.edit(8, 8, "", 0)  # a click before the sigil
    r.expect(r.field()["cursor"] == 1, "the caret is in the sigil: %s" % r.field())
    r.edit(0, 1, "")
    r.do({"wait": {"node": dict(FIELD, text="echo hi", cursor=0)}}, {"wait": {"no_node": {"role": "omp.composer.mode"}}})
    r.edit(0, 0, "!!")
    r.do({"wait": {"node": {"title": "Not sent to the model"}}}, {"key": "enter"}, {"wait": {"node": {"k": "tool", "role": "omp.bash", "status": "done"}, "idle": 0.4}})
    r.expect(r.draft() == "", "the draft stayed")
    r.quit()


@case
def composer_completion():
    """the command list and the mention palette by click and by key"""
    r = Run("composer_completion")
    os.makedirs(r.path("work/src"))
    for n in ("src/one.txt", "two.txt"): open(r.path("work/" + n), "w").close()
    r.ready()
    pop, picker = {"role": "omp.autocomplete"}, {"role": "omp.mention-picker"}
    item = lambda icon: {"k": "item", "icon": icon}
    find = lambda label: next(n for n in r.t.live().doc.nodes.values() if n["k"] == "item" and "".join(s["t"] for s in n["p"]["label"]) == label)["id"]
    r.do({"keys": "/mo"}, {"wait": {"node": pop, "idle": 0.3}})
    r.expect(r.t.find(pop)[1]["p"]["anchor"] == {"caret": r.t.find(FIELD)[1]["id"]}, "anchor %s" % r.t.find(pop)[1]["p"])
    r.do({"event": {"ev": "select", "item": find("move")}, "node": {"k": "list"}}, {"wait": {"node": dict(FIELD, text="/move ", cursor=6)}})
    r.do({"key": "ctrl+u"}, {"keys": "/hotk"}, {"wait": {"node": pop, "idle": 0.3}})
    r.do({"event": {"ev": "activate", "item": find("hotkeys")}, "node": {"k": "list"}}, {"wait": {"node": {"role": "omp.overlay.hotkeys"}}})  # it runs
    r.do({"key": "escape"}, {"wait": {"surface": "s:1", "node": dict(FIELD, text=""), "idle": 0.3}})
    # the palette: a scope entered and left, a query cleared, closed
    p = lambda: r.t.find(picker)[1]["p"]
    r.do({"keys": "see @"}, {"wait": {"node": picker, "idle": 0.4}})
    r.expect([s["id"] for s in p()["scopes"]] == ["files", "models", "chat", "git", "integrations", "ssh"] and "scope" not in p(), "scopes %s" % p())
    scope = lambda s: {"event": {"ev": "action", "act": "scope", "value": s}, "node": picker}
    r.do(scope("models"), {"wait": {"node": dict(picker, scope="models")}})
    r.expect(r.draft() == "see @m:", r.draft())
    r.do(scope("models"), {"wait": {"node": dict(FIELD, text="see @")}}, {"keys": "zzzz"}, {"wait": {"node": dict(picker, query="zzzz")}})
    r.expect(p()["items"] == [] and "selected" not in p(), "no match, but %s" % p())
    r.do(act("clear", picker), {"wait": {"node": dict(FIELD, text="see @")}}, {"wait": {"node": dict(picker, query="")}})
    r.do(act("close", picker), {"wait": {"no_node": picker}})
    # a click on a file inserts it; a directory goes on
    r.do({"keys": "s"}, {"wait": {"node": picker, "idle": 0.4}}, {"event": {"ev": "select", "item": "file:src/"}, "node": picker},
         {"wait": {"node": dict(FIELD, text="see @src/")}}, {"wait": {"node": picker, "idle": 0.4}},
         {"event": {"ev": "select", "item": "file:src/one.txt"}, "node": picker}, {"wait": {"node": dict(FIELD, text="see @src/one.txt ")}})
    # the first click on a model highlights it, so that its thinking can be set; the second takes it
    r.do({"key": "ctrl+u"}, {"keys": "^mock"}, {"wait": {"node": picker, "idle": 0.4}})
    models = [i["id"] for i in p()["items"]]
    r.expect(p()["selected"] == models[0] and len(models) > 1, "%s" % p())
    r.do({"key": "up"}, {"wait": {"node": dict(picker, selected=models[1])}}, {"key": "down"}, {"wait": {"node": dict(picker, selected=models[0])}})
    thinks = next(i for i in models if "mock-1" in i)
    if p()["selected"] == thinks: r.do({"key": "up"}, {"sleep": 0.2})
    r.do({"event": {"ev": "select", "item": thinks}, "node": picker}, {"wait": {"node": dict(picker, selected=thinks)}},
         {"event": {"ev": "action", "act": "level", "value": "low"}, "node": picker}, {"sleep": 0.3})
    r.expect(p()["level"]["value"] == "low" and p()["level"]["steps"][0] == {"id": "auto", "label": "default"}, "%s" % p().get("level"))
    r.do({"event": {"ev": "activate", "item": thinks}, "node": picker}, {"wait": {"node": dict(FIELD, text="^mock/mock-1:low ")}}, {"key": "ctrl+u"})
    r.quit()


@case
def composer_attachments():
    """cards, their previews, a paste edited there, a picture annotated, and what is sent of them"""
    r = Run("composer_attachments")
    with open(r.path("work/shot.png"), "wb") as f: f.write(png(300, 200))
    r.ready()
    card, preview = {"role": "omp.composer.chip"}, {"role": "omp.composer.chipPreview"}
    r.do({"keys": "say:got it"}, {"paste": "./shot.png"}, {"wait": {"node": dict(card, kind="image")}})
    first = r.t.find({"k": "image", "alt": r.draft()[10:-1]})[1]["p"]
    r.expect((first["w"], first["h"]) == (300, 200) and first["actions"] == {"click": "annotate"} and r.field()["decor"][0]["blob"] == first["blob"], "%s" % first)
    r.do(act("preview", card), {"wait": {"node": preview}})
    anchor = r.t.find(preview)[1]["p"]["anchor"]
    r.expect(anchor == {"node": r.t.find(card)[1]["id"], "side": "above"}, "anchor %s" % anchor)
    r.do(act("preview", card), {"wait": {"no_node": preview}}, act("preview", card), {"wait": {"node": preview}}, {"key": "escape"}, {"wait": {"no_node": preview}},
         act("preview", card), {"wait": {"node": preview}}, act("close", preview), {"wait": {"no_node": preview}},
         act("preview", card), {"wait": {"node": preview}}, {"keys": " "}, {"wait": {"no_node": preview}})  # typing closes it
    # the annotator's picture takes its place
    new = __import__("base64").b64encode(png(320, 240)).decode()
    r.do({"event": {"ev": "change", "value": {"mime": "image/png", "data": new, "w": 320, "h": 240}}, "node": {"k": "image", "title": "Annotate"}},
         {"wait": {"node": {"k": "image", "w": 320, "h": 240, "title": "Annotate"}}})
    # a paste edited in its preview, emptied while typing, and typed again
    r.do({"paste": LONG}, {"wait": {"node": dict(card, kind="paste")}}, act("preview", dict(card, kind="paste")), {"wait": {"node": {"k": "doc", "text": LONG}}})
    doc = {"k": "doc"}
    r.do({"event": {"ev": "change", "text": ""}, "node": doc}, {"sleep": 0.2})
    r.expect(r.t.find(doc)[1]["p"].get("text", "") == "" and r.t.find(dict(card, kind="paste")), "an emptied paste")
    r.do({"event": {"ev": "change", "text": "new\ntext"}, "node": doc}, {"wait": {"node": {"k": "doc", "text": "new\ntext"}}}, act("close", preview), {"wait": {"no_node": preview}})
    r.expect(r.t.holds({"node": {"k": "text", "spans": [{"t": "+2 lines", "s": "dim"}]}}), "the card's caption")
    r.do(act("submit", {"role": "omp.composer.send"}), {"wait": {"node": dict(FIELD, text=""), "no_node": card, "idle": 0.8}})
    text = asked(r)
    r.expect("320x240" in text and "new\ntext" in text and "line 3" not in text, "sent %s" % text)
    with open(os.environ["MOCK_LOG"]) as f: r.expect(new[:200] in f.read(), "not the annotated picture")
    r.quit()


@case
def composer_ask():
    """an ask above folds the composer; a click gives it the keys, its message goes instead of the answers"""
    r = Run("composer_ask")
    r.ready()
    q = {"questions": [{"id": "q", "question": "Which one?", "options": [{"label": "Left"}, {"label": "Right"}]}]}
    col = {"k": "col", "role": "omp.editor"}
    r.do({"paste": "calls:" + json.dumps([["ask", q]])}, {"key": "enter"}, {"wait": {"text": "Submit", "node": dict(col, folded=True)}})
    r.expect(r.t.live().doc.focus is None, "the focus is on %s" % r.t.live().doc.focus)
    r.do({"event": {"ev": "focus"}, "node": FIELD}, {"wait": {"no_node": dict(col, folded=True)}}, {"sleep": 0.2})
    r.expect(r.t.live().doc.focus == r.t.find(FIELD)[1]["id"], "a click did not give the field the keys")
    r.do({"keys": "say:never mind"}, {"wait": {"node": {"role": "omp.composer.skip"}}}, act("submit", {"role": "omp.composer.skip"}),
         {"wait": {"node": {"role": "omp.composer.send"}, "text": "never mind"}, "timeout": 10})
    r.quit()


@case
def composer_dialog():
    """a dialog rises over the composer, which stays, folded, and has the keys again afterwards; a glowing word costs no frames"""
    r = Run("composer_dialog", config="setupVersion: 3\ninput:\n  confirmClear: confirm\n")
    r.ready()
    col = {"k": "col", "role": "omp.editor"}
    r.do({"keys": "ultrathink"}, {"wait": {"node": dict(FIELD, text="ultrathink"), "idle": 0.4}})
    r.expect(r.field()["decor"] == [{"from": 0, "to": 10, "s": "accent", "fx": "shimmer"}], "%s" % r.field())
    frames, field = len(r.sent("f")), r.t.find(FIELD)[1]["id"]
    r.do({"sleep": 1.5})
    r.expect(len(r.sent("f")) == frames, "the glow was sent: %s" % r.sent("f")[frames:][:2])
    r.do({"key": "ctrl+c"}, {"wait": {"node": {"role": "omp.dock.dialog"}, "text": "Clear the prompt?"}}, {"wait": {"node": dict(col, folded=True)}})
    r.expect(r.t.find(FIELD)[1]["id"] == field and r.draft() == "ultrathink" and r.t.live().doc.focus is None, "under the dialog: %s" % r.field())
    # a click gives the prompt the keys while the card stays, a click on the card gives them back
    r.do({"event": {"ev": "focus"}, "node": FIELD}, {"wait": {"no_node": dict(col, folded=True)}}, {"keys": "!"}, {"wait": {"node": dict(FIELD, text="ultrathink!")}}, {"key": "backspace"})
    r.expect(r.t.holds({"node": {"role": "omp.dock.dialog"}}), "the card went")
    r.do({"event": {"ev": "focus"}, "node": {"role": "omp.overlay.hook-confirm"}}, {"wait": {"node": dict(col, folded=True)}})
    r.do({"key": "escape"}, {"wait": {"no_node": {"role": "omp.dock.dialog"}}}, {"wait": {"no_node": dict(col, folded=True)}})
    r.expect(r.t.live().doc.focus == field, "the focus is on %s" % r.t.live().doc.focus)
    r.do({"keys": " on"}, {"wait": {"node": dict(FIELD, text="ultrathink on")}}, {"key": "ctrl+u"}, {"wait": {"node": dict(FIELD, text="")}})
    r.quit()


@case
def composer_viewing():
    """a subagent's view: the header names it and leads back"""
    r = Run("composer_viewing")
    r.ready()
    r.do({"paste": "calls:" + json.dumps([["task", {"context": "c", "tasks": [{"name": "Anna", "task": "slow:4:child here"}]}], ["wait", {}]])},
         {"sleep": 0.3}, {"key": "enter"}, {"wait": {"node": {"role": "omp.job.tile"}, "text": "Anna"}}, {"sleep": 0.4})
    r.do({"event": {"ev": "action", "act": "fleet.open=Anna"}, "node": {"role": "omp.job.tile"}}, {"wait": {"node": {"role": "omp.composer.focus"}}})
    r.expect(r.t.find({"role": "omp.composer.agent"})[1]["p"]["text"] == "Anna" and r.field()["placeholder"] == "Message Anna", "%s" % r.field())
    r.expect(r.t.find({"role": "omp.composer.exit"})[1]["p"]["title"] == "Back to the main session  esc", "the way back")
    r.do(act("focus:Main", {"role": "omp.composer.exit"}), {"wait": {"no_node": {"role": "omp.composer.focus"}, "node": FIELD}})
    r.do({"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 20})
    r.quit()


@case
def stop_viewed():
    """Stop over a subagent's view ends its turn alone; what was queued for it comes back ahead of the draft"""
    r = Run("stop_viewed")
    r.ready()
    r.do(*prompt("batch:" + json.dumps([spawn(("Anna", "slow:20:child here")), ["bash", {"command": "sleep 25"}]]), {"wait": card("Anna", status="running"), "timeout": 20}))
    r.do(tray("tray.open", "Anna"), {"wait": {"node": {"role": "omp.composer.stop", "title": "Stop Anna"}}})
    stop = r.t.find({"role": "omp.working.stop"})
    r.expect(stop and stop[1]["p"]["title"] == "Stop" and "esc" not in json.dumps(stop[0].doc.tree(stop[1]["id"])), "the row's Stop: %s" % (stop,))
    r.do({"keys": "queued for her"}, {"key": "enter"}, {"sleep": 0.5}, {"keys": "draft"}, act("interrupt", {"role": "omp.composer.stop"}),
         {"wait": {"no_node": {"role": "omp.composer.stop"}}, "timeout": 8})
    r.expect(r.draft() == "queued for her\n\ndraft", "the draft: %r" % r.draft())
    r.do({"sleep": 1})
    r.expect(not r.t.holds({"node": {"role": "omp.working"}}), "main's work, or the queued message, holds the row")
    r.do({"key": "ctrl+u"}, {"key": "backspace"}, {"key": "ctrl+u"}, act("focus:Main", {"role": "omp.composer.exit"}), {"wait": {"node": {"role": "omp.composer.stop", "title": "Stop  esc"}}, "timeout": 8})
    r.quit()


@case
def replies():
    """folds, copies and the error card's actions"""
    r = Run("replies", config="setupVersion: 3\n")
    r.ready()
    r.say("think:Weigh it.|The **answer**.\\n\\nSecond.", "Second.", node={"k": "row", "role": "omp.turn.usage"})
    r.expect(r.t.holds({"node": {"k": "section", "role": "omp.thinking", "collapsed": True}}), "the thought is not folded")
    # Tern folds and opens by itself: the program keeps to it without sending the block again
    frames = len(r.sent("f"))
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": {"k": "section", "role": "omp.thinking"}}, {"sleep": 0.4})
    r.expect(not any("omp.thinking" in json.dumps(f) for f in r.sent("f")[frames:]), "a fold came back: %s" % r.sent("f")[frames:])
    copied = lambda text: "\x1b]52;c;" + __import__("base64").b64encode(text.encode()).decode() in r.t.grid.decode("utf-8", "replace")
    r.do(act("copy-answer", {"k": "icon", "role": "omp.turn.copy"}), {"wait": {"node": {"k": "toast", "text": "Copied to clipboard", "tone": "success"}}})
    r.expect(copied("The **answer**.\n\nSecond."), "the answer was not copied")
    r.do(act("copy-message", {"k": "icon", "name": "copy", "role": "omp.user.tool"}), {"sleep": 0.3})
    r.expect(copied("think:Weigh it.|The **answer**.\\n\\nSecond."), "the prompt was not copied")
    r.expect(roles(r).count("omp.toast.status") == 1, "two toasts: %s" % roles(r))
    # a state it shows elsewhere stays out of the document, a result does not
    r.do({"key": "ctrl+t"}, {"sleep": 0.3})
    r.expect(not r.t.holds({"text": "Thinking blocks"}), "a state echo was sent")
    r.do({"wait": {"no_node": {"role": "omp.thinking"}}}, {"key": "ctrl+t"}, {"wait": {"node": {"role": "omp.thinking"}}})
    # a failed request: one card, no banner over the composer
    r.do({"paste": "fail:400:broken\nbroken in detail"}, {"key": "enter"}, {"wait": {"node": {"k": "card", "role": "omp.error"}, "idle": 0.7}})
    r.expect(not r.t.holds({"node": {"role": "omp.errorBanner"}}), "the error is pinned as well")
    r.do(act("copy-error", {"k": "row", "role": "omp.error.action", "title": "Copy the error message"}), {"sleep": 0.3})
    r.expect(copied("broken in detail (type=invalid_request_error)") or "YnJva2VuIGluIGRldGFpbA" in r.t.grid.decode("utf-8", "replace"), "the error was not copied")
    asked = r.requests()
    r.do(act("retry", {"k": "row", "role": "omp.error.action", "title": "Retry the failed turn"}), {"sleep": 1.5})
    r.expect(r.requests() > asked, "retry sent nothing")
    r.do(act("switch-model", {"k": "row", "role": "omp.error.action", "title": "Pick another model for this session"}), {"wait": {"node": {"k": "picker"}, "text": "mock-2"}},
         {"key": "escape"}, {"wait": {"no_node": {"k": "picker"}}})
    r.quit()


@case
def turns():
    """a turn's Edit, Retry, Rewind and Fork"""
    r = Run("turns")
    r.ready()
    for i in range(3): r.say("say:answer %d here" % i, "answer %d here" % i, node={"k": "row", "role": "omp.turn.usage"})
    r.expect(roles(r).count("omp.user") == 3, "blocks %s" % roles(r))
    last = [n for n in r.region("main") if n["p"].get("role") == "omp.user"][-1]["id"]
    r.do({"event": {"ev": "action", "act": "edit-turn", "id": last}}, {"wait": {"idle": 0.7}})
    r.expect(roles(r).count("omp.user") == 2 and r.draft() == "say:answer 2 here", "edit: %s" % roles(r))
    r.do({"event": {"ev": "action", "act": "retry-turn", "id": [n for n in r.region("main") if n["p"].get("role") == "omp.user"][-1]["id"]}}, {"wait": {"idle": 0.7}})
    r.expect(roles(r).count("omp.user") == 2 and r.t.holds({"node": {"k": "text", "text": "Send or clear the draft to retry this turn"}})
             or r.t.holds({"node": {"k": "toast", "text": "Send or clear the draft to retry this turn"}}), "a draft did not stop the retry")
    asked = r.requests()
    reply = [n for n in r.region("main") if n["p"].get("role") == "omp.assistant"][-1]["id"]
    r.do({"key": "ctrl+u"}, {"sleep": 0.2}, {"event": {"ev": "action", "act": "retry-turn", "id": reply}}, {"sleep": 0.8}, {"wait": {"text": "answer 1 here", "idle": 0.7}})
    r.expect(r.requests() > asked and roles(r).count("omp.user") == 2, "retry: %s" % roles(r))
    first = [n for n in r.region("main") if n["p"].get("role") == "omp.user"][0]["id"]
    r.do({"event": {"ev": "action", "act": "rewind-turn", "id": first}}, {"wait": {"node": {"role": "omp.rewind.bar"}, "idle": 0.4}})
    r.expect(r.t.live().mode == "screen", "no rewind page")
    r.do({"key": "escape"}, {"wait": {"surface": "s:1", "idle": 0.4}})
    reply = [n for n in r.region("main") if n["p"].get("role") == "omp.assistant"][0]["id"]
    r.do({"event": {"ev": "action", "act": "fork-turn", "id": reply}}, {"wait": {"text": "Forked into a new session", "idle": 0.5}})
    r.expect(roles(r).count("omp.user") == 1, "fork: %s" % roles(r))
    r.say("say:in the fork", "in the fork")
    r.quit()


@case
def concise():
    """a run of compact blocks stands in one column, which settles with its last block"""
    r = Run("concise", config="setupVersion: 3\ndisplay:\n  toolActivity: concise\n")
    r.ready()
    three = [["bash", {"command": "echo a%d" % i}] for i in range(3)]
    r.say("batch:" + json.dumps(three), "Tool said:")
    runs = [n for n in r.region("main") if n["p"].get("role") == "omp.compact"]
    r.expect(len(runs) == 1 and len(runs[0]["c"]) == 3 and runs[0]["id"] in r.t.live().doc.settled, "runs %s in %s" % (runs, [n["p"] for n in r.region("main")]))
    r.say("say:between", "between")
    r.say("seq:" + json.dumps(three), "Tool said:")
    before = roles(r)
    r.do({"key": "ctrl+o"}, {"wait": {"idle": 0.5}})  # the full cards stand alone again
    r.expect("omp.compact" not in roles(r), "expanded: %s" % roles(r))
    r.do({"key": "ctrl+o"}, {"wait": {"idle": 0.5}})
    r.expect(roles(r) == before, "folded again: %s, before %s" % (roles(r), before))
    r.quit()


@case
def expanded_thinking():
    """expandThinkingBlocks: finished thoughts stay open; the settings page offers it in a Tern terminal, and it applies at once"""
    r = Run("expanded_thinking", config="setupVersion: 3\nexpandThinkingBlocks: true\n")
    r.ready()
    r.say("think:Weigh it.|Done here.", "Done here.", node={"k": "row", "role": "omp.turn.usage"})
    r.expect(r.t.holds({"node": {"k": "section", "role": "omp.thinking", "collapsed": False}}), "the thought was folded")
    r.say("/settings", "Appearance", node={"k": "prefs"})
    r.do({"keys": "expand thinking"}, {"wait": {"text": "Expand Thinking Blocks", "idle": 0.4}}, {"key": "enter"}, {"sleep": 0.4})
    r.do({"key": "escape"}, {"sleep": 0.4}, {"key": "escape"}, {"wait": {"no_node": {"k": "prefs"}}})  # out of the search, then of the window
    r.do({"wait": {"surface": "s:1", "node": {"k": "section", "role": "omp.thinking", "collapsed": True}}})
    r.quit()


@case
def resumed():
    """every fold of a resumed session: it stays as clicked until the whole transcript is folded or opened, a thought beyond that"""
    here = os.path.dirname(HERE)
    session = os.path.join(SCRATCH, "resumed.jsonl")
    work = os.path.join(SCRATCH, "resumed", "work")
    os.makedirs(work, exist_ok=True)
    with open(os.path.join(here, "fixtures/tsp/resumed.session.json")) as f: spec = json.load(f)
    picture = {"type": "image", "mimeType": "image/png", "data": __import__("base64").b64encode(png(32, 16)).decode()}
    spec.append({"entry": {"type": "message", "message": {"role": "user", "timestamp": 1793534400000,
                                                          "content": [{"type": "text", "text": "see [Image #1, 32x16]"}, picture]}}})
    with open(session + ".spec", "w") as f: json.dump(spec, f)
    subprocess.run([sys.executable, "-I", os.path.join(here, "tui/mksession.py"), session + ".spec", work, session], check=True)
    r = Run("resumed", "--resume", session)
    r.do({"wait": {"surface": True, "node": {"role": "omp.compaction"}, "idle": 0.6}})
    nodes = r.t.live().doc.nodes
    inside = lambda n: n["id"].startswith("main/")
    folds = lambda want: [n["id"] for n in nodes.values() if inside(n) and n["p"].get("collapsible") and n["p"].get("role") in FOLDS and bool(n["p"].get("collapsed")) == want]
    FOLDS = ("omp.thinking", "omp.hook", "omp.skill.prompt", "omp.branch", "omp.compaction")
    shut = folds(True)
    r.expect({nodes[i]["p"]["role"] for i in shut} == set(FOLDS), "folded: %s" % [nodes[i]["p"]["role"] for i in shut])
    for i in shut: r.do({"event": {"ev": "toggle", "collapsed": False, "id": i}}, {"sleep": 0.1})
    r.say("say:more", "more")
    r.expect(not r.t.errors, "%s" % r.t.errors[:2])
    r.do({"key": "ctrl+o"}, {"wait": {"idle": 0.6}})
    r.expect(not folds(True), "still folded: %s" % folds(True))
    r.do({"key": "ctrl+o"}, {"wait": {"idle": 0.6}})
    left = folds(False)
    r.expect(folds(True) and [nodes[i]["p"]["role"] for i in left] == ["omp.thinking"], "still open: %s" % left)
    images = [n for n in nodes.values() if n["k"] == "image" and "blob" in n["p"]]
    r.expect([(n["p"]["w"], n["p"]["h"]) for n in images] == [(32, 16)], "the prompt's thumbnail: %s" % images)
    r.quit()


@case
def reports():
    """the release notes of an upgrade, the debug tools' output, a finished background task"""
    r = Run("reports", marker="18.13.0")
    r.ready()
    r.do({"wait": {"node": {"k": "card", "role": "omp.changelog"}, "idle": 0.3}})
    main = r.region("main")
    notes = next(n for n in main if n["p"].get("role") == "omp.changelog")
    nodes = r.t.live().doc.nodes
    r.expect(main.index(notes) == 3 and "releases" in notes["p"]["meta"] and
             [nodes[i]["p"]["head"][0]["t"] for i in notes["c"]] == ["Breaking Changes", "Added", "Changed", "Fixed"] and all(nodes[i]["p"]["collapsed"] for i in notes["c"]),
             "release notes %s" % notes)
    r.do({"paste": "/debug"}, {"wait": {"text": "/debug"}}, {"key": "enter"}, {"wait": {"text": "View: system info", "idle": 0.3}})
    tool = next(n for n in r.inside("dock") if n["k"] == "item" and "View: system info" in json.dumps(n["p"]["label"]))
    r.do({"event": {"ev": "activate", "item": tool["id"], "id": tool["parent"]}}, {"wait": {"text": "System Information", "idle": 0.4}})
    block = r.region("main")[-1]
    kids = [nodes[i] for i in block["c"]] if block["id"] in nodes else []
    r.expect(block["k"] == "col" and [k["p"].get("hidden", False) for k in kids] == [True, False, True], "system info: %s %s" % (block, kids))
    r.quit()


@case
def tools():
    """a running command's output is appended, not sent again; a click folds a card and Ctrl+O all of them"""
    r = Run("tools")
    os.makedirs(r.path("work/src"))
    for name in ("a.txt", "b.txt", "c.txt"):
        with open(r.path("work/src/" + name), "w") as f: f.write("needle %s\n" % name)
    r.ready()
    # what a command prints goes out once, also past the limit of what a card keeps
    rows = 3000
    r.say("bash:for i in $(seq 1 %d); do echo \"row $i %s\"; [ $((i %% 10)) = 0 ] && sleep 0.005; done" % (rows, "." * 50),
          "row %d ." % rows, no_node={"k": "tool", "status": "running"}, node={"k": "tool", "name": "bash", "status": "done"})
    card = r.t.find({"k": "tool", "name": "bash"})[1]["id"]
    ops = [len(json.dumps(op)) for f in r.sent("f") for op in f["ops"] if op[1].startswith(card)]
    r.expect(len(ops) > 60 and sum(ops) < 1.5 * 60 * rows, "%d ops with %d bytes for %d of output" % (len(ops), sum(ops), 60 * rows))

    def fold(collapsed, **node):
        r.do({"event": {"ev": "toggle", "collapsed": collapsed}, "node": node}, {"wait": {"node": dict(node, collapsed=collapsed), "idle": 0.3}})
    r.say("seq:" + json.dumps([["grep", {"pattern": "needle", "path": "src"}]]), "1 more file")
    grep, third = {"k": "tool", "name": "grep"}, {"k": "code", "text": "needle c.txt"}
    r.expect(not r.t.holds({"node": third}), "a folded grep lists every file")
    fold(False, **grep)
    r.expect(r.t.holds({"node": third}) and r.t.holds({"node": {"k": "tool", "name": "bash", "collapsed": True}}), "only grep unfolds")
    fold(True, **grep)
    r.expect(not r.t.holds({"node": third}), "a grep folded again lists every file")
    # Ctrl+O unfolds every card, one folded by hand too
    r.do({"key": "ctrl+o"}, {"wait": {"node": third, "no_node": {"k": "tool", "collapsed": True}}})
    fold(True, k="tool", name="bash")
    r.do({"key": "ctrl+o"}, {"wait": {"no_node": {"k": "tool", "collapsed": False}}})
    r.quit()


@case
def concise_cards():
    """concise tool activity: a call is a line of its own that opens into its card"""
    r = Run("concise_cards", config="setupVersion: 3\ndisplay:\n  toolActivity: concise\n")
    r.ready()
    r.say("bash:echo from-$((40+2)); echo two", "", node={"k": "tool", "name": "bash", "status": "done"})
    output = {"k": "ansi", "text": "from-42\ntwo"}
    r.expect(not r.t.holds({"node": output}), "a concise call shows its output")
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": {"k": "tool", "name": "bash"}}, {"wait": {"node": output, "idle": 0.3}})
    r.do({"event": {"ev": "toggle", "collapsed": True}, "node": {"k": "tool", "name": "bash"}}, {"wait": {"no_node": output, "idle": 0.3}})
    # a run of reads is one block; each opens on its own
    for name in ("a", "b"):
        with open(r.path("work/%s.txt" % name), "w") as f: f.write(name)
    r.say("seq:" + json.dumps([["read", {"path": "a.txt"}], ["read", {"path": "b.txt"}]]), "", no_node={"k": "tool", "status": "running"})
    reads = lambda: [(n["p"]["target"], n["p"]["collapsible"]) for n in r.t.live().doc.nodes.values() if n["p"].get("name") == "read"]
    folded = reads()
    r.expect(len(folded) == 2 and all(c for _, c in folded), "the reads: %s" % folded)
    first = {"k": "tool", "name": "read"}
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": first}, {"wait": {"idle": 0.3}})
    r.expect(sorted(c for _, c in reads()) == [False, True], "one read open: %s" % reads())
    r.quit()


@case
def ask():
    r = Run("ask")
    r.ready()
    q = {"questions": [{"id": "q", "question": "Which one?", "options": [{"label": "Left"}, {"label": "Right"}]}]}
    r.do({"paste": "calls:" + json.dumps([["ask", q]])}, {"key": "enter"}, {"wait": {"text": "Submit"}}, {"sleep": 0.3})
    r.do({"key": "down"}, {"key": "enter"}, {"wait": {"text": "script done", "idle": 0.7}})
    r.quit()


def answers(r):
    """what the model got back from its tools, in order"""
    with open(os.environ["MOCK_LOG"]) as f: mine = [l for l in f if r.path("work") in l and l.endswith("\n")]
    last = json.loads(mine[-1])
    text = lambda c: c if isinstance(c, str) else "".join(p.get("text", "") for p in c)
    return [text(m["content"]) for m in last.get("body", last)["messages"] if m["role"] == "tool"]


def calls(*c): return "calls:" + json.dumps(list(c))


DIALOG = {"role": "omp.dock.dialog"}
FOLDED = {"k": "col", "role": "omp.editor", "folded": True}


def approval_answers(by_keys):
    """each answer, by key or by click: once, for the session, a remembered scope, denied; the draft stays"""
    r = Run("approval_keys" if by_keys else "approval_clicks", config="setupVersion: 3\ntools:\n  approvalMode: always-ask-cached\n")
    r.ready()
    ask = {"role": "omp.approval"}
    choice = lambda n: {"event": {"ev": "select"}, "node": {"role": "omp.approval.choices"}, "item_node": {"role": "omp.approval.choice", "label": [{"t": n}]}}
    long = "\n".join("line %d" % i for i in range(12))
    r.do(*prompt(calls(["bash", {"command": "echo one"}], ["write", {"path": "a/x.txt", "content": long}], ["write", {"path": "a/y.txt", "content": "y"}],
                       ["bash", {"command": "echo two"}], ["bash", {"command": "echo three"}], ["glob", {"pattern": "*.txt", "path": "a"}])))
    r.do({"wait": {"node": FOLDED}})
    r.asks("echo one")
    r.expect(r.t.live().doc.focus is None, "the focus is on %s" % r.t.live().doc.focus)
    r.do({"key": "ctrl+enter"} if by_keys else act("approve", ask))
    r.asks("x.txt")
    # its details: a page down, all of them, back again; the toggle that keeps a grant
    r.do({"key": "ctrl+o"} if by_keys else act("expand", {"role": "omp.approval.bar"}), {"wait": {"text": "line 11", "node": {"role": "omp.btn", "text": "Show less"}}})
    r.do({"key": "pagedown"}, {"sleep": 0.2})
    if by_keys: r.do({"key": "up"}, {"key": "up"}, {"key": "up"}, {"sleep": 0.1})
    label = next(n for n in r.inside("dock") if n["p"].get("role") == "omp.approval.choice")["p"]["label"]
    mark = {"event": {"ev": "select"}, "node": {"role": "omp.approval.choices"}, "item_node": {"role": "omp.approval.choice"}}
    r.expect(label[1]["t"] == "Remember across sessions", "%s" % label)
    r.do({"key": "enter"} if by_keys else mark, {"wait": {"text": "Always Approve Directory"}})
    r.do({"key": "enter"} if by_keys else mark, {"wait": {"no_text": "Always Approve Directory"}})
    folder = next(n for n in r.inside("dock") if n["p"].get("role") == "omp.approval.choice" and n["p"]["label"][0]["t"].startswith("Approve Directory"))
    r.do(*([{"key": "down"}, {"key": "enter"}] if by_keys else [choice(folder["p"]["label"][0]["t"])]))  # y.txt is in it: not asked for
    r.asks("echo two")
    if not by_keys:  # the composer takes the keys and gives them back
        r.do({"event": {"ev": "focus"}, "node": FIELD}, {"wait": {"no_node": FOLDED, "node": ask}}, {"keys": "a draft"}, {"wait": {"node": dict(FIELD, text="a draft")}})
        r.expect(r.t.live().doc.focus == r.t.find(FIELD)[1]["id"], "the field did not get the keys")
    else: r.do({"keys": "a draft"}, {"wait": {"node": dict(FIELD, text="a draft"), "text": "Enter denies and sends your message"}}, {"key": "up"}, {"wait": {"no_text": "Enter denies"}})
    r.do({"key": "escape"} if by_keys else act("deny", ask))
    r.asks("echo three")
    r.expect(r.draft() == "a draft", "the draft is %r" % r.draft())
    r.do(*([{"key": "ctrl+u"}, {"key": "up"}, {"key": "enter"}] if by_keys else [choice("Approve bash for this session")]))
    r.do({"wait": {"text": "script done", "no_node": ask}, "timeout": 10}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.expect(r.draft() == ("" if by_keys else "a draft"), "the draft is %r" % r.draft())
    got = answers(r)
    want = ["one", "x.txt", "y.txt", "denied by user: bash", "three", "x.txt"]
    r.expect(len(got) == 6 and all(w in g for w, g in zip(want, got)), "the model got %s" % got)
    r.do({"key": "ctrl+u"}, {"sleep": 0.1})
    r.quit()


@case
def approval_keys(): approval_answers(True)


@case
def approval_clicks(): approval_answers(False)


@case
def approval_steers():
    """a message denies the call and goes first: from under the dialog, and from the composer after a click gave it the keys"""
    r = Run("approval_steers", config="setupVersion: 3\ntools:\n  approvalMode: always-ask\n")
    r.ready()
    ask = {"role": "omp.approval"}
    for n, click in enumerate((False, True)):
        r.do(*prompt("bash:echo never%d" % n))
        r.asks("never%d" % n)
        if click: r.do({"event": {"ev": "focus"}, "node": FIELD}, {"wait": {"no_node": FOLDED}}, {"sleep": 0.1})
        r.do({"paste": "say:rather %d" % n}, {"wait": {"node": dict(FIELD, text="say:rather %d" % n)}}, {"key": "enter"})
        r.do({"wait": {"no_node": ask}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 15})
        r.expect(asked(r).endswith("say:rather %d" % n) and "denied by user" in answers(r)[-1], "%r after %s" % (asked(r), answers(r)))
    r.quit()


FORM = """<form><p>Context</p>
<fieldset><legend>Channel</legend><label><input type="radio" name="channel" value="beta" checked> Beta</label><label><input type="radio" name="channel" value="stable"> Stable</label></fieldset>
<fieldset><legend>Targets</legend><label><input type="checkbox" name="os" value="linux"> Linux</label><label><input type="checkbox" name="os" value="mac" checked> macOS</label></fieldset>
<fieldset><legend>Where</legend><label><input type="radio" name="where" value="here"> Here</label><label><input type="radio" name="where" value="there"> There</label></fieldset>
<label>Region <select name="region"><option value="eu">Europe</option><option value="us">America</option><option value="as">Asia</option></select></label>
<label>Title <input name="title" value="old"></label>
<label>Copies <input type="number" name="n" min="1" max="9"></label>
<label>Day <input type="date" name="day"></label>
<label>Token <input type="password" name="token"></label>
<label>Notes <textarea name="notes"></textarea></label></form>"""
CARD = {"role": "omp.ask.card"}


def form_answers(by_keys):
    """every control of a form answered by keys alone or by Tern's events alone: the model gets the same"""
    r = Run("form_keys" if by_keys else "form_clicks")
    r.ready()
    options = {"role": "omp.ask.options"}
    pick = lambda text, role="option": {"event": {"ev": "select"}, "node": options, "item_node": {"role": "omp.ask." + role, "label": [{"t": text}]}}
    box = lambda: next(n for n in r.inside("dock") if n["k"] in ("editor", "input") and "ask" in n["id"])

    def step(keys, *events):
        r.do(*(s for x in (keys if by_keys else events) for s in (x, {"sleep": 0.12})))

    def typed(text, *keys):
        """types into the open box, by keys or as one edit over all of it"""
        if by_keys: return r.do(*keys, {"keys": text}, {"sleep": 0.15})
        n = box()
        r.do({"event": {"ev": "edit", "from": 0, "to": u16(n["p"]["text"]), "text": text, "cursor": u16(text), "len": u16(n["p"]["text"])}, "node": {"id": n["id"]}}, {"sleep": 0.15})
    r.do(*prompt(calls(["ask", {"html": FORM}])), {"wait": {"node": CARD}}, {"wait": {"node": FOLDED}}, {"sleep": 0.3})
    r.expect(r.t.live().doc.focus is None, "a radio group has no caret")
    step([{"keys": "n"}], {"event": {"ev": "action", "act": "note"}, "node": {"role": "omp.ask.option", "label": [{"t": "Beta"}]}})
    typed("why \U0001F469 not")
    r.expect(r.t.live().doc.focus == box()["id"], "the note has no caret")
    step([{"key": "enter"}], act("save-note", {"role": "omp.ask.note.editor"}))
    r.do({"wait": {"no_node": {"role": "omp.ask.note.editor"}, "text": "why \U0001F469 not"}})
    step([{"key": "down"}, {"key": "enter"}], pick("Stable"), act("open:1", CARD))
    step([{"key": "up"}, {"key": "space"}, {"key": "down"}, {"key": "space"}, {"key": "tab"}], pick("Linux", "check"), pick("macOS", "check"), act("open:2", CARD))
    step([{"key": "down"}, {"key": "down"}], pick("Other\u2026"))
    typed("over e\u0301 there")
    step([{"key": "enter"}, {"key": "right"}, {"key": "right"}, {"key": "enter"}], act("open:3", CARD), pick("Asia"), act("open:4", CARD))
    typed("a n\u00e9w \U0001F469 one", {"key": "ctrl+k"})
    step([{"key": "enter"}], act("open:5", CARD))
    typed("12")
    step([{"key": "enter"}], act("open:6", CARD))
    r.do({"wait": {"node": {"role": "omp.ask.error"}}})
    typed("2026-12-31")
    step([{"key": "enter"}], act("open:7", CARD))
    typed("s\u00e9cret")
    r.expect(box()["p"]["text"] == "\u2022" * 6 and not r.t.holds({"text": "s\u00e9cret"}), "the password shows: %s" % box())
    step([{"key": "enter"}], act("open:8", CARD))
    if by_keys: r.do({"keys": "one"}, {"key": "shift+enter"}, {"keys": "two"}, {"sleep": 0.15})
    else: typed("one\ntwo")
    r.expect(box()["p"]["text"] == "one\ntwo", "the textarea holds %s" % box())
    # the composer keeps its draft under all of it, takes the keys on a click and gives them back
    composer = lambda: next(n for n in r.inside("dock") if n["k"] == "editor" and "ask" not in n["id"])
    r.do({"key": "escape"} if by_keys else {"event": {"ev": "focus"}, "node": {"id": composer()["id"]}}, {"wait": {"no_node": FOLDED}}, {"keys": "/draft"}, {"sleep": 0.2})
    r.expect(composer()["p"]["text"] == "/draft" and r.t.live().doc.focus == composer()["id"], "the composer has %s" % composer())
    r.do({"key": "escape"}, {"sleep": 0.1}) if r.t.find({"k": "overlay"}) else None
    r.do({"key": "shift+tab"} if by_keys else act("open:8", CARD), {"wait": {"node": FOLDED}})
    step([{"key": "enter"}, {"key": "enter"}], act("submit", CARD))
    r.do({"wait": {"text": "script done", "no_node": CARD}, "timeout": 15}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.expect(composer()["p"]["text"] == "/draft" and r.t.live().doc.focus == composer()["id"], "after it the composer has %s" % composer())
    got = answers(r)[-1]
    data = json.loads(got[got.index("{"):got.rindex("}") + 1])
    want = {"channel": "stable", "os": ["linux"], "where": "over e\u0301 there", "region": "as", "title": "a n\u00e9w \U0001F469 one", "n": 12, "day": "2026-12-31",
            "token": "s\u00e9cret", "notes": "one\ntwo"}
    r.expect(data == want and "why \U0001F469 not" in got and "not chosen" in got, "the model got %s" % got)
    r.do({"key": "ctrl+u"}, {"sleep": 0.1})
    r.quit()


@case
def form_keys(): form_answers(True)


@case
def form_clicks(): form_answers(False)


@case
def form_ends():
    """a form dismissed by click and by keys, skipped by a message, and events that come after its end"""
    r = Run("form_ends")
    r.ready()
    html = '<form><fieldset><legend>Which</legend><label><input type="radio" name="a" value="1"> One</label><label><input type="radio" name="a" value="2"> Two</label></fieldset></form>'
    ask = prompt(calls(["ask", {"html": html}])) + ({"wait": {"node": CARD}}, {"sleep": 0.3})
    r.do(*ask, act("cancel", CARD), {"key": "down"}, {"key": "enter"}, {"wait": {"no_node": CARD}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.do(*ask, {"key": "escape"}, {"sleep": 0.2}, {"key": "escape"}, {"wait": {"no_node": CARD}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    # a double click answers once, and what is sent to the closed card goes nowhere
    r.do(*ask)
    submit = r.t.find({"role": "omp.btn", "text": "Submit"})[1]["id"]
    r.do(*[{"event": {"ev": "action", "act": "submit"}, "node": {"id": submit}}] * 2, {"wait": {"text": "script done", "no_node": CARD}, "timeout": 10})
    r.do({"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.do(*ask, act("pick:0:1", CARD), {"sleep": 0.1}, {"event": {"ev": "focus"}, "node": {"k": "editor"}}, {"sleep": 0.2}, {"keys": "say:rather this"})
    r.do({"wait": {"node": {"role": "omp.ask.skip"}}}, {"key": "enter"}, {"wait": {"no_node": CARD}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.expect(asked(r).endswith("say:rather this") and '"a": "2"' in answers(r)[-1], "%r after %s" % (asked(r), answers(r)[-1:]))
    r.quit()


@case
def settings_change():
    """a cfg:// change asks over the composer: allowed once by key, denied by click, dismissed; the draft stays and has the keys again"""
    r = Run("settings_change")
    r.ready()
    card = {"role": "omp.overlay.hook-select"}
    change = lambda n: ["write", {"path": "cfg://" + n, "content": "7"}]
    r.do(*prompt(calls(change("retry.maxRetries"), change("task.maxConcurrency"), change("ask.timeout"))),
         {"wait": {"node": card, "text": "retry.maxRetries"}}, {"wait": {"node": FOLDED}}, {"keys": "x"}, {"key": "up"}, {"key": "up"}, {"key": "down"}, {"sleep": 0.2})
    r.expect(r.draft() == "", "a dialog's key went to the draft: %r" % r.draft())
    r.do({"key": "enter"}, {"wait": {"node": card, "text": "change task.maxConcurrency"}})
    r.do({"event": {"ev": "focus"}, "node": FIELD}, {"wait": {"no_node": FOLDED}}, {"keys": "draft"}, {"wait": {"node": dict(FIELD, text="draft")}})
    pick = {"event": {"ev": "select"}, "node": {"role": "omp.hook-select.options"}, "item_node": {"k": "item", "label": [{"t": "Deny"}]}}
    r.do(pick, {"wait": {"text": "change ask.timeout", "node": card}, "timeout": 10}, {"key": "escape"}, {"wait": {"text": "script done", "no_node": card}, "timeout": 15})
    r.expect(r.draft() == "draft" and r.t.live().doc.focus == r.t.find(FIELD)[1]["id"], "afterwards: %s" % r.field())
    got = answers(r)
    r.expect(["set to" in got[0] or "7" in got[0]] + [any(w in g.lower() for w in ("denied", "declined", "not approve")) for g in got[1:]] == [True] * 3, "the model got %s" % got)
    r.do({"key": "ctrl+u"}, {"sleep": 0.1})
    r.quit()


@case
def hook_editor():
    """the multi-line prompt of /tree: typed and edited, its completion by click, cancelled back to the question, sent by button"""
    r = Run("hook_editor", config="setupVersion: 3\nbranchSummary:\n  enabled: true\n")
    with open(r.path("work/notes.txt"), "w") as f: f.write("x\n")
    r.ready()
    r.say("say:first answer", "first answer")
    r.say("say:second answer", "second answer")
    card = {"role": "omp.overlay.hook-editor"}
    custom = ({"wait": {"text": "Summarize branch?"}}, {"sleep": 0.2}, {"key": "down"}, {"key": "down"}, {"key": "enter"}, {"wait": {"node": card}}, {"sleep": 0.2})
    box = lambda: next(n for n in r.inside("dock") if n["k"] == "editor")
    r.do(*prompt("/tree"), {"sleep": 0.8}, {"key": "up"}, {"key": "up"}, {"key": "enter"}, *custom)
    r.expect(r.t.live().doc.focus == box()["id"], "the box has no caret")
    r.do({"keys": "one"}, {"key": "enter"}, {"sleep": 0.1}, act("cancel", card), {"wait": {"no_node": card}}, *custom)
    r.do({"keys": "keep"}, {"key": "enter"}, {"keys": "it @not"}, {"wait": {"node": {"role": "omp.autocomplete"}}})
    r.do({"event": {"ev": "select"}, "node": {"k": "list", "empty": "No items"}, "item_node": {"k": "item"}}, {"wait": {"no_node": {"role": "omp.autocomplete"}}}, {"sleep": 0.2})
    text = box()["p"]["text"]
    r.expect(text == "keep\nit @notes.txt ", "completed to %r" % text)
    r.do({"event": {"ev": "edit", "from": 0, "to": 4, "text": "say it", "cursor": 6, "len": u16(text)}, "node": {"id": box()["id"]}}, {"sleep": 0.2})
    r.expect(box()["p"]["text"] == "say it\nit @notes.txt " and box()["p"]["cursor"] == 6, "edited to %s" % box())
    seen = r.requests()
    r.do(act("submit", card), {"wait": {"no_node": card}}, {"sleep": 1.5})
    with open(os.environ["MOCK_LOG"]) as f: new = f.read().split("\n")[seen:]
    r.expect(any("say it\\nit @notes.txt" in l for l in new), "the summary was asked without the instructions")
    r.do({"key": "ctrl+u"}, {"sleep": 0.3})
    r.quit()


def review(r, typed=""):
    """a plan written and proposed: its sheet, with `typed` in the composer before it opens"""
    plan = "# Retry\n\nWhy \U0001F469 it fails.\n\n## Steps\n\n1. First.\n2. Second.\n\n### Details\n\nMore.\n\n## Risks\n\n- none\n"
    r.do(*prompt(calls(["write", {"path": "local://retry-plan.md", "content": plan}], *([["bash", {"command": "sleep 2"}]] if typed else []), ["bash", {"command": "propose --title retry"}])),
         *([{"wait": {"text": "sleep 2"}}, {"keys": typed}, {"wait": {"node": dict(FIELD, text=typed)}}] if typed else []), {"wait": {"node": SHEET}, "timeout": 20}, {"sleep": 0.3})
    return plan


SHEET = {"k": "overlay", "role": "omp.overlay.planReview", "size": "lg", "head": "Retry"}
DOC = {"role": "omp.plan.doc"}


@case
def plan_review():
    """the plan as a document: sections by key and click, comments, edits, undo; Refine sends the notes, Approve runs it"""
    r = Run("plan_review")
    r.ready()
    r.do(*prompt("/plan"), {"sleep": 1})
    plan = review(r)
    doc = lambda: r.t.find(DOC)[1]["p"]
    shown = lambda: [n["p"]["label"] for n in r.inside("layer") if n["p"].get("role", "").startswith("omp.plan.toc.depth")]
    body = plan[plan.index("\n") + 1:]
    r.expect(doc()["text"] == body and shown() == ["Steps", "Details", "Risks"] and doc()["comments"] == [], "opened as %s" % doc())
    # by key: down to a section, away with it and those under it, and back
    r.do({"key": "down"}, {"key": "up"}, {"sleep": 0.1}, {"key": "d"}, {"sleep": 0.2})
    r.expect(shown() == [] and "## Steps" not in doc()["text"] and "Risks" in doc()["text"], "after d: %s" % doc())
    r.expect(r.t.holds({"node": {"k": "button", "text": "Refine"}}), "a deletion is no feedback")
    r.do({"key": "u"}, {"sleep": 0.2})
    r.expect(doc()["text"] == body and shown() == ["Steps", "Details", "Risks"], "after u: %s" % doc())
    # by click: a jump to each, counted so that the same one is shown again
    toc = lambda text: {"event": {"ev": "select"}, "node": {"role": "omp.plan.toc"}, "item_node": {"k": "item", "label": text}}
    before = doc()["jump"]["n"]
    r.do(toc("Risks"), {"sleep": 0.1}, toc("Risks"), {"sleep": 0.2})
    r.expect(doc()["jump"] == {"heading": 2, "n": before + 2}, "jumped to %s" % doc())
    # an edit of the document reaches the file, a comment on it stays with its words; its offsets count UTF-16
    edited = body.replace("First.", "At first.")
    r.do({"event": {"ev": "change", "text": edited}, "node": DOC}, {"sleep": 0.2})
    at = u16(edited[:edited.index("Second")])
    r.do({"event": {"ev": "comment", "quote": "Second", "at": at, "note": " and third? "}, "node": DOC}, {"sleep": 0.2})
    r.expect([(c["quote"], c["at"], c["note"]) for c in doc()["comments"]] == [("Second", at, "and third?")] and shown() == [], "comments %s" % doc())
    r.do({"event": {"ev": "change", "text": "New.\n" + edited}, "node": DOC}, {"sleep": 0.2})
    r.expect(doc()["comments"][0]["at"] == at + 5, "the comment moved to %s" % doc()["comments"])
    r.do({"event": {"ev": "comment", "comment": doc()["comments"][0]["id"], "note": "and a third?"}, "node": DOC}, {"sleep": 0.2})
    # the notes go to the model, in the draft's place nothing is lost
    r.do({"key": "enter"}, {"wait": {"no_node": SHEET}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 15})
    with open(os.environ["MOCK_LOG"]) as f: sent = [json.loads(l) for l in f if r.path("work") in l]
    r.expect(any('> "Second"\n- and a third?' in json.dumps(q, ensure_ascii=False).replace('\\"', '"').replace("\\n", "\n") for q in sent), "the notes were not sent")
    # another review: cancelled by key, then approved from the menu
    review(r)
    r.do({"key": "escape"}, {"wait": {"no_node": SHEET}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 15})
    review(r)
    r.do({"event": {"ev": "action", "act": "keep"}, "node": {"k": "menu", "title": "Approve options"}}, {"wait": {"no_node": SHEET}, "timeout": 15},
         {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 15})
    with open(os.environ["MOCK_LOG"]) as f: last = [l for l in f if r.path("work") in l][-1]
    r.expect("Plan approved" in last, "the plan does not run: %s" % last[-1500:])
    r.quit()


@case
def plan_save():
    """a copy of the plan: a typed path, the suggested one, no copy; the review stays under it"""
    r = Run("plan_save")
    r.ready()
    r.do(*prompt("/plan"), {"sleep": 1})
    plan = review(r, "a draft")
    box = {"k": "overlay", "role": "omp.overlay.planSave", "anchor": "bottom", "size": "sm", "head": "Save plan"}
    save = act("save", {"k": "button", "text": "Save", "role": "omp.btn"})
    r.do(save, {"wait": {"node": box}}, {"sleep": 0.2})
    field = lambda: next(n for n in r.inside("layer") if n["k"] == "input")
    r.expect(r.t.live().doc.focus == field()["id"], "the path has no caret")
    r.do({"keys": "a.md"}, {"sleep": 0.1}, {"event": {"ev": "edit", "from": 0, "to": 1, "text": "copy", "cursor": 4, "len": 4}, "node": {"k": "input"}}, {"sleep": 0.1})
    r.expect(field()["p"]["text"] == "copy.md", "the path is %s" % field())
    r.do({"key": "enter"}, {"wait": {"no_node": box}}, {"sleep": 0.2})
    with open(r.path("work/copy.md")) as f: r.expect(f.read() == plan, "not the plan")
    r.do({"wait": {"node": {"k": "toast", "tone": "success"}, "text": "Saved plan to "}})
    r.do(save, {"wait": {"node": box}}, {"wait": {"text": "Empty saves to "}}, {"sleep": 0.5}, act("cancel", {"k": "button", "title": "Cancel  esc"}), {"wait": {"no_node": box}})
    r.do(save, {"wait": {"node": box}}, {"sleep": 1.0}, {"key": "enter"}, {"wait": {"no_node": box}}, {"sleep": 0.3})
    r.expect(len([n for n in os.listdir(r.path("work")) if n.endswith(".md")]) == 2, "saved as %s" % os.listdir(r.path("work")))
    r.do({"wait": {"node": SHEET}}, act("cancel", {"k": "button", "text": "Cancel"}), {"wait": {"no_node": SHEET}}, {"keys": " typed"}, {"wait": {"node": dict(FIELD, text="a draft typed")}}, {"key": "ctrl+u"})
    r.quit()


def deck_answers(by_keys):
    """a deck of yes/no cards swiped by keys alone or thrown and clicked: the model gets the same verdicts and notes"""
    r = Run("deck_keys" if by_keys else "deck_clicks")
    r.ready()
    html = "<form><p>Sort them</p><booldeck yes='Fix' no='Ignore'>" + "".join("<card name='c%d'><p>Card %d</p><p>more</p></card>" % (i, i) for i in range(4)) + "</booldeck></form>"
    top = lambda i: {"role": "omp.swipe.card", "id": next(n["id"] for n in r.inside("dock") if n["p"].get("role") == "omp.swipe.card" and n["id"].endswith("k%d" % i))}
    throw = lambda what, i: act(what, top(i))
    on = lambda i: ({"wait": {"node": {"role": "omp.swipe.card", "id": "dock/composer/ask/0/body/deck/k%d" % i}}}, {"sleep": 0.1})
    r.do(*prompt(calls(["ask", {"html": html}])), {"wait": {"node": CARD}}, {"sleep": 0.3})
    r.do({"key": "right"} if by_keys else throw("yes", 0), *on(1))
    r.expect(bool(r.t.find({"role": "omp.swipe.gone"})) == by_keys, "a thrown card flies off by itself, a decided one is sent away")
    r.do({"key": "up"} if by_keys else act("note", CARD), {"wait": {"node": {"k": "editor", "placeholder": "Note on this card"}}}, {"sleep": 0.1})
    box = r.t.find({"k": "editor", "placeholder": "Note on this card"})[1]["id"]
    r.expect(r.t.live().doc.focus == box, "the note has no caret")
    r.do({"keys": "not \U0001F469 now"} if by_keys else {"event": {"ev": "edit", "from": 0, "to": 0, "text": "not \U0001F469 now", "cursor": 10, "len": 0}, "node": {"id": box}}, {"sleep": 0.1})
    # an arrow is the note's while it is open; a click decides and keeps the note
    r.do(*([{"key": "left"}, {"key": "enter"}, {"sleep": 0.1}, {"key": "left"}] if by_keys else [throw("no", 1)]), *on(2))
    if not by_keys: r.do({"event": {"ev": "action", "act": "yes", "id": top(2)["id"].replace("k2", "k1")}}, {"sleep": 0.2})  # thrown before: gone
    r.do({"key": "s"} if by_keys else throw("skip", 2), *on(3))
    r.do(*([{"key": "down"}, {"sleep": 0.1}, {"key": "down"}] if by_keys else [act("go:1", CARD)]), *on(1))
    r.expect(r.t.holds({"text": "Answered "}) and r.t.holds({"text": "\u270e not \U0001F469 now"}), "a revisited card forgot")
    r.do({"key": "h"} if by_keys else throw("no", 1), *on(3), {"key": "y"} if by_keys else act("yes", {"role": "omp.btn", "text": "\u2665"}))
    r.do({"wait": {"text": "That's every card"}}, {"wait": {"text": "2 Fix"}}, {"sleep": 0.1}, {"key": "enter"} if by_keys else act("submit", CARD))
    r.do({"wait": {"text": "script done", "no_node": CARD}, "timeout": 15}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    got = answers(r)[-1]
    r.expect(json.loads(got[got.index("{"):got.index("}") + 1]) == {"c0": True, "c1": False, "c3": True} and "- Card 1: Ignore [c1=false] \u2014 not \U0001F469 now" in got, "the model got %s" % got)
    r.quit()


@case
def deck_keys(): deck_answers(True)


@case
def deck_clicks(): deck_answers(False)


@case
def deck_skipped():
    """a message instead of the rest of a deck: what was swiped goes along; then its countdown sends what there is"""
    r = Run("deck_skipped", config="setupVersion: 3\nask:\n  timeout: 3\n")
    r.ready()
    html = "<form><booldeck><card name='a'><p>A?</p></card><card name='b'><p>B?</p></card></booldeck></form>"
    r.do(*prompt(calls(["ask", {"html": html}])), {"wait": {"node": CARD}}, {"sleep": 0.3}, {"key": "right"}, {"sleep": 0.2}, {"key": "escape"}, {"keys": "say:rather"},
         {"wait": {"node": {"role": "omp.ask.skip"}}}, {"key": "enter"}, {"wait": {"no_node": CARD}}, {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.expect(asked(r).endswith("say:rather") and '"a": true' in answers(r)[-1] and "b" not in answers(r)[-1].split("{")[1], "after %s" % answers(r))
    r.do(*prompt(calls(["ask", {"html": html}])), {"wait": {"node": CARD}}, {"sleep": 0.3}, {"key": "left"}, {"wait": {"no_node": CARD}, "timeout": 10},
         {"wait": {"node": {"role": "omp.composer.send"}}, "timeout": 10})
    r.expect('"a": false' in answers(r)[-1] and "timeout" in answers(r)[-1], "after the time %s" % answers(r)[-1])
    r.quit()


@case
def jobs():
    """the tiles of a wait card: a settled job's shows its output and hides it again, a subagent's opens its chat"""
    r = Run("jobs")
    r.ready()
    tile = lambda title: next((n["id"] for n in r.t.live().doc.nodes.values() if n["p"].get("role") == "omp.job.tile" and '"t": "%s"' % title in
                               json.dumps(r.t.live().doc.tree(n["id"]))), None)
    # the command becomes a background job (a 2 s deadline leaves it a 1 s foreground) and ends the wait; the agent runs on
    r.do({"paste": "calls:" + json.dumps([["bash", {"i": "Nightly build", "command": "sleep 1.7; echo built-$((40+2))", "timeout": 2}],
                                          ["task", {"context": "c", "tasks": [{"name": "Anna", "task": "slow:5:child here"}]}], ["wait", {}]])},
         {"sleep": 0.3}, {"key": "enter"}, {"wait": {"node": {"k": "tool", "name": "wait", "status": "done"}}})
    r.expect(tile("Nightly build") and tile("Anna"), "no tiles: %s" % json.dumps(r.region("main"))[-900:])
    output = {"role": "omp.wait.output"}  # a bash card has a run box too
    r.do({"event": {"ev": "action", "act": "job.output=sleep-1", "id": tile("Nightly build")}}, {"wait": {"node": output}})
    r.expect("built-42" in json.dumps(r.t.find(output)[1]["p"]), "not its output: %s" % (r.t.find(output),))
    r.do({"event": {"ev": "action", "act": "job.output=sleep-1", "id": tile("Nightly build")}}, {"wait": {"no_node": output}})
    r.do({"event": {"ev": "action", "act": "fleet.open=Anna", "id": tile("Anna")}}, {"wait": {"text": "child here", "no_node": {"k": "tool", "name": "wait"}, "idle": 0.3}})
    r.quit()


# ---------- the dock ----------

def dock(r):
    """the roles in the dock, what shows only; a node without one by its kind"""
    return [n["p"].get("role") or n["k"] for n in r.region("dock") if not n["p"].get("hidden")]


def role(of, **more): return {"node": dict({"role": of}, **more)}


def prompt(text, *then): return ({"paste": text}, {"wait": {"text": text.split("\n")[0][:20]}}, {"key": "enter"}, *then)


@case
def dock_working():
    """the working row of a turn: Tern animates it, nothing is sent meanwhile, and Stop stops without the question the key asks"""
    r = Run("dock_working", config="setupVersion: 3\ninput:\n  confirmInterrupt: true\n")
    r.ready()
    idle = r.region("dock")
    r.expect(dock(r) == ["col", "row", "col"] and not idle[2]["c"] and idle[3]["p"] == {"role": "omp.tray", "hub": True, "hidden": True} and idle[4]["p"] == {"transition": "layout"}, "the idle dock: %s" % idle)
    r.do(*prompt("bash:sleep 20; echo never"), {"wait": {"node": {"k": "tool", "status": "running"}}}, {"sleep": 0.8})
    row = {n["k"]: n["p"] for n in r.inside("dock") if n["id"].startswith(idle[2]["id"])}
    r.expect(row["spinner"] == {"style": "starburst", "tone": "accent"} and 0 <= row["elapsed"]["age"] < 3000, "the row %s" % row)
    r.expect(row["shimmer"]["mode"] == "classic" and row["shimmer"]["spans"] == [{"t": "Working…", "s": "muted"}], "its label %s" % row["shimmer"])
    frames = len(r.sent("f"))
    r.do({"sleep": 2.5})
    r.expect(not r.ops(frames), "sent while nothing happened: %s" % json.dumps(r.ops(frames))[:600])
    r.do(act("interrupt", {"role": "omp.working.stop"}), {"wait": {"no_node": {"role": "omp.working"}}, "timeout": 5})
    r.expect("Stop current turn?" not in json.dumps(r.inside("dock")), "Stop asked")
    r.expect(r.region("dock")[2]["id"] == idle[2]["id"], "the status row is another node")
    r.do({"wait": role("omp.hint.retry")})  # the turn died in a call
    r.quit()


@case
def dock_queue():
    """queued messages: a pill each, Edit takes the last one back"""
    r = Run("dock_queue")
    r.ready()
    r.do(*prompt("slow:6:late", {"wait": role("omp.working")}, {"sleep": 0.3}))
    composer = r.region("dock")[-1]
    r.do(*prompt("steer 🚀 one\nand  two", {"wait": role("omp.queue")}))
    r.do({"paste": "after that"}, {"wait": {"text": "after that"}}, {"key": "ctrl+q"}, {"wait": role("omp.queue.icon.follow-up", name="clock")})
    pills = [n["p"]["text"] for n in r.inside("dock") if n["k"] == "text" and n["p"].get("truncate") == "end"]
    r.expect(pills == ["steer 🚀 one ↵ and two", "after that"], "pills %s" % pills)
    r.expect(sum(n["p"].get("role") == "omp.queue.edit" for n in r.inside("dock")) == 1, "more than one Edit")
    r.expect(dock(r)[:3] == ["omp.queue", "col", "omp.hud.activity"], "order %s" % dock(r))
    now = r.region("dock")[-1]
    r.expect(now["id"] == composer["id"] and now["c"] == composer["c"], "the composer is another node: %s %s" % (composer, now))
    r.do(act("queue.edit", {"role": "omp.queue.edit"}), {"wait": {"no_node": {"role": "omp.queue.item", "title": "Steering"}}})
    r.expect("steer" in "".join(plain(l) for l in lines(r, "dock")) or r.t.holds({"node": {"k": "editor"}, "text": "steer"}), "not in the composer")
    r.do(act("queue.edit", {"role": "omp.queue.edit"}), {"wait": {"no_node": {"role": "omp.queue"}}})
    r.do({"key": "ctrl+u"}, {"sleep": 0.2}, {"key": "escape"}, {"wait": {"no_node": {"role": "omp.working"}}}, {"key": "ctrl+c"}, {"sleep": 0.7})
    r.quit()


@case
def dock_retry():
    """a retry waiting out its delay: a ring that empties every half second, and Cancel"""
    r = Run("dock_retry", config="setupVersion: 3\nretry:\n  baseDelayMs: 8000\n")
    r.ready()
    r.do(*prompt("fail:503:busy", {"wait": role("omp.working.label", k="shimmer"), "timeout": 20}, {"wait": {"node": {"k": "meter", "style": "ring"}}, "timeout": 20}))
    label = json.dumps(r.t.find({"role": "omp.working.label"})[1]["p"], ensure_ascii=False)
    r.expect("Retrying · attempt 1 of 10 · 503 busy" in label, "label %s" % label)
    frames = len(r.sent("f"))
    r.do({"sleep": 2.2})
    ops, values = r.ops(frames), [o[2]["value"] for o in r.ops(frames) if o[0] == "set" and "value" in o[2]]
    r.expect(3 <= len(values) <= 5 and values == sorted(values, reverse=True) and len(ops) == len(values), "the countdown %s" % ops)
    r.expect(r.t.holds({"node": {"k": "row", "role": "omp.working.stop", "title": "Cancel  esc"}}), "no Cancel")
    asked = lambda: sum("fail:503:busy" in l for l in open(os.environ["MOCK_LOG"])) if os.environ.get("MOCK_LOG") else 0  # other cases log there too
    before = asked()
    r.do(act("interrupt", {"role": "omp.working.stop"}), {"wait": {"no_node": {"role": "omp.working"}}, "timeout": 5}, {"sleep": 0.5})
    r.expect(asked() == before, "it was sent again")
    r.do({"key": "ctrl+u"}, {"sleep": 0.6})
    r.quit()


@case
def dock_compaction():
    """a compaction holds the row while idle, and has a progress row beside a turn"""
    r = Run("dock_compaction", config="setupVersion: 3\ncompaction:\n  keepRecentTokens: 1\n")
    r.ready()
    r.say("say:first SLOWSUMMARY", "first SLOWSUMMARY", node={"role": "omp.turn.usage"})
    r.say("say:second", "second", no_node={"role": "omp.working"})
    r.do(*prompt("/compact soft", {"wait": role("omp.working")}))
    r.expect(r.t.holds({"text": "Soft compacting…", "node": {"k": "progress"}}), "no bar: %s" % r.inside("dock"))
    frames = len(r.sent("f"))
    r.do({"sleep": 1.2})
    r.expect(not r.ops(frames), "sent while compacting: %s" % r.ops(frames))
    r.do(act("interrupt", {"role": "omp.working.stop"}), {"wait": {"no_node": {"role": "omp.working"}}, "timeout": 5})
    r.do(*prompt("bash:sleep 3; echo beside", {"wait": {"node": {"k": "tool", "status": "running"}}}))
    r.do(*prompt("/handoff", {"wait": role("omp.hud.progress", k="row")}))
    r.expect(r.t.holds({"text": "Handing off in the background (", "node": {"k": "progress", "max": {"w": "18ch"}}}), "no progress row: %s" % r.inside("dock"))
    r.expect(r.t.holds({"node": {"role": "omp.working"}}), "the turn's row went")
    r.do({"wait": {"no_node": {"role": "omp.working"}, "text": "beside"}, "timeout": 25}, {"wait": {"no_node": {"role": "omp.hud.progress"}}, "timeout": 10})
    r.quit()


@case
def compaction_keeps_rows():
    """a compaction takes the older rows away and leaves the kept ones as Tern holds them"""
    r = Run("compaction_keeps_rows", config="setupVersion: 3\ncompaction:\n  keepRecentTokens: 60\n")
    r.ready()
    for i in range(5): r.say("say:" + "turn%d " % i * 12, "turn%d" % i, no_node={"role": "omp.working"})
    def turns():
        named = [(re.search(r"turn\d", json.dumps(r.t.live().doc.tree(n["id"]))), n) for n in r.region("main")]
        return {m.group(0) + n["p"].get("role", ""): n["id"] for m, n in named if m and n["p"].get("role") != "omp.compaction"}
    before = turns()
    frames = len(r.sent("f"))
    r.do(*prompt("/compact soft", {"wait": {"node": {"role": "omp.compaction"}, "no_node": {"role": "omp.working"}, "idle": 0.7}, "timeout": 20}))
    after = turns()
    r.expect(0 < len(after) < len(before) and all(before[k] == i for k, i in after.items()), "rows %s, before %s" % (after, before))
    again = [o[1] for o in r.ops(frames) if o[0] in ("add", "del") and o[1] in after.values()]
    r.expect(not again, "sent again: %s" % again)
    r.quit()


@case
def dock_jobs():
    """background jobs: a line each, sent again only when its output or the lines change; cancelling one and opening the list"""
    r = Run("dock_jobs")
    r.ready()
    # a message sent while a command runs moves it to the background
    r.do(*prompt("batch:" + json.dumps([["bash", {"i": "Nightly build", "command": "echo one; sleep 5; echo two; sleep 40"}]]),
                 {"wait": {"node": {"k": "tool", "status": "running"}}}, {"sleep": 0.5}))
    r.do(*prompt("go on", {"wait": role("omp.hud.job")}, {"wait": {"text": "Waiting for background job"}}))
    line = {n["p"].get("role"): n["p"] for n in r.inside("dock")}
    r.expect(line["omp.hud.job"]["aria"] == "Nightly build, one" and line["omp.hud.job"]["ref"] == "echo-one" and "omp.hud.job.hook" in line, "the line %s" % line)
    r.expect(dock(r)[-3:] == ["omp.hud.activity", "omp.hud.jobs", "col"], "order %s" % dock(r))
    r.do({"sleep": 0.5})
    frames = len(r.sent("f"))
    r.do({"wait": {"node": {"role": "omp.hud.job", "aria": "Nightly build, two"}}, "timeout": 10}, {"sleep": 1.5})
    sent = [f for f in r.sent("f")[frames:] if any(not str(o[1]).startswith("dock/composer") for o in f["ops"])]
    r.expect(len(sent) == 1, "%d frames for one line of output: %s" % (len(sent), r.ops(frames)))
    r.do(act("jobs.open=echo-one", {"role": "omp.hud.job"}), {"wait": {"node": {"role": "omp.jobs.detail"}}}, {"key": "escape"}, {"wait": {"no_node": {"role": "omp.overlay.jobs"}}})
    r.do(act("jobs.cancel=echo-one", {"role": "omp.hud.job"}), {"wait": {"no_node": {"role": "omp.hud.jobs"}}, "timeout": 10})
    r.quit()


@case
def dock_order():
    """what stands where: the plan beside the working row, an error over it, a shell run at the transcript's end, an ask over the composer"""
    r = Run("dock_order", config="setupVersion: 3\ntodo:\n  reminders: false\n")  # a reminder's turn would take the next prompt along
    r.ready()
    composer = r.region("dock")[-1]["id"]
    todo = ["todo", {"op": "init", "list": [{"phase": "Look", "items": ["Read it", "Fix it"]}, {"phase": "Then", "items": ["Test it"]}]}]
    r.do(*prompt("seq:" + json.dumps([todo, ["bash", {"command": "sleep 4; echo planned"}]]), {"wait": {"node": {"k": "checklist", "role": "omp.hud.todo"}}}))
    plan = r.t.find({"role": "omp.hud.todo"})[1]["p"]
    r.expect(plan["mode"] == "hud" and [p["title"] for p in plan["phases"]] == ["I. Look", "II. Then"] and plan["phases"][0]["items"][0]["status"] == "active", "plan %s" % plan)
    r.do({"wait": {"node": {"k": "tool", "name": "bash", "status": "running"}}}, {"keys": "!echo mine"}, {"key": "enter"}, {"wait": role("omp.pending-run")})
    r.expect("omp.pending-run" in json.dumps(r.t.live().doc.tree(r.region("main")[-1]["id"])), "the shell run is not at the end: %s" % roles(r))
    r.do({"wait": {"text": "Tool said:", "no_node": {"role": "omp.working"}}, "timeout": 20}, {"wait": role("omp.hud.todo")})
    q = {"questions": [{"id": "q", "question": "Which one?", "options": [{"label": "Left"}, {"label": "Right"}]}]}
    r.do(*prompt("calls:" + json.dumps([["ask", q]]), {"wait": {"text": "Submit"}}))
    over = r.t.live().doc.tree(r.region("dock")[-1]["id"])["c"][0]
    r.expect(over["p"] == {"role": "omp.dock.dialog", "motionKey": "ask"} and over["c"][0]["p"]["role"] == "omp.ask.card", "the ask is not over the composer: %s" % over)
    r.do({"key": "down"}, {"key": "enter"}, {"wait": {"text": "script done", "no_node": {"role": "omp.working"}, "idle": 0.5}})
    # a dialog in the composer's place rises over it, in its column; the column stays the same node
    r.do(*prompt("/debug", {"wait": role("omp.dock.dialog", motionKey="dialog")}))
    column = r.region("dock")[-1]
    r.expect(column["id"] == composer and r.t.live().doc.nodes[column["c"][0]]["p"].get("role") == "omp.dock.dialog", "the dialog: %s" % column)
    r.do({"key": "escape"}, {"wait": {"no_node": {"role": "omp.dock.dialog"}}})
    r.expect(r.region("dock")[-1]["id"] == composer, "the composer's column is another node")
    r.expect(not [n for n in r.region("dock") if n["k"] == "rows"], "an empty canvas in the dock")
    r.quit()


@case
def dock_error():
    """an error that no card shows is pinned over the row, with its details, until it is dismissed"""
    r = Run("dock_error", config="setupVersion: 3\nretry:\n  enabled: false\n")
    r.ready()
    r.do(*prompt("dropcall:close:9:echo lost", {"wait": role("omp.errorBanner"), "timeout": 25}))
    button = lambda label: act(label.lower() if label != "Less" else "details", {"k": "button", "role": "omp.btn", "text": label})
    if r.t.holds({"node": {"k": "button", "text": "Details"}}):
        r.do(button("Details"), {"wait": {"node": {"k": "button", "text": "Less"}}}, button("Less"), {"wait": {"node": {"k": "button", "text": "Details"}}})
    r.do(button("Dismiss"), {"wait": {"no_node": {"role": "omp.errorBanner"}}})
    r.quit()


@case
def dock_pills():
    """a Tern without the tray and the job lines counts agents and jobs in a pill, which opens their lists"""
    r = Run("dock_pills", features=[f for f in __import__("mock_tern").FEATURES if f not in ("tray", "jobs")])
    r.ready()
    r.do(*prompt("bash:sleep 40", {"wait": {"node": {"k": "tool", "status": "running"}}}, {"sleep": 0.5}))
    r.do(*prompt("go on", {"wait": role("omp.hud.seg", aria="1 job running")}))
    r.expect(not r.t.holds({"node": {"role": "omp.hud.jobs"}}) and dock(r)[0] == "omp.hud", "dock %s" % dock(r))
    r.do(act("jobs.open", {"role": "omp.hud.seg", "aria": "1 job running"}), {"wait": {"node": {"role": "omp.jobs.detail"}}}, {"key": "escape"}, {"wait": {"no_node": {"role": "omp.overlay.jobs"}}})
    r.quit()


def spawn(*agents):
    """a call that starts these agents in the background: (name, script)"""
    return ["task", {"i": "Working", "context": "A test", "tasks": [{"name": n, "task": t, "solutionSpace": "any"} for n, t in agents]}]


def sleeper(secs, *before): return "seq:" + json.dumps([*before, ["bash", {"command": "sleep %d" % secs}]])


def cards(r): return {n["p"]["ref"]: n for n in r.inside("dock") if n["p"].get("role") == "omp.tray.card"}


def tray(name, value="", **more): return dict({"event": {"ev": "action", "act": name, "value": value}, "node": {"role": "omp.tray"}}, **more)


def card(ref, **more): return {"node": dict({"role": "omp.tray.card", "ref": ref}, **more)}


@case
def tray_cards():
    """fifty agents: a card each, nothing is sent while nothing happens, and what one does touches its own card only"""
    names = ["Agent%02d" % i for i in range(50)]
    r = Run("tray_cards", config="setupVersion: 3\ntask:\n  maxConcurrency: 60\n")
    r.ready()
    r.do(*prompt("batch:" + json.dumps([spawn(*((n, sleeper(30)) for n in names[1:]), (names[0], sleeper(30, ["bash", {"command": "sleep 7"}]))), ["bash", {"command": "sleep 25"}]])))
    r.do({"wait": card(names[49], aria="Agent49, task, running, Bash sleep 30, 1 tool"), "timeout": 30}, {"wait": {"idle": 1}, "timeout": 30})
    seen = cards(r)
    r.expect(sorted(seen) == names and all(n["p"]["status"] == "running" for n in seen.values()), "cards %s" % sorted(seen))
    ids = {ref: n["id"] for ref, n in seen.items()}
    frames = len(r.sent("f"))
    r.do({"sleep": 1.5})
    r.expect(not [o for o in r.ops(frames) if not str(o[1]).startswith("dock/composer")], "sent while nothing happened: %s" % json.dumps(r.ops(frames))[:400])
    r.do({"wait": card(names[0], aria="Agent00, task, running, Bash sleep 30, 2 tools")}, {"sleep": 0.3})
    touched = {str(o[1]) for o in r.ops(frames) if str(o[1]).startswith("dock/") and not str(o[1]).startswith("dock/composer")}
    r.expect(touched and all(t.startswith(ids[names[0]]) for t in touched), "one call touched %s" % sorted(touched)[:8])
    r.expect({ref: n["id"] for ref, n in cards(r).items()} == ids, "cards were replaced")
    r.do({"event": {"ev": "features", "features": [f for f in __import__("mock_tern").FEATURES if f != "tray"]}}, {"wait": {"no_node": {"role": "omp.tray.card"}}, "timeout": 5})
    r.expect("50 agents running" in json.dumps(r.region("dock")[0]) or r.t.holds({"node": {"role": "omp.hud.seg", "aria": "50 agents running"}}), "no pill once the tray is gone")
    r.do({"event": {"ev": "features", "features": __import__("mock_tern").FEATURES}}, {"wait": card(names[3])})
    r.quit()


@case
def tray_acts():
    """every act of a card: look, open, steer, model, stop, retry, dismiss, kill, the hub, the Tape, and the key that goes into the tray"""
    r = Run("tray_acts", config="setupVersion: 3\nretry:\n  enabled: false\n")
    r.ready()
    r.do(*prompt("batch:" + json.dumps([spawn(("Slow", sleeper(60)), ("Broke", "streamerr:invalid request|On it")), ["bash", {"command": "sleep 60"}]])))
    r.do({"wait": card("Broke", status="failed"), "timeout": 30}, {"wait": card("Slow", status="running")}, {"wait": {"text": "sleep 60"}}, {"sleep": 0.5})
    r.do({"key": "alt+a"}, {"wait": {"node": {"role": "omp.tray", "focus": 1}}})
    r.do(tray("tray.peek", "Slow"), {"wait": role("omp.tray.peek", ref="Slow")}, tray("tray.peek", "nobody"), {"wait": {"no_node": {"role": "omp.tray.peek"}}})
    # opening shows the agent's chat; the way back is the composer's
    r.do(tray("tray.open", "Slow"), {"wait": role("omp.composer.agent", text="Slow")}, act("focus:Main", {"role": "omp.composer.exit"}), {"wait": {"no_node": {"role": "omp.composer.agent"}}})
    # Steer addresses the draft, Esc takes the address back and leaves the message
    r.do({"keys": "faster"}, tray("agent.steer", "Slow"), {"wait": role("omp.composer.to", ref="Slow", status="running")})
    r.expect(r.draft().endswith(" task faster"), "the draft %r" % r.draft())  # the chip names the type, as omp's
    r.do({"key": "escape"}, {"wait": {"no_node": {"role": "omp.composer.to"}}})
    r.expect(r.draft() == "faster" and r.t.holds({"node": {"role": "omp.working"}}), "Esc took %r" % r.draft())
    r.do(tray("agent.steer", "Slow"), {"wait": role("omp.composer.to")}, {"key": "enter"}, {"wait": role("omp.fleet.sent", ref="Slow")}, {"wait": {"node": {"k": "editor", "text": ""}}})
    r.do({"wait": {"node": {"k": "text", "text": "faster"}}})
    r.do(tray("tray.model", "Slow"), {"wait": {"node": {"k": "picker", "placeholder": "Search models…"}}}, {"key": "escape"}, {"wait": {"no_node": {"k": "picker"}}})
    r.do(tray("fleet.tape", "on"), {"wait": role("omp.tape.lane", ref="Slow")}, {"key": "escape"}, {"wait": {"no_node": {"role": "omp.overlay.tape"}}})
    r.do(*prompt("/hub", {"wait": role("omp.tape")}, act("fleet.tape", {"role": "omp.tape"}, value="off"), {"wait": {"no_node": {"role": "omp.tape"}}}))
    r.do(tray("tray.thread", "Broke"), {"wait": role("omp.agent.acts")}, act("agent.fold=Broke", {"role": "omp.agent.acts"}), {"wait": {"no_node": {"role": "omp.agent.acts"}}})
    r.do(tray("tray.stop", "Slow"), {"wait": card("Slow", status="stopped"), "timeout": 10}, {"wait": role("omp.fleet.receipt", ref="Slow", status="stopped")})
    r.do(tray("tray.retry", "Broke"), {"sleep": 0.5}, tray("tray.open", "Broke"), {"wait": {"text": "Run your assignment again from the start."}, "timeout": 10})
    r.do(act("focus:Main", {"role": "omp.composer.exit"}), {"wait": {"no_node": {"role": "omp.composer.agent"}}})
    r.do(tray("tray.dismiss_all"), {"wait": {"no_node": {"role": "omp.tray.card", "ref": "Slow"}}}, {"wait": card("done")})
    r.do(tray("tray.kill", "Slow"), tray("agents.open"), {"sleep": 0.5}, {"key": "escape"}, {"sleep": 0.3})
    r.quit()


def pictured(who, words):
    """how many pictures the newest request of agent `who` whose last message holds `words` carries; None: there is none"""
    with open(os.environ["MOCK_LOG"]) as f: log = [json.loads(l) for l in f if l.endswith("\n")]
    for q in reversed([q.get("body") or q for q in log]):  # another case's request may have none
        m = q.get("messages") or [{}]
        last = m[-1].get("content")
        if who in json.dumps(m[:-1]) and isinstance(last, list) and words in json.dumps(last): return sum(p.get("type") == "image_url" for p in last)
    return None


@case
def tray_pictures():
    """a picture goes with an addressed draft and with one sent in an agent's own view; what fails to go comes back whole"""
    r = Run("tray_pictures")
    with open(r.path("work/shot.png"), "wb") as f: f.write(png(300, 200))
    r.ready()
    chip = {"role": "omp.composer.chip", "kind": "image"}
    picture = [{"paste": "./shot.png"}, {"wait": {"node": chip}}, {"sleep": 0.2}]
    gone = {"wait": {"no_node": chip, "node": {"k": "editor", "text": ""}}}

    def arrives(who, words):
        end = time.time() + 10
        while pictured(who, words) is None and time.time() < end: r.t.pump(0.1)
        r.expect(pictured(who, words) == 1, "%s got %s pictures with %r" % (who, pictured(who, words), words))
    r.do(*prompt("batch:" + json.dumps([spawn(("Slow", "slow:6:mark-slow"), ("Quick", "say:mark-quick"))])))
    r.do({"wait": card("Quick", status="done"), "timeout": 30}, {"wait": card("Slow", status="running")})
    # a running agent is steered with it, an idle one starts a turn; a picture alone is a message
    r.do(tray("agent.steer", "Slow"), {"wait": role("omp.composer.to", ref="Slow")}, {"keys": "say:look "}, *picture, {"key": "enter"}, {"wait": role("omp.fleet.sent", ref="Slow")}, gone)
    r.expect(r.t.holds({"node": {"k": "text", "text": "say:look"}}), "the sent row: %s" % r.t.find({"role": "omp.fleet.sent"})[1])
    arrives("mark-slow", "say:look")
    r.do({"keys": "agent://Quick "}, {"wait": role("omp.composer.to", ref="Quick")}, *picture, {"key": "enter"}, {"wait": role("omp.fleet.sent", ref="Quick")}, gone)
    arrives("mark-quick", "[Image #1")
    # one of two is gone: it alone gets the draft back, picture included
    r.do({"keys": "agent://Quick + agent://Nobody say:both "}, *picture, {"key": "enter"}, {"wait": {"text": "Nobody: Agent is no longer available"}}, {"wait": {"node": chip}})
    arrives("mark-quick", "say:both")
    r.expect(re.fullmatch(r"\S+ Nobody say:both \S+ #1 ", r.draft()), "the draft %r" % r.draft())
    r.do({"key": "ctrl+c"}, gone, {"sleep": 1})
    r.do(tray("tray.open", "Quick"), {"wait": role("omp.composer.agent", text="Quick")}, {"keys": "say:here "}, *picture, {"key": "enter"}, gone)
    arrives("mark-quick", "say:here")
    r.do(act("focus:Main", {"role": "omp.composer.exit"}), {"wait": {"no_node": {"role": "omp.composer.agent"}}})
    r.quit()


@case
def tray_receipts():
    """a receipt outlives the session: there after a resume, and never in what the model reads"""
    r = Run("tray_receipts")
    r.ready()
    r.do(*prompt("batch:" + json.dumps([spawn(("Quick", "say:All **good**"))]), {"wait": role("omp.fleet.receipt", ref="Quick"), "timeout": 30}))
    r.do({"wait": {"no_node": {"role": "omp.working"}, "idle": 1}, "timeout": 20})
    r.expect("completed" not in json.dumps([n["p"].get("text") for n in r.inside("layer")]), "a toast beside the receipt")
    r.quit()
    again = Run("tray_receipts", "--continue", again=True)
    again.ready()
    again.expect([n["p"]["aria"].split(" · ")[0] for n in again.inside("main") if n["p"].get("role") == "omp.fleet.receipt"] == ["✓ Quick finished"], "receipts %s" % roles(again))
    before = again.requests()
    again.say("say:and on", "and on")
    log = open(os.environ["MOCK_LOG"]).read().splitlines()[before:]
    again.expect(log and "Quick finished" not in "".join(log), "the model read a receipt")
    again.quit()


@case
def hidden_pane():
    """it does not get the working row's animation, but the session goes on in it"""
    r = Run("hidden_pane")
    r.ready()
    r.do({"paste": "bash:sleep 3; echo unseen"}, {"wait": {"text": "sleep 3"}}, {"key": "enter"}, {"wait": {"text": "Working"}},
         {"event": {"ev": "visible", "visible": False}}, {"sleep": 0.2})
    frames = len(r.sent("f"))
    r.do({"sleep": 2})
    r.expect(len(r.sent("f")) - frames <= 4, "%d frames to a hidden pane" % (len(r.sent("f")) - frames))
    r.do({"wait": {"text": "Tool said: unseen"}}, {"event": {"ev": "visible", "visible": True}}, {"wait": {"idle": 0.7}})
    r.quit()


# ---------- the start ----------

@case
def late_hello():
    """a slow Tern: the surface is open before the reply, which then confirms it"""
    r = Run("late_hello", hello_delay=0.6, da1=False)
    r.ready()
    r.do({"sleep": 1.2})
    r.expect(len(r.sent("o")) == 1 and not r.sent("x"), "opened %s, closed %s" % (r.sent("o"), r.sent("x")))
    r.say("say:hello there", "hello there")
    r.quit()


def cells(r, typed="", opened=False):
    """the cell renderer has the terminal, with what was typed before it did"""
    r.do({"wait": {"output": "╰─"}, "timeout": 10})
    r.expect(bool(r.sent("o")) == opened, "surfaces opened: %s" % r.sent("o"))
    r.do({"sleep": 0.5})
    r.expect(typed in r.text(), "typed keys were lost")
    r.do({"key": "ctrl+u"}, {"keys": "say:in cells"}, {"sleep": 0.2}, {"key": "enter"}, {"sleep": 1})
    r.expect(r.text().count("in cells") >= 2, "no answer")
    r.expect("tsp;" not in r.text() and "\"r\"" not in r.text(), "protocol text on the screen")
    titles = re.findall(r"\x1b\]0;(.*?)\x1b\\", r.t.grid.decode())
    r.expect("π >" in titles[-1] or "π" in titles[-1], "titles %s" % titles)
    r.quit(native=False)


@case
def facts():
    """the composer's facts: they follow the session, a click opens what it names, and nothing is sent while a clock runs"""
    r = Run("facts", config="setupVersion: 3\ncomposer:\n  bar: [mode, path, git, time_spent, cost]\n")
    git = "git -c user.name=t -c user.email=t@t -c init.defaultBranch=main"
    subprocess.run(["sh", "-c", "rm -rf .git && %s init -q && echo a >a && %s add a && %s commit -qm one && echo b >>a" % (git, git, git)],
                   cwd=r.path("work"), check=True, stdin=subprocess.DEVNULL)
    os.makedirs(r.path("work/else where"))
    r.ready()
    model, bar = {"role": "omp.composer.model"}, {"role": "omp.composer.bar"}
    git_fact = {"k": "seg", "role": "omp.composer.fact", "icon": "branch"}
    r.do({"wait": {"node": git_fact, "text": " *1"}})
    # Tern shows the checkout itself, then no longer
    r.do({"event": {"ev": "checkout", "shown": True}}, {"wait": {"no_node": git_fact}}, {"event": {"ev": "checkout", "shown": False}}, {"wait": {"node": git_fact}})
    # the level: the next one, then one picked in Tern's menu
    level = lambda: next(n["p"]["level"] for n in r.t.live().doc.nodes.values() if n["k"] == "effort")
    was = level()
    r.do(act("thinking.cycle", {"k": "effort"}), {"wait": {"idle": 0.3}})
    r.expect(level() != was, "the level is still %s" % was)
    r.do(act("thinking.set", {"k": "effort"}, value="low"), {"wait": {"node": {"k": "effort", "level": "low"}}})
    # what each control opens
    r.do(act("status.model", model), {"wait": {"text": "mock-2", "node": {"k": "picker"}}}, {"key": "escape"}, {"wait": {"no_node": {"k": "picker"}, "idle": 0.3}})
    r.do(act("status.context", {"role": "omp.composer.context"}), {"wait": {"text": "Context \u00b7 mock-1", "idle": 0.3}}, {"key": "escape"}, {"wait": {"no_text": "Context \u00b7 mock-1", "idle": 0.3}})
    r.do(act("status.cost", {"role": "omp.composer.usage"}), {"wait": {"text": "sage", "idle": 0.5}}, {"key": "escape"}, {"wait": {"idle": 0.3}})
    # Tern's clock runs on its own: the bar is not described again for it
    r.do({"paste": "bash:sleep 4; echo slept"}, {"wait": {"idle": 0.4}}, {"key": "enter"}, {"wait": {"node": {"k": "elapsed", "format": "short"}}, "timeout": 10})
    timers = {i for i, n in r.t.live().doc.nodes.items() if n["k"] == "elapsed" and n["p"].get("format") == "short"}
    before = len(r.sent("f"))
    r.do({"sleep": 1.5})
    clocks = [op for f in r.sent("f")[before:] for op in f["ops"] if op[1] in timers]
    r.expect(not clocks, "a running clock was sent again: %s" % clocks[:2])
    r.do({"wait": {"text": "Tool said:", "idle": 1}, "timeout": 20})
    r.expect(any(n["k"] == "elapsed" and n["p"].get("stopped") for n in r.t.live().doc.nodes.values()), "the clock goes on after the turn")
    r.do(act("status.cache", bar), {"wait": {"node": {"role": "omp.overlay.sessionInfo"}, "idle": 0.3}}, {"key": "escape"}, {"wait": {"no_node": {"role": "omp.overlay.sessionInfo"}, "idle": 0.3}})
    r.do(act("status.tree", bar), {"wait": {"node": dict(PICKER, title="Session tree"), "idle": 0.3}}, {"key": "escape"}, GONE)
    # the folder picked on Tern's chip
    r.do(act("session.move", bar, value=r.path("work/else where")), {"wait": {"text": "Moved to", "idle": 0.5}})
    r.quit()


@case
def declined():
    """DA1 without the hello: TERM_PROGRAM=tern was inherited by another terminal, which never sees a surface"""
    r = Run("declined", hello=False)
    r.do({"keys": "early-keys"})
    cells(r, "early-keys")


@case
def hello_after_da1():
    r = Run("hello_after_da1", hello_delay=0.4)
    cells(r)


@case
def unanswered():
    """nothing answers: the surface is given up after a second, and its keys go on"""
    r = Run("unanswered", hello=False, da1=False)
    r.do({"wait": {"surface": True}}, {"keys": "typed-ahead"}, {"wait": {"no_surface": True}, "timeout": 5})
    r.expect(r.sent("x") == [{"id": "s:1", "keep": False}], "closed %s" % r.sent("x"))
    cells(r, "typed-ahead", opened=True)


@case
def other_version():
    r = Run("other_version", version=2)
    cells(r)


@case
def opted_out():
    for name, env in (("PI_TUI_NATIVE", "0"), ("TERN_TSP", "0")):
        r = Run("opted_out", env={name: env})
        r.do({"wait": {"output": "╰─"}, "timeout": 10})
        r.expect(not r.t.messages, "messages with %s=0: %s" % (name, r.t.messages[:2]))
        r.quit(native=False)


@case
def elsewhere():
    """no Tern pane by its environment (ssh): the hello decides, for 300 ms"""
    r = Run("elsewhere", tern=False)
    r.ready()
    r.say("say:over ssh", "over ssh")
    r.quit()
    r = Run("elsewhere", tern=False, hello_delay=0.8, da1=False)
    cells(r)


@case
def identities():
    """other terminals get the query, answer nothing to it and show nothing of it"""
    for env in ({"TERM_PROGRAM": "ghostty"}, {"TERM_PROGRAM": "vscode"}, {"TERM_PROGRAM": "iTerm.app", "TERM": "xterm-256color"},
                {"TERM_PROGRAM": "", "TERM": "xterm-kitty", "KITTY_WINDOW_ID": "1"}, {"TERM_PROGRAM": "", "TERM": "xterm"}):
        r = Run("identities", tern=False, env=env, hello=False, da1=env["TERM_PROGRAM"] != "vscode")
        cells(r)
        r.expect(len(r.sent("q")) == 1, "queries with %s: %s" % (env, r.sent("q")))
    r = Run("identities", tern=False, env={"ZELLIJ": "0"}, hello=False)
    cells(r)
    r.expect(not r.t.messages, "a multiplexer without Tern's option got %s" % r.t.messages[:2])


# ---------- losses ----------

@case
def losses():
    r = Run("losses")
    r.ready()
    for i in range(3): r.say("say:answer %d" % i, "answer %d" % i)
    first = [n["id"] for n in r.region("main") if n["id"] in r.t.live().doc.settled][:2]
    r.do({"evict": first}, {"sleep": 0.2})  # Tern's retention dropped the oldest blocks
    r.say("say:after eviction", "after eviction")
    r.expect(not any(r.t.find({"id": i}) for i in first), "an evicted block came back")
    r.do({"key": "ctrl+o"}, {"sleep": 0.4})  # a change across the transcript: still not
    r.expect(not any(r.t.find({"id": i}) for i in first), "an evicted block came back")
    r.t.lost(r.t.live())  # the surface's anchor row left the scrollback
    r.do({"wait": {"surface": "s:1", "text": "after eviction"}})
    r.do({"lose": 1})  # a frame arrives corrupted: everything is described again
    r.say("say:after a loss", "after a loss")
    r.quit(tolerate=("malformed f body",))


# ---------- handing the terminal over ----------

def ask_system(*argv): return subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, timeout=10).stdout.decode()


def stopped(pid): return ask_system("ps", "-o", "stat=", "-p", str(pid)).strip()[:1] == "T"


def omc_pid(r): return int(ask_system("pgrep", "-P", str(r.t.pid)).split()[0])


@case
def suspend():
    r = Run("suspend")
    r.ready()
    r.say("say:before", "before")
    r.do({"key": "ctrl+z"})
    end = time.time() + 5
    while not stopped(r.t.pid) and time.time() < end: r.t.pump(0.05)
    r.expect(stopped(r.t.pid), "ctrl+z did not stop the program")
    r.t.pump(0.2)
    r.handed_back()
    r.expect(termios.tcgetattr(r.t.fd)[3] & termios.ICANON, "the terminal is still raw")
    os.killpg(r.t.pid, signal.SIGCONT)
    r.do({"wait": {"surface": True, "text": "before", "idle": 0.5}})
    r.say("say:after", "after")
    r.expect(len(r.sent("o")) == 2 and len(r.sent("x")) == 1, "o %s x %s" % (r.sent("o"), r.sent("x")))
    r.quit()


@case
def editor():
    log = os.path.join(SCRATCH, "editor", "editor.log")
    look = os.path.join(SCRATCH, "editor-look.sh")
    with open(look, "w") as f:  # an editor that says it has the terminal, then waits for the test
        f.write('#!/bin/sh\nprintf "editor: $(stty -a | tr " ;" "\\n\\n" | grep icanon)\\r\\n"; sleep 1\nexec "%s/fake_editor.sh" "$1"\n' % HERE)
    os.chmod(look, 0o755)
    r = Run("editor", env={"EDITOR": look, "FAKE_EDITOR_LOG": log})
    r.ready()
    r.do({"keys": "a draft"}, {"wait": {"text": "a draft"}}, {"key": "ctrl+g"}, {"wait": {"output": "editor: icanon"}})
    r.handed_back()
    r.do({"wait": {"surface": True, "text": "edited by fake editor", "idle": 0.5}})
    r.do({"key": "ctrl+u"}, {"key": "ctrl+c"}, {"sleep": 0.2}, {"key": "ctrl+c"})
    r.end(native=False)


def tern_command(name):
    """a stand-in for the `tern` command (fake_tern.sh): its environment, and what it was called with"""
    d = os.path.join(SCRATCH, name + "-tern")
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    env = {"TERN_EXE": os.path.join(HERE, "fake_tern.sh"), "FAKE_TERN": d, "TERN_PANE": "7", "TERN_PANE_SOCKET": os.path.join(d, "no socket")}
    return d, env, lambda: [c.split("\0")[:-1] for c in open(os.path.join(d, "calls")).read().split("\n")[:-1]]


@case
def fork_into_tern():
    """/fork opens this omc, not omp, in a pane or a tab of Tern; what Tern refuses, bare /fork does in place"""
    d, env, calls = tern_command("fork_into_tern")
    sessions = os.path.join(SCRATCH, "it's a \"dir\" $HOME")  # quoted by Tern: a word stays a word
    shutil.rmtree(sessions, ignore_errors=True)
    r = Run("fork_into_tern", "--session-dir", sessions, "--append-system-prompt", "two words", env=env)
    r.ready()
    slash = lambda s: r.do({"paste": s}, {"sleep": 0.3}, {"key": "enter"})
    slash("/fork")
    r.do({"wait": {"text": "Session forked into a new pane", "idle": 0.3}})
    r.expect(len(open(os.path.join(d, "forked.jsonl")).read().splitlines()) >= 2, "an unsaved session was forked")
    r.say("say:hello", "hello")
    r.do(*prompt("bash:sleep 4"), {"wait": {"node": {"k": "tool", "status": "running"}}})
    slash("/fork tab")
    r.do({"wait": {"text": "Session forked into a new tab \u00b7 the running response continues here, not in the fork"}})
    r.expect("hello" in open(os.path.join(d, "forked.jsonl")).read(), "the fork lacks the conversation")
    pane, tab = calls()
    work = os.path.realpath(r.path("work"))
    r.expect(pane[:6] == ["split", "7", "right", "--cwd", work, "--"] and tab[:5] == ["new", "tab", "--cwd", work, "--"], "calls %s" % calls())
    for words in (pane[6:], tab[5:]):
        r.expect(words[0] == "env" and "OMC_CODING_AGENT_DIR=" + r.path("agent") in words, "the setup is lost: %s" % words)
        r.expect(os.path.realpath(OMC) in words and "omp" not in [os.path.basename(w) for w in words], "another program: %s" % words)
        r.expect(words[words.index("--append-system-prompt") + 1] == "two words" and "--model" in words, "flags: %s" % words)
        r.expect(words[-2] == "--fork" and words[-1].startswith(sessions) and os.path.isfile(words[-1]), "the file: %s" % words)
    r.do({"wait": {"idle": 1, "no_node": {"role": "omp.working"}}, "timeout": 20})
    with open(os.path.join(d, "refuse"), "w") as f: f.write("tern split: a picture in picture does not split\n")
    slash("/fork pane")
    r.do({"wait": {"text": "Tern could not open the fork: tern split: a picture in picture does not split"}})
    slash("/fork")
    r.do({"wait": {"text": "return to original"}})
    r.quit()


@case
def fork_hangs():
    """a `tern` that never answers: the UI goes on, Esc and Ctrl+C do what they always do, and after 10 s it is told; nothing else is forked"""
    d, env, calls = tern_command("fork_hangs")
    open(os.path.join(d, "hang"), "w").close()
    r = Run("fork_hangs", env=env)
    r.ready()
    r.say("say:hello", "hello")
    r.do(*prompt("bash:sleep 60"), {"wait": {"node": {"k": "tool", "status": "running"}}})
    r.do({"paste": "/fork"}, {"sleep": 0.3}, {"key": "enter"})
    end, start = time.time() + 5, time.time()
    while not os.path.exists(os.path.join(d, "calls")) and time.time() < end: r.t.pump(0.05)
    r.expect(calls()[0][0] == "split", "`tern` was not called")
    r.do({"keys": "typed"}, {"wait": {"node": {"k": "editor", "text": "typed"}}, "timeout": 2})
    r.do({"key": "ctrl+c"}, {"wait": {"node": {"k": "editor", "text": ""}}, "timeout": 2})
    r.do({"key": "escape"}, {"wait": {"no_node": {"role": "omp.working"}}, "timeout": 3})  # the turn ends, the fork does not
    r.say("say:meanwhile", "meanwhile")
    r.expect(time.time() - start < 9, "that took %.1f s" % (time.time() - start))
    r.do({"wait": {"text": "Tern did not confirm the fork: Tern fork timed out after 10000ms"}, "timeout": 14})
    r.expect(9.5 < time.time() - start < 14, "told after %.1f s" % (time.time() - start))
    r.expect(not r.t.holds({"text": "return to original"}) and len(calls()) == 1, "forked in place as well")
    r.do({"paste": "/fork tab"}, {"sleep": 0.3}, {"key": "enter"}, {"sleep": 0.5})
    start = time.time()
    r.quit()  # does not wait for it
    r.expect(time.time() - start < 5, "the quit took %.1f s" % (time.time() - start))
    shutil.rmtree(d)  # lets the stand-in go


@case
def fork_refused():
    """what Tern refuses while a turn runs: `/fork pane` leaves the turn alone, bare /fork ends it and forks in place"""
    d, env, calls = tern_command("fork_refused")
    with open(os.path.join(d, "refuse"), "w") as f: f.write("no\n")
    r = Run("fork_refused", env=env)
    r.ready()
    r.say("say:hello", "hello")
    r.do(*prompt("bash:sleep 60"), {"wait": {"node": {"k": "tool", "status": "running"}}})
    r.do({"paste": "/fork pane"}, {"sleep": 0.3}, {"key": "enter"}, {"wait": {"text": "Tern could not open the fork: no"}})
    r.expect(r.t.holds({"node": {"role": "omp.working"}}), "the turn was ended")
    r.do({"paste": "/fork"}, {"sleep": 0.3}, {"key": "enter"}, {"wait": {"text": "return to original"}, "timeout": 5}, {"wait": {"no_node": {"role": "omp.working"}}})
    r.quit()


@case
def paste_in_editor():
    """the pen of a pasted text opens it in a file block of Tern: each save lands in the draft, in that paste only"""
    d, env, calls = tern_command("paste_in_editor")
    r = Run("paste_in_editor", env=env)
    r.ready()
    text = "\n".join("line %d" % i for i in range(20))
    pen = {"k": "button", "title": "Edit in editor"}
    r.do({"paste": text}, {"wait": {"node": {"role": "omp.composer.chip"}}}, {"event": {"ev": "action", "act": "preview"}, "node": {"role": "omp.composer.chip"}},
         {"wait": {"node": pen}}, {"event": {"ev": "action", "act": "open-editor"}, "node": pen})
    r.do({"wait": {"node": {"k": "doc", "text": "saved once"}}}, {"wait": {"node": dict(pen, disabled="Open in an editor")}})
    call = calls()[0]
    r.expect(call[:4] == ["open", "--wait", "--split", "right"] and call[4].endswith(".txt") and len(call) == 5, "called %s" % call)
    r.expect(open(os.path.join(d, "opened")).read() == text, "opened with another text")
    r.do({"event": {"ev": "action", "act": "close"}, "node": {"role": "omp.composer.chipPreview"}}, {"sleep": 0.3}, {"keys": " say:sent"}, {"key": "enter"})
    r.do({"wait": {"idle": 1, "no_node": {"role": "omp.working"}}, "timeout": 20})
    r.do({"paste": text}, {"wait": {"node": {"role": "omp.composer.chip"}, "idle": 0.3}})  # the next draft's first paste has the same label
    open(os.path.join(d, "close"), "w").close()
    r.do({"sleep": 1})
    r.expect("saved twice" not in json.dumps(r.t.find({"role": "omp.composer.chip"})[1]), "a save landed in another draft")
    r.expect(not os.path.exists(call[4]), "the edited file was left behind")
    r.do({"key": "ctrl+u"}, {"key": "ctrl+c"}, {"sleep": 0.2}, {"key": "ctrl+c"})
    r.end(native=False)


# ---------- woken, resumed, set up ----------

TOKEN = "native-token-of-no-terminal"


def reported(r, since=0):
    """what the terminal was told beside the surface: (code, text) from report `since` on"""
    out = []
    for _, seq in r.t.reports[since:]:
        code, _, rest = seq[2:].partition(";")
        out.append((code, rest.rstrip("\x07\x1b\\")))
    return out


def standing(r):
    """what the terminal knows of the session after all reports: (the command that brings it back, its directory, its file). A file without
    a command must never stand: Tern would start `omp --resume` on it"""
    argv = cwd = file = None
    plain = lambda s: base64.b64decode(s).decode()
    for code, text in reported(r):
        if code == "7577":
            body, _, mac = text.partition(":mac=")
            r.expect(mac == hashlib.sha256((body + ":" + TOKEN).encode()).hexdigest(), "the signature of %s" % text)
            f = dict(x.split("=", 1) for x in body.split(":"))
            argv, cwd = (None, None) if "clear" in f else ([plain(w) for w in f["argv"].split(",")], plain(f["cwd"]))
        elif code == "1337" and text.startswith("SetUserVar="):  # iTerm is asked for other things with it
            name, _, value = text[len("SetUserVar="):].partition("=")
            r.expect(name == "omp_session_file", "a variable %s" % name)
            file = plain(value) if value else None
            r.expect(not file or argv, "the session file went out without a resume record")
    r.expect(not file or argv, "the session file outlived the resume record")
    return argv, cwd, file


def told(r):
    """the reports among OSC 7577, 1337, 7 and 9;4 (progress; other OSC 9 are notifications)"""
    return {c for c, t in reported(r) if c in ("7577", "7") or c == "1337" and t.startswith("SetUserVar=") or c == "9" and t.startswith("4;")}


@case
def resume_record():
    """the reported command brings the session back: this very omc by its full path, however it was started and whatever the names hold"""
    odd = "it's a \"dir\" $HOME `x` Gr\u00f6\u00dfe \u65e5\u672c"
    full = os.path.join(SCRATCH, "resume_record-bin", odd, "omc")
    shutil.rmtree(os.path.dirname(os.path.dirname(full)), ignore_errors=True)
    os.makedirs(os.path.dirname(full))
    try: os.link(os.path.realpath(OMC), full)
    except OSError: shutil.copy(OMC, full)
    name = os.path.join("resume_record", odd)
    work = os.path.join(SCRATCH, name, "work")
    for program, path in ((full, None), (os.path.relpath(full, work), None), ("omc", os.path.dirname(full))):
        env = {"OSC7577_TOKEN": TOKEN}
        if path: env["PATH"] = path + ":" + os.environ["PATH"]
        r = Run(name, "--append-system-prompt", odd, env=env, program=program)
        r.ready()
        argv, cwd, file = standing(r)
        r.expect(argv == [full, "--append-system-prompt", odd] and cwd == os.path.realpath(work), "at the start, called as %s: %s in %s" % (program, argv, cwd))
        r.say("say:kept words", "kept words")
        argv, cwd, file = standing(r)
        r.expect(file and os.path.isfile(file) and argv == [full, "--restore", file, "--append-system-prompt", odd], "called as %s: %s, file %s" % (program, argv, file))
        os.kill(omc_pid(r), signal.SIGHUP)  # the terminal goes away
        r.end(rc=r"\d+", native=False)
        r.expect(standing(r) == (argv, cwd, file), "a killed omc took its record back: %s" % (standing(r),))
        r = Run(name, *argv[1:], env={"OSC7577_TOKEN": TOKEN}, program=argv[0], again=True)
        r.do({"wait": {"text": "kept words"}})
        r.ready()
        r.expect(standing(r) == (argv, cwd, file), "brought back with another record: %s" % (standing(r),))
        r.quit()
        r.expect(standing(r) == (None, None, None), "after a quit: %s" % (standing(r),))


@case
def unsaid_record():
    """a command too long for a record: none goes out, one that stood is taken back, and the session file goes with it"""
    r = Run("unsaid_record", "--append-system-prompt", "x" * 3000, env={"OSC7577_TOKEN": TOKEN})
    r.ready()
    r.say("say:hello", "hello")
    r.expect(told(r) == {"7", "9"}, "told %s" % told(r))
    r.quit()
    pad = 0
    for _ in range(2):  # the second time as long as goes, so that a longer directory is too much
        r = Run("unsaid_record", "--append-system-prompt", "x" * pad, env={"OSC7577_TOKEN": TOKEN})
        r.ready()
        r.say("say:hello", "hello")
        before = standing(r)
        if not pad: r.quit()
        pad = (1950 - max(len(q) for _, q in r.t.reports if q.startswith("\x1b]7577;"))) * 3 // 4
    far = r.path("work/" + "d" * 120)
    os.makedirs(far)
    for to, there in ((far, False), (r.path("work"), True)):
        r.do({"paste": "/move " + to}, {"sleep": 0.3}, {"key": "enter"}, {"wait": {"text": "Moved to"}}, {"wait": {"idle": 1}})
        argv, cwd, file = standing(r)
        r.expect(bool(argv) == there and bool(file) == there, "moved to %s: %s %s" % (to[-20:], argv, file))
    r.expect(before[0] and cwd == before[1], "back in %s, from %s" % (cwd, before[1]))
    r.quit()


@case
def reports_elsewhere():
    """each report only where omp sends it: Tern gets all, another terminal the record it asked for and the progress it was set to show"""
    token, bar = {"OSC7577_TOKEN": TOKEN}, "setupVersion: 3\nterminal:\n  showProgress: true\n"
    tmux = {"TERM": "tmux-256color", "TERM_PROGRAM": "tmux", "TMUX": "/nowhere/tmux,1,0", "TMUX_PANE": "%0"}
    for env, config, want in (({}, "setupVersion: 3\n", set()), (token, "setupVersion: 3\n", {"7577"}), ({}, bar, {"9"}), (tmux, "setupVersion: 3\n", set())):
        r = Run("reports_elsewhere", tern=False, hello=False, env=env, config=config)
        cells(r)
        r.expect(told(r) == want, "with %s and %s: told %s" % (env, config, told(r)))
    r = Run("reports_elsewhere", tern=False, env=token)  # Tern at the other end of an ssh connection: drawn natively, yet omp's reports go by the environment
    r.ready()
    r.say("say:over ssh", "over ssh")
    r.expect(told(r) == {"7577"}, "over ssh: told %s" % told(r))
    r.quit()
    r = Run("reports_elsewhere", "-p", "say:printed", env=token)
    r.end(native=False)
    r.expect("printed" in r.text() and not told(r), "print mode: told %s" % told(r))


@case
def terminal_reports():
    """the session file only beside a resume record; an empty session keeps the launch command; a wake-up signs a new record"""
    r = Run("terminal_reports")  # a terminal that brings nothing back would start `omp --resume` from the session file
    r.ready()
    r.say("say:hello", "hello")
    seen = [c for c, _ in reported(r)]
    r.expect("7577" not in seen and "1337" not in seen and "7" in seen and "9" in seen, "without a token: %s" % seen)
    r.quit()
    r = Run("terminal_reports", env={"OSC7577_TOKEN": TOKEN})
    r.ready()
    r.say("bash:echo \"token=[$OSC7577_TOKEN]\"", "token=[]")
    n = len(r.t.reports)
    r.do({"paste": "/new"}, {"sleep": 0.3}, {"key": "enter"}, {"wait": {"idle": 1}})
    after = [(c, "restore" if base64.b64encode(b"--restore").decode() in t else t[:30]) for c, t in reported(r, n)]
    r.expect([c for c, _ in after] == ["7577", "1337", "7501"] and after[0][1] != "restore" and after[2][1].startswith("state=idle"), "/new: %s" % after)
    n = len(r.t.reports)
    r.do({"key": "ctrl+z"})
    end = time.time() + 5
    while not stopped(r.t.pid) and time.time() < end: r.t.pump(0.05)
    os.killpg(r.t.pid, signal.SIGCONT)
    r.do({"wait": {"surface": True, "idle": 1}})
    again = [c for c, _ in reported(r, n)]
    r.expect("7577" in again and "1337" not in again, "after a stop: %s" % again)
    r.quit()
    r = Run("terminal_reports", tern=False, hello=False, env={"OSC7577_TOKEN": TOKEN})  # any terminal may ask for the record, the rest is Tern's
    cells(r)
    seen = [c for c, _ in reported(r)]
    r.expect("7577" in seen and not {"1337", "7", "9"} & set(seen), "outside Tern: %s" % seen)


@case
def hibernation():
    r = Run("hibernation")
    r.ready()
    r.say("say:frozen words", "frozen words")
    r.quit()
    r = Run("hibernation", "--continue", env={"TERN_HIBERNATE_RESUME": "1"}, again=True)
    r.ready()
    r.expect("frozen words" in json.dumps(r.sent("f")[0]), "the first frame lacks the transcript")
    r.say("bash:echo \"woke=[$TERN_HIBERNATE_RESUME]\"", "woke=[]")
    r.quit()


@case
def picker():
    r = Run("picker")
    r.ready()
    r.say("say:to be resumed", "to be resumed")
    r.quit()
    r = Run("picker", "--resume", env={"TERN_HIBERNATE_RESUME": "1"}, again=True)  # a picker must show, woken or not
    r.do({"wait": {"text": "to be resumed", "idle": 0.4}, "timeout": 8})
    r.expect(r.t.live().mode == "screen", "the picker is no page")
    r.do({"key": "enter"}, {"wait": {"surface": "s:1", "text": "Session resumed", "idle": 0.4}})
    r.expect(r.t.live().mode == "inline", "the picker stayed")
    r.quit()
    r = Run("picker", "--resume", again=True)
    r.do({"wait": {"text": "to be resumed", "idle": 0.4}}, {"key": "escape"})
    r.do({"wait": {"output": "No session selected"}})
    r.end(native=False)


@case
def setup():
    r = Run("setup", config="")
    r.do({"wait": {"surface": True, "idle": 0.1}}, {"sleep": 0.5})
    r.expect(r.t.live().mode == "screen", "the wizard is no page")
    for _ in range(12):  # the splash, then the scenes that are asked in Tern, too: sign in and the model
        if r.t.live() and r.t.live().mode == "inline": break
        r.do({"key": "escape"}, {"sleep": 0.7})
    seen = json.dumps(r.sent("f"), ensure_ascii=False)
    r.expect("Sign in to your providers" in seen and "Choose glyph mode" not in seen and "Pick a theme" not in seen, "the wrong scenes")
    r.ready()
    with open(r.path("agent/config.yml")) as f: r.expect("setupVersion" in f.read(), "setup is not recorded")
    r.quit()


# ---------- ways out ----------

@case
def signals():
    for sig, rc in (("TERM", 143), ("HUP", 129)):
        r = Run("signals")
        r.ready()
        os.kill(omc_pid(r), getattr(signal, "SIG" + sig))
        r.end(rc=r"\d+", native=False)


@case
def crash():
    r = Run("crash")
    r.ready()
    r.say("say:kept words", "kept words")
    r.do({"key": "escape"}, {"sleep": 0.05}, {"key": "escape"}, {"wait": {"node": {"role": "omp.rewind.bar"}, "idle": 0.3}})  # both surfaces are open
    os.kill(omc_pid(r), signal.SIGSEGV)
    r.end(rc=r"\d+", native=False)
    r.expect([x["id"] for x in r.sent("x")][-2:] == [r.sent("o")[1]["id"], "s:1"], "closed %s" % r.sent("x"))
    r = Run("crash", env={"OSC7577_TOKEN": TOKEN})  # in a turn: no progress stays, but what brings the session back does
    r.ready()
    r.say("say:kept words", "kept words")
    r.do(*prompt("bash:sleep 30"), {"wait": {"node": {"k": "tool", "status": "running"}}})
    stood = standing(r)
    os.kill(omc_pid(r), signal.SIGSEGV)
    r.end(rc=r"\d+", native=False)
    r.expect(stood[0] and stood[2] and standing(r) == stood, "a crash took the record back: %s" % (standing(r),))
    progress = [t for c, t in reported(r) if c == "9" and t.startswith("4;")]
    r.expect(progress[-2:] == ["4;3", "4;0;"], "the progress %s" % progress)


@case
def restart():
    r = Run("restart")
    r.ready()
    r.say("say:kept words", "kept words")
    r.do({"paste": "/restart"}, {"sleep": 0.2}, {"key": "enter"})
    r.do({"wait": {"no_surface": True}})
    r.ready()
    r.do({"wait": {"text": "kept words"}})
    r.quit()


@case
def pause():
    """the first sheet that is omp's own: its size and anchor, Resume by click and by key, the draft and the focus after it"""
    r = Run("pause")
    r.ready()
    r.do({"keys": "a draft"}, {"wait": {"node": {"k": "editor", "text": "a draft"}}})
    sheet = {"k": "overlay", "role": "omp.overlay.pause", "anchor": "center", "size": "md", "modal": True, "head": "Paused"}
    for leave in (act("resume", {"role": "omp.btn"}), {"key": "enter"}, {"key": "escape"}):
        r.do({"key": "ctrl+u"}, {"paste": "/pause"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": sheet, "idle": 0.3}})
        r.expect(r.t.live().mode == "inline" and not r.t.holds({"node": {"k": "rows"}}), "not a sheet of nodes: %s" % r.t.live().dump())
        frames = len(r.sent("f"))
        r.do({"sleep": 1.3})
        r.expect(len(r.sent("f")) == frames, "the clock is Tern's: %s" % r.sent("f")[frames:])
        r.do(leave, {"wait": {"no_node": {"k": "overlay"}, "idle": 0.3}})
        r.do({"keys": "typed"}, {"wait": {"node": {"k": "editor", "text": "typed"}}})
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


PICKER = {"k": "picker"}
GONE = {"wait": {"no_node": PICKER, "idle": 0.3}}


def picker_of(r):
    found = r.t.find(PICKER)
    r.expect(found, "no picker")
    return found[1]["p"]


def listed(r):
    """the rows a filter leaves"""
    p = picker_of(r)
    return p["items"] if p.get("order") is None else [x for x in p["order"] if isinstance(x, str)]


def click(item, what="activate"): return {"event": {"ev": what, "item": item}, "node": PICKER}


def model_fact(r, part):
    """the model button in the prompt's bar: its `name` or `effort`"""
    found = r.t.find({"id": "dock/composer/composer/bar/model/" + part})
    return json.dumps(found and found[1]["p"])


def typed(r, text="typed"):
    """the prompt has the keys again: what is typed lands behind its draft"""
    before = r.draft()
    r.do({"keys": text}, {"wait": {"node": dict(FIELD, text=before + text)}}, *[{"key": "backspace"}] * len(text), {"wait": {"node": dict(FIELD, text=before)}})


def command(r, text, node=None):
    r.do({"key": "ctrl+u"}, {"paste": text}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": node or PICKER, "idle": 0.4}, "timeout": 20})


@case
def selectors():
    """the small sheets: a click picks, keys move and filter, Escape and Close leave; then the prompt has the keys and its draft"""
    r = with_catalog("selectors", args=["--model", "alpha-lab/alpha-large-2"])
    r.ready()
    effort = lambda: model_fact(r, "effort")
    command(r, "/effort")
    r.do(click("low", "select"), {"wait": {"node": dict(PICKER, selected="low")}}, act("close", PICKER), GONE)
    typed(r)
    command(r, "/effort")
    r.do(click("low"), GONE)
    r.expect('"level": "low"' in effort(), "the click set no level: %s" % effort())
    command(r, "/effort")
    r.do({"key": "up"}, {"key": "enter"}, GONE)
    r.expect('"level": "low"' not in effort(), "Enter set no level: %s" % effort())
    command(r, "/effort")
    r.do({"event": {"ev": "focus"}, "node": FIELD}, GONE)  # a click beside it
    typed(r)
    r.quit()

    r = Run("selectors")
    r.ready()
    os.makedirs(r.path("work/alpha"))
    command(r, "/login")
    all_of = len(listed(r))
    r.do({"keys": "openro"}, {"wait": {"node": dict(PICKER, query="openro")}})
    r.expect(0 < len(listed(r)) < all_of, "the filter left %d of %d" % (len(listed(r)), all_of))
    r.do({"key": "escape"}, {"wait": {"idle": 0.3}}, *[{"key": "escape"}] * r.t.holds({"node": PICKER}), GONE)
    typed(r)

    r.say("say:first words", "first words")
    r.say("say:other words", "other words")
    r.do({"keys": "kept "}, {"key": "ctrl+r"}, {"wait": {"node": PICKER, "idle": 0.5}}, {"keys": "first"}, {"wait": {"node": dict(PICKER, query="first"), "idle": 0.4}})
    items = picker_of(r)["items"]
    r.expect(len(items) == 1, "found %s" % items)
    r.do({"key": "escape"}, {"wait": {"idle": 0.3}}, *[{"key": "escape"}] * r.t.holds({"node": PICKER}), GONE)
    r.expect(r.draft() == "kept ", "the draft is %r" % r.draft())
    r.do({"key": "ctrl+r"}, {"wait": {"node": PICKER, "idle": 0.5}}, click(items[0]["id"]), GONE)
    r.expect(r.draft() == "say:first words", "the click left %r" % r.draft())

    move = {"role": "omp.dialog.move"}
    command(r, "/move", move)
    field = {"k": "input"}
    now = u16(r.t.find(field)[1]["p"]["text"])
    r.do({"event": {"ev": "edit", "from": 0, "to": now, "text": "alp", "cursor": 3, "len": now}, "node": field}, {"wait": {"node": dict(field, text="alp"), "idle": 0.3}})
    r.expect("alpha" in json.dumps(r.t.live().dump()), "no such directory listed")
    r.do({"key": "escape"}, {"wait": {"no_node": move, "idle": 0.3}})
    typed(r)
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


CATALOG = """  alpha-lab:
    baseUrl: http://127.0.0.1:9/v1
    apiKey: MOCK_KEY
    api: openai-completions
    models:
      - {id: alpha-large-2, name: Alpha Large 2, reasoning: true, contextWindow: 200000, maxTokens: 32000, cost: {input: 3, output: 15}}
      - {id: alpha-small-2, name: Alpha Small 2, contextWindow: 128000, maxTokens: 8192, cost: {input: 1, output: 2}}
"""


def with_catalog(name, args=(), **more):
    """a run with models of a second provider"""
    r = Run.__new__(Run)
    global MODELS
    kept, extra = MODELS, os.path.join(SCRATCH, name + ".models.yml")
    os.makedirs(SCRATCH, exist_ok=True)
    with open(MODELS) as f, open(extra, "w") as g: g.write(f.read().rstrip("\n") + "\n" + CATALOG)
    MODELS = extra
    try: r.__init__(name, *args, **more)
    finally: MODELS = kept
    return r


def config(r):
    with open(r.path("agent/config.yml")) as f: return f.read()


@case
def model_picker():
    """Alt+P: a click switches the model, Escape clears the query first; the draft stays"""
    r = with_catalog("model_picker")
    r.ready()
    shown = lambda: model_fact(r, "name")
    r.do({"keys": "a draft"}, {"wait": {"node": dict(FIELD, text="a draft")}}, {"key": "alt+p"}, {"wait": {"node": PICKER, "idle": 0.4}})
    r.expect(r.t.live().mode == "inline" and not r.t.holds({"node": {"k": "rows"}}), "not a sheet")
    r.do({"keys": "smalll"}, {"key": "backspace"}, {"wait": {"node": dict(PICKER, query="small", cursor=5), "idle": 0.3}})
    r.expect(picker_of(r)["selected"] == "alpha-lab/alpha-small-2" and picker_of(r)["hits"], "found %s" % picker_of(r).get("selected"))
    r.do({"key": "escape"}, {"wait": {"node": dict(PICKER, query="")}}, {"key": "escape"}, GONE)
    r.expect(r.draft() == "a draft" and "mock-1" in shown(), "Escape switched: %s" % shown())
    r.do({"key": "alt+p"}, {"wait": {"node": PICKER, "idle": 0.4}}, act("close", PICKER), GONE)
    typed(r)
    r.do({"key": "alt+p"}, {"wait": {"node": PICKER, "idle": 0.4}}, click("alpha-lab/alpha-large-2"), GONE)
    r.expect("Alpha Large 2" in shown(), "the click switched nothing: %s" % shown())
    typed(r)
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


@case
def settings():
    """the settings window beside the session: values by click and by key reach config.yml, the session under it stays usable"""
    r = Run("settings")
    prefs = {"k": "prefs"}
    now = lambda: r.t.find(prefs)[1]["p"]
    page = lambda what, **more: ({"event": dict({"ev": what}, **more), "node": prefs}, {"wait": {"idle": 0.2}})
    r.ready()
    r.do({"paste": "/settings"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": prefs, "idle": 0.3}})
    r.expect(r.t.live().mode == "inline" and not r.t.holds({"node": {"k": "rows"}}), "not a window of nodes: %s" % r.t.live().dump())
    frames = len(r.sent("f"))
    r.do({"sleep": 0.6})
    r.expect(len(r.sent("f")) == frames, "an idle window is sent again: %s" % r.sent("f")[frames:])
    r.do(*page("change", item="colorBlindMode", value=True))
    r.expect("colorBlindMode: true" in config(r), "the switch is not stored: %s" % config(r))
    r.do(*page("change", item="colorBlindMode", value=None))
    r.expect("colorBlindMode" not in config(r), "the reset is not stored: %s" % config(r))
    # the session beside it: a click takes the keys to the prompt, another one back
    r.do({"event": {"ev": "focus"}, "node": {"k": "editor"}}, {"sleep": 0.2}, {"keys": "a draft"}, {"wait": {"node": {"k": "editor", "text": "a draft"}}})
    r.expect("query" not in now(), "the window took the prompt's keys: %s" % now().get("query"))
    r.do({"event": {"ev": "focus"}, "node": {"role": "omp.prefs.search"}}, {"sleep": 0.2}, {"keys": "steer"}, {"wait": {"idle": 0.3}})
    r.expect(now().get("query") == "steer" and r.draft() == "a draft", "typed %s, %s" % (now().get("query"), r.draft()))
    r.do({"key": "escape"}, {"wait": {"idle": 0.2}})
    r.expect(now()["page"] == "interaction" and now()["focus"] == "steeringMode", "found %s, %s" % (now()["page"], now()["focus"]))
    r.do({"key": "enter"}, {"wait": {"idle": 0.2}})  # a plain choice takes its next value
    r.expect("steeringMode: all" in config(r), "Enter stored nothing: %s" % config(r))
    # keys that arrive together act one after the other
    r.do({"key": "down"}, {"key": "down"}, {"key": "enter"}, {"wait": {"idle": 0.2}})
    r.expect("interruptMode: wait" in config(r), "quick keys: %s" % config(r))
    # a text, by its field; a limit, by a click in the list
    r.do(*page("activate", item="tools.restrictedFolders"), {"key": "left"}, {"keys": "\"~/s\""}, {"key": "enter"}, {"wait": {"idle": 0.2}})
    r.expect("~/s" in config(r) and "editing" not in now(), "the text: %s" % config(r))
    r.do(*page("action", act="page", value="providers"), *page("action", act="edit", value="providers.maxInFlightRequests"))
    r.do({"event": {"ev": "activate"}, "node": {"k": "list"}, "item_node": {"k": "item"}}, {"wait": {"node": {"k": "input"}, "idle": 0.2}})
    r.do({"event": {"ev": "edit", "from": 0, "to": 0, "text": "2", "cursor": 1, "len": 0}, "node": {"k": "input"}}, {"key": "enter"}, {"wait": {"idle": 0.2}})
    r.expect("mock: 2" in config(r), "the limit: %s" % config(r))
    # `/settings` again only gives the open window the keys
    r.do({"event": {"ev": "focus"}, "node": {"k": "editor"}}, {"key": "ctrl+u"}, {"paste": "/settings"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"idle": 0.3}})
    r.expect(len([n for n in r.region("layer") if n["k"] == "prefs"]) == 1, "two windows")
    r.do({"key": "escape"}, {"wait": {"no_node": prefs, "idle": 0.2}}, {"keys": "typed"}, {"wait": {"node": {"k": "editor", "text": "typed"}}})
    # closed by a click while the prompt has the keys, the draft stays
    r.do({"key": "ctrl+u"}, {"paste": "/settings"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": prefs, "idle": 0.3}},
         {"event": {"ev": "focus"}, "node": {"k": "editor"}}, {"keys": "kept"}, {"event": {"ev": "action", "act": "close"}, "node": prefs},
         {"wait": {"no_node": prefs, "idle": 0.2}}, {"keys": "!"}, {"wait": {"node": {"k": "editor", "text": "kept!"}}}, {"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


@case
def model_hub():
    """Alt+M by clicks alone: a provider, a model, its role; then a role's own row and the way out by keys"""
    r = with_catalog("model_hub")
    r.ready()
    r.do({"keys": "a draft"}, {"wait": {"node": dict(FIELD, text="a draft")}}, {"key": "alt+m"}, {"wait": {"node": dict(PICKER, title="Models"), "idle": 0.4}})
    r.do(act("scope", PICKER, value="provider:alpha-lab"), {"wait": {"node": dict(PICKER, scope="provider:alpha-lab"), "idle": 0.3}})
    r.do(click("alpha-lab/alpha-small-2"), {"wait": {"node": dict(PICKER, focus="strip"), "idle": 0.3}})
    chips = picker_of(r)["strip"]["items"]
    smol = next(c["id"] for c in chips if "smol" in json.dumps(c).lower() or "fast" in json.dumps(c).lower())
    r.do(act("strip", PICKER, value=smol), {"wait": {"idle": 0.4}})
    if picker_of(r)["focus"] == "strip": r.do(act("stripApply", PICKER), {"wait": {"idle": 0.4}})  # its thinking level
    r.expect("smol: alpha-lab/alpha-small-2" in config(r), "the role is not saved: %s" % config(r))
    r.do({"wait": {"idle": 0.3}}, *[{"key": "escape"}] * (picker_of(r)["focus"] == "strip"), act("scope", PICKER, value="roles"))
    r.do({"wait": {"node": dict(PICKER, scope="roles", noun="roles"), "idle": 0.3}}, {"keys": "n"}, {"keys": "docs"}, {"wait": {"idle": 0.3}})
    r.expect("docs" in json.dumps(picker_of(r)["strip"]), "no field for a name: %s" % picker_of(r).get("strip"))
    r.do({"key": "escape"}, {"wait": {"node": dict(PICKER, title="Models"), "idle": 0.3}}, {"key": "escape"}, GONE)
    r.expect(r.draft() == "a draft", "the draft is %r" % r.draft())
    r.do({"key": "alt+m"}, {"wait": {"node": PICKER, "idle": 0.4}}, act("close", PICKER), GONE)
    typed(r)
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


@case
def sheets():
    """command reports are sheets with nodes in them: they scroll by key, close by click and by key, and one replaces another"""
    r = Run("sheets")
    r.ready()
    open_ = lambda cmd, **sheet: ({"paste": cmd}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": dict({"k": "overlay", "modal": True}, **sheet), "idle": 0.3}})
    scrolls = lambda: [o[2] for o in r.ops(0) if o[0] == "scroll"]
    for cmd, sheet, inside in (("/hotkeys", {"role": "omp.overlay.hotkeys", "head": "Keyboard shortcuts"}, "table"),
                               ("/tools", {"role": "omp.overlay.report", "head": "Available Tools"}, "md"),
                               ("/mcp help", {"role": "omp.overlay.report", "head": "MCP Server Management"}, "text"),
                               ("/session", {"role": "omp.overlay.sessionInfo", "head": "Session info", "size": "md"}, "kv")):
        r.do(*open_(cmd, **sheet))
        r.expect(r.t.live().mode == "inline" and inside in [n["k"] for n in r.inside("layer")] and not [n for n in r.inside("layer") if n["k"] == "rows"],
                 "%s: %s" % (cmd, r.region("layer")))
        before = len(scrolls())
        r.do({"key": "pagedown"}, {"key": "down"}, {"key": "home"}, {"sleep": 0.3})
        r.expect(scrolls()[before:], "%s does not scroll by key" % cmd)
        r.do({"event": {"ev": "action", "act": "close"}, "node": {"text": "Close"}}, {"wait": {"no_node": {"k": "overlay"}, "idle": 0.2}})
        r.do(*open_(cmd, **sheet), {"key": "escape"}, {"wait": {"no_node": {"k": "overlay"}, "idle": 0.2}})
        r.do({"keys": "typed"}, {"wait": {"node": {"k": "editor", "text": "typed"}}}, {"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


def with_sessions(name, *args, more=None, **kw):
    """a run in a folder with the saved sessions of sessions.setup.sh; `more` writes others"""
    r = Run(name)
    r.t.finish()
    env = dict(os.environ, TMPDIR=r.path("tmp"))
    subprocess.run([os.path.join(HERE, "../fixtures/tsp/sessions.setup.sh"), r.path("agent"), r.path("work")], env=env, check=True, stdin=subprocess.DEVNULL, timeout=20)
    if more: more(r)
    return Run(name, *args, again=True, **kw)


def named(r, label):
    """the id of the row called `label`"""
    found = [x["id"] for x in picker_of(r)["items"] if x["label"] == label]
    r.expect(found, "no row %r among %s" % (label, [x["label"] for x in picker_of(r)["items"]]))
    return found[0]


SPLIT = {"role": "omp.picker.sessions.graph"}


@case
def sessions():
    """/resume by clicks and by keys: search, scope, pin, rename, delete, a branch in the fork graph; a picked session is opened"""
    r = with_sessions("sessions")
    r.ready()
    command(r, "/resume")
    plan = named(r, "Plan the release with a second line")
    r.do(click(plan, "select"), {"wait": {"node": dict(PICKER, selected=plan)}}, act("pin", PICKER), {"wait": {"idle": 0.4}})
    r.expect(listed(r)[0] == plan and "Pinned" in json.dumps(picker_of(r)["items"][0]["badges"]), "not pinned: %s" % picker_of(r)["items"][0])
    # the rename form takes edits of its field, keys and Escape
    r.do(act("rename", PICKER), {"wait": {"node": {"k": "input", "text": ""}}}, {"event": {"ev": "edit", "from": 0, "to": 0, "text": "Rel\u00e9ase", "cursor": 7, "len": 0}, "node": {"k": "input"}},
         {"wait": {"node": {"k": "input", "text": "Rel\u00e9ase"}}}, {"keys": "s"}, {"key": "home"}, {"keys": "My "}, {"wait": {"node": {"k": "input", "text": "My Rel\u00e9ases", "cursor": 3}}},
         {"key": "enter"}, {"wait": {"node": PICKER, "idle": 0.3}})
    r.expect(named(r, "My Rel\u00e9ases") == plan, "not renamed")
    with open(plan) as f: r.expect("My Rel\\u00e9ases" in f.read() or "My Rel\u00e9ases" in open(plan).read(), "the title is not in the file")
    r.do(act("rename", PICKER), {"wait": {"node": {"k": "input"}}}, {"key": "escape"}, {"wait": {"node": PICKER, "idle": 0.3}})
    # a caret in the query; nothing else is done while the question stands
    r.do({"keys": "tars"}, {"key": "left"}, {"key": "home"}, {"wait": {"node": dict(PICKER, query="tars")}})
    r.do({"key": "ctrl+a"}, {"keys": "s"}, {"wait": {"node": dict(PICKER, query="stars", cursor=1), "idle": 0.4}})
    stars = named(r, "Stars")
    r.do({"key": "delete"}, {"wait": {"idle": 0.3}}, act("clear", PICKER), {"key": "escape"}, {"wait": {"idle": 0.3}}, act("clear", PICKER), {"wait": {"node": dict(PICKER, query="")}}, click(stars, "select"), act("delete", PICKER), {"wait": {"idle": 0.3}})
    r.expect(picker_of(r).get("confirm", {}).get("act") == "delete-confirm", "no question: %s" % picker_of(r).get("confirm"))
    r.do(click(stars), act("cancel", PICKER), {"wait": {"idle": 0.3}})
    r.expect(os.path.exists(stars) and "confirm" not in picker_of(r), "Cancel deleted it")
    r.do(act("delete", PICKER), act("delete-confirm", PICKER), {"wait": {"idle": 0.4}})
    r.expect(not os.path.exists(stars) and stars not in listed(r), "not deleted")
    r.do(act("scope", PICKER), {"wait": {"node": dict(PICKER, placeholder="Search all sessions\u2026"), "text": "Alpha fixes"}}, {"key": "tab"}, {"wait": {"no_text": "Alpha fixes", "idle": 0.3}})
    r.do({"key": "escape"}, GONE)
    typed(r)
    # the graph: a branch resumed by a double click
    command(r, "/resume")
    r.do(click(named(r, "Parser work"), "select"), act("family", PICKER), {"wait": {"node": SPLIT, "idle": 0.3}}, {"key": "alt+e"}, {"wait": {"no_node": SPLIT, "idle": 0.3}},
         {"key": "alt+e"}, {"wait": {"node": SPLIT, "idle": 0.3}}, {"keys": "typed"}, {"wait": {"idle": 0.2}})
    r.expect(picker_of(r)["query"] == "", "the graph lets keys through")
    r.do(act("resume-branch", {"k": "el", "title": "Add a fuzzer \u00b7 \u2192 It found a bug."}), GONE, {"wait": {"no_node": SPLIT, "text": "It found a bug.", "idle": 0.4}})
    typed(r)
    # it is the current one now, and selected; a click on another opens that
    command(r, "/resume")
    here = next(x for x in picker_of(r)["items"] if x["id"] == picker_of(r)["selected"])
    r.expect("Current" in json.dumps(here.get("badges")), "the current session is not selected: %s" % here)
    r.do(click(plan), GONE, {"wait": {"text": "Here is the plan.", "idle": 0.4}})
    typed(r)
    r.quit()


@case
def session_asked():
    """the question and the rename form stay on the session they were opened for when late matches put another one first"""
    def more(r):  # "parsr" is a word of this one alone; the pinned one is a guess and stands before it once it comes
        path = os.path.join(r.path("agent/sessions"), next(x for x in os.listdir(r.path("agent/sessions")) if x != "--srv-alpha--"), "2026-01-01T00-00-00-000Z_0190a0a1-0000-7000-8000-000000000001.jsonl")
        with open(path, "w") as f:
            f.write(json.dumps({"type": "session", "version": 3, "id": "0190a0a1-0000-7000-8000-000000000001", "timestamp": "2026-01-01T00:00:00.000Z", "cwd": r.path("work"), "title": "Parsr typo"}) + "\n" +
                    json.dumps({"type": "message", "id": "00000001", "parentId": None, "timestamp": "2026-01-01T00:00:00.000Z", "message": {"role": "user", "content": "hello", "timestamp": 1}}) + "\n")
    r = with_sessions("session_asked", more=more)
    r.ready()
    command(r, "/resume")
    typo, pinned = named(r, "Parsr typo"), named(r, "Reading list")
    late = {"wait": {"node": PICKER, "idle": 0.5}}
    r.do({"paste": "parsr"}, {"key": "f2"}, {"sleep": 0.5}, {"wait": {"node": {"k": "input", "text": "Parsr typo"}}}, {"keys": "s"}, {"key": "enter"}, late)
    r.expect(listed(r)[0] == pinned and named(r, "Parsr typos") == typo and named(r, "Reading list") == pinned, "renamed another: %s" % picker_of(r)["items"][:2])
    r.do(act("clear", PICKER), {"wait": {"idle": 0.3}}, {"paste": "parsr"}, {"key": "delete"}, late)
    r.expect(listed(r)[0] == pinned and "Parsr typos" in picker_of(r)["confirm"]["text"], "asks about %s" % picker_of(r)["confirm"])
    r.do({"key": "enter"}, late)
    r.expect(os.path.exists(pinned) and not os.path.exists(typo) and typo not in listed(r) and pinned in listed(r), "deleted another")
    r.do({"key": "escape"}, GONE)
    r.quit()


@case
def session_link():
    """/switch-folder opens another folder's session here; removing it from this folder's list leaves the session itself"""
    r = with_sessions("session_link")
    r.ready()
    command(r, "/switch-folder")
    there = named(r, "Alpha fixes")
    r.expect(picker_of(r)["title"] == "Switch Session Folder" and "scope" not in [a["id"] for a in picker_of(r)["actions"]], "not that picker: %s" % picker_of(r)["actions"])
    r.do(click(there), GONE, {"wait": {"text": "Session linked to this folder", "idle": 0.4}})
    links = lambda: [f for d, _, fs in os.walk(r.path("agent/sessions")) for f in fs if f.endswith(".link.json")]
    r.expect(len(links()) == 1, "links: %s" % links())
    command(r, "/resume")
    r.do(click(there, "select"), act("delete", PICKER), {"wait": {"idle": 0.3}})
    ask = picker_of(r)["confirm"]
    r.expect(ask["label"] == "Remove" and "Alpha fixes" in ask["text"] and "stays in its own" in ask["text"], "asks %s" % ask)
    r.do(act("delete-confirm", PICKER), {"wait": {"idle": 0.4}})
    r.expect(not links() and os.path.exists(there) and there not in listed(r), "links %s, the session %s" % (links(), os.path.exists(there)))
    r.do({"key": "escape"}, GONE)
    r.quit()


BRANCHES = [{"user": "Write the parser"}, {"say": "A parser is there.\n\n```c\nint parse(void);\n```\n\nSee https://example.com/spec"},
            {"user": "Add tests for it"}, {"tool": "bash", "args": {"command": "make test"}, "text": "ok 3\n", "details": {}}, {"say": "Three tests."},
            {"user": "Now the docs"}, {"say": "Documented."}, {"parent": "00001006"}, {"user": "Benchmark it instead"}, {"say": "Fast enough."},
            {"parent": "00001003"}, {"user": "Add a fuzzer"}, {"say": "> It found\n> a bug."}, {"user": "Fix the bug"}, {"say": "Fixed."}]


def with_history(name, turns=BRANCHES, more=None, **kw):
    """a run that resumes a saved conversation (tests/tui/mksession.py's spec)"""
    r = Run(name)
    r.t.finish()
    with open(r.path("spec.json"), "w") as f: json.dump(turns, f)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "../tui/mksession.py"), r.path("spec.json"), r.path("work"), r.path("session.jsonl")], check=True, timeout=20)
    if more: more(r)
    r = Run(name, "--resume", r.path("session.jsonl"), again=True, **kw)
    r.ready()
    return r


@case
def tree():
    """/tree by clicks and by keys: tabs, search, a label, the graph; a pick moves there, on a prompt with its text in the draft"""
    r = with_history("tree")
    r.do({"keys": "kept"}, {"wait": {"node": dict(FIELD, text="kept")}})
    command(r, "/tree")
    r.expect(picker_of(r)["tab"] == "branches" and r.t.holds({"node": SPLIT}), "no graph: %s" % picker_of(r))
    r.do(act("tab", PICKER, value="default"), {"wait": {"node": dict(PICKER, tab="default")}}, click("00001004", "select"), {"wait": {"node": dict(PICKER, selected="00001004")}},
         {"key": "home"}, {"keys": "fuzz"}, {"wait": {"node": dict(PICKER, query="fuzz"), "idle": 0.3}})
    r.expect(listed(r) == ["0000100c"], "the search left %s" % listed(r))
    r.do(act("clear", PICKER), {"wait": {"node": dict(PICKER, query="")}}, act("label", PICKER), {"wait": {"node": {"k": "input"}}}, {"keys": "ma"},
         {"event": {"ev": "edit", "from": 2, "to": 2, "text": "rk", "cursor": 4, "len": 2}, "node": {"k": "input"}}, {"wait": {"node": {"k": "input", "text": "mark"}}}, act("label-save", PICKER),
         {"wait": {"no_node": {"k": "input"}, "idle": 0.3}})
    r.expect("mark" in json.dumps([x for x in picker_of(r)["items"] if x.get("badges")]), "no label")
    r.do(act("label", PICKER), {"wait": {"node": {"k": "input"}}}, act("close", PICKER), {"wait": {"no_node": {"k": "input"}}}, {"key": "escape"}, GONE)
    with open(r.path("session.jsonl")) as f: r.expect('"mark"' in f.read(), "the label is not saved")
    typed(r)
    # a reply: the conversation goes back there; a prompt: before it, its text in the field
    command(r, "/tree")
    r.do(act("tab", PICKER, value="default"), {"wait": {"node": dict(PICKER, tab="default")}}, click("00001003"), GONE, {"wait": {"no_text": "Fixed.", "idle": 0.4}})
    r.expect(r.t.holds({"text": "A parser is there."}), "the history is gone")
    command(r, "/tree")
    r.do(act("resume-branch", {"k": "el", "title": "Benchmark it instead \u00b7 \u2192 Fast enough. \u00b7 from mid-turn"}), GONE, {"wait": {"text": "Fast enough.", "idle": 0.4}})
    command(r, "/tree")
    r.do({"key": "alt+u"}, {"wait": {"node": dict(PICKER, tab="user-only"), "idle": 0.3}}, click("00001006", "select"), click("00001007", "select"), {"key": "end"}, {"key": "up"}, {"wait": {"idle": 0.2}})
    want = picker_of(r)["selected"]
    text = "".join(t["t"] for t in next(x for x in picker_of(r)["items"] if x["id"] == want)["label"]).split(": ", 1)[1]
    r.do({"key": "enter"}, GONE, {"wait": {"node": dict(FIELD, text=text), "idle": 0.3}})
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


DRAFT = "kept \U0001f600 draft\nof two lines"


def screen_keys(r):
    """keys for the screens that have none by default: a command typed would take the draft's place"""
    with open(r.path("agent/keybindings.yml"), "w") as f: f.write("app.session.resume: f3\napp.session.tree: f4\napp.session.fork: f5\n")


def drafted(r):
    r.do({"paste": DRAFT}, {"wait": {"node": dict(FIELD, text=DRAFT), "idle": 0.2}})
    def same(what): r.expect(r.draft() == DRAFT, "%s: the draft is %r" % (what, r.draft()))
    return same


def session_acts(by_keys):
    """what the session picker does to a session, by keys or by clicks alone: nothing goes without its question, the draft stays"""
    name = "session_" + ("keys" if by_keys else "clicks")
    r = with_sessions(name, more=screen_keys)
    r.ready()
    same, bar = drafted(r), lambda a: act(a, PICKER)
    still, asks = {"wait": {"node": PICKER, "idle": 0.3}}, lambda: picker_of(r).get("confirm") is not None
    r.do({"key": "f3"}, {"wait": {"node": PICKER, "idle": 0.4}})
    stars, plan = named(r, "Stars"), named(r, "Plan the release with a second line")
    if by_keys: r.do({"keys": "stars"}, {"wait": {"node": dict(PICKER, query="stars"), "idle": 0.4}})
    else: r.do(click(stars, "select"), still)
    r.expect(picker_of(r)["selected"] == stars, "selected %s" % picker_of(r)["selected"])
    # every way to say no, and what must not answer
    ask = {"key": "delete"} if by_keys else bar("delete")
    for no in (({"key": "escape"},), ({"key": "down"}, {"key": "enter"})) if by_keys else ((bar("cancel"),), (bar("close"),)):
        r.do(ask, still)
        r.expect(asks() and "Stars" in picker_of(r)["confirm"]["text"], "no question")
        r.do(*(({"keys": "xyn"}, {"key": "delete"}, {"key": "tab"}, {"key": "f2"}) if by_keys else (click(plan), click(plan, "select"), bar("pin"), bar("rename"), bar("scope"), bar("resume"), bar("delete"))), still)
        r.expect(asks() and os.path.exists(stars) and os.path.exists(plan), "answered by something else")
        r.do(*no, still)
        r.expect(not asks() and os.path.exists(stars) and picker_of(r)["selected"] == stars, "gone without a yes")
    if not by_keys:
        r.do(bar("delete-confirm"), still)
        r.expect(os.path.exists(stars) and os.path.exists(plan), "a yes without a question")
    # renamed, then deleted, by its new name
    r.do({"key": "f2"} if by_keys else bar("rename"), {"wait": {"node": {"k": "input", "text": "Stars"}}},
         *(({"keys": "hip"},) if by_keys else ({"event": {"ev": "edit", "from": 5, "to": 5, "text": "hip", "cursor": 8, "len": 5}, "node": {"k": "input"}},)), {"wait": {"node": {"k": "input", "text": "Starship"}}}, {"key": "enter"}, still)
    r.expect(named(r, "Starship") == stars, "not renamed")
    r.do(ask, still)
    r.expect("Starship" in picker_of(r)["confirm"]["text"], "asks for %s" % picker_of(r)["confirm"])
    r.do({"key": "enter"} if by_keys else bar("delete-confirm"), still)
    r.expect(not os.path.exists(stars) and stars not in listed(r) and os.path.exists(plan), "not deleted, or more than that")
    r.do(*({"key": "escape"},) if by_keys else (bar("close"),), GONE)
    same("closed")
    # another session opened, then deleted while it is the one in use
    r.do({"key": "f3"}, {"wait": {"node": PICKER, "idle": 0.4}})
    if by_keys: r.do({"keys": "plan the release"}, {"wait": {"node": dict(PICKER, query="plan the release"), "idle": 0.4}}, {"key": "home"}, {"wait": {"idle": 0.2}})
    if by_keys and picker_of(r)["selected"] != plan: r.do({"key": "down"}, still)
    r.do({"key": "enter"} if by_keys else click(plan), GONE, {"wait": {"text": "Here is the plan.", "idle": 0.4}})
    same("picked")
    r.do({"key": "f3"}, {"wait": {"node": PICKER, "idle": 0.4}})
    r.expect(picker_of(r)["selected"] == plan, "the current session is not selected")
    r.do(ask, still, {"key": "enter"} if by_keys else bar("delete-confirm"), still)
    r.expect(not os.path.exists(plan), "not deleted")
    r.do({"key": "escape"} if by_keys else bar("close"), GONE)
    r.expect(not r.t.holds({"text": "Here is the plan."}), "the deleted session still shows")
    same("deleted")
    r.quit()


@case
def session_keys(): session_acts(True)


@case
def session_clicks(): session_acts(False)


def history_moves(by_keys):
    """a jump in the tree and a rewind, by keys or by clicks alone, end in the same place and leave the draft"""
    r = with_history("history_" + ("keys" if by_keys else "clicks"), more=screen_keys)
    same, bar = drafted(r), {"role": "omp.rewind.bar"}
    gone = {"wait": {"no_node": bar, "surface": "s:1", "idle": 0.4}}
    for leave in ({"key": "escape"}, act("close", PICKER)):
        r.do({"key": "f4"}, {"wait": {"node": PICKER, "idle": 0.4}}, leave, GONE)
        same("/tree left")
    for leave in ({"key": "escape"}, act("cancel", {"k": "button", "text": "Cancel"})):
        r.do({"key": "f5"}, {"wait": {"node": bar, "idle": 0.4}}, leave, gone)
        same("rewind left")
    r.expect(r.t.holds({"text": "Fixed."}), "looking moved the session")
    # the reply before the last prompt
    r.do({"key": "f5"}, {"wait": {"node": bar, "idle": 0.4}})
    if by_keys: r.do({"key": "up"}, {"key": "up"}, {"wait": {"node": {"mark": "pick", "text": "> It found\n> a bug."}}}, {"key": "enter"}, gone)
    else: r.do(act("rewind-pick", {"text": "> It found\n> a bug."}), {"wait": {"node": {"mark": "pick", "text": "> It found\n> a bug."}}}, act("rewind", {"k": "button", "text": "Rewind here"}), gone)
    r.expect(r.t.holds({"text": "a bug."}) and not r.t.holds({"text": "Fix the bug"}), "the rewind left %s" % roles(r))
    same("rewound")
    # and on to a reply of another branch
    r.do({"key": "f4"}, {"wait": {"node": PICKER, "idle": 0.4}}, {"key": "alt+a"} if by_keys else act("tab", PICKER, value="all"), {"wait": {"node": dict(PICKER, tab="all"), "idle": 0.3}})
    if by_keys: r.do({"keys": "documented"}, {"wait": {"node": dict(PICKER, query="documented"), "idle": 0.3}}, {"key": "enter"}, GONE)
    else: r.do(click("00001009", "select"), {"wait": {"node": dict(PICKER, selected="00001009")}}, act("switch", PICKER), GONE)
    r.do({"wait": {"text": "Documented.", "idle": 0.4}})
    r.expect(not r.t.holds({"text": "Add a fuzzer"}) and r.t.holds({"text": "Three tests."}), "the jump left %s" % roles(r))
    same("jumped")
    with open(r.path("session.jsonl")) as f: r.expect("Fixed." in f.read(), "the branch left is not in the file")
    r.quit()


@case
def history_keys(): history_moves(True)


@case
def history_clicks(): history_moves(False)


def spawned(name, *tasks):
    """a run in which main has started agents: (name, script) each"""
    r = Run(name, config="setupVersion: 3\ntask:\n  maxRecursionDepth: 3\n")
    with open(r.path("work/notes.txt"), "w") as f: f.write("one\ntwo\n")
    r.ready()
    for who, script in tasks:
        r.do({"paste": "call:task:" + json.dumps({"context": "ctx", "tasks": [{"name": who, "task": script}]})}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"text": who, "idle": 1.5}, "timeout": 40})
    return r


VIEWER, READ = {"role": "omp.hub.transcript"}, "seq:" + json.dumps([["read", {"path": "notes.txt"}], ["bash", {"command": "exit 3"}]])


@case
def agent_hub():
    """the running agents by clicks and by keys: scopes, filter, tree, kill and revive, the log; Enter shows an agent's session"""
    r = spawned("agent_hub", ("Alpha", READ), ("Beta", "say:beta done"), ("Slow", "slow:60:slow done"))
    r.do({"keys": "kept"}, {"wait": {"node": dict(FIELD, text="kept")}}, {"key": "alt+a"}, {"wait": {"node": {"role": "omp.tray", "focus": 1}}}, {"key": "escape"},
         {"key": "ctrl+s"}, {"wait": {"node": PICKER, "idle": 0.4}})
    rows, dot = lambda: [x["id"] for x in picker_of(r)["items"]], lambda who: next(x["dot"] for x in picker_of(r)["items"] if x["id"] == who)
    r.expect(sorted(rows()) == ["Alpha", "Beta", "Slow"] and dot("Slow") == "pending", "the roster is %s" % picker_of(r)["items"])
    r.do(click("Alpha", "select"), {"wait": {"node": dict(PICKER, selected="Alpha")}}, {"key": "pagedown"}, {"wait": {"idle": 0.3}})
    r.expect(r.t.live().doc.scrolls, "Page Down scrolls nothing")
    r.do(act("scope", PICKER, value="running"), {"wait": {"node": dict(PICKER, scope="running"), "idle": 0.2}})
    r.expect(rows() == ["Slow"], "running: %s" % rows())
    r.do(act("scope", PICKER, value="all"), {"wait": {"node": dict(PICKER, scope="all")}}, act("filter", PICKER), {"wait": {"node": dict(PICKER, query="")}}, {"keys": "bt"}, {"wait": {"node": dict(PICKER, query="bt")}},
         {"event": {"ev": "edit", "from": 1, "to": 1, "text": "e", "cursor": 2, "len": 2}, "node": PICKER}, {"wait": {"node": dict(PICKER, query="bet"), "idle": 0.2}})
    r.expect(rows() == ["Beta"], "the filter left %s" % rows())
    r.do(act("clear", PICKER), {"wait": {"no_node": dict(PICKER, query="bet"), "idle": 0.2}}, {"key": "escape"}, {"wait": {"idle": 0.2}}, click("Slow", "select"), act("kill", PICKER), {"wait": {"idle": 1}})
    r.expect(dot("Slow") == "error" and dot("Alpha") != "error" and dot("Beta") != "error", "not killed, or more than that: %s" % picker_of(r)["items"])
    r.do({"keys": "r"}, {"wait": {"idle": 0.5}})
    r.expect(dot("Slow") == "success" and not r.t.holds({"text": "shutting down"}), "not revived: %s" % picker_of(r)["items"])
    r.do({"keys": "r"}, {"wait": {"text": "only parked or killed agents can be revived."}}, act("view", PICKER), {"wait": {"node": dict(PICKER, layout="tree")}}, {"keys": "t"}, {"wait": {"node": dict(PICKER, layout="rows")}})
    r.do(act("tab", PICKER, value="activity"), {"wait": {"node": dict(PICKER, tab="activity"), "idle": 0.3}})
    log = picker_of(r)["items"]
    r.expect(len({x["id"] for x in log}) == len(log) and picker_of(r)["selected"] == log[-1]["id"], "the log %s" % log)
    r.do(click(log[0]["id"], "select"), {"wait": {"node": dict(PICKER, selected=log[0]["id"])}}, act("follow", PICKER), {"wait": {"node": dict(PICKER, selected=log[-1]["id"])}},
         {"keys": "1"}, {"wait": {"node": dict(PICKER, tab="agents")}}, {"key": "tab"}, {"wait": {"idle": 0.2}}, {"key": "escape"}, GONE)
    typed(r)
    # ←← of an empty prompt goes to the tray as Alt+A does; in the hub a pick shows the agent's session, Escape leads back
    r.do({"key": "ctrl+u"}, {"key": "left"}, {"sleep": 0.1}, {"key": "left"}, {"wait": {"node": {"role": "omp.tray", "focus": 2}}}, {"key": "escape"}, {"key": "ctrl+s"}, {"wait": {"node": PICKER, "idle": 0.4}}, click("Beta"), GONE, {"wait": {"text": "Complete assignment thoroughly", "idle": 0.4}},
         {"key": "escape"}, {"wait": {"no_text": "Complete assignment thoroughly", "idle": 0.4}})
    r.quit()


def hub_kills(by_keys):
    """one agent ends, by key or by click: the others and the draft stay"""
    r = spawned("hub_" + ("keys" if by_keys else "clicks"), ("Alpha", "say:alpha done"), ("Slow", "slow:60:slow done"), ("Later", "slow:60:later done"))
    same = drafted(r)
    dots = lambda: {x["id"]: x["dot"] for x in picker_of(r)["items"]}
    r.do({"key": "ctrl+s"}, {"wait": {"node": PICKER, "idle": 0.4}})
    to = lambda who: ({"key": "home"}, *[{"key": "down"}] * [x["id"] for x in picker_of(r)["items"]].index(who), {"wait": {"node": dict(PICKER, selected=who)}})
    if by_keys: r.do(*to("Slow"), {"keys": "x"}, {"wait": {"idle": 1}})
    else: r.do(click("Slow", "select"), {"wait": {"node": dict(PICKER, selected="Slow")}}, act("kill", PICKER), {"wait": {"idle": 1}})
    r.expect(dots() == {"Alpha": "success", "Slow": "error", "Later": "pending"}, "left %s" % dots())
    r.do({"key": "escape"} if by_keys else act("close", PICKER), GONE)
    same("the hub closed")
    # an agent's session in the main view and back
    r.do({"key": "ctrl+s"}, {"wait": {"node": PICKER, "idle": 0.4}})
    if by_keys: r.do(*to("Alpha"), {"key": "enter"}, GONE)
    else: r.do(click("Alpha"), GONE)
    r.do({"wait": {"text": "alpha done", "idle": 0.4}})
    same("an agent is shown")
    r.quit()


@case
def hub_keys(): hub_kills(True)


@case
def hub_clicks(): hub_kills(False)


@case
def agent_transcript():
    """an agent's transcript from the hub: the session's blocks, a message to an idle and to a busy agent, the draft, what stays unsent"""
    r = spawned("agent_transcript", ("Alpha", READ))
    opened = {"wait": {"node": VIEWER, "idle": 0.5}, "timeout": 20}
    field = lambda: r.t.find(FIELD)[1]["p"]["text"]
    r.do({"key": "ctrl+s"}, {"wait": {"node": PICKER, "idle": 0.4}}, act("transcript", {"role": "omp.hub.activity.row"}), opened)
    r.expect(r.t.live().mode == "screen" and r.t.live().doc.focus and r.t.holds({"node": {"k": "tool", "name": "read"}}) and r.t.holds({"node": {"k": "tool", "command": "exit 3"}}), "the page holds %s" % roles(r))
    page = json.dumps(list(r.t.live().doc.nodes.values()))
    r.expect("copy-answer" in page and "edit-turn" not in page and "retry-turn" not in page, "acts on turns of another session")
    # an unchanged transcript is not sent again, however often the file is looked at
    frames = len(r.t.messages)
    r.do({"sleep": 1.2})
    r.expect(len(r.t.messages) == frames, "an idle page sent %s" % r.t.messages[frames:][:3])
    # a fold of one card outlives the next message; keys scroll while nothing is typed, and Escape first drops the draft
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": {"k": "tool", "name": "read"}}, {"wait": {"node": {"k": "tool", "name": "read", "collapsed": False}}}, {"keys": "k"}, {"wait": {"idle": 0.3}})
    r.expect(field() == "" and r.t.live().doc.scrolls, "k was typed: %r" % field())
    r.do({"keys": "say:helo"}, {"wait": {"node": dict(FIELD, text="say:helo")}}, {"key": "escape"}, {"wait": {"node": dict(FIELD, text="")}}, {"keys": "say:helo"},
         {"event": {"ev": "edit", "from": 7, "to": 7, "text": "l", "cursor": 9, "len": 8}, "node": FIELD}, {"wait": {"node": dict(FIELD, text="say:hello")}}, {"key": "enter"},
         {"wait": {"node": {"k": "md", "text": "hello"}, "idle": 0.6}, "timeout": 20})
    r.expect(field() == "" and r.t.holds({"node": {"k": "tool", "name": "read", "collapsed": False}}), "the fold is gone")
    r.do({"key": "ctrl+o"}, {"wait": {"node": {"k": "tool", "command": "exit 3", "collapsed": False}}}, {"key": "ctrl+o"}, {"wait": {"node": {"k": "tool", "command": "exit 3", "collapsed": True}}})
    # a message steers the turn that runs
    r.do({"keys": "bash:sleep 2; echo woke"}, {"key": "enter"}, {"wait": {"node": {"k": "tool", "command": "sleep 2; echo woke"}}, "timeout": 10}, {"wait": {"node": {"k": "badge", "text": "running"}}},
         {"paste": "say:steered\nin two lines"}, {"wait": {"node": dict(FIELD, text="say:steered\nin two lines")}}, {"key": "enter"}, {"wait": {"node": {"k": "md", "text": "say:steered\nin two lines"}, "text": "plain answer", "idle": 0.6}, "timeout": 20},
         {"wait": {"node": {"k": "badge", "text": "idle"}}})
    # the draft of the session is another one; Close leads back to the hub, the hub's key out of both
    r.do(act("close", {"k": "button", "aria": "Close"}), {"wait": {"no_node": VIEWER, "node": PICKER, "idle": 0.3}}, {"keys": "2"}, {"wait": {"node": dict(PICKER, tab="activity")}}, {"key": "enter"}, opened, {"key": "alt+a"}, GONE)
    r.expect(r.draft() == "", "the draft is %r" % r.draft())
    typed(r)
    r.quit()


PARTS = [{"user": "Write the parser"}, {"say": "A parser is there."}, {"user": "Add tests for it"},
         {"entry": {"type": "message", "message": {"role": "assistant", "api": "openai-completions", "provider": "mock", "model": "mock-1", "stopReason": "toolUse", "timestamp": 1793534400000,
                                                   "usage": {"input": 1, "output": 1, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 2, "cost": {"total": 0}},
                                                   "content": [{"type": "thinking", "thinking": "Tests first."}, {"type": "text", "text": "I run them."},
                                                               {"type": "toolCall", "id": "c1", "name": "bash", "arguments": {"command": "make test"}},
                                                               {"type": "toolCall", "id": "c2", "name": "bash", "arguments": {"command": "make lint"}}]}}},
         {"entry": {"type": "message", "message": {"role": "toolResult", "toolCallId": "c1", "toolName": "bash", "content": [{"type": "text", "text": "ok 3"}], "isError": False, "timestamp": 1793534400000}}},
         {"entry": {"type": "message", "message": {"role": "toolResult", "toolCallId": "c2", "toolName": "bash", "content": [{"type": "text", "text": "clean"}], "isError": False, "timestamp": 1793534400000}}},
         {"say": "Three tests."}, {"user": "Now the docs"}, {"say": "Documented."}, {"parent": "00001008"}, {"user": "Benchmark it"}, {"say": "Fast enough."}]


@case
def rewind():
    """Esc Esc: the page outlines by key and by click, filters, slides between branches; what is picked is where the session goes on"""
    r = with_history("rewind", PARTS)
    bar, picked = {"role": "omp.rewind.bar"}, lambda: (r.t.find({"mark": "pick"}) or (0, {"p": {}}))[1]["p"]
    leave = {"wait": {"no_node": bar, "surface": "s:1", "idle": 0.4}}
    escapes = ({"key": "escape"}, {"sleep": 0.05}, {"key": "escape"}, {"wait": {"node": bar, "idle": 0.4}})
    r.do(*escapes[:3], {"wait": {"node": bar}}, {"key": "escape"}, {"wait": {"idle": 0.4}})  # the last still belongs to the gesture
    r.expect(r.t.live().mode == "screen" and r.t.live().role == "omp.rewind" and picked().get("text") == "Fast enough.", "opened on %s" % picked())
    # a click on a call, then on the fork's note; a branch by key and back; what comes after the outline is dimmed
    r.do(act("rewind-pick", {"k": "tool", "command": "make test"}), {"wait": {"node": {"k": "tool", "command": "make test", "mark": "pick"}}})
    r.expect(r.t.holds({"node": {"command": "make lint", "mark": "drop"}}) and not r.t.holds({"node": {"text": "I run them.", "mark": "drop"}}), "the marks after the outline")
    r.do(act("rewind-fork", {"role": "omp.rewind.fork"}), {"wait": {"node": {"role": "omp.rewind.strip"}}}, {"key": "right"}, {"wait": {"idle": 0.2}}, {"key": "down"}, {"wait": {"node": {"text": "Documented.", "mark": "pick"}}},
         {"key": "left"}, {"wait": {"no_node": {"text": "Documented.", "mark": "pick"}}}, act("rewind-pick", {"text": "Documented."}), {"wait": {"node": {"text": "Documented.", "mark": "pick"}}})
    # the filter: typed, edited in place, cleared by its button; folding a thought is not a pick
    r.do({"keys": "f"}, {"wait": {"node": {"k": "input"}}}, {"keys": "parse"}, {"wait": {"text": "no matches"}},
         {"event": {"ev": "edit", "from": 5, "to": 5, "text": "r", "cursor": 6, "len": 5}, "node": {"k": "input"}}, {"wait": {"node": {"k": "input", "text": "parser"}, "no_text": "no matches"}},
         act("cancel", {"k": "button", "text": "Show all"}), {"wait": {"no_node": {"k": "input"}}})
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": {"role": "omp.thinking"}}, {"wait": {"node": {"role": "omp.thinking", "collapsed": False}, "idle": 0.2}})
    r.do(act("cancel", {"k": "button", "text": "Cancel"}), leave)
    typed(r)
    # the reply cut after its first call: a copy with that call's result, the rest left on its branch
    r.do(*escapes, act("rewind-pick", {"k": "tool", "command": "make test"}), {"wait": {"idle": 0.2}}, {"key": "enter"}, leave)
    r.expect(r.t.holds({"node": {"k": "tool", "command": "make test"}}) and not r.t.holds({"node": {"k": "tool", "command": "make lint"}}) and not r.t.holds({"text": "Three tests."}), "the cut left %s" % roles(r))
    r.say("say:go on", "go on")
    with open(os.environ["MOCK_LOG"]) as f: last = json.loads([l for l in f if r.path("work") in l][-1])
    sent = json.dumps(last.get("body", last)["messages"])
    r.expect("ok 3" in sent and "make test" in sent and "make lint" not in sent and "Documented" not in sent, "the request holds %s" % sent[-900:])
    # a prompt goes back to the field: by its Edit, which is a rewind to before it
    r.do(*escapes, act("edit-turn", {"k": "icon", "title": "Edit & resend: rewind to before this message and put it in the composer"}), leave)
    r.expect(r.draft() == "Write the parser", "the draft is %r" % r.draft())
    r.do({"key": "ctrl+u"}, {"sleep": 0.2})
    r.quit()


@case
def copy():
    """/copy by clicks and by keys: a turn, a block of it, a section of the preview; the draft stays"""
    r = with_history("copy")
    copied = lambda: base64.b64decode(re.findall(rb"\x1b\]52;c;([^\x07\x1b]*)", r.t.grid)[-1]).decode()
    command(r, "/copy")
    r.do({"key": "enter"}, GONE, {"wait": {"text": "Copied assistant message to clipboard"}})
    r.expect(copied() == "Fixed.", "copied %r" % copied())
    command(r, "/copy")
    r.do(click("00001003"), {"wait": {"idle": 0.3}}, act("blocks", PICKER), {"wait": {"node": dict(PICKER, noun="blocks")}}, {"key": "enter"}, GONE, {"wait": {"text": "Copied c code to clipboard"}})
    r.expect(copied() == "int parse(void);", "copied %r" % copied())
    command(r, "/copy")
    r.do(click("00001003", "select"), {"wait": {"node": dict(PICKER, selected="00001003")}}, act("pick", {"role": "omp.picker.block", "head": "link"}), GONE, {"wait": {"text": "Copied link to clipboard"}})
    r.expect(copied() == "https://example.com/spec", "copied %r" % copied())
    command(r, "/copy")
    r.do(click("00001003", "select"), {"key": "tab"}, {"wait": {"node": dict(PICKER, noun="blocks")}}, click("copy-block:00001003:1", "select"),
         {"wait": {"node": dict(PICKER, selected="copy-block:00001003:1")}}, act("back", PICKER), {"wait": {"node": dict(PICKER, noun="turns")}}, act("close", PICKER), GONE)
    # the filter: a half-typed word does not drag the outline to an old turn, Tern's "Clear search" empties it, Escape closes it
    command(r, "/copy")
    shown = lambda: r.t.find(PICKER)[1]["p"]
    last = shown()["selected"]
    r.do({"keys": "f"}, {"wait": {"node": dict(PICKER, query="")}}, {"keys": "parser"}, {"wait": {"node": dict(PICKER, query="parser"), "idle": 0.3}})
    r.expect(0 < len(shown()["items"]) < shown()["total"] and shown()["selected"] != last, "filtered %s" % shown())
    r.expect([a["id"] for a in shown()["actions"]] == ["pick", "blocks", "close"], "actions %s" % shown()["actions"])
    r.do({"keys": "zz"}, {"wait": {"node": dict(PICKER, empty='No turns match "parserzz"'), "idle": 0.3}})
    r.expect(not shown()["items"] and not shown().get("selected"), "nothing matches: %s" % shown())
    r.do(act("clear", PICKER), {"wait": {"node": dict(PICKER, query="", selected=last)}}, {"key": "escape"}, {"wait": {"node": dict(PICKER, empty="Nothing to copy")}}, {"key": "escape"}, GONE)
    typed(r)
    r.quit()


@case
def long_history():
    """the pages over a long session open on its end and take in the rest when asked, or when a step or a word leads there"""
    r = with_history("long_history", [x for i in range(400) for x in ({"user": "question %d" % i}, {"say": "Answer **%d**." % i})])
    bar, picked = {"role": "omp.rewind.bar"}, lambda: (r.t.find({"mark": "pick"}) or (0, {"p": {}}))[1]
    earlier = {"role": "omp.rewind.earlier"}
    command(r, "/rewind", bar)
    r.expect(r.t.holds({"node": earlier}) and r.t.holds({"text": "600/600"}), "all of it was replayed")
    r.do({"keys": "f"}, {"keys": "77"}, {"wait": {"text": "2/2", "idle": 0.3}})
    r.do({"key": "escape"}, {"wait": {"no_node": {"k": "input"}, "idle": 0.3}})
    r.expect(not r.t.holds({"node": earlier}) and picked()["p"].get("text") == "Answer **77**.", "outlined %s" % picked()["p"])
    begun = time.time()
    for _ in range(10): r.do({"key": "up"})
    r.do({"wait": {"node": {"text": "Answer **72**.", "mark": "pick"}}})
    r.expect(time.time() - begun < 3, "ten steps took %.1f s" % (time.time() - begun))
    r.do({"key": "escape"}, {"wait": {"no_node": bar, "surface": "s:1", "idle": 0.4}})
    command(r, "/copy")
    r.do({"wait": {"node": dict(PICKER, total=600)}}, act("earlier", PICKER), {"wait": {"node": dict(PICKER, total=800), "idle": 0.3}}, {"key": "escape"}, GONE)
    r.quit()


@case
def many_sessions():
    """a list of thousands goes out a window at a time and follows the wheel, the keys and the search"""
    def more(r):
        d = os.path.join(r.path("agent/sessions"), next(x for x in os.listdir(r.path("agent/sessions")) if x != "--srv-alpha--"))
        now = time.time()
        for i in range(3000):
            path = os.path.join(d, "2026-01-01T00-00-00-000Z_0190a0a1-0000-7000-8000-%012d.jsonl" % i)
            with open(path, "w") as f:
                f.write(json.dumps({"type": "session", "version": 3, "id": "0190a0a1-0000-7000-8000-%012d" % i, "timestamp": "2026-01-01T00:00:00.000Z", "cwd": r.path("work"), "title": "Session %04d" % i}) + "\n" +
                        json.dumps({"type": "message", "id": "%08x" % i, "parentId": None, "timestamp": "2026-01-01T00:00:00.000Z", "message": {"role": "user", "content": "prompt %d" % i, "timestamp": 1}}) + "\n")
            os.utime(path, (now - 1e6 - i, now - 1e6 - i))
    r = with_sessions("many_sessions", more=more)
    r.ready()
    command(r, "/resume")
    window = lambda: picker_of(r)["window"]
    r.do({"wait": {"idle": 1.0}})
    r.expect(window() == {"at": 0, "size": 3007} and len(picker_of(r)["items"]) == 200, "window %s of %d" % (window(), len(picker_of(r)["items"])))
    r.do({"event": {"ev": "range", "from": 1500, "to": 1540}, "node": PICKER}, {"wait": {"idle": 0.3}})
    r.expect(window()["at"] == 1420 and "Session 1500" in json.dumps(picker_of(r)["items"]), "the wheel left %s" % window())
    r.do({"key": "end"}, {"wait": {"idle": 0.3}})
    r.expect(window()["at"] == 2807 and picker_of(r)["selected"].endswith("2999.jsonl"), "End left %s" % window())
    r.do(*[{"key": "pageup"}] * 12, {"wait": {"idle": 0.3}})
    r.expect(listed(r).index(picker_of(r)["selected"]) > 40, "the selection is at the window's edge")
    frames = len(r.sent("f"))
    r.do({"key": "up"}, {"wait": {"idle": 0.3}})
    r.expect(len(json.dumps(r.sent("f")[frames:])) < 1500, "an arrow sent %d bytes" % len(json.dumps(r.sent("f")[frames:])))
    begun = time.time()
    r.do({"keys": "1234"}, {"wait": {"node": dict(PICKER, query="1234"), "text": "Session 1234"}})
    r.expect(time.time() - begun < 1, "the search took %.1f s" % (time.time() - begun))
    r.do({"event": {"ev": "range", "from": 90000, "to": 90040}, "node": PICKER}, {"key": "escape"}, GONE)
    r.quit()


@case
def agents_hub():
    """/agents: switched off by a click, a pattern typed into its field, a model picked in the browser, a new agent drafted and saved;
    the card is a page and the picker a sheet again after it"""
    r = with_catalog("agents_hub")
    r.ready()
    hub, card = dict(PICKER, title="Agents"), {"k": "card", "role": "omp.hub.agents"}
    command(r, "/agents", hub)
    r.do(click("agent:bundled:scout", "select"), {"wait": {"node": dict(PICKER, selected="agent:bundled:scout")}}, act("toggle", PICKER), {"wait": {"node": dict(PICKER, subtitle="scout disabled")}})
    r.expect("disabledAgents" in config(r) and "scout" in config(r), "not saved: %s" % config(r))
    r.do(act("toggle", PICKER), {"wait": {"node": dict(PICKER, subtitle="scout enabled")}})

    r.do(act("model", PICKER), {"wait": {"node": dict(PICKER, focus="strip")}}, act("strip", PICKER, value="1"), {"wait": {"node": card, "idle": 0.3}})
    r.expect(r.t.live().mode == "screen", "the card is no page")
    r.do({"event": {"ev": "edit", "from": 0, "to": 0, "text": "@smol", "cursor": 5, "len": 0}, "node": {"k": "input"}}, {"wait": {"node": {"k": "input", "text": "@smol"}}})
    r.do({"key": "enter"}, {"wait": {"surface": "s:1", "node": hub, "idle": 0.3}})
    r.expect(r.t.live().mode == "inline" and "scout: \"@smol\"" in config(r).replace("'", '"'), "the pattern is not saved: %s" % config(r))

    r.do(click("agent:bundled:scout"), {"wait": {"node": dict(PICKER, focus="strip")}}, {"key": "right"}, {"key": "right"}, {"key": "enter"}, {"wait": {"idle": 0.3}})
    r.do(act("strip", PICKER, value="3"), {"wait": {"node": {"role": "omp.model-browser.list"}, "idle": 0.3}}, {"keys": "large"}, {"wait": {"node": {"k": "input", "text": "large"}, "idle": 0.3}})
    models = r.t.find({"role": "omp.model-browser.list"})[1]
    r.do({"event": {"ev": "activate", "item": models["c"][0]}, "node": {"role": "omp.model-browser.list"}}, {"wait": {"surface": "s:1", "node": hub, "idle": 0.3}})
    r.expect("scout: alpha-lab/alpha-large-2" in config(r), "the model is not saved: %s" % config(r))

    r.do(act("new", PICKER), {"wait": {"node": FIELD, "idle": 0.3}}, {"paste": "AGENTSPEC docs"}, {"key": "enter"}, {"keys": "more"}, {"wait": {"node": dict(FIELD, text="AGENTSPEC docs\nmore")}})
    r.do({"event": {"ev": "edit", "from": 0, "to": 0, "text": "An ", "cursor": 3, "len": 19}, "node": FIELD}, {"wait": {"node": dict(FIELD, text="An AGENTSPEC docs\nmore")}})
    r.do({"key": "ctrl+enter"}, {"wait": {"text": "Review generated agent", "idle": 0.3}, "timeout": 20})
    fold = {"k": "card", "collapsible": True}
    r.do({"event": {"ev": "toggle", "collapsed": False}, "node": fold}, {"key": "tab"}, {"wait": {"node": dict(fold, collapsed=False), "idle": 0.3}})
    r.do({"key": "enter"}, {"wait": {"surface": "s:1", "node": hub, "idle": 0.4}})
    r.expect(os.path.exists(r.path("agent/agents/docs-writer.md")), "the agent is not saved")
    r.do(act("close", PICKER), {"wait": {"no_node": PICKER, "node": dict(FIELD, text=""), "idle": 0.3}})
    typed(r)
    r.quit()


@case
def hook_cards():
    """a question over the composer: its buttons and its rows take clicks"""
    r = Run("hook_cards", config="setupVersion: 3\ninput:\n  confirmClear: confirm\n")
    r.ready()
    ask, menu = {"role": "omp.overlay.hook-confirm"}, {"role": "omp.overlay.hook-select"}
    r.do({"keys": "a draft"}, {"wait": {"node": dict(FIELD, text="a draft")}}, {"key": "ctrl+c"}, {"wait": {"node": ask, "idle": 0.3}})
    r.do(act("pick:1", {"k": "button", "text": "No"}), {"wait": {"no_node": ask, "idle": 0.3}})
    r.expect(r.draft() == "a draft", "No cleared the prompt")
    typed(r)
    r.do({"key": "ctrl+c"}, {"wait": {"node": ask, "idle": 0.3}}, act("pick:0", {"k": "button", "text": "Yes"}), {"wait": {"no_node": ask, "node": dict(FIELD, text=""), "idle": 0.3}})
    command(r, "/debug", menu)
    r.do({"key": "escape"}, {"wait": {"no_node": menu, "idle": 0.3}})
    typed(r)
    r.quit()


@case
def mcp_wizard():
    """a server that wants a sign-in: waiting is stopped, tried again and finished in a browser, then the server is checked and saved"""
    r = Run("mcp_wizard", env={"OMC_NO_BROWSER": "1"})
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    mock = subprocess.Popen([sys.executable, "-I", os.path.join(HERE, "mock_mcp_oauth.py"), str(port)])
    try:
        r.ready()
        title = lambda text, **more: {"wait": dict({"node": {"role": "omp.mcpAdd.title", "text": text}}, **more), "timeout": 20}
        go = act("next", {"k": "button", "text": "Continue"})
        r.do({"paste": "/mcp add oa"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, title("How does omp reach it?"))
        r.do({"event": {"ev": "select", "item": "1"}, "node": {"k": "list"}}, title("Server URL"), {"paste": "http://127.0.0.1:%d/mcp" % port}, {"wait": {"idle": 0.2}}, go,
             title("Sign in to continue"))
        r.expect(r.t.holds({"node": {"k": "spinner"}}) and r.t.holds({"node": {"k": "button", "text": "Stop waiting"}}), "waiting: %s" % r.region("dock"))
        r.do(act("back", {"k": "button", "text": "Stop waiting"}), title("Sign-in cancelled"))
        links = lambda: [n["p"]["href"] for n in r.inside("main") if n["p"].get("href", "").startswith("http://127.0.0.1:%d/authorize" % port)]
        before = len(links())
        r.do({"key": "enter"}, title("Sign in to continue"), {"sleep": 1.0})
        r.expect(len(links()) > before, "no second link")
        urllib.request.urlopen(links()[-1], timeout=10).read()
        r.do(title("Where should it live?"), {"key": "enter"}, title("Review and save"))
        shown = json.dumps(next(n for n in r.inside("layer") if n["k"] == "kv")["p"])
        r.expect("OAuth, signed in" in shown and "Remote server" in shown, "review %s" % shown)
        r.do(act("next", {"k": "button", "text": "Save server"}), {"wait": {"no_node": {"role": "omp.overlay.mcpAdd"}, "idle": 0.5}, "timeout": 20})
        with open(r.path("agent/mcp.json")) as f: r.expect(json.load(f)["mcpServers"]["oa"]["url"].endswith("/mcp"), "not saved")
        r.quit()
    finally:
        mock.kill()
        mock.wait()


@case
def usage():
    """/usage as a sheet: its views by click and by key, Refresh, and it goes by Close, Escape and q"""
    r = Run("usage")
    for port in range(20000 + os.getpid() % 9000, 40000):
        try: socket.create_connection(("127.0.0.1", port), 0.2).close()
        except OSError: break
    mock = subprocess.Popen([sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "mock_usage.py"), str(port)], stdin=subprocess.DEVNULL)
    try:
        with open(r.path("agent/models.yml"), "a") as f: f.write("  zai:\n    baseUrl: http://127.0.0.1:%d/api/coding/paas/v4\n" % port)
        with open(r.path("agent/auth.json"), "w") as f: json.dump({"zai": {"type": "api_key", "key": "zai-mock-key"}}, f)
        sheet, view = {"role": "omp.overlay.usage", "modal": True, "size": "lg"}, lambda: r.t.find({"k": "tabs"})[1]["p"]["active"]
        r.ready()
        for leave in ({"event": {"ev": "action", "act": "close"}, "node": {"text": "Close"}}, {"key": "escape"}, {"keys": "q"}):
            r.do({"paste": "/usage"}, {"wait": {"idle": 0.3}}, {"key": "enter"}, {"wait": {"node": sheet, "text": "Tightest quota", "idle": 0.5}, "timeout": 30})
            r.expect(view() == "overview" and r.t.holds({"node": {"role": "omp.usage.window"}}), "no quotas: %s" % r.t.live().dump())
            r.do({"event": {"ev": "select", "item": "detail"}, "node": {"k": "tabs"}}, {"wait": {"node": {"k": "table"}, "idle": 0.2}})
            r.do({"key": "escape"}, {"wait": {"no_node": {"k": "table"}, "idle": 0.2}}, {"key": "tab"}, {"wait": {"node": {"k": "table"}, "idle": 0.2}})
            r.do({"key": "tab"}, {"wait": {"no_node": {"k": "table"}, "idle": 0.2}})
            frames = len(r.sent("f"))
            r.do({"sleep": 1.2})
            r.expect(len(r.sent("f")) == frames, "an idle sheet is sent again: %s" % r.sent("f")[frames:])
            r.do({"keys": "r"}, {"wait": {"no_text": "Refreshing", "idle": 0.4}})
            r.expect(len(r.sent("f")) > frames, "Refresh changed nothing")
            r.do(leave, {"wait": {"no_node": sheet, "idle": 0.2}}, {"keys": "x"}, {"wait": {"node": {"k": "editor", "text": "x"}}}, {"key": "ctrl+u"}, {"sleep": 0.2})
        r.quit()
    finally: mock.kill()


def main():
    names = sys.argv[4:] or list(CASES)
    if len(names) == 1:
        try: CASES[names[0]]()
        except Failed as e: return print("%s: %s" % (names[0], e)) or 1
        print(names[0] + " ok")
        return 0
    running, bad = [], []
    queue = list(names)
    while queue or running:
        while queue and len(running) < 3:
            n = queue.pop(0)
            running.append((n, subprocess.Popen([sys.executable, "-I", os.path.abspath(__file__), *sys.argv[1:4], n], stdin=subprocess.DEVNULL,
                                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)))
        for n, p in list(running):
            try: out, _ = p.communicate(timeout=0.1)
            except subprocess.TimeoutExpired: continue
            running.remove((n, p))
            if p.returncode: bad.append(out.decode("utf-8", "replace").strip())
    print("\n".join(bad) if bad else "native ok (%d cases)" % len(names))
    return 1 if bad else 0


if __name__ == "__main__": sys.exit(main())
