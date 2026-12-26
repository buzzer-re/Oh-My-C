#!/usr/bin/env bash
# sessions.setup.sh <agent dir> <work dir>   for tsp_diff.sh: saved sessions of this folder and of another one: titled and not, one of each
# ending, a pinned one, forks by hand, and a family of automatic forks that share their first turns.
set -eu
python3 -I - "$1" "$2" "${TMPDIR:-/tmp}" <<'PY'
import json, os, sys, time
agent, work, tmp = sys.argv[1], os.path.realpath(sys.argv[2]), os.path.realpath(sys.argv[3])
now = time.time()
enc = lambda p: p.replace("/", "-")
here = os.path.join(agent, "sessions", "-tmp-" + enc(os.path.relpath(work, tmp)) if work.startswith(tmp + "/") else "--" + enc(work[1:]) + "--")
there = os.path.join(agent, "sessions", "--srv-alpha--")
iso = lambda t: time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(t))
usage = {"input": 100, "output": 20, "cacheRead": 0, "cacheWrite": 0, "totalTokens": 120, "cost": {"input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0, "total": 0}}
paths = {}


def sid(n): return "0190a0a0-0000-7000-8000-%012d" % n


def session(n, age, turns, title=None, cwd=work, dir=here, parent=None, trigger=None, branch=None, stop="stop"):
    """`turns`: (id, prompt, reply); the ids a fork shares with its parent make them one conversation"""
    at = now - age
    head = {"type": "session", "version": 3, "id": sid(n), "timestamp": iso(at - 60), "cwd": cwd}
    head["pad"] = "." * (600 - len(cwd) - len(paths[parent] if parent else ""))  # the same size wherever the scratch directory is
    if title: head["title"] = title
    if parent: head.update(parentSession=paths[parent])
    if trigger: head.update(forkTrigger=trigger, branchOf=sid(branch or parent))
    out, last = [head], None
    for i, (key, prompt, reply) in enumerate(turns):
        t, ms = iso(at - 50 + i), int((at - 50 + i) * 1000)
        out.append({"type": "message", "id": key + "u", "parentId": last, "timestamp": t,
                    "message": {"role": "user", "content": [{"type": "text", "text": prompt}], "timestamp": ms}})
        last = key + "u"
        if reply is None: continue
        end = stop if i == len(turns) - 1 else "stop"
        out.append({"type": "message", "id": key + "a", "parentId": last, "timestamp": t,
                    "message": {"role": "assistant", "content": [{"type": "text", "text": reply}], "api": "openai-completions", "provider": "mock", "model": "mock-1",
                                "usage": usage, "stopReason": end, "timestamp": ms, **({"errorMessage": "it broke"} if end == "error" else {})}})
        last = key + "a"
    os.makedirs(dir, exist_ok=True)
    paths[n] = os.path.join(dir, "%s_%s.jsonl" % (iso(at - 60).replace(":", "-").replace(".", "-"), sid(n)))
    with open(paths[n], "w") as f: f.write("".join(json.dumps(x) + "\n" for x in out))
    os.utime(paths[n], (at, at))


H, D = 3600, 86400
one, two, three = ("aaaa001", "Write the parser", "A parser is there."), ("aaaa002", "Add tests for it", "Three tests."), ("aaaa003", "Now the docs", "Documented.")
session(1, 5 * D, [one, two, three], "Parser work")
session(2, 4 * D, [one, two, ("bbbb003", "Benchmark it instead", "Fast enough.")], "Parser work", parent=1, trigger="rewind")
session(3, 3 * D, [one, ("cccc002", "Add a fuzzer", "It found a bug.")], "Parser work", parent=2, trigger="edit", branch=1)
session(4, 2 * D, [one, two, ("bbbb003", "Benchmark it instead", "Fast enough."), ("dddd004", "Faster please", "Twice as fast.")], "Parser work", parent=2, trigger="retry")
session(5, 2 * H, [("eeee001", "Plan the release\nwith a second line", "Here is the plan.")])
session(6, 3 * H, [("ffff001", "Why does the build fail", "It")], "Broken build", stop="error")
session(7, 4 * H, [("gggg001", "Long story", "Once upon a time")], "Cut short", stop="aborted")
session(8, 5 * H, [("hhhh001", "Count the stars", "One, two")], "Stars", stop="length")
session(9, 6 * H, [("eeee001", "Plan the release\nwith a second line", "Here is the plan."), ("iiii002", "Side question", "Side answer.")], "Release aside", parent=5, trigger="btw")
session(10, 9 * D, [("jjjj001", "Notes about parser generators and why they are hard to debug in practice; " * 3 + "the end", "Noted.")], "Reading list")
session(11, 7 * H, [("kkkk001", "Fix the alpha parser", "Fixed.")], "Alpha fixes", cwd="/srv/alpha", dir=there)
session(12, 8 * D, [("llll001", "Alpha beginnings", "Begun.")], cwd="/srv/alpha", dir=there)
with open(os.path.join(agent, "session-pins.json"), "w") as f: json.dump([sid(10)], f)
PY
