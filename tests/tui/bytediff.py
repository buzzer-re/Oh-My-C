#!/usr/bin/env python3
"""Drives two omc binaries through the same scripted sessions on a pty and compares every byte they write.
usage: bytediff.py <baseline> <omc> <dir> [scenario ...]     (see bytediff.sh)

A scenario is a list of steps; after each one the driver waits until the terminal has been quiet, so the output splits at the
same places. The wall clock and random bytes are pinned (detclock.c), spinners stand still, model text arrives in chunks
further apart than two frames, and durations and rates are replaced before comparing. Timing still decides now and then
which changes share a frame, between two runs of one binary too. So a step passes when one run of the new binary wrote only
frames that some baseline run wrote as well and both ended the step on the same frame; both binaries run again, up to
BYTEDIFF_RUNS times each, until every step did."""
import difflib, fcntl, json, os, pty, re, select, shutil, signal, struct, subprocess, sys, termios, threading, time

BASE, OMC, D = sys.argv[1:4]
WANT = sys.argv[4:]
if os.path.realpath(BASE) == os.path.realpath(OMC): sys.exit("the same binary twice: for a control run compare it with a copy")
HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = [(100, 20), (140, 40)]
MAX_RUNS = int(os.environ.get("BYTEDIFF_RUNS", "4"))
QUIET = 0.45

UP, DOWN, PGUP, PGDN, ESC, ENTER = "\x1b[A", "\x1b[B", "\x1b[5~", "\x1b[6~", "\x1b", "\r"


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

SCENARIOS = {
    "stream": {"steps": [("say", STREAM), ("say", LONG), ("say", "think:a hidden thought\\nwith two lines|short answer"),
                         ("say", "md:table"), ("key", "\x0f"), ("key", "\x14"), ("key", "\x14")]},
    "tools": {"steps": [("say", TOOLS), ("key", "\x0f"), ("key", "\x0f"), ("say", "!seq 1 5"), ("say", LONG), ("say", TOOLS)]},
    "concise": {"config": "display:\n  toolActivity: concise\n", "steps": [("say", TOOLS), ("say", "say:between"), ("say", TOOLS), ("key", "\x0f")]},
    "overlays": {"steps": [("say", LONG), ("key", "/"), ("key", "mo"), ("key", ESC), ("key", "\x15"), ("say", "/hotkeys"), ("key", PGDN),
                           ("key", ESC), ("say", "/settings"), ("key", DOWN), ("key", DOWN), ("key", "\x1b[C"), ("key", ESC), ("say", "/model"),
                           ("key", DOWN), ("key", ESC), ("key", "\x12"), ("key", "lorem"), ("key", ESC), ("say", "/resume"), ("key", ESC),
                           ("say", "/tree"), ("key", UP), ("key", ESC), ("say", "/context"), ("key", ESC), ("key", "\x10"), ("wait", 4.5),
                           ("say", "say:after the overlays")]},
    "ask": {"steps": [("say", "calls:" + json.dumps([["ask", {"questions": [{"id": "q", "question": "Which one?", "options": [
                          {"label": "Left"}, {"label": "Right"}]}]}]])), ("key", DOWN), ("key", ENTER), ("say", "say:thanks")]},
    "resize": {"steps": [("say", LONG), ("say", TOOLS), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:between sizes"),
                         ("say", "/settings"), ("size", (90, 24)), ("key", ESC), ("size", (90, 18)), ("say", LONG)]},
    "resize-append": {"config": "tui:\n  resizeScrollback: append\n", "steps": [("say", LONG), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:x")]},
    "resize-preserve": {"config": "tui:\n  resizeScrollback: preserve\n", "steps": [("say", LONG), ("size", (80, 16)), ("size", (120, 30)), ("say", "say:x")]},
    "fullscreen": {"config": "tui:\n  screen: fullscreen\n", "steps": [
        ("say", LONG), ("key", PGUP), ("key", PGUP), ("key", "\x1b[1;5B"), ("key", "\x1b[<64;5;5M"), ("wait", 0.4), ("key", "\x1b[<65;5;5M"),
        ("key", "\x1b[<0;3;3M"), ("key", "\x1b[<32;12;5M"), ("key", "\x1b[<0;12;5m"), ("key", "\x1b/"), ("key", "p7_"), ("key", ENTER), ("key", ESC),
        ("key", "\x1b[5;3~"), ("key", "\x1b[1;5F"), ("say", TOOLS), ("size", (90, 24)), ("say", "/settings"), ("key", ESC), ("say", STREAM)]},
    "fullscreen-plain": {"config": "tui:\n  screen: fullscreen\n  scrollbar: false\n", "steps": [("say", LONG), ("key", PGUP), ("say", TOOLS)]},
    "mouse": {"config": "tui:\n  mouse: true\n", "steps": [("say", LONG), ("key", "\x1b[<35;5;5M"), ("key", "\x1b[<0;5;5M"), ("say", "say:clicked")]},
    "resume": {"session": 260, "steps": [("say", "say:first"), ("say", TOOLS), ("key", "\x0f"), ("key", "\x14"), ("size", (90, 24)), ("say", STREAM), ("say", "/compact"),
                                         ("say", "say:compacted")]},
    "queue": {"steps": [("start", "slow:2:" + words(20, "s")), ("say", "say:steered"), ("say", "fail:400:broken request"), ("say", "say:after")]},
}


def session(path, cwd, turns):
    spec = []
    for i in range(turns):
        spec.append({"user": "question %d" % i})
        if i % 3 == 0:
            spec.append({"tool": "bash", "args": {"command": "echo %d" % i}, "text": "%d\nmore\n" % i, "details": {}})
        if i % 7 == 0:
            spec.append({"tools": [{"tool": "read", "args": {"path": "f%d.c" % j}, "text": "1|x", "details": {}} for j in range(3)]})
        spec.append({"say": "Answer **%d**: %s\n\n```py\nprint(%d)\n```" % (i, words(6, "w"), i)})
    with open(path + ".spec", "w") as f:
        json.dump(spec, f)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "mksession.py"), path + ".spec", cwd, path], check=True)


class Run:
    def __init__(self, binary, sc, size, port, slot):
        """slot: one letter, the run's own directory (as long as any other, and hidden from the comparison)"""
        d = "%s/%s/run" % (D, slot)
        shutil.rmtree(d, ignore_errors=True)
        self.agent, work, home = d + "/agent", d + "/work", d + "/home"
        for p in (self.agent, work, home, d + "/tmp", work + "/.git"):
            os.makedirs(p)
        with open(work + "/big.txt", "w") as f:
            f.write("".join("line %d\n" % i for i in range(1, 60)))
        with open(self.agent + "/models.yml", "w") as f:
            f.write("providers:\n  mock:\n    baseUrl: http://127.0.0.1:%d/v1\n    apiKey: MOCK_KEY\n    api: openai-completions\n"
                    "    models:\n      - id: mock-1\n        name: Mock One\n        contextWindow: 100000\n        maxTokens: 4096\n" % port)
        with open(self.agent + "/config.yml", "w") as f:
            cfg = sc.get("config", "")
            f.write("setupVersion: 3\nmodelRoles:\n  default: mock/mock-1\nstartup:\n  checkUpdate: false\ncomposer:\n  predictions: false\n"
                    "recap:\n  enabled: false\n")
            f.write(cfg)
            if not cfg.startswith("display:"):
                f.write("display:\n  smoothStreaming: false\n")
            else:
                f.write("  smoothStreaming: false\n")
        args = [binary, "--motion", "none"]
        if sc.get("session"):
            path = d + "/session.jsonl"
            session(path, work, sc["session"])
            args += ["--resume", path]
        env = {k: v for k, v in os.environ.items() if k in ("PATH", "LANG", "LC_ALL", "USER", "SHELL")}
        env.update(HOME=home, OMC_CODING_AGENT_DIR=self.agent, PI_CODING_AGENT_DIR=home + "/.omp/agent", TERM="xterm-256color", COLORTERM="truecolor",
                   TERM_PROGRAM="ghostty", TMPDIR=d + "/tmp", OMC_NO_UPDATE_CHECK="1", OMC_PLATFORM="linux", PI_NO_DESKTOP_NOTIFY="1",
                   MOCK_KEY="x", LD_PRELOAD=os.environ["BYTEDIFF_PRELOAD"], LANG="C.UTF-8", TZ="UTC")
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", size[1], size[0], 0, 0))
            os.chdir(work)
            os.execve(binary, args, env)
        self.buf = bytearray()
        self.steps = []

    def pump(self, quiet, limit=60):
        """collects output until `quiet` seconds pass without any"""
        out, end, last = bytearray(), time.time() + limit, time.time()
        while time.time() < end and time.time() - last < quiet:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if not r:
                continue
            try:
                data = os.read(self.fd, 1 << 20)
            except OSError:
                break
            if not data:
                break
            out += data
            last = time.time()
            # the replies a terminal gives: primary attributes, the cursor's row
            if b"\x1b[6n" in data:
                os.write(self.fd, b"\x1b[1;1R")
            if b"\x1b[c" in data:
                os.write(self.fd, b"\x1b[?62;22c")
        return bytes(out)

    def step(self, kind, arg):
        if kind in ("say", "start"):
            text = arg.encode()
            # as a paste, so the draft is one frame and no completion list opens for it
            os.write(self.fd, b"\x1b[200~" + text + b"\x1b[201~" if len(text) > 40 else text)
            out = self.pump(QUIET)
            os.write(self.fd, b"\r")
            return out + self.pump(0.3 if kind == "start" else 1.3)
        if kind == "key":
            os.write(self.fd, arg.encode())
            return self.pump(QUIET)
        if kind == "size":
            fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", arg[1], arg[0], 0, 0))
            os.kill(self.pid, signal.SIGWINCH)
            return self.pump(0.8)
        if kind == "wait":
            return self.pump(arg)
        raise SystemExit("unknown step " + kind)

    def play(self, steps):
        self.steps = [self.pump(1.5)]
        for kind, arg in steps:
            self.steps.append(self.step(kind, arg))
        os.write(self.fd, b"\x15")
        self.pump(QUIET)
        os.write(self.fd, b"\x04")
        self.steps.append(self.pump(QUIET, 10))
        try:
            os.kill(self.pid, signal.SIGKILL)
        except OSError:
            pass
        os.waitpid(self.pid, 0)
        os.close(self.fd)
        return self.steps


SUBST = [
    (rb"\x1b_tsp;q;\{[^\x1b]*\}\x1b\\", b""),  # the hello query, which releases up to v19.8.11 did not send
    (rb"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", b"<uuid>"),
    (rb"\b\d{1,2}:\d\d(:\d\d)?( [AP]M)?\b", b"<clock>"),
    (rb"\b(\d+m )?\d+(\.\d+)?(ms|s)\b", b"<t>"),
    (rb"\b\d+(\.\d+)?( tok/s|/s)", b"<rate>"),
    (rb"<t>( ago)?", b"<t>"),
    (rb"/[a-d]/run/", b"/_/run/"),
]


def frames(raw, intro=False):
    """`intro`: the logo's sweep runs on the monotonic clock, so its colors differ in every run"""
    for pat, rep in SUBST + ([(rb"38;2;\d+;\d+;\d+", b"<rgb>")] if intro else []):
        raw = re.sub(pat, rep, raw)
    out = []
    for f in raw.split(b"\x1b[?2026h"):
        # a duration that changed its length moves the padding after it
        f = re.sub(rb"(<(?:t|rate|clock)>[^\n]*?) {2,}", rb"\1  ", f)
        if f and (not out or out[-1] != f):
            out.append(f)
    return out


def unseen(new, base):
    """the frames of a run's step that no baseline run wrote, and the last one when none of them ended on it"""
    seen = {f for run in base for f in run}
    odd = [f for f in new if f not in seen]
    if not odd and (new or [b""])[-1] not in [(run or [b""])[-1] for run in base]:
        odd = new[-1:]
    return odd


def show(frames, base):
    near = [f for run in base for f in run]
    for f in frames[:3]:
        print("    new:      %s" % clip(f))
        close = max(near, key=lambda g: difflib.SequenceMatcher(None, f[:4000], g[:4000], autojunk=False).quick_ratio(), default=b"")
        at = next((i for i, (x, y) in enumerate(zip(f, close)) if x != y), min(len(f), len(close)))
        print("    baseline: %s" % clip(close))
        print("    differ at byte %d: %r / %r" % (at, bytes(f[max(0, at - 30):at + 60]), bytes(close[max(0, at - 30):at + 60])))


def clip(f):
    r = repr(bytes(f))[2:-1]
    return r if len(r) < 600 else r[:600] + " …"


def play(sc, port):
    """one run of each binary at each size, side by side: {size: (baseline steps, new steps)}"""
    out, threads = {}, []

    def one(binary, size, slot):
        raw = Run(binary, sc, size, port, slot).play(sc["steps"])
        out[size, binary] = [frames(s, i == 0) for i, s in enumerate(raw)], sum(map(len, raw))

    for i, size in enumerate(SIZES):
        for j, binary in enumerate((BASE, OMC)):
            threads.append(threading.Thread(target=one, args=(binary, size, "abcd"[2 * i + j])))
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    return out


def main():
    failed = 0
    port = int(os.environ["BYTEDIFF_PORT"])
    names = WANT or list(SCENARIOS)
    for name in names:
        sc = SCENARIOS[name]
        base, new, total, bad = {z: [] for z in SIZES}, {z: [] for z in SIZES}, {}, {}
        for run in range(MAX_RUNS):
            got = play(sc, port)
            for z in SIZES:
                base[z].append(got[z, BASE][0])
                new[z].append(got[z, OMC][0])
                total[z] = got[z, OMC][1]
                # each step on its own: what differs by timing in one step does not hide the next
                bad[z] = [i for i in range(len(base[z][0])) if not any(not unseen(b[i], [a[i] for a in base[z]]) for b in new[z])]
            if not any(bad.values()):
                break
        for size in SIZES:
            label = "%s %dx%d" % (name, *size)
            if not bad[size]:
                print("ok   %-28s %7d bytes, %d run(s)" % (label, total[size], run + 1), flush=True)
                continue
            failed += 1
            steps = [("start", "")] + sc["steps"] + [("quit", "")]
            print("DIFF %s" % label)
            for i in bad[size]:
                print("  step %d: %s %.60r" % (i, steps[i][0], steps[i][1]))
                seen = [a[i] for a in base[size]]
                show(min((unseen(b[i], seen) for b in new[size]), key=len), seen)
            sys.stdout.flush()
    return 1 if failed else 0


sys.exit(main())
