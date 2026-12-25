#!/usr/bin/env python3
"""omc drawn natively, under the fake Tern (mock_tern.py): starts and fallbacks, a whole session, losses, handing the
terminal over, and every way out. After each case the shell must have its terminal back as it was, nothing of a TSP reply may
wait in its input, and the fake Tern must have seen no protocol error or warning.
usage: native_tui.py <omc> <models.yml> <scratch dir> [case...]     cases run three at a time, each in a process of its own
Prints "native ok (N cases)" or what failed."""
import json, os, re, shutil, signal, struct, subprocess, sys, termios, time, zlib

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
    CASES[fn.__name__] = fn
    return fn


def png(w, h):
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress((b"\0" + b"\x20\x80\xc0" * w) * h)) + chunk(b"IEND", b""))


class Run:
    """omc in a fresh home, agent and work directory, started from a shell"""

    def __init__(self, name, *args, config="setupVersion: 3\n", env=None, tern=True, again=None, marker=None, **mock):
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
        self.t = MockTern(["bash", "--norc", "-c", SHELL, "sh", OMC, *args], e, self.path("work"), **mock)

    def path(self, p): return os.path.join(self.dir, p)

    def do(self, *steps):
        for s in steps:
            error = self.t.step(s)
            if error: raise Failed("%s\n   screen: %r\n   last: %s" % (error, self.text()[-300:], json.dumps(self.t.messages[-3:])[:600]))

    def ready(self): self.do({"wait": {"surface": True, "text": "╰─", "idle": 0.3}})

    def say(self, text, shows, **more):
        self.do({"paste": text}, {"wait": {"text": text.split("\n")[0][:20]}}, {"key": "enter"}, {"wait": dict({"text": shows, "idle": 0.7}, **more), "timeout": 30})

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

    def ops(self, frame):
        """what the frames from `frame` on changed outside the composer"""
        return [o for f in self.sent("f")[frame:] for o in f["ops"] if not str(o[1]).startswith("dock/composer")]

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
    r.expect("\\ue0b0" in json.dumps(r.sent("f")[0]) or "\\uf" in json.dumps(r.sent("f")[0]), "not the nerd symbols")
    # an answer with thinking, then tool calls: each block settles once it is final
    r.say("think:Weigh it.|Here is **bold** text.\n\n- one\n- two", "two")
    r.expect(r.t.holds({"text": "Weigh it."}), "no thinking")
    r.say("seq:" + json.dumps([["bash", {"command": "echo from-$((40+2))"}], ["read", {"path": "shot.png"}]]), "from-42", node={"k": "image"})
    s = r.t.live()
    blocks = [n["id"] in s.doc.settled for n in r.region("main") if not n["p"].get("hidden")]
    r.expect(blocks[3:] and all(blocks[3:]) and not any(blocks[:3]), "unsettled blocks: %s of %s" % (s.doc.settled, s.doc.nodes["main"]["c"]))
    image = next(n for n in s.doc.nodes.values() if n["k"] == "image" and "blob" in n["p"])  # not the welcome's logo
    r.expect(image["p"].get("w") and image["p"]["w"] == 2 * image["p"]["h"] and r.t.blobs[image["p"]["blob"]]["mime"].startswith("image/"), "image %s" % image)
    r.expect(all(n["p"].get("cols") <= (120 if place == "dock" else 100) for place in ("main", "dock") for n in r.inside(place) if n["k"] == "rows" and n["p"].get("lines")),
             "a canvas wider than its place")
    # the caret is a cell in reverse; what is typed shows up in the dock
    r.do({"keys": "draft"}, {"wait": {"text": "draft\x1b"}})
    dock = json.dumps(r.inside("dock"))
    r.expect("\\u001b[7m" in dock and "_pi:c" not in dock, "no caret in the composer")
    r.do({"key": "ctrl+u"}, {"wait": {"no_text": "draft\x1b"}})
    # a page is a screen surface of its own, a sheet an overlay in the layer; both close again
    r.say("/settings", "Appearance", node={"k": "rows", "cols": 120})
    r.expect(r.t.live().mode == "screen" and not r.region("layer"), "the settings page: %s" % r.t.live().dump())
    r.do({"key": "escape"}, {"wait": {"surface": "s:1", "no_text": "Appearance", "idle": 0.3}})
    r.expect(r.t.live().mode == "inline", "the page is still up")
    r.do({"key": "alt+p"}, {"wait": {"text": "mock-2", "idle": 0.3, "node": {"k": "overlay", "anchor": "bottom", "modal": True, "role": "omp.app.screen"}}})
    r.do({"key": "escape"}, {"wait": {"no_node": {"k": "overlay"}, "idle": 0.3}})
    # a width change is the terminal's affair: the transcript has no rows cut to a width, and is not sent again
    r.expect(not [n for n in r.region("main") if n["k"] == "rows"], "a canvas in main: %s" % r.region("main"))
    frames = len(r.sent("f"))
    r.do({"resize": [70, 30]}, {"sleep": 0.3}, {"wait": {"idle": 0.4}})
    r.expect("omp.assistant" not in json.dumps(r.sent("f")[frames:]), "the transcript was sent again: %s" % r.sent("f")[frames:])
    r.say("say:after the resize", "after the resize")
    titles = re.findall(r"\x1b\]0;(.*?)\x1b\\", r.t.grid.decode())
    r.expect(titles and all("π" not in x for x in titles), "titles %s" % titles)
    r.quit()


def act(what, where, n=0, **more):
    """a click or menu pick of `what` on the n-th node that matches"""
    return {"event": dict({"ev": "action", "act": what}, **more), "node": where}


def lines(r, place): return [l for n in r.inside(place) for l in n["p"].get("lines", [])]


def plain(line): return re.sub(r"\x1b\[[0-9;]*m", "", line)


def roles(r): return [n["p"].get("role") or n["k"] for n in r.region("main")]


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
    r.do(act("switch-model", {"k": "row", "role": "omp.error.action", "title": "Pick another model for this session"}), {"wait": {"node": {"k": "overlay"}, "text": "mock-2"}},
         {"key": "escape"}, {"wait": {"no_node": {"k": "overlay"}}})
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
    r.expect(roles(r).count("omp.user") == 2 and "say:answer 2 here" in json.dumps(r.inside("dock")), "edit: %s" % roles(r))
    r.do({"event": {"ev": "action", "act": "retry-turn", "id": [n for n in r.region("main") if n["p"].get("role") == "omp.user"][-1]["id"]}}, {"wait": {"idle": 0.7}})
    r.expect(roles(r).count("omp.user") == 2 and r.t.holds({"node": {"k": "text", "text": "Send or clear the draft to retry this turn"}})
             or r.t.holds({"node": {"k": "toast", "text": "Send or clear the draft to retry this turn"}}), "a draft did not stop the retry")
    asked = r.requests()
    reply = [n for n in r.region("main") if n["p"].get("role") == "omp.assistant"][-1]["id"]
    r.do({"key": "ctrl+u"}, {"sleep": 0.2}, {"event": {"ev": "action", "act": "retry-turn", "id": reply}}, {"sleep": 0.8}, {"wait": {"text": "answer 1 here", "idle": 0.7}})
    r.expect(r.requests() > asked and roles(r).count("omp.user") == 2, "retry: %s" % roles(r))
    first = [n for n in r.region("main") if n["p"].get("role") == "omp.user"][0]["id"]
    r.do({"event": {"ev": "action", "act": "rewind-turn", "id": first}}, {"wait": {"text": "Rewind", "node": {"k": "rows", "cols": 120}, "idle": 0.4}})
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
    r.say("/settings", "Appearance", node={"k": "rows", "cols": 120})
    r.do({"keys": "expand thinking"}, {"wait": {"text": "Expand Thinking Blocks", "idle": 0.4}}, {"key": "enter"}, {"sleep": 0.4})
    for _ in range(3):  # out of the search, then of the page
        if r.t.live().mode != "screen": break
        r.do({"key": "escape"}, {"sleep": 0.4})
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
             [nodes[i]["p"]["head"][0]["t"] for i in notes["c"]] == ["Added", "Changed", "Fixed"] and all(nodes[i]["p"]["collapsed"] for i in notes["c"]),
             "release notes %s" % notes)
    r.do({"paste": "/debug"}, {"wait": {"text": "/debug"}}, {"key": "enter"}, {"wait": {"text": "View: system info", "idle": 0.3}})
    tools = [l for l in map(plain, lines(r, "dock")) if ": " in l]
    at = [next(i for i, l in enumerate(tools) if name in l) for name in ("Open: artifact folder", "View: system info")]
    for _ in range(at[1] - at[0]): r.do({"key": "down"}, {"sleep": 0.1})
    r.do({"key": "enter"}, {"wait": {"text": "System Information", "idle": 0.4}})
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
def concise():
    """concise tool activity: a call is a line of its own that opens into its card"""
    r = Run("concise", config="setupVersion: 3\ndisplay:\n  toolActivity: concise\n")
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
    r.expect(dock(r) == ["col", "row", "col"] and not idle[2]["c"] and idle[3]["p"] == {"transition": "layout"}, "the idle dock: %s" % idle)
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
    r.do(act("jobs.open=echo-one", {"role": "omp.hud.job"}), {"wait": {"text": "Background Jobs"}}, {"key": "escape"}, {"wait": {"no_text": "Background Jobs"}})
    r.do(act("jobs.cancel=echo-one", {"role": "omp.hud.job"}), {"wait": {"no_node": {"role": "omp.hud.jobs"}}, "timeout": 10})
    r.quit()


@case
def dock_order():
    """what stands where: the plan beside the working row, an error over it, a shell run and an ask at the transcript's end"""
    r = Run("dock_order")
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
    last = r.region("main")[-1]
    r.expect(last["k"] == "rows" and "Which one?" in "".join(plain(l) for l in last["p"]["lines"]), "the ask is not at the end: %s" % roles(r))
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
    r.do(act("jobs.open", {"role": "omp.hud.seg", "aria": "1 job running"}), {"wait": {"text": "Background Jobs"}}, {"key": "escape"}, {"wait": {"no_text": "Background Jobs"}})
    r.quit()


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
    if not r.t.holds({"node": model}): return r.quit()  # the composer still is a canvas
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
    r.do(act("status.model", model), {"wait": {"text": "mock-2", "node": {"k": "overlay"}}}, {"key": "escape"}, {"wait": {"no_node": {"k": "overlay"}, "idle": 0.3}})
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
    r.do(act("status.cache", bar), {"wait": {"text": "Session Info", "idle": 0.3}}, {"key": "escape"}, {"wait": {"no_text": "Session Info", "idle": 0.3}})
    r.do(act("status.tree", bar), {"wait": {"text": "Session Tree", "idle": 0.3}}, {"key": "escape"}, {"wait": {"no_text": "Session Tree", "idle": 0.3}})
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


# ---------- woken, resumed, set up ----------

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
    r.say("/settings", "Appearance")  # both surfaces are open
    os.kill(omc_pid(r), signal.SIGSEGV)
    r.end(rc=r"\d+", native=False)
    r.expect([x["id"] for x in r.sent("x")][-2:] == [r.sent("o")[1]["id"], "s:1"], "closed %s" % r.sent("x"))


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
