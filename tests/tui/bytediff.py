#!/usr/bin/env python3
"""Drives two omc binaries through the same scripted sessions on a pty and compares every byte they write.
usage: bytediff.py <baseline> <omc> <dir> [scenario ...]     (see bytediff.sh)

Both binaries run one after the other in the same directory against a mock model of their own on the same port, on a clock
that stands still until everything has come to rest (detclock.c): the driver answers the terminal's queries, lets omc's threads run
one at a time, waits until no thread of omc, of what it spawned or of the mock can run any more, and moves the clock to the next
deadline. So timing decides nothing and nothing has to be replaced in the output before comparing: one byte of difference fails
the step, unless the step names the change made since the baseline (its third element). For a step that
differs, a small terminal emulator (vt.py) says whether the screen and scrollback differ as well."""
import concurrent.futures, fcntl, json, mmap, os, pty, select, shutil, signal, socket, struct, subprocess, sys, termios, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.dont_write_bytecode = True
import vt

SIZES = [(100, 20), (140, 40)]
MS = 1000000
QUIET = 450  # ms without output that end a step
NEWEST_FIRST = os.environ.get("BYTEDIFF_ORDER") == "newest"  # the order omc's threads take turns in: another one is another schedule
SCREENS = os.environ.get("BYTEDIFF_SCREENS")  # a prefix for files with the new binary's screen after every step: what a scenario reaches
TRACE = os.environ.get("BYTEDIFF_TRACE")  # a prefix for logs of every move of the clock and what waited then

UP, DOWN, RIGHT, LEFT, PGUP, PGDN, ESC, ENTER, TAB = "\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D", "\x1b[5~", "\x1b[6~", "\x1b", "\r", "\t"
CLEAR = "\x15"  # the line of a search or the draft


def keys(*presses):
    return [("key", k) for k in presses]


def calls(*tools):
    return "calls:" + json.dumps([list(t) for t in tools])


def words(n, tag):
    return " ".join("%s%d lorem ipsum" % (tag, i) for i in range(n))


def md_chunks(*parts):
    """an answer streamed in the given pieces (["r", text]: thinking)"""
    return "chunks:" + json.dumps(list(parts))


TABLE = "| Name | Size | Note |\n|---|---:|---|\n| alpha | 1 | first row |\n"
CODE = "Here is code:\n\n```c\nint main(void) {\n"
STREAM = md_chunks(["r", "Let me think "], ["r", "about **this**.\n\n"], ["r", "- one\n- two\n"], "# Title\n\n", "A paragraph with `code` and ",
                   "**bold** text that wraps once it is long enough to pass the right edge of the pane, twice.\n\n", TABLE,
                   "| beta | 22 | a much longer second row |\n", "| gamma | 333 | third |\n\n", CODE, "    puts(\"hi\");\n",
                   "    return 0;\n}\n```\n\n", "1. first\n2. second\n   - nested\n\n", "> a quote\n\n", "Done.")
LONG = md_chunks(*["%s\n\n" % words(9, "p%d_" % i) for i in range(14)])
TODO = {"op": "init", "items": ["read the code", "change it", "test it"]}
TOOLS = "seq:" + json.dumps([
    ["todo", TODO], ["bash", {"command": "seq 1 30"}], ["write", {"path": "a.txt", "content": "one\ntwo\nthree\n"}],
    [["read", {"path": "a.txt"}], ["read", {"path": "big.txt"}], ["grep", {"pattern": "line 1", "path": "big.txt"}]],
    ["bash", {"command": "echo err >&2; exit 3"}], ["glob", {"pattern": "*.txt"}]])

PIXEL = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg=="


def reply(content, stop="stop", **more):
    return {"entry": {"type": "message", "message": dict({
        "role": "assistant", "content": content, "api": "openai-completions", "provider": "mock", "model": "mock-1", "stopReason": stop,
        "usage": {"input": 100, "output": 20, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 120, "cost": {"total": 0.01}}, "timestamp": 1793534400000}, **more)}}


def custom(kind, content, **more):
    return {"entry": dict({"type": "custom_message", "customType": kind, "content": content, "display": True}, **more)}


def text(s):
    return {"type": "text", "text": s}


# every kind of message a session can hold (src/ui/messages/), beside what a model or tool writes
MESSAGES = [
    {"user": "look at [Image #1, 1x1] and agent://Anna, then ultrathink about `ultrathink`"},
    reply([{"type": "thinking", "thinking": "First.\n\n```c\nint x;\n```", "duration": 4200}, {"type": "thinking", "thinking": "Second."}, text("One\n\n> [!NOTE] Mind\n> this"),
           {"type": "toolCall", "id": "c1", "name": "read", "arguments": {"path": "dot.png"}}, text("after the call")], "toolUse"),
    {"entry": {"type": "message", "message": {"role": "toolResult", "toolCallId": "c1", "toolName": "read", "isError": False, "timestamp": 1793534400000,
                                              "content": [text("1x1"), {"type": "image", "data": PIXEL, "mimeType": "image/png"}]}}},
    reply([text("done")], providerRetries=[{"attempt": 1, "status": 529}], ttft=61000, longestSilenceMs=65000),
    {"user": "again"}, reply([], "error", errorMessage="503 upstream\n503 upstream overloaded\n" + "\n".join("line %d" % i for i in range(12))),
    {"user": "stop"}, reply([text("partial")], "aborted", errorMessage="Request was aborted"),
    {"user": "stop too"}, reply([], "aborted", errorMessage="the budget is spent"),
    custom("some-extension", "An **extension** says\n\n- so"), custom("notes", [text("one"), text("two")]),
    {"entry": {"type": "message", "message": {"role": "hookMessage", "customType": "hook", "display": True, "timestamp": 1793534400000,
                                              "content": "\n".join("row %d" % i for i in range(9))}}},
    custom("skill-prompt", "# Skill\n\nDo it.", attribution="user", details={"name": "review", "prompt": "/skill:review the **diff** ultrathink", "lineCount": 3}),
    custom("skill-prompt", "One line.", attribution="user", details={"name": "review", "prompt": "please /skill:review it", "lineCount": 1}),
    custom("async-result", "x", display=False, details={"jobs": [
        {"jobId": "build", "type": "bash", "status": "completed", "durationMs": 1500, "label": "make"}, {"jobId": "t", "type": "task", "status": "failed"},
        {"jobId": "z", "status": "cancelled"}]}),
    custom("async-notify", "x", display=False, details={"reports": [
        {"id": "srv", "type": "service", "lines": ["ready\tnow", "x" * 150], "omitted": 3}, {"id": "job", "lines": ["l%d" % i for i in range(12)], "stopped": True}]}),
    {"entry": {"type": "message", "message": {"role": "user", "content": [text("x")], "timestamp": 1793534400000, "parentIrc": {"from": "Main", "body": "One\ntwo\nthree\nfour"}}}},
    {"entry": {"type": "message", "message": {"role": "user", "content": [text("Please use **B**")], "customType": "btw-inject", "attribution": "user", "timestamp": 1793534400000}}},
    {"entry": {"type": "branch_summary", "summary": "Tried **A**, went back."}},
    {"entry": {"type": "compaction", "summary": "## Goal\nShip it.", "tokensBefore": 123456, "tokensAfter": 7890, "method": "soft", "warning": "images dropped", "firstKeptEntryId": "00001002"}},
    {"user": "go on"}, {"say": "$x^2$ and\n\n```mermaid\ngraph LR; a-->b\n```"}]

# a form with every kind of control
FORM = """<form><h3>Release</h3><p>Before <b>Friday</b>, see <code>notes.md</code>.</p><ul><li>one thing</li><li>another thing that is long enough to wrap on a narrow terminal, since nobody keeps it short</li></ul>
<fieldset><legend>Channel</legend><label><input type=radio name=ch value=s checked> Stable</label><label><input type=radio name=ch value=b> Beta <i>early</i></label></fieldset>
<fieldset><legend>Checks</legend><label><input type=checkbox name=k value=u> Unit</label><label><input type=checkbox name=k value=e> End to end</label><label><input type=checkbox name=k value=w disabled> Windows</label></fieldset>
<label>Version <input name=v placeholder="19.8.x" required></label><label>Days <input type=number name=n value=3 min=1 max=5></label>
<label>Region <select name=r><option>eu</option><option selected>us</option><option>asia</option></select></label><p>Anything else?</p><textarea name=t rows=3></textarea>
<table><tr><th>Part</th><th>State</th></tr><tr><td>cli</td><td>done</td></tr></table><pre>make release</pre></form>"""
PLAN = "# Retry\n\nWhy it fails.\n\n## Steps\n\n1. First.\n2. Second `x`.\n\n### Details\n\n" + "More words. " * 30 + "\n\n## Risks\n\n- none\n"
MODELS = "".join("      - id: %s\n        name: %s\n        contextWindow: %d\n        maxTokens: 4096\n%s" % m for m in (
    ("mock-think", "Mock Thinker", 200000, "        reasoning: true\n"), ("tiny-model", "Tiny", 8000, ""),
    ("a-model-with-a-rather-long-id-2026-12-26", "A Model With A Rather Long Name", 1000000, "        reasoning: true\n        input: [text, image]\n")))
# a conversation that went back twice: to its second prompt, and into a reply
BRANCHES = [{"user": "Write the parser"}, {"say": "A parser is there.\n\n```c\nint parse(void);\n```\n\nSee https://example.com/spec"},
            {"user": "Add tests for it"}, {"tool": "bash", "args": {"command": "make test"}, "text": "ok 3\n", "details": {}}, {"say": "Three tests."},
            {"user": "Now the docs"}, {"say": "Documented."}, {"label": "documented"}, {"parent": "00001006"}, {"user": "Benchmark it instead"}, {"say": "Fast enough."},
            {"parent": "00001003"}, {"user": "Add a fuzzer"}, {"say": "> It found\n> a bug."}, {"user": "Fix the bug"}, {"say": "Fixed."}]

STEADY = "display:\n  smoothStreaming: false\n"
SCENARIOS = {
    "stream": {"steps": [("say", STREAM), ("say", LONG), ("say", "think:a hidden thought\\nwith two lines|short answer"),
                         ("say", "md:table"), ("key", "\x0f"), ("key", "\x14"), ("key", "\x14")]},
    "motion": {"motion": True, "config": "", "steps": [("say", STREAM), ("say", TOOLS), ("say", LONG)]},
    "tools": {"steps": [("say", TOOLS), ("key", "\x0f"), ("key", "\x0f"), ("say", "!seq 1 5"), ("say", LONG), ("say", TOOLS)]},
    "concise": {"config": "display:\n  toolActivity: concise\n  smoothStreaming: false\n",
                "steps": [("say", TOOLS), ("say", "say:between"), ("say", TOOLS), ("key", "\x0f")]},
    "overlays": {"steps": [("say", LONG), ("key", "/"), ("key", "mo"), ("key", ESC), ("key", "\x15"), ("say", "/hotkeys"), ("key", PGDN),
                           ("key", ESC), ("say", "/settings"), ("key", DOWN), ("key", DOWN), ("key", "\x1b[C"), ("key", ESC), ("say", "/model"),
                           ("key", DOWN), ("key", ESC), ("key", "\x12"), ("key", "lorem"), ("key", ESC), ("say", "/resume"), ("key", ESC),
                           ("say", "/tree"), ("key", UP), ("key", ESC), ("say", "/context"), ("key", ESC), ("key", "\x10"), ("wait", 4500),
                           ("say", "say:after the overlays")]},
    "ask": {"steps": [("say", "calls:" + json.dumps([["ask", {"questions": [{"id": "q", "question": "Which one?", "options": [
                          {"label": "Left"}, {"label": "Right"}]}]}]])), ("key", DOWN), ("key", ENTER), ("say", "say:thanks")]},
    "selectors": {"session": 12, "models": MODELS, "steps": [
        ("say", "/effort"), *keys(DOWN, UP, ESC), ("say", "/login"), *keys(DOWN, PGDN, "anthropic", DOWN, CLEAR, "zzz", ESC, ESC),
        ("say", "/logout"), *keys(ESC), ("say", "/resume"), *keys("quest", DOWN, ESC, ESC), ("say", "/tree"), *keys(UP, UP, LEFT, RIGHT, "w3", ESC, ESC),
        ("key", ESC), ("key", ESC), *keys(UP, DOWN, ESC), ("say", "/move"), *keys(ESC), ("size", (70, 18)),
        ("say", "/tree"), *keys(UP, ESC), ("say", "say:after the selectors")]},
    "model-picker": {"models": MODELS, "steps": [
        ("say", "say:first"), *keys("\x1bp", DOWN, DOWN, RIGHT, LEFT, "think", CLEAR, "nothing like it", CLEAR, "@", CLEAR, TAB, "\x1b[Z", ESC),
        *keys("\x1bp", "\x1bp", ESC, "\x1bp", DOWN, ENTER), ("say", "say:with another"), ("say", "/switch"), ("size", (72, 18)), *keys(DOWN, ESC)]},
    "models": {"models": MODELS, "steps": [
        ("say", "/model"), *keys(DOWN, DOWN, PGDN, PGUP, TAB, TAB, "\x1b[Z", RIGHT, LEFT, "mock", DOWN, CLEAR, "zzz", CLEAR), ("size", (80, 20)), *keys(DOWN, ENTER, DOWN, ESC, ESC, ESC),
        ("say", "/model"), *keys("think", ENTER, ENTER, ESC, ESC, ESC), ("say", "say:after the models")]},
    "agents": {"steps": [
        ("say", "/agents"), *keys(DOWN, DOWN, UP, "sco", CLEAR, "zzz", CLEAR, TAB, DOWN, UP, "\x1b[Z", ENTER, RIGHT, LEFT, ENTER, ESC, ESC), ("size", (80, 20)),
        *keys(DOWN, ESC, ESC), ("say", "/hub"), *keys(TAB, DOWN, ESC, ESC), ("say", "say:after the agents")]},
    # Rows, their order and their descriptions follow omp's data since v19.8.11: the pages that changed are named.
    "settings": {"steps": [
        ("say", "/settings"), *keys(DOWN, DOWN, ENTER, DOWN, "tit", ESC, PGDN, PGUP, TAB, DOWN, TAB, RIGHT, PGDN, DOWN, ENTER, ESC), ("size", (80, 24)), *keys(DOWN, UP),
        *keys(LEFT, "border", DOWN, ENTER, CLEAR, "zzzz"), ("size", (100, 30)), *keys(ESC, ESC), ("say", "/settings"), *keys("max in-flight", ENTER, ESC, ESC, ESC),
        ("say", "/settings"), *keys("hindsight api url", ENTER, "x", ESC, ESC, ESC), ("say", "say:after the settings")]},
    "settings-data": {"steps": [
        ("say", "/settings"), *[("key", RIGHT, "rows, sections and descriptions from omp's data") for _ in range(9)], ("key", ESC, "the same page closes"),
        ("say", "say:after the pages")]},
    "usage": {"usage": True, "steps": [
        ("say", "say:first"), ("say", "/usage"), ("wait", 1500), *keys(DOWN, TAB, DOWN, PGDN, TAB, "r"), ("wait", 1500), ("size", (80, 20)), *keys(TAB, ESC, ESC),
        ("say", "say:after the usage")]},
    "history": {"steps": [
        ("say", "say:alpha one"), ("say", "say:beta two"), ("say", "say:alpha three\nover two lines"), *keys("\x12", UP, DOWN, "alpha", "\x12", DOWN, UP, " th", "zzz", CLEAR, ESC),
        *keys("draft", "\x12", "beta", ENTER, CLEAR, UP, UP, DOWN, CLEAR), ("size", (70, 16)), *keys("\x12", "two", ESC), ("say", "say:after the history")]},
    "approval": {"config": STEADY + "tools:\n  approvalMode: always-ask\n", "steps": [
        # the clock beside a waiting call ticks every second: `say` would wait for it to rest
        ("start", calls(["bash", {"command": "echo one; echo two"}])), ("wait", 900), *keys(DOWN, DOWN, UP, UP), ("wait", 900), ("key", ENTER), ("wait", 900),
        ("start", calls(["write", {"path": "b.txt", "content": "one\ntwo\n"}], ["edit", {"path": "b.txt", "edits": [{"op": "replace"}]}])), ("wait", 900), ("key", ENTER), ("wait", 900),
        ("key", ESC), ("wait", 900), ("start", calls(["bash", {"command": "echo " + "long " * 80}])), ("wait", 900), ("size", (70, 18)), *keys("\x0f", "\x0f", DOWN, DOWN, DOWN),
        *keys("no, do it", CLEAR, DOWN, ENTER), ("wait", 900), ("start", calls(["bash", {"command": "echo of the session"}])), ("wait", 900), ("say", "say:after the approvals")]},
    "ask-form": {"config": STEADY + "ask:\n  timeout: 90\n", "steps": [
        ("start", calls(["ask", {"html": FORM}])), ("wait", 900), *keys(DOWN, ENTER, " ", DOWN, " ", "n", "a note", ENTER, TAB, "19", TAB, "\x7f9", TAB, " ", DOWN, ENTER, PGUP, PGDN, TAB),
        ("size", (64, 18)), *keys(UP, UP, "\x1bh", "\x1bh", ESC, "a draft", "\x1b[Z", TAB), *keys(ESC, CLEAR, UP, PGDN, PGDN, PGDN, TAB, "more", TAB, ENTER), ("wait", 900),
        ("start", calls(["ask", {"html": "<form><p>Skip?</p><label><input type=checkbox name=a> Yes</label></form>"}])), ("key", ESC), ("start", "say:instead"), ("wait", 900)]},
    "plan": {"steps": [
        ("say", "/plan"), ("say", calls(["write", {"path": "local://retry-plan.md", "content": PLAN}], ["bash", {"command": "propose --title retry"}])), ("wait", 900),
        *keys(DOWN, DOWN, "d", "u", PGDN, PGUP, TAB, DOWN, TAB, "?", RIGHT, LEFT), ("size", (76, 18)), *keys(DOWN, UP, ESC), ("wait", 900),
        ("say", calls(["bash", {"command": "propose --title retry"}])), ("wait", 900), ("key", ENTER), ("wait", 900), ("say", "say:after the plan")]},
    "resize": {"steps": [("say", LONG), ("say", TOOLS), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:between sizes"),
                         ("say", "/settings"), ("size", (90, 24)), ("key", ESC), ("size", (90, 18)), ("say", LONG)]},
    "resize-append": {"config": STEADY + "tui:\n  resizeScrollback: append\n",
                      "steps": [("say", LONG), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:x")]},
    "resize-preserve": {"config": STEADY + "tui:\n  resizeScrollback: preserve\n",
                        "steps": [("say", LONG), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:x")]},
    "fullscreen": {"config": STEADY + "tui:\n  screen: fullscreen\n", "steps": [
        ("say", LONG), ("key", PGUP), ("key", PGUP), ("key", "\x1b[1;5B"), ("key", "\x1b[<64;5;5M"), ("wait", 400), ("key", "\x1b[<65;5;5M"),
        ("key", "\x1b[<0;3;3M"), ("key", "\x1b[<32;12;5M"), ("key", "\x1b[<0;12;5m"), ("key", "\x1b/"), ("key", "p7_"), ("key", ENTER), ("key", ESC),
        ("key", "\x1b[5;3~"), ("key", "\x1b[1;5F"), ("say", TOOLS), ("size", (90, 24)), ("say", "/settings"), ("key", ESC), ("say", STREAM)]},
    "fullscreen-plain": {"config": STEADY + "tui:\n  screen: fullscreen\n  scrollbar: false\n", "steps": [("say", LONG), ("key", PGUP), ("say", TOOLS)]},
    "mouse": {"config": STEADY + "tui:\n  mouse: true\n", "steps": [("say", LONG), ("key", "\x1b[<35;5;5M"), ("key", "\x1b[<0;5;5M"), ("say", "say:clicked")]},
    "resume": {"session": 260, "steps": [("say", "say:first"), ("say", TOOLS), ("key", "\x0f"), ("key", "\x14"), ("size", (90, 24)), ("say", STREAM), ("say", "/compact"),
                                         ("say", "say:compacted")]},
    "messages": {"session": MESSAGES, "config": STEADY + "  cacheMissMarker: true\n  usage:\n    items: [turn.time, turn.tokens, turn.cost, request.stamp, request.input, request.output, request.cost]\n",
                 "steps": [("key", "\x0f"), ("size", (60, 24)), ("key", "\x0f"), ("key", "\x14"), ("say", STREAM), ("key", "\x14"), ("say", "/fork"), ("say", "/new")]},
    # what a reply shows while it waits, thinks unseen, fails and is tried again
    "waiting": {"motion": True, "config": "display:\n  requestStatusDelaySeconds: 0\nhideThinkingBlock: true\n", "steps": [
        ("say", "slow:3:" + words(12, "s")), ("say", STREAM), ("key", "\x0f"), ("say", "slow:2:x"), ("say", "failfor:1:503:busy|say:recovered"), ("wait", 9000)]},
    # the live rows over the composer: a titled session's working row, compactions, the plan folded into the row
    "dock": {"motion": True, "config": STEADY + "compaction:\n  keepRecentTokens: 1\n", "steps": [
        ("say", "say:first SLOWSUMMARY"), ("say", "/rename Park tests"), ("say", "slow:2:titled"), ("start", "/compact soft"), ("wait", 900), ("key", ESC),
        ("wait", 600), ("start", "slow:3:beside"), ("start", "/handoff"), ("wait", 9000),
        ("say", "seq:" + json.dumps([["todo", {"op": "init", "list": [{"phase": "Look", "items": ["Read it", "Fix it"]}, {"phase": "Then", "items": ["Test it"]}]}]])),
        ("size", (100, 16)), ("start", "slow:2:folded"), ("wait", 3500), ("start", "/compact soft"), ("wait", 900), ("key", ESC), ("wait", 600)]},
    # background jobs, which a message sent while their command runs makes of them; without motion, or a step would last as long as they
    "jobs": {"steps": [
        ("start", "batch:" + json.dumps([["bash", {"i": "Nightly build", "command": "echo one; sleep 4; echo two; sleep 40"}]])), ("start", "go on"), ("wait", 700),
        ("start", "batch:" + json.dumps([["bash", {"command": "sleep 41"}]])), ("start", "go on"), ("wait", 700),
        ("start", "batch:" + json.dumps([["bash", {"i": "Third", "command": "echo three; sleep 42"}]])), ("start", "go on"), ("wait", 3000), ("key", ESC),
        ("wait", 1500), ("say", "/jobs kill all"), ("wait", 700), ("start", "bash:sleep 30"), ("key", ESC), ("wait", 700)]},
    # saved sessions (tests/fixtures/tsp/sessions.setup.sh) and a conversation with branches: the pickers over them
    "sessions": {"setup": "sessions.setup.sh", "steps": [
        ("say", "/resume"), ("key", DOWN), ("key", UP), ("key", UP), ("key", "\x1be"), ("key", DOWN), ("key", UP), ("key", "\x1be"), ("key", "\x1b[H"), ("key", DOWN),
        ("key", "\x1bk"), ("key", "\x1bOQ"), ("key", " two\x7f"), ("key", ENTER), ("key", "\x1bK"), ("key", "\x7f"), ("key", DOWN), ("key", ENTER), ("key", "\x7f"),
        ("key", ENTER), ("key", "parser"), ("key", DOWN), ("key", " fzz"), ("key", "\x15"), ("key", "\t"), ("wait", 600), ("key", "alpha"), ("size", (60, 16)), ("key", "\x15"),
        ("key", "\x1b[F"), ("key", ENTER), ("wait", 600), ("say", "/resume"), ("key", ESC)]},
    "branches": {"session": BRANCHES, "steps": [
        ("say", "/tree"), ("key", UP), ("key", UP), ("key", "\x0f"), ("key", "\x0f"), ("key", "L"), ("key", " mark"), ("key", ENTER), ("key", "docs"), ("key", ESC), ("key", "\t"), ("key", UP),
        ("key", DOWN), ("key", "\t"), ("key", ESC), ("start", ESC), ("key", ESC), ("key", UP), ("key", UP), ("key", "\x1b[D"), ("key", "\x1b[C"), ("key", PGUP), ("key", ESC),
        ("say", "/copy"), ("key", UP), ("key", "\x1b[C"), ("key", DOWN), ("key", "\x1b[D"), ("key", ESC), ("size", (70, 18)), ("say", "/tree"), ("key", UP), ("key", ENTER),
        ("key", ESC), ("key", ESC)]},
    "hub": {"steps": [
        ("say", "call:task:" + json.dumps({"context": "ctx", "tasks": [{"name": "Alpha", "task": "seq:" + json.dumps([["read", {"path": "big.txt"}], ["bash", {"command": "exit 3"}]])}]})), ("wait", 900),
        ("say", "call:task:" + json.dumps({"context": "ctx", "tasks": [{"name": "Beta", "task": "say:beta done"}]})), ("wait", 900),
        ("key", "\x1ba"), ("key", DOWN), ("key", UP), ("key", "\t"), ("key", PGDN), ("key", "\t"), ("key", "/"), ("key", "bt"), ("key", ENTER), ("key", ESC), ("key", "t"), ("key", "t"), ("key", "r"),
        ("key", "x"), ("wait", 300), ("key", "r"), ("key", "2"), ("key", UP), ("key", "f"), ("key", "f"), ("key", "f"), ("key", "f"), ("key", "s"), ("key", "s"), ("key", "s"), ("key", "/"),
        ("key", "exit"), ("key", ENTER), ("key", ENTER), ("key", "\x0f"), ("key", PGUP), ("key", "j"), ("key", "G"), ("key", "say:more"), ("key", ENTER), ("wait", 900), ("key", "draft"), ("key", ESC),
        ("size", (70, 18)), ("key", ESC), ("key", ESC), ("key", "1"), ("key", ENTER), ("wait", 300), ("key", ESC)]},
    "queue": {"steps": [("start", "slow:2:" + words(20, "s")), ("say", "say:steered"), ("say", "fail:400:broken request"), ("say", "say:after")]},
}


def write_session(path, cwd, turns):
    spec = turns if isinstance(turns, list) else []
    for i in range(turns if isinstance(turns, int) else 0):
        spec.append({"user": "question %d" % i})
        if i % 3 == 0:
            spec.append({"tool": "bash", "args": {"command": "echo %d" % i}, "text": "%d\nmore\n" % i, "details": {}})
        if i % 7 == 0:
            spec.append({"tools": [{"tool": "read", "args": {"path": "f%d.c" % j}, "text": "1|x", "details": {}} for j in range(3)]})
        spec.append({"say": "Answer **%d**: %s\n\n```py\nprint(%d)\n```" % (i, words(6, "w"), i)})
    with open(path + ".spec", "w") as f:
        json.dump(spec, f)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "mksession.py"), path + ".spec", cwd, path], check=True)


class Clock:
    """the shared memory of detclock.c (its shared_t and slot_t)"""
    HEAD, SLOT, SLOTS = struct.Struct("=qqqQiI"), struct.Struct("=iiIIIIq"), 16384
    RUN, WAIT, READY, BLOCKED, HELPER = range(5)
    NEVER = (1 << 63) - 1

    def __init__(self, path):
        with open(path, "w+b") as f:
            f.truncate(self.HEAD.size + self.SLOT.size * self.SLOTS)
            self.mem = mmap.mmap(f.fileno(), 0)
        self.set_now(100000 * 1000 * MS)  # as if the machine had been up for a while

    now = property(lambda self: struct.unpack_from("=q", self.mem, 0)[0])
    tty_out = property(lambda self: struct.unpack_from("=q", self.mem, 8)[0])
    tty_in = property(lambda self: struct.unpack_from("=q", self.mem, 16)[0])

    def set_now(self, ns):
        struct.pack_into("=q", self.mem, 0, ns)

    def watch(self, tty, pid):
        struct.pack_into("=Qi", self.mem, 24, tty, pid)

    def slots(self):
        """{(pid, tid): (state, gen, looks, until, offset)}"""
        used = min(struct.unpack_from("=I", self.mem, 36)[0], self.SLOTS)
        data = self.mem[self.HEAD.size:self.HEAD.size + used * self.SLOT.size]
        return {(p, t): (state, gen, looks, until, self.HEAD.size + i * self.SLOT.size)
                for i, (p, t, state, gen, looks, _, until) in enumerate(self.SLOT.iter_unpack(data)) if p}

    def grant(self, at):
        n = struct.unpack_from("=I", self.mem, at + 20)[0]
        struct.pack_into("=I", self.mem, at + 20, (n + 1) & 0xffffffff)


def tree(pid):
    out, todo = [], [pid]
    while todo:
        p = todo.pop()
        try:
            tids = os.listdir("/proc/%d/task" % p)
            for t in tids:
                with open("/proc/%d/task/%s/children" % (p, t)) as f:
                    todo += map(int, f.read().split())
        except OSError:
            continue
        out.append((p, [int(t) for t in tids]))
    return out


def switches(pid, tid):
    """how often a sleeping thread was switched out, None while it can run"""
    try:
        with open("/proc/%d/task/%d/status" % (pid, tid)) as f:
            s = f.read()
    except OSError:
        return -1  # gone
    if s.split("State:\t", 1)[1][0] not in "SZXTt":
        return None
    return sum(int(line.split()[1]) for line in s.splitlines() if "ctxt_switches" in line)


class Run:
    def __init__(self, binary, sc, size, port, usage_port, d, session):
        shutil.rmtree(d, ignore_errors=True)
        self.agent, work, home = d + "/agent", d + "/work", d + "/home"
        for p in (self.agent, work, home, d + "/tmp", work + "/.git"):
            os.makedirs(p)
        with open(work + "/big.txt", "w") as f:
            f.write("".join("line %d\n" % i for i in range(1, 60)))
        with open(self.agent + "/models.yml", "w") as f:
            f.write("providers:\n  mock:\n    baseUrl: http://127.0.0.1:%d/v1\n    apiKey: MOCK_KEY\n    api: openai-completions\n"
                    "    models:\n      - id: mock-1\n        name: Mock One\n        contextWindow: 100000\n        maxTokens: 4096\n" % port + sc.get("models", ""))
            if sc.get("usage"):
                f.write("  zai:\n    baseUrl: http://127.0.0.1:%d/api/coding/paas/v4\n" % usage_port)
        if sc.get("usage"):
            with open(self.agent + "/auth.json", "w") as f:
                json.dump({"zai": {"type": "api_key", "key": "zai-mock-key"}}, f)
        with open(self.agent + "/config.yml", "w") as f:
            f.write("setupVersion: 3\nmodelRoles:\n  default: mock/mock-1\nstartup:\n  checkUpdate: false\ncomposer:\n  predictions: false\n"
                    "recap:\n  enabled: false\n" + sc.get("config", STEADY))
        if sc.get("setup"):
            subprocess.run([os.path.join(HERE, "../fixtures/tsp", sc["setup"]), self.agent, work], check=True, stdin=subprocess.DEVNULL, env=dict(os.environ, TMPDIR=d + "/tmp"))
        args = [binary] + ([] if sc.get("motion") else ["--motion", "none"])
        if session:
            shutil.copy(session, d + "/session.jsonl")
            args += ["--resume", d + "/session.jsonl"]
        self.clock = Clock(d + "/clock")
        if TRACE:
            self.trace = open("%s-%s-%s.log" % (TRACE, os.path.basename(os.path.dirname(d)), os.path.basename(binary)), "w")
        base = {k: v for k, v in os.environ.items() if k in ("PATH", "USER", "SHELL")}
        base.update(LD_PRELOAD=os.environ["BYTEDIFF_PRELOAD"], DETCLOCK=d + "/clock", LANG="C.UTF-8", TZ="UTC", TMPDIR=d + "/tmp")
        # Threads that wait for the interpreter's lock would ask for it at deadlines of their own: once in a (clock's) day is enough.
        # The kernel works on real time: it tries again when the backlog is full, and holds small writes back for an acknowledgement.
        mock = "import runpy, socketserver, sys; sys.setswitchinterval(86400); socketserver.TCPServer.request_queue_size = 128; socketserver.StreamRequestHandler.disable_nagle_algorithm = True; sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name='__main__')"
        self.mocks = [self.serve(mock, "mock_openai.py", port, d, dict(base, MOCK_DELAY=os.environ.get("BYTEDIFF_PACE", "0.12"), MOCK_LOG=d + "/req.jsonl"))]
        if sc.get("usage"):
            self.mocks.append(self.serve(mock, "mock_usage.py", usage_port, d, base))
        env = dict(base, HOME=home, OMC_CODING_AGENT_DIR=self.agent, PI_CODING_AGENT_DIR=home + "/.omp/agent", TERM="xterm-256color",
                   COLORTERM="truecolor", TERM_PROGRAM="ghostty", OMC_NO_UPDATE_CHECK="1", OMC_PLATFORM="linux", PI_NO_DESKTOP_NOTIFY="1",
                   MOCK_KEY="x")
        go, start = os.pipe()
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.read(go, 1)
            os.chdir(work)
            os.execve(binary, args, env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", size[1], size[0], 0, 0))
        self.tty = os.open(os.ptsname(self.fd), os.O_RDWR | os.O_NOCTTY)
        self.clock.watch(os.fstat(self.tty).st_rdev, self.pid)
        os.write(start, b"x")
        os.close(go), os.close(start)
        self.screen = vt.Screen(*size)
        self.out, self.read, self.sent, self.asked, self.dead = bytearray(), 0, 0, 0, False

    @staticmethod
    def serve(run, script, port, d, env):
        mock = subprocess.Popen([sys.executable, "-I", "-c", run, HERE + "/../e2e/" + script, str(port)], stdin=subprocess.DEVNULL,
                                stdout=open("%s/%s.log" % (d, script), "w"), stderr=subprocess.STDOUT, env=env)
        for _ in range(200):
            try:
                socket.create_connection(("127.0.0.1", port), 1).close()
                return mock
            except OSError:
                time.sleep(0.05)
        raise SystemExit("%s did not start" % script)

    def on_its_way(self):
        """input the kernel has not handed to the terminal's other side yet: it does that on its own time"""
        waiting = struct.unpack("i", fcntl.ioctl(self.tty, termios.FIONREAD, b"\0" * 4))[0]
        return self.clock.tty_in + waiting < self.sent

    # ---------- the terminal ----------

    def write(self, data):
        self.sent += len(data)
        os.write(self.fd, data)

    def drain(self):
        """takes what omc wrote and answers its queries; whether there was anything"""
        got = False
        while select.select([self.fd], [], [], 0)[0] or self.read < self.clock.tty_out:
            data = os.read(self.fd, 1 << 20)
            got = True
            self.read += len(data)
            self.out += data
            self.screen.feed(data)
            while True:  # the replies a terminal gives: primary attributes, the cursor's place
                at = min((i for i in (self.out.find(q, self.asked) for q in (b"\x1b[6n", b"\x1b[c")) if i >= 0), default=-1)
                if at < 0:
                    self.asked = max(self.asked, len(self.out) - 3)
                    break
                cursor = self.out[at:at + 4] == b"\x1b[6n"
                self.asked = at + 3
                self.write(b"\x1b[%d;%dR" % (self.screen.row + 1, min(self.screen.col, self.screen.cols - 1) + 1) if cursor else b"\x1b[?62;22c")
        return got

    # ---------- the clock ----------

    def look(self):
        """every thread's place when all of them wait, else None; and the slots"""
        slots, now, out = self.clock.slots(), self.clock.now, {}
        for pid, tids in tree(self.pid) + [p for mock in self.mocks for p in tree(mock.pid)]:
            for tid in tids:
                s = slots.get((pid, tid))
                if s and s[0] == Clock.HELPER:
                    continue
                if s and s[0] in (Clock.WAIT, Clock.BLOCKED) and s[3] <= now:
                    return None, slots
                if s and s[0] in (Clock.WAIT, Clock.READY):
                    out[pid, tid] = s[:2]
                else:
                    n = switches(pid, tid)
                    if n is None:
                        return None, slots
                    out[pid, tid] = n
        return out, slots

    def settle(self):
        """until nothing can run before the clock moves; whether omc wrote something"""
        wrote, stop, sent = False, time.monotonic() + 120, time.monotonic()
        while True:
            if time.monotonic() > stop:
                raise SystemExit("omc does not come to rest: %r" % (self.look(),))
            self.dead = os.waitid(os.P_PID, self.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT) is not None
            wrote |= self.drain()
            if self.dead:
                break
            before, slots = self.look()
            if before is None:
                time.sleep(0.0002)
                continue
            # Each waiting thread has to look twice more and still find nothing: then no signal, byte or time is under way.
            due = {k: slots[k][2] + 2 for k in before if k in slots and slots[k][0] == Clock.WAIT}
            begun = time.monotonic()
            while due and time.monotonic() < begun + 0.5:  # one that was killed never looks again: then a new look finds it gone
                time.sleep(0.0002)
                slots = self.clock.slots()
                due = {k: n for k, n in due.items() if slots[k][2] < n and slots[k][:2] == before[k]}
            after, slots = self.look()
            if due or after != before or self.clock.tty_out > self.read or select.select([self.fd], [], [], 0)[0]:
                continue
            if self.on_its_way() and time.monotonic() < sent + 1:  # not for ever: a cooked terminal swallows some
                time.sleep(0.0005)
                continue
            ready = [k for k in after if k in slots and slots[k][0] == Clock.READY]
            if ready:  # one thread at a time, the drawing one last
                k = min(ready, key=lambda k: (k[1] == self.pid, -slots[k][4] if NEWEST_FIRST else slots[k][4]))
                self.clock.grant(slots[k][4])
                while self.clock.slots()[k][1] == slots[k][1] and time.monotonic() < stop:
                    time.sleep(0.0001)
                continue
            waits = [k for k in after if k in slots and slots[k][0] in (Clock.WAIT, Clock.BLOCKED)]
            self.until = min((slots[k][3] for k in waits), default=Clock.NEVER)
            if TRACE:
                places = ["%s@%s" % ("ui" if k == (self.pid, self.pid) else "mock" if any(k[0] == mock.pid for mock in self.mocks) else "t",
                                    "-" if slots[k][3] == Clock.NEVER else (slots[k][3] - self.clock.now) // MS) if k in waits else "sleep" for k in after]
                print("%d out %d: %s" % (self.clock.now // MS, len(self.out), " ".join(sorted(places))), file=self.trace)
            break
        return wrote

    def pump(self, quiet, limit=60000):
        """moves the clock until omc wrote nothing for `quiet` ms; returns what it wrote"""
        at, last = len(self.out), self.clock.now
        end = last + limit * MS
        while True:
            if self.settle():
                last = self.clock.now
            stop = min(last + quiet * MS, end)
            if self.dead or self.clock.now >= stop:
                return bytes(self.out[at:])
            self.clock.set_now(min(self.until, stop))

    # ---------- the script ----------

    def step(self, kind, arg):
        if kind in ("say", "start"):
            text = arg.encode()
            # as a paste, so the draft is one frame and no completion list opens for it
            self.write(b"\x1b[200~" + text + b"\x1b[201~" if len(text) > 40 else text)
            out = self.pump(QUIET)
            self.write(b"\r")
            return out + self.pump(300 if kind == "start" else 1300)
        if kind == "key":
            self.write(arg.encode())
            return self.pump(QUIET)
        if kind == "size":
            self.screen.resize(*arg)
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", arg[1], arg[0], 0, 0))
            return self.pump(800)
        if kind == "wait":
            return self.pump(arg)
        raise SystemExit("unknown step " + kind)

    def play(self, steps):
        """[(bytes, the terminal's state after them)] per step"""
        done = []
        try:
            for kind, arg, *_ in [("wait", 1500)] + steps + [("key", "\x15"), ("key", "\x04")]:
                done.append((self.step(kind, arg), self.screen.state()))
        finally:
            for pid in (self.pid, *(mock.pid for mock in self.mocks)):
                try:
                    os.kill(pid, signal.SIGKILL)
                except OSError:
                    pass
            os.waitpid(self.pid, 0)
            for mock in self.mocks:
                mock.wait()
            os.close(self.fd)
            os.close(self.tty)
        return done


HELLO = b'\x1b_tsp;q;{"q":"hello",'


def without_hello(done):
    """The one difference to v19.8.11 there may be: the query for a Tern terminal, once, with the startup probes, right before
    their DA1."""
    out, state = done[0]
    at = out.find(HELLO)
    end = out.find(b"\x1b\\", at) + 2
    if at >= 0 and out[end:end + 3] == b"\x1b[c":
        done[0] = (out[:at] + out[end:], state)
    return done


def clip(b):
    return repr(bytes(b))[2:-1]


def report(i, step, old, new):
    (a, sa), (b, sb) = old, new
    at = next((k for k, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
    same = [x == y for x, y in zip(sa, sb)]
    what = "the same screen and scrollback" if all(same) else "a different " + " and ".join(
        n for n, ok in zip(("scrollback", "screen", "cursor", "buffer"), same) if not ok)
    print("  step %d: %s %.60r: %d bytes, baseline %d, from byte %d on; %s" % (i, step[0], step[1], len(b), len(a), at, what))
    print("      baseline: %s" % clip(a[max(0, at - 100):at + 160]))
    print("      new:      %s" % clip(b[max(0, at - 100):at + 160]))
    for name, x, y in (("scrollback", sa[0], sb[0]), ("screen", sa[1], sb[1])):
        if x == y:
            continue
        k = next((k for k, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y)))
        print("      %s row %d of %d, baseline %d:" % (name, k, len(y), len(x)))
        print("        baseline: %s" % (vt.plain(x[k]) if k < len(x) else "(none)"))
        print("        new:      %s" % (vt.plain(y[k]) if k < len(y) else "(none)"))


def compare(base, new, d, name, size):
    """one scenario at one size; prints the verdict, returns whether it passed"""
    sc, label = SCENARIOS[name], "%s %dx%d" % (name, *size)
    with socket.socket() as s, socket.socket() as u:
        s.bind(("127.0.0.1", 0)), u.bind(("127.0.0.1", 0))
        ports = s.getsockname()[1], u.getsockname()[1]
    session = None
    if sc.get("session"):
        os.makedirs(d, exist_ok=True)
        session = d + "/session.jsonl"
        write_session(session, d + "/run/work", sc["session"])
    start = time.monotonic()
    a, b = (without_hello(Run(binary, sc, size, *ports, d + "/run", session).play(sc["steps"])) for binary in (base, new))
    steps = [("start", "")] + sc["steps"] + [("quit", "clear"), ("quit", "")]
    if SCREENS:
        with open("%s-%s-%dx%d.txt" % (SCREENS, name, *size), "w") as f:
            for i, (_, state) in enumerate(b):
                f.write("==== %d: %s %.80r\n%s\n" % (i, steps[i][0], steps[i][1], "\n".join(vt.plain(r) for r in state[1])))
    named = {i: steps[i][2] for i in range(len(a)) if a[i] != b[i] and len(steps[i]) > 2}
    bad = [i for i in range(len(a)) if a[i] != b[i] and i not in named]
    total = sum(len(s[0]) for s in b)
    print("%s %-28s %8d bytes, %.0f s" % ("DIFF" if bad else "ok  ", label, total, time.monotonic() - start))
    for i, why in named.items():
        print("  step %d differs from the baseline as meant: %s" % (i, why))
    for i in bad[:4]:
        report(i, steps[i], a[i], b[i])
    if len(bad) > 4:
        print("  and %d more steps" % (len(bad) - 4))
    return not bad


def main():
    base, new, d = sys.argv[1:4]
    if len(sys.argv) > 5 and sys.argv[4] == "--one":
        return 0 if compare(base, new, d, sys.argv[5], tuple(map(int, sys.argv[6].split("x")))) else 1
    names = sys.argv[4:] or list(SCENARIOS)
    for n in names:
        if n not in SCENARIOS:
            raise SystemExit("unknown scenario %s (%s)" % (n, ", ".join(SCENARIOS)))

    def one(job):  # a process of its own: pty.fork and threads do not mix
        i, (name, size) = job
        return subprocess.run([sys.executable, "-I", __file__, base, new, "%s/%02d" % (d, i), "--one", name, "%dx%d" % size],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    failed = 0
    jobs = [(n, z) for n in names for z in SIZES]
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get("BYTEDIFF_JOBS", "3"))) as pool:
        for r in pool.map(one, enumerate(jobs)):
            failed += r.returncode != 0
            sys.stdout.write(r.stdout)
            sys.stdout.flush()
    print("%d of %d differ" % (failed, len(jobs)) if failed else "all %d the same, byte for byte" % len(jobs))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
