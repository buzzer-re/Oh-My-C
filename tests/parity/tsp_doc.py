#!/usr/bin/env python3
"""The documents of a mock_tern.py dump as text for tsp_diff.sh: one line per node (indented; kind, role, the other props
as JSON), one section per snapshot, with what changes from run to run replaced by placeholders.
  tsp_doc.py <dump.json> [--strip DIR]...   DIR: a run's scratch directory, printed as <dir>"""
import json, re, sys

DURATIONS = {"age", "took", "stopped"}
STRINGS = [
    (re.compile(r"\b(?:\d{4}-\d\d-\d\dT[\d:.]+Z?|\d{1,2}/\d{1,2}/\d{4}(?:, \d{1,2}:\d\d(?::\d\d)?(?: [AP]M)?)?|\d{4}-\d\d-\d\d)"), "<date>"),
    (re.compile(r"\b\d{1,2}:\d\d(?::\d\d)?(?: [AP]M)?\b"), "<time>"),
    (re.compile(r"\bv?\d+\.\d+\.\d+\b(?!\.\d)"), "<version>"),
    (re.compile(r"\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b|\b[0-9a-f]{16,}\b"), "<id>"),
    (re.compile(r"\b\d+(?:\.\d+)?\s?(?:ms|s|m|h)\b(?: \d+s\b)?"), "<duration>"),
    (re.compile(r"\b127\.0\.0\.1:\d+"), "127.0.0.1:<port>"),
    (re.compile(r"\bomc\b"), "omp"),  # the product's name; roles are omp's in both
]
RANDOM_ROLES = {"omp.welcome.tip-text": "<tip>"}


def normal(v, ids, strip, key=None):
    if isinstance(v, dict): return {k: normal(x, ids, strip, k) for k, x in sorted(v.items())}
    if isinstance(v, list): return [normal(x, ids, strip) for x in v]
    if isinstance(v, str):
        if v in ids: return "@" + ids[v]  # a reference to a node: ids are each program's own
        for d in strip: v = v.replace(d, "<dir>")
        for pattern, to in STRINGS: v = pattern.sub(to, v)
        return v
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        if key in DURATIONS or (key or "").endswith("Ns") or v > 1e11: return "<n>"  # the last: a wall clock in ms
    return v


def names(n, ids):
    ids[n["id"]] = (n.get("p") or {}).get("role") or n["k"]
    for c in n.get("c") or []: names(c, ids)


def lines(n, ids, strip, depth, out):
    p = dict(n.get("p") or {})
    role = p.pop("role", None)
    if role in RANDOM_ROLES: p = {"text": RANDOM_ROLES[role]}
    row = "  " * depth + n["k"] + (" " + role if isinstance(role, str) else "")
    if p: row += " " + json.dumps(normal(p, ids, strip), ensure_ascii=False, separators=(",", ":"))
    out.append(row)
    for c in n.get("c") or []: lines(c, ids, strip, depth + 1, out)


def surface(s, strip, out):
    ids = {}
    names(s["doc"], ids)
    settled = set(s["settled"])
    main = next((c for c in s["doc"].get("c") or [] if c["id"] == "main"), {})
    out.append("surface %s title=%s role=%s%s" % (s["mode"], s["title"], s["role"], "" if s["open"] else " closed"))
    out.append("  focus=%s settled=%s sheets=%s" % (
        ids.get(s["focus"], s["focus"]), "".join("x" if c["id"] in settled else "." for c in main.get("c") or []), ",".join(s["sheets"])))
    lines(s["doc"], {k: v for k, v in ids.items() if "/" in k}, strip, 1, out)


def main():
    args, strip = sys.argv[1:], []
    while "--strip" in args:
        at = args.index("--strip")
        strip.append(args[at + 1])
        del args[at:at + 2]
    d = json.load(open(args[0], encoding="utf-8"))
    out = ["hello " + json.dumps(normal(d["hello"] or {}, {}, strip), ensure_ascii=False)]
    sections = list(d["snapshots"].items()) + ([("exit", d["surfaces"] + d["removed"])] if d["exit"] is not None else [])
    for name, found in sections:
        out += ["", "== " + name]
        for s in found: surface(s, strip, out)
    print("\n".join(out))


main()
