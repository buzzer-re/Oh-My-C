#!/usr/bin/env python3
"""Dev-only fake Tern terminal: runs a program on a pty and speaks the Tern Surface Protocol to it, modelled on omp's
packages/tui/test/native/fake-tern.ts and as strict as Tern's own decoder (lib/term/src/{surface/wire,surface/doc,
screen/surface}.rs): whatever Tern would reject is answered with Tern's `error` event and recorded as an error.

  mock_tern.py [options] -- <program> [args...]
    --script FILE|JSON   steps to play (below); without one the program just runs until it exits
    --dump FILE          write what happened as JSON (below)
    --cols N --rows N    pane size (default 120x40); --cell WxH pixels (default 8x17)
    --timeout SECS       the whole run (default 120); a run that hits it fails
    --tern-env           set the environment of a Tern pane (TERM_PROGRAM=tern, TERM=xterm-kitty, KITTY_WINDOW_ID) and
                         drop the variables of whatever terminal this runs in
    --version N          protocol version answered (default 1); --no-hello never answers; --hello-delay SECS answers
                         late (after DA1); --no-da1 leaves DA1 unanswered
    --features a,b       terminal features (default: Tern's); --kinds a,b (default: Tern's); --credits N; --apc N
    --no-ack             frames are never acknowledged; --allow-errors: exit 0 although the terminal reported errors

Steps (a JSON list; each an object, or a string naming an argument-less one):
  {"wait": COND, "timeout": 20}  COND: {"text": s} a node of an open surface shows s; {"no_text": s}; {"node": {...}} one
                                 matches (k, id, role or any prop); {"no_node": {...}}; {"idle": secs} no message
                                 from the program and no input to it for so long; {"surface": id or true}; {"no_surface": true}; {"output": s} bytes outside TSP
                                 hold s; {"exit": true}; {"any": [COND, ...]}. Several keys must all hold
  {"sleep": secs}, {"keys": s} text and raw bytes, {"key": "enter"|"escape"|"ctrl+c"|...} encoded as Tern does,
  {"paste": s}, {"raw": s} bytes to the program as they are, {"signal": "TERM"}
  {"event": {...}, "node": {...}} a TSP event; `sf` defaults to the live surface, `id` to the first node matching `node`;
                                 `item_node` likewise names `item`
  {"resize": [cols, rows]}, {"evict": [ids]} Tern's retention dropped these nodes, {"drop_blobs": true} and the blobs,
  {"lose": n} the next n frames arrive corrupted, {"ack": bool} stop or go on acknowledging (going on acks what waits)
  {"snapshot": name} keep the documents as they are now

The dump: {exit, error (a failed step or timeout), errors [{t, sf, s, op, msg}], warnings [...], hello (the program's
query), surfaces (open or kept), removed (surfaces as they were when removed), snapshots {name: [surface...]},
blobs {id: {mime, size}}, messages [{t, dir, verb, params, chunks, body}], output (what went to the grid),
reports [[t, sequence]] (OSC strings to the terminal and the title stack, as written, and the names of the snapshots)}.
A surface is {id, mode, title, role, open, focus, suspended, settled, reveals, scrolls, sheets, doc}, `doc` the tree
{id, k, p, c}.
Exit status: 0 fine, 1 protocol errors or a failed step, 2 usage. Importable: MockTern does it all."""
import argparse, base64, binascii, fcntl, hashlib, json, os, pty, re, select, signal, struct, sys, termios, time

KINDS = """col row card section rule spacer text md code diff ansi math image media web kv stats table tree json badge kbd
icon spinner shimmer elapsed progress rate list item tabs editor input button status seg overlay toast rows picker prefs
tool checklist agent chart meter block effort select switch slider field otp buttons avatar avatars breadcrumb pager empty
skeleton calendar date menu menubar nav split scroll carousel message attachment trace stacktrace shell suggestions
questions doc el""".split()
TEXT_KINDS = {"text", "md", "code", "ansi", "math", "editor", "input", "shimmer", "doc", "el"}
FEATURES = """blobs settle adopt dock reduce-motion aside scroll styles flow font pace tray annotate window jobs inline
hold hibernate links picker-tap""".split()
EL_TAGS = set("""div span p section header footer nav aside main article figure blockquote ul ol li dl dt dd h1 h2 h3 h4
pre code kbd strong b em i del mark hr table thead tbody tr th td label button form input textarea""".split())
SCROLLS = ("line-up", "line-down", "page-up", "page-down", "start", "end")
MAX_ESCAPE = 262144  # parser.rs: a longer string is abandoned
MAX_MESSAGE, MAX_FRAME = 24 << 20, 400000000
MAX_NODES, MAX_DEPTH, MAX_BLOB, MAX_SHEETS = 200000, 64, 16 << 20, 256 << 10
MAX_JSON_DEPTH = 127
PARAM = re.compile(rb"([A-Za-z0-9_-]+)=([\x21-\x3a\x3c-\x7e]*)\Z")
KEYS = {"enter": (13, b"\r"), "tab": (9, b"\t"), "backspace": (127, b"\x7f"), "escape": (27, b"\x1b"), "space": (32, b" ")}
CSI_KEYS = {"up": b"A", "down": b"B", "right": b"C", "left": b"D", "home": b"H", "end": b"F"}
TILDE_KEYS = {"insert": b"2", "delete": b"3", "pageup": b"5", "pagedown": b"6"}
F_KEYS = {"f1": b"\x1bOP", "f2": b"\x1bOQ", "f3": b"\x1bOR", "f4": b"\x1bOS", "f5": b"\x1b[15~", "f6": b"\x1b[17~"}
MODS = {"shift": 1, "alt": 2, "ctrl": 4, "super": 8}


class Rejected(Exception):
    pass


def js_str(v):
    """How JavaScript prints a value, as Tern's error messages do (MISSING: undefined)."""
    if v is MISSING: return "undefined"
    if v is None: return "null"
    if isinstance(v, bool): return "true" if v else "false"
    if isinstance(v, float) and v == int(v): return str(int(v))
    if isinstance(v, list): return ",".join("" if x is None else js_str(x) for x in v)
    if isinstance(v, dict): return "[object Object]"
    return str(v)


MISSING = object()


def same(a, b):
    return a is not MISSING and b is not MISSING and not isinstance(a, (list, dict)) and type(a) is type(b) and a == b


def parse_json(body):
    """serde_json's strictness: UTF-8, no NaN, no lone surrogates, no raw control characters, bounded nesting."""
    def constant(name): raise ValueError("expected value: " + name)
    text = body.decode("utf-8")
    depth = deepest = 0
    in_string = esc = False
    for c in text:
        if in_string:
            if esc: esc = False
            elif c == "\\": esc = True
            elif c == '"': in_string = False
        elif c == '"': in_string = True
        elif c in "[{":
            depth += 1
            deepest = max(deepest, depth)
        elif c in "]}": depth -= 1
    if deepest > MAX_JSON_DEPTH: raise ValueError("recursion limit exceeded")
    value = json.loads(text, parse_constant=constant)
    json.dumps(value, ensure_ascii=False).encode("utf-8")  # a lone surrogate escape
    return value


class Document:
    """One surface's document (doc.rs): ops apply in order, a bad one is rejected alone."""

    def __init__(self, root):
        self.root = root
        self.nodes = {root: {"id": root, "k": "col", "p": {}, "c": [], "parent": None}}
        self.settled, self.focus, self.suspended = set(), None, False
        self.reveals, self.scrolls = [], []

    def node_id(self, v):
        if not isinstance(v, str) or v not in self.nodes: raise Rejected("unknown id " + js_str(v))
        return v

    def text_node(self, v):
        n = self.nodes[self.node_id(v)]
        if n["k"] not in TEXT_KINDS: raise Rejected("%s (%s) has no primary text" % (v, n["k"]))
        return n

    def depth(self, i):
        d = 0
        while self.nodes[i]["parent"] is not None: i, d = self.nodes[i]["parent"], d + 1
        return d

    def height(self, i):
        level, h = [i], 0
        while level: level, h = [c for x in level for c in self.nodes[x]["c"]], h + 1
        return h

    def index(self, parent, before):
        kids = self.nodes[parent]["c"]
        if before is None: return len(kids)
        if isinstance(before, str) and before in kids: return kids.index(before)
        raise Rejected("%s is not a child of %s" % (js_str(before), parent))

    def unsettle(self, i):
        while i is not None:
            self.settled.discard(i)
            i = self.nodes[i]["parent"]

    def remove(self, i):
        for c in self.nodes[i]["c"]: self.remove(c)
        del self.nodes[i]
        self.settled.discard(i)
        if self.focus == i: self.focus = None

    def detach(self, i):
        parent = self.nodes[i]["parent"]
        self.nodes[parent]["c"].remove(i)
        self.remove(i)
        return parent

    def build(self, wire, parent, depth, out):
        get = wire.get if isinstance(wire, dict) else lambda k, d=None: d
        i, k, kids = get("id"), get("k", MISSING), get("c")
        if not isinstance(i, str) or not i: raise Rejected("node without id")
        if not isinstance(k, str) or k not in KINDS: raise Rejected("unknown kind " + js_str(k))
        if i in self.nodes or i in out: raise Rejected("duplicate id " + i)
        if len(self.nodes) + len(out) >= MAX_NODES: raise Rejected("surface node limit (%d) reached" % MAX_NODES)
        if depth > MAX_DEPTH: raise Rejected("%s exceeds the depth limit (%d)" % (i, MAX_DEPTH))
        p = get("p")
        node = out[i] = {"id": i, "k": k, "p": {a: b for a, b in p.items() if b is not None} if isinstance(p, dict) else {},
                         "c": [], "parent": parent}
        if kids and not isinstance(kids, list): raise Rejected("node without id")
        for c in kids or []:
            self.build(c, i, depth + 1, out)
            node["c"].append(c["id"])

    def apply(self, op):
        name = op[0] if isinstance(op, (list, str)) and op else MISSING  # of a string, JavaScript's op[0]
        arg = lambda i: op[i] if i < len(op) else MISSING
        if isinstance(op, str): raise Rejected("unknown op " + js_str(name))
        if name == "add":
            i, parent, before, wire = arg(1), arg(2), arg(3), arg(4)
            wire_id = wire.get("id", MISSING) if isinstance(wire, dict) else MISSING
            if not same(i, wire_id): raise Rejected("add id %s does not match node id %s" % (js_str(i), js_str(wire_id)))
            self.node_id(parent)
            at, built = self.index(parent, before), {}
            self.build(wire, parent, self.depth(parent) + 1, built)
            self.nodes.update(built)
            self.nodes[parent]["c"].insert(at, i)
            self.unsettle(parent)
        elif name == "set":
            node = self.nodes[self.node_id(arg(1))]
            if not isinstance(arg(2), dict): raise Rejected("set props must be an object")
            for k, v in arg(2).items():
                if v is None: node["p"].pop(k, None)
                else: node["p"][k] = v
            self.unsettle(arg(1))
        elif name == "text":
            node = self.text_node(arg(1))
            if not isinstance(arg(3), str): raise Rejected("text must be a string")
            old = node["p"].get("text")
            if arg(2) == "append": node["p"]["text"] = (old if isinstance(old, str) else "") + arg(3)
            elif arg(2) == "replace": node["p"]["text"] = arg(3)
            else: raise Rejected("unknown text mode " + js_str(arg(2)))
            self.unsettle(arg(1))
        elif name == "splice":
            node = self.text_node(arg(1))
            old = node["p"].get("text")
            units = (old if isinstance(old, str) else "").encode("utf-16-le")
            at, cut, n = arg(2), arg(3), len(units) // 2
            if not all(isinstance(x, int) and not isinstance(x, bool) for x in (at, cut)) or at < 0 or cut < 0 or at + cut > n:
                raise Rejected("splice range %s+%s outside text of length %d" % (js_str(at), js_str(cut), n))
            for x in (at, at + cut):
                if x < n and 0xDC <= units[2 * x + 1] <= 0xDF: raise Rejected("splice range %d+%d splits a surrogate pair" % (at, cut))
            node["p"]["text"] = units[:2 * at].decode("utf-16-le") + js_str(arg(4)) + units[2 * (at + cut):].decode("utf-16-le")
            self.unsettle(arg(1))
        elif name == "move":
            i, parent, before = self.node_id(arg(1)), arg(2), arg(3)
            if i == self.root: raise Rejected("cannot move the root")
            up = self.node_id(parent)
            while up is not None:
                if up == i: raise Rejected("cannot move %s into its own subtree" % i)
                up = self.nodes[up]["parent"]
            if same(before, i): raise Rejected("move before itself")
            self.index(parent, before)
            if self.depth(parent) + self.height(i) > MAX_DEPTH: raise Rejected("move of %s exceeds the depth limit (%d)" % (i, MAX_DEPTH))
            old = self.nodes[i]["parent"]
            self.nodes[old]["c"].remove(i)
            self.nodes[parent]["c"].insert(self.index(parent, before), i)
            self.nodes[i]["parent"] = parent
            self.unsettle(old)
            self.unsettle(i)
        elif name == "del":
            if self.node_id(arg(1)) == self.root: raise Rejected("cannot delete the root")
            self.unsettle(self.detach(arg(1)))
        elif name == "settle": self.settled.add(self.node_id(arg(1)))
        elif name == "focus": self.focus = None if arg(1) is None else self.node_id(arg(1))
        elif name == "reveal": self.reveals.append([self.node_id(arg(1)), arg(2) if arg(2) in ("start", "end") else "nearest"])
        elif name == "scroll":
            self.node_id(arg(1))
            if arg(2) not in SCROLLS: raise Rejected("unknown scroll amount " + js_str(arg(2)))
            self.scrolls.append([arg(1), arg(2)])
        elif name in ("suspend", "resume"): self.suspended = name == "suspend"
        else: raise Rejected("unknown op " + js_str(name))

    def close(self):
        """`x keep:true`: the live-only regions and the focus go, `main` stays."""
        for region in ("dock", "layer"):
            if region in self.nodes and self.nodes[region]["parent"] == self.root: self.detach(region)
        self.focus = None

    def tree(self, i=None):
        n = self.nodes[i or self.root]
        out = {"id": n["id"], "k": n["k"]}
        if n["p"]: out["p"] = n["p"]
        if n["c"]: out["c"] = [self.tree(c) for c in n["c"]]
        return out


class Surface:
    def __init__(self, body, mode):
        self.id, self.mode, self.open, self.seq, self.acked, self.told = body["id"], mode, True, None, None, False
        self.doc, self.sheets = Document(body["id"]), {}
        self.options(body)

    def options(self, body):
        text = lambda k: body[k] if isinstance(body.get(k), str) else getattr(self, k, None)
        self.title, self.role = text("title"), text("role")
        self.listens = body.get("listen") is not False
        self.inline = self.mode == "screen" and body.get("inline") is True

    def dump(self):
        d = self.doc
        return {"id": self.id, "mode": self.mode, "title": self.title, "role": self.role, "open": self.open, "focus": d.focus,
                "suspended": d.suspended, "settled": sorted(d.settled), "reveals": list(d.reveals), "scrolls": list(d.scrolls),
                "sheets": dict(self.sheets), "doc": json.loads(json.dumps(d.tree()))}


class MockTern:
    def __init__(self, argv, env=None, cwd=None, cols=120, rows=40, cell=(8, 17), version=1, hello=True, hello_delay=0,
                 da1=True, features=None, kinds=None, credits=2, apc=65536, ack=True):
        self.cols, self.rows, self.cell = cols, rows, cell
        self.version, self.hello, self.hello_delay, self.da1 = version, hello, hello_delay, da1
        self.features = FEATURES if features is None else features
        self.kinds = KINDS if kinds is None else kinds
        self.credits, self.apc, self.ack = credits, apc, ack
        self.t0 = self.last_message = time.time()
        self.last_input = 0
        self.surfaces, self.removed, self.snapshots, self.blobs = [], [], {}, {}
        self.messages, self.errors, self.warnings = [], [], []
        self.query, self.chunk, self.lose, self.listening = None, None, 0, False
        self.buf, self.grid, self.later, self.reports = b"", bytearray(), [], []
        self.kitty, self.alt, self.inband, self.modes = [0], False, False, {}
        self.exit = None
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            try:
                time.sleep(0.05)  # the size is set before the program looks
                if cwd: os.chdir(cwd)
                os.execvpe(argv[0], argv, env if env is not None else os.environ)
            finally:
                os._exit(127)
        self.winsize()

    # ---- the pty

    def winsize(self):
        size = struct.pack("HHHH", self.rows, self.cols, self.cols * self.cell[0], self.rows * self.cell[1])
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, size)

    def now(self): return round((time.time() - self.t0) * 1000)

    def write(self, data):
        while data and self.exit is None:
            _, w, _ = select.select([], [self.fd], [], 5)
            if not w: break
            try: data = data[os.write(self.fd, data[:4096]):]
            except OSError: break

    def send(self, verb, body):
        self.messages.append({"t": self.now(), "dir": "in", "verb": verb, "body": body})
        self.write(b"\x1b_tsp;" + verb.encode() + b";" + json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode() + b"\x1b\\")

    def pump(self, secs):
        """Read and handle what the program writes for `secs`; false once it exited."""
        end = time.time() + secs
        while self.exit is None:
            for item in [x for x in self.later if x[0] <= time.time()]:
                self.later.remove(item)
                item[1]()
            left = end - time.time()
            wake = min([left] + [x[0] - time.time() for x in self.later])
            if left <= 0: break
            r, _, _ = select.select([self.fd], [], [], max(wake, 0))
            if not r: continue
            try: data = os.read(self.fd, 1 << 20)
            except OSError: data = b""
            if not data:
                _, status = os.waitpid(self.pid, 0)
                self.exit = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -os.WTERMSIG(status)
                for s in list(self.surfaces): self.crash(s)
                break
            self.buf += data
            self.parse()
            self.send_acks()
        return self.exit is None

    def finish(self):
        """End the program if it still runs; only the child this started is signalled."""
        for sig in (signal.SIGHUP, signal.SIGKILL):
            if self.exit is not None: break
            os.kill(self.pid, sig)
            self.pump(3)
        os.close(self.fd)

    # ---- output: escape sequences, answered in order as they come

    def parse(self):
        b, i = self.buf, 0
        while i < len(b):
            esc = b.find(b"\x1b", i)
            if esc < 0 or esc > i:
                stop = len(b) if esc < 0 else esc
                self.grid += b[i:stop]
                i = stop
                continue
            if i + 1 >= len(b): break
            c = b[i + 1:i + 2]
            if c == b"[":
                m = re.compile(rb"\x1b\[([\x30-\x3f]*)([\x20-\x2f]*)([\x40-\x7e])").match(b, i)
                if not m:
                    if len(b) - i < 256: break
                    i += 2
                    continue
                self.csi(m.group(1), m.group(2) + m.group(3))
                i = m.end()
            elif c in b"]P_^X":
                end = self.string_end(b, i + 2)
                if end is None:
                    if c == b"_" and len(b) - i > MAX_ESCAPE:
                        self.fail("APC string over %d bytes: Tern abandons it silently" % MAX_ESCAPE)
                        i += 2
                        continue
                    break
                body, after = b[i + 2:end[0]], end[1]
                self.string(c, body, bel=b[end[0]:end[0] + 1] == b"\a")
                i = after
            else:
                i += 3 if c in b"()*+#%" else 2
        self.buf = b[i:]

    @staticmethod
    def string_end(b, i):
        """Only BEL and `ESC \\` end a string; another ESC in it is payload."""
        bel, st = b.find(b"\a", i), b.find(b"\x1b\\", i)
        if bel < 0 and st < 0: return None
        return (bel, bel + 1) if st < 0 or 0 <= bel < st else (st, st + 2)

    def csi(self, params, final):
        p = params.decode()
        screen = self.kitty
        if final == b"c" and p in ("", "0"):
            if self.da1: self.write(b"\x1b[?62;52;c")
        elif final == b"c" and p in (">", ">0"): self.write(b"\x1b[>1;4000;45c")
        elif final == b"q" and p in (">", ">0"): self.write(b"\x1bP>|kitty(0.45.0)\x1b\\")
        elif final == b"n" and p == "5": self.write(b"\x1b[0n")
        elif final == b"n" and p == "6": self.write(b"\x1b[1;1R")
        elif final == b"n" and p == "?996": self.write(b"\x1b[?997;1n")
        elif final == b"$p":
            known = p[1:] in ("1", "7", "25", "1000", "1002", "1003", "1004", "1006", "1016", "1049", "2004", "2026", "2031", "2048", "5522")
            self.write(b"\x1b[%s;%d$y" % (params, (1 if self.modes.get(p[1:]) else 2) if p.startswith("?") and known else 0))
        elif final == b"t" and p in ("22;2", "23;2"): self.reports.append([self.now(), "\x1b[" + p + "t"])
        elif final == b"t" and p == "14": self.write(b"\x1b[4;%d;%dt" % (self.rows * self.cell[1], self.cols * self.cell[0]))
        elif final == b"t" and p == "16": self.write(b"\x1b[6;%d;%dt" % (self.cell[1], self.cell[0]))
        elif final == b"t" and p == "18": self.write(b"\x1b[8;%d;%dt" % (self.rows, self.cols))
        elif final == b"u" and p == "?": self.write(b"\x1b[?%du" % screen[-1])
        elif final == b"u" and p[:1] == ">": screen.append(int(p[1:] or 0))
        elif final == b"u" and p[:1] == "<":
            del screen[max(1, len(screen) - int(p[1:] or 1)):]
        elif final == b"u" and p[:1] == "=": screen[-1] = int(p[1:].split(";")[0] or 0)
        elif final in (b"h", b"l") and p[:1] == "?":
            for mode in p[1:].split(";"):
                self.modes[mode] = final == b"h"
                if mode == "2048" and final == b"h": self.report_size()
                if mode in ("47", "1047", "1049"):
                    self.alt = final == b"h"
                    if not self.alt:  # a screen surface opened on the alternate screen goes with it
                        for s in [s for s in self.surfaces if s.open and s.mode == "screen" and s.on_alt]: self.lost(s)
        self.grid += b"\x1b[" + params + final

    def report_size(self):
        if self.modes.get("2048"):
            self.write(b"\x1b[48;%d;%d;%d;%dt" % (self.rows, self.cols, self.rows * self.cell[1], self.cols * self.cell[0]))

    def string(self, intro, body, bel):
        if intro == b"_" and body.startswith(b"tsp;"):
            if bel: self.warn("a TSP message ended by BEL instead of ST")
            if len(body) > MAX_ESCAPE: return self.fail("APC string over %d bytes: Tern abandons it silently" % MAX_ESCAPE)
            return self.apc_string(body[4:])
        if intro == b"]" and body in (b"10;?", b"11;?", b"12;?"):
            self.write(b"\x1b]" + body[:2] + b";rgb:" + (b"1a1a/1b1b/2626" if body[:2] == b"11" else b"dddd/dddd/dddd") + b"\x1b\\")
        elif intro == b"]" and body.startswith(b"99;") and b"p=?" in body:
            i = re.search(rb"i=([^:;]*)", body)
            self.write(b"\x1b]99;i=" + (i.group(1) if i else b"") + b":p=?;a=focus,report:o=always:u=0,1,2:p=title,body,?,close\x1b\\")
        if intro == b"]": self.reports.append([self.now(), (b"\x1b]" + body + (b"\a" if bel else b"\x1b\\")).decode("utf-8", "replace")])
        self.grid += b"\x1b" + intro + body + b"\x1b\\"

    # ---- TSP

    def warn(self, msg): self.warnings.append({"t": self.now(), "msg": msg})

    def fail(self, msg, **at): self.errors.append(dict({"t": self.now()}, **at, msg=msg))

    def error(self, msg, **at):
        """What Tern answers a message or op it rejects."""
        self.fail(msg, **at)
        if self.listening: self.send("e", dict({"ev": "error"}, **at, msg=msg))

    def apc_string(self, inner):
        head, _, rest = inner.partition(b";")
        if not head: return self.fail("a TSP message without a verb")
        verb, params = head.decode("utf-8", "replace"), {}
        while b";" in rest:
            segment, _, after = rest.partition(b";")
            m = PARAM.match(segment)
            if not m: break
            params.setdefault(m.group(1).decode(), m.group(2).decode())
            rest = after
        if len(rest) > self.apc: self.warn("a %s body of %d bytes, over the announced %d" % (verb, len(rest), self.apc))
        chunk, more = params.get("c"), params.get("m") == "1"
        if self.chunk and (chunk != self.chunk["id"] or verb != self.chunk["verb"]):
            if self.chunk["body"] is not None:
                self.error("chunked %s message c=%s dropped: interrupted" % (self.chunk["verb"], self.chunk["id"]))
            self.chunk = None
        if chunk is None: return self.message(verb, params, rest, 1)
        if not self.chunk:
            own = {k: v for k, v in params.items() if k not in "cm"}
            self.chunk = {"id": chunk, "verb": verb, "params": own, "body": bytearray(), "n": 0}
        whole = self.chunk
        whole["n"] += 1
        if whole["body"] is not None:
            whole["body"] += rest
            limit = MAX_FRAME if verb == "f" else MAX_MESSAGE
            if len(whole["body"]) > limit:
                self.error("chunked %s message c=%s dropped: over %d bytes" % (verb, chunk, limit))
                whole["body"] = None
        if more: return
        self.chunk = None
        if whole["body"] is not None: self.message(verb, whole["params"], bytes(whole["body"]), whole["n"])

    def message(self, verb, params, raw, chunks):
        self.last_message = time.time()
        entry = {"t": self.now(), "dir": "out", "verb": verb, "params": params, "chunks": chunks}
        self.messages.append(entry)
        if verb == "b": return self.blob(params, raw, entry)
        if verb == "f" and self.lose > 0:
            self.lose -= 1
            entry["lost"] = True
            if self.listening: self.send("e", {"ev": "error", "msg": "malformed f body: control character (\\u0000-\\u001F) found"})
            return
        if verb not in ("q", "o", "f", "s", "x"): return self.warn("unknown verb " + verb)
        if verb in ("q", "o"): self.listening = True
        try: body = entry["body"] = parse_json(raw)
        except (ValueError, RecursionError) as e:
            entry["body"] = raw.decode("utf-8", "replace")
            return self.error("malformed %s body: %s" % (verb, e))
        if not isinstance(body, dict): body = {}
        if verb == "o" and body.get("listen") is False: self.listening = False
        {"q": self.ask, "o": self.open, "f": self.frame, "s": self.sheet, "x": self.close}[verb](body)

    def ask(self, body):
        if body.get("q") == "hello":
            self.query = body
            if not isinstance(body.get("v"), list) or 1 not in body["v"]: return self.warn("a hello without version 1 gets no answer")
            if not self.hello: return
            reply = {"r": "hello", "v": self.version, "term": "tern", "ver": "0.0.0-mock", "kinds": self.kinds, "features": self.features,
                     "apc": self.apc, "credits": self.credits, "cols": self.cols, "cell": {"w": self.cell[0], "h": self.cell[1]},
                     "dark": True, "reduceMotion": False, "hour12": False}
            if self.hello_delay: self.later.append((time.time() + self.hello_delay, lambda: self.send("r", reply)))
            else: self.send("r", reply)
        elif body.get("q") == "blobs":
            ids = body.get("ids") if isinstance(body.get("ids"), list) else []
            self.send("r", {"r": "blobs", "have": [i for i in ids if isinstance(i, str) and i in self.blobs]})
        else: self.warn("a query Tern does not answer: %s" % js_str(body.get("q", MISSING)))

    def named(self, i): return next((s for s in self.surfaces if s.open and s.id == i), None)

    def live(self):
        """The surface input goes to: a screen surface covers the inline one."""
        found = [s for s in self.surfaces if s.open]
        return next((s for s in found if s.mode == "screen"), found[-1] if found else None)

    def drop(self, s):
        self.removed.append(s.dump())
        self.surfaces.remove(s)

    def crash(self, s, keep=True):
        """A program that ended, or a new surface of the same mode, closes this one."""
        if not s.open: return
        if keep and s.mode != "screen":
            if self.exit is not None: self.removed.append(s.dump())  # with its dock, as the program left it
            s.open = False
            s.doc.close()
        else: self.drop(s)

    def lost(self, s):
        self.drop(s)
        if s.listens: self.send("e", {"ev": "gone", "sf": s.id, "ids": [s.id]})

    def open(self, body):
        i, mode = body.get("id"), body.get("mode")
        if not isinstance(i, str) or not i: return self.error("open without id")
        mode = mode if isinstance(mode, str) else "inline"
        if mode not in ("inline", "screen", "flow"): return self.error("unknown mode " + mode, sf=i)
        same_mode = lambda m: next((s for s in self.surfaces if s.open and s.mode == m), None)
        if body.get("adopt") is True:
            now = same_mode("inline")
            if now and now.id == i: return
            old = next((s for s in reversed(self.surfaces) if not s.open and s.mode == "inline" and s.id == i), None)
            if not old:
                if body.get("listen") is not False: self.send("e", {"ev": "gone", "ids": [i]})
                return
            for s in (same_mode("screen"), now):
                if s: self.crash(s)
            old.open = True
            return old.options(body)
        if mode != "screen" and self.alt: return self.error("%s surfaces need the main screen" % mode, sf=i)
        if mode == "inline" and same_mode("screen"): self.drop(same_mode("screen"))
        if same_mode(mode): self.crash(same_mode(mode))
        s = Surface(body, mode)
        s.on_alt = self.alt
        self.surfaces.append(s)

    def frame(self, body):
        sf, seq, ops = body.get("sf"), body.get("s"), body.get("ops")
        if not isinstance(sf, str): return self.error("frame without sf")
        seq = seq if isinstance(seq, int) and not isinstance(seq, bool) and seq >= 0 else 0
        s = self.named(sf)
        if not s: return self.error("unknown surface " + sf, sf=sf, s=seq)
        if not isinstance(ops, list): return self.error("frame ops must be an array", sf=sf, s=seq)
        if s.seq is not None and seq <= s.seq: self.warn("frame %d of %s after %d" % (seq, sf, s.seq))
        for at, op in enumerate(ops):
            try: s.doc.apply(op)
            except Rejected as e: self.error(str(e), sf=sf, s=seq, op=at)
            else: self.look(s, op)
        if s.seq is None: s.before = seq - 1  # a program numbers on when it opens its surface again
        # an echo of input may overdraw the credits by two (omp's INPUT_OVERDRAFT)
        allowed = self.credits + (2 if time.time() - self.last_input < 5 else 0)
        if s.seq is not None and s.seq - (s.before if s.acked is None else s.acked) >= allowed: self.warn("frame %d of %s sent without a credit" % (seq, sf))
        s.seq = seq

    def look(self, s, op):
        """What only drawing finds: elements the view cannot make of an `el`."""
        if op[0] == "add": todo = [op[4]]
        elif op[0] == "set": todo = [dict(s.doc.nodes[op[1]], c=[])] if "tag" in op[2] else []
        else: return
        while todo:
            n = todo.pop()
            todo += n.get("c") or []
            p = n.get("p") or {}
            tag = p.get("tag", "div")
            if n["k"] != "el" or (tag in EL_TAGS and (tag != "input" or p.get("type") in ("checkbox", "radio"))): continue
            what = "input type %s" % p["type"] if tag == "input" and "type" in p else tag
            self.error("unknown el tag %s" % what, sf=s.id, id=n["id"])

    def blob(self, params, raw, entry):
        try: data = base64.b64decode(raw, validate=True)
        except (binascii.Error, ValueError) as e: return self.error("malformed b body: %s" % e)
        if len(data) > MAX_BLOB: return self.error("blob over %d bytes" % MAX_BLOB)
        i = hashlib.sha256(data).hexdigest()
        if params.get("id", i) != i: self.fail("blob id %s is not the sha256 of its bytes" % params["id"])
        entry["body"] = {"id": i, "size": len(data)}
        self.blobs[i] = {"mime": params.get("mime", ""), "size": len(data)}

    def sheet(self, body):
        sf, name, css = body.get("sf"), body.get("name"), body.get("css")
        s = self.named(sf) if isinstance(sf, str) else self.live()
        if not s: return self.error("unknown surface " + sf, sf=sf) if isinstance(sf, str) else self.error("stylesheet without an open surface")
        if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", name): return self.error("bad sheet name", sf=s.id)
        if css is not None and not isinstance(css, str): return self.error("sheet %s css must be a string" % name, sf=s.id)
        size = sum(len(c.encode()) for n, c in s.sheets.items() if n != name) + len((css or "").encode())
        if size > MAX_SHEETS: return self.error("stylesheets of %s over %d bytes" % (s.id, MAX_SHEETS), sf=s.id)
        if css: s.sheets[name] = css
        else: s.sheets.pop(name, None)

    def close(self, body):
        i = body.get("id")
        if not isinstance(i, str): return self.error("close without id")
        s = self.named(i)
        if not s: return self.error("unknown surface " + i, sf=i)
        if body.get("keep") is False or s.mode == "screen": return self.drop(s)
        s.open = False
        s.doc.close()

    def send_acks(self):
        for s in self.surfaces:
            if not (s.open and s.listens): continue
            if s.seq is not None and not s.told:  # first drawn
                s.told = True
                self.send("e", {"ev": "resize", "sf": s.id, "cols": self.cols, "cell": {"w": self.cell[0], "h": self.cell[1]}, "visible": True})
            if self.ack and s.seq is not None and (s.acked is None or s.seq > s.acked):
                s.acked = s.seq
                self.send("e", {"ev": "ack", "sf": s.id, "s": s.seq})

    # ---- the script

    def find(self, want):
        """The first node of an open surface, screen surface first, matching every field of `want` (k, id or a prop)."""
        for s in sorted((s for s in self.surfaces if s.open), key=lambda s: s.mode != "screen"):
            order = [s.doc.root]
            while order:
                n = s.doc.nodes[order.pop(0)]
                if all((n[k] if k in ("k", "id") else n["p"].get(k)) == v for k, v in want.items()): return s, n
                order = n["c"] + order
        return None

    def shows(self, text):
        def walk(v):
            if isinstance(v, str): return text in v
            if isinstance(v, dict): return any(walk(x) for x in v.values())
            if isinstance(v, list):  # spans: the text runs across them
                run = "".join(x if isinstance(x, str) else x.get("t", "") if isinstance(x, dict) and isinstance(x.get("t", ""), str) else "\0" for x in v)
                return text in run or any(walk(x) for x in v)
            return False
        return any(walk(n["p"]) for s in self.surfaces if s.open for n in s.doc.nodes.values())

    def holds(self, cond):
        checks = {"text": self.shows, "no_text": lambda v: not self.shows(v), "node": lambda v: self.find(v) is not None,
                  "no_node": lambda v: self.find(v) is None, "idle": lambda v: time.time() - self.last_message >= v,
                  "surface": lambda v: self.live() is not None if v is True else self.named(v) is not None,
                  "no_surface": lambda v: self.live() is None, "output": lambda v: v.encode() in self.grid,
                  "exit": lambda v: self.exit is not None, "any": lambda v: any(self.holds(c) for c in v)}
        return all(checks[k](v) for k, v in cond.items())

    def wait(self, cond, timeout=20):
        end = time.time() + timeout
        while not self.holds(cond):
            if time.time() >= end or (not self.pump(0.02) and not self.holds(cond)): return False
        return True

    def key(self, name):
        *mods, base = name.split("+") if name != "+" else ["+"]
        mod = sum(MODS[m] for m in mods)
        kitty = self.kitty[-1] & 1
        if base in CSI_KEYS: return b"\x1b[1;%d" % (mod + 1) + CSI_KEYS[base] if mod else b"\x1b[" + CSI_KEYS[base]
        if base in TILDE_KEYS: return b"\x1b[" + TILDE_KEYS[base] + (b";%d~" % (mod + 1) if mod else b"~")
        if name in F_KEYS: return F_KEYS[name]
        code, plain = KEYS.get(base) or (ord(base), base.encode())
        if kitty and (mod & ~1 or base == "escape" or (mod and base in KEYS)): return b"\x1b[%d" % code + (b";%du" % (mod + 1) if mod else b"u")
        if mod == MODS["ctrl"] and base.isalpha(): return bytes([code & 0x1f])
        if mod == MODS["shift"] and base == "tab": return b"\x1b[Z"
        if mod == MODS["shift"]: return base.upper().encode()
        return (b"\x1b" if mod & MODS["alt"] else b"") + plain

    def step(self, s):
        if isinstance(s, str): s = {s: True}
        if not s.keys() & {"wait", "sleep", "snapshot"}: self.last_message = time.time()
        if s.keys() & {"keys", "key", "paste", "event"}: self.last_input = time.time()
        if "wait" in s:
            if not self.wait(s["wait"], s.get("timeout", 20)): return "timed out waiting for " + json.dumps(s["wait"], ensure_ascii=False)
        elif "sleep" in s: self.pump(s["sleep"])
        elif "keys" in s: self.write(s["keys"].encode())
        elif "key" in s: self.write(self.key(s["key"]))
        elif "raw" in s: self.write(s["raw"].encode("latin-1"))
        elif "paste" in s:
            text = s["paste"].encode()
            self.write(b"\x1b[200~" + text + b"\x1b[201~" if self.modes.get("2004") else text)
        elif "signal" in s: os.kill(self.pid, getattr(signal, "SIG" + s["signal"]))
        elif "event" in s:
            event, live = dict(s["event"]), self.live()
            for field, want in (("id", s.get("node")), ("item", s.get("item_node"))):
                if want is None: continue
                found = self.find(want)
                if not found: return "no node matches " + json.dumps(want)
                live, event[field] = found[0], found[1]["id"]
            if live and event["ev"] not in ("theme", "motion", "features"): event.setdefault("sf", live.id)
            self.send("e", event)
        elif "resize" in s:
            self.cols, self.rows = s["resize"]
            self.winsize()
            self.report_size()
            live = self.live()
            if live: self.send("e", {"ev": "resize", "sf": live.id, "cols": self.cols, "cell": {"w": self.cell[0], "h": self.cell[1]}, "visible": True})
        elif "evict" in s:
            live = self.live()
            for i in s["evict"]: live.doc.unsettle(live.doc.detach(i))
            self.send("e", {"ev": "gone", "sf": live.id, "ids": s["evict"]})
        elif "drop_blobs" in s:
            ids = list(self.blobs)
            self.blobs = {}
            self.send("e", {"ev": "gone", "ids": ids})
        elif "lose" in s: self.lose = s["lose"]
        elif "ack" in s:
            self.ack = s["ack"]
            self.send_acks()
        elif "snapshot" in s:
            self.snapshots[s["snapshot"]] = [x.dump() for x in self.surfaces]
            self.reports.append([self.now(), "== " + s["snapshot"]])
        else: return "unknown step " + json.dumps(s)
        self.pump(0)
        return None

    def missing_blobs(self):
        """Pictures no upload ever brought."""
        def walk(v):
            if isinstance(v, dict):
                if isinstance(v.get("blob"), str): yield v["blob"]
                for x in v.values(): yield from walk(x)
            elif isinstance(v, list):
                for x in v: yield from walk(x)
        return sorted({b for s in self.surfaces if s.open for n in s.doc.nodes.values() for b in walk(n["p"])} - set(self.blobs))

    def dump(self, error=None):
        return {"exit": self.exit, "error": error, "errors": self.errors, "warnings": self.warnings, "hello": self.query,
                "size": [self.cols, self.rows], "surfaces": [s.dump() for s in self.surfaces], "removed": self.removed,
                "snapshots": self.snapshots, "blobs": self.blobs, "messages": self.messages,
                "output": self.grid.decode("utf-8", "replace"), "reports": self.reports}

    def play(self, steps, timeout=120):
        """Runs the steps, then the program to its end; returns what went wrong, None when nothing did."""
        end, error = self.t0 + timeout, None
        for at, s in enumerate(steps):
            if time.time() > end: error = "the run took over %d s" % timeout
            else: error = self.step(s)
            if error:
                error = "step %d: %s" % (at, error)
                break
        for b in self.missing_blobs(): self.warn("no upload of blob " + b)
        while error is None and self.exit is None:
            if time.time() > end: error = "the program did not exit within %d s" % timeout
            self.pump(0.05)
        self.finish()
        return error


def tern_env(base=os.environ):
    """The environment of a program in a Tern pane, without a trace of the terminal this runs in."""
    drop = re.compile(r"KITTY_|TERN_|OSC7577_|TERM_|TMUX|STY$|ZELLIJ|HERDR_|CMUX_|WMUX|ORCA_|WT_|GHOSTTY_|WEZTERM_|ITERM_|VSCODE_|ALACRITTY_|"
                      r"LC_TERMINAL|SSH_|PI_TUI_NATIVE|DEVENV_RELOAD_FILE|COLUMNS$|LINES$")
    env = {k: v for k, v in base.items() if not drop.match(k)}
    env.update(TERM="xterm-kitty", COLORTERM="truecolor", TERM_PROGRAM="tern", TERM_PROGRAM_VERSION="0.0.0-mock", KITTY_WINDOW_ID="1")
    return env


def main():
    split = sys.argv.index("--") if "--" in sys.argv else len(sys.argv)
    a = argparse.ArgumentParser(usage=__doc__)
    names = lambda s: [x for x in s.split(",") if x]
    a.add_argument("--script"), a.add_argument("--dump")
    a.add_argument("--cols", type=int, default=120), a.add_argument("--rows", type=int, default=40)
    a.add_argument("--cell", default="8x17"), a.add_argument("--timeout", type=float, default=120)
    a.add_argument("--version", type=int, default=1), a.add_argument("--hello-delay", type=float, default=0)
    a.add_argument("--credits", type=int, default=2), a.add_argument("--apc", type=int, default=65536)
    a.add_argument("--env", action="append", default=[], metavar="NAME=VALUE")  # over what --tern-env sets and drops
    a.add_argument("--features", type=names), a.add_argument("--kinds", type=names)
    for flag in ("--tern-env", "--no-hello", "--no-da1", "--no-ack", "--allow-errors"): a.add_argument(flag, action="store_true")
    o, argv = a.parse_args(sys.argv[1:split]), sys.argv[split + 1:]
    if not argv: a.error("no program")
    steps = []
    if o.script: steps = json.loads(o.script if o.script.lstrip()[:1] == "[" else open(o.script, encoding="utf-8").read())
    env = tern_env() if o.tern_env else dict(os.environ)
    env.update(x.split("=", 1) for x in o.env)
    t = MockTern(argv, env, None, o.cols, o.rows, tuple(map(int, o.cell.split("x"))), o.version, not o.no_hello,
                 o.hello_delay, not o.no_da1, o.features, o.kinds, o.credits, o.apc, not o.no_ack)
    error = t.play(steps, o.timeout)
    if o.dump:
        with open(o.dump, "w", encoding="utf-8") as f: json.dump(t.dump(error), f, ensure_ascii=False, indent=1)
    for e in t.errors: print("protocol error:", json.dumps(e, ensure_ascii=False))
    for w in t.warnings: print("warning:", w["msg"])
    if error: print("failed:", error)
    return 1 if error or (t.errors and not o.allow_errors) else 0


if __name__ == "__main__":
    sys.exit(main())
