#!/usr/bin/env python3
"""The fake Tern itself (mock_tern.py), against a small program speaking the protocol well and badly: the parity harness
trusts it to report what Tern would reject and to keep the document Tern would hold.
Prints "mock tern ok" or what went wrong. As `mock_tern_check.py program` it is that program."""
import json, os, re, sys

NODE = lambda i, k, p=None, c=None: {"id": i, "k": k, "p": p or {}, "c": c or []}
REJECTED = [  # op, Tern's message (doc.rs)
    (["add", "x", "main", None, NODE("y", "col")], "add id x does not match node id y"),
    (["add", "x", "nope", None, NODE("x", "col")], "unknown id nope"),
    (["add", "x", "main", "ed", NODE("x", "col")], "ed is not a child of main"),
    (["add", "x", "main", None, NODE("x", "canvas")], "unknown kind canvas"),
    (["add", "x", "main", None, NODE("x", "col", None, [NODE("ed", "col")])], "duplicate id ed"),
    (["set", "ed", 3], "set props must be an object"),
    (["text", "main", "append", "x"], "main (col) has no primary text"),
    (["text", "ed", "insert", "x"], "unknown text mode insert"),
    (["splice", "ed", 2, 1, ""], "splice range 2+1 splits a surrogate pair"),
    (["splice", "ed", 0, 99, ""], "splice range 0+99 outside text of length 4"),
    (["move", "main", "main", None], "cannot move main into its own subtree"),
    (["del", "s"], "cannot delete the root"),
    (["scroll", "ed", "left"], "unknown scroll amount left"),
    (["nope"], "unknown op nope"),
    (["focus"], "unknown id undefined"),
]


def program():
    import tty
    tty.setraw(0)

    def send(verb, body, params=""):
        body = body if isinstance(body, str) else json.dumps(body, ensure_ascii=False)
        os.write(1, ("\x1b_tsp;%s;%s%s\x1b\\" % (verb, params, body)).encode())
    os.write(1, b"\x1b[?u")
    send("q", {"q": "hello", "v": [1], "app": "x"})
    os.write(1, b"\x1b[c")
    got = b""
    while not got.endswith(b"c"): got += os.read(0, 65536)
    if got.find(b"\x1b_tsp;r;") > got.find(b"\x1b[?62"): os._exit(3)  # the hello reply comes ahead of DA1
    send("o", {"id": "s", "mode": "inline", "title": "T", "role": "r"})
    editor = NODE("ed", "editor", {"text": "a😀b"})
    send("f", {"sf": "s", "s": 1, "ops": [["add", "main", "s", None, NODE("main", "col")], ["add", "dock", "s", None, NODE("dock", "col", None, [editor])],
                                          ["focus", "ed"]]})
    send("f", {"sf": "s", "s": 2, "ops": [op for op, _ in REJECTED] + [["splice", "ed", 1, 2, "c"]]})
    frame = json.dumps({"sf": "s", "s": 3, "ops": [["add", "t", "main", None, NODE("t", "text", {"spans": ["he", {"t": "llo"}], "gone": None})], ["settle", "t"]]})
    send("f", frame[:20], "c=1;m=1;")
    send("f", frame[20:], "c=1;")
    send("f", frame[:20], "c=2;m=1;")
    send("b", "YWJj", "mime=image/png;")  # interrupts the sequence before it
    send("f", '{"sf":"s","s":4,"ops":["\\ud800"]}')
    send("x", {"id": "other"})
    got = b""
    while b'"act":"go"' not in got: got += os.read(0, 65536)
    send("f", {"sf": "s", "s": 5, "ops": [["text", "ed", "replace", "keys:" + re.sub(rb"\x1b_.*?\x1b\\", b"", got, flags=re.S).decode()]]})
    while not got.endswith(b"q"): got += os.read(0, 65536)
    send("x", {"id": "s", "keep": False})


def main():
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from mock_tern import MockTern, tern_env
    t = MockTern([sys.executable, "-I", os.path.abspath(__file__), "program"], tern_env())
    failed = t.play([{"wait": {"text": "hello", "node": {"k": "editor"}, "idle": 0.3}}, {"snapshot": "drawn"}, {"key": "up"}, {"sleep": 0.1},
                     {"event": {"ev": "action", "act": "go"}, "node": {"k": "editor"}}, {"wait": {"text": "keys:"}}, {"snapshot": "keys"}, {"keys": "q"}], 30)
    want = [m for _, m in REJECTED] + ["chunked f message c=2 dropped: interrupted", "malformed f body", "unknown surface other"]
    errors = [e["msg"].split(": 'utf-8'")[0] for e in t.errors]
    drawn = t.snapshots.get("drawn", [{}])[0]
    ids = lambda n: [n["id"]] + [i for c in n.get("c", []) for i in ids(c)]
    acks = [m["body"]["s"] for m in t.messages if m["dir"] == "in" and m["body"].get("ev") == "ack"]
    for ok, what in (
        (failed is None and t.exit == 0, "run: %s, exit %s" % (failed, t.exit)),
        (errors == want, "errors: %s" % [e for e in errors if e not in want] + " missing: %s" % [w for w in want if w not in errors]),
        (ids(drawn.get("doc", {"id": 0})) == ["s", "main", "t", "dock", "ed"], "document: %s" % drawn),
        (drawn.get("focus") == "ed" and drawn.get("settled") == ["t"], "focus or settled: %s" % drawn),
        ("'text': 'acb'" in str(drawn) and "gone" not in str(drawn), "props: %s" % drawn),
        ("keys:\\x1b[A" in str(t.snapshots.get("keys")), "keys: %s" % t.snapshots.get("keys")),
        (acks and acks[-1] == 5 and acks == sorted(set(acks)), "acks: %s" % acks),
        (list(t.blobs.values()) == [{"mime": "image/png", "size": 3}], "blobs: %s" % t.blobs),
        (not t.surfaces and len(t.removed) == 1, "surfaces after x: %s" % t.surfaces),
    ):
        if not ok: return print("mock tern: " + what)
    print("mock tern ok")


program() if sys.argv[1:] == ["program"] else main()
