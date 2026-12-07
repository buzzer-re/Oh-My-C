#!/usr/bin/env python3
"""The tool calls of one assistant message start together and each waits only on the earlier calls it depends on
(omp f972b51d69, tests/e2e/run.sh): a read waits for the shell command before it, two shell commands run side by
side (the second sees nothing of the first, which still sleeps), an edit of a file waits for the command before it,
and results keep message order.
usage: batch_order.py <omc> <req.jsonl>
Prints one line per case."""
import json, subprocess, sys

omc, log = sys.argv[1], sys.argv[2]


def results(batch):
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "-p", "batch:" + json.dumps(batch)],
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
    reqs = [json.loads(l) for l in open(log)]
    out = []
    for m in reqs[-1]["messages"]:
        if m.get("role") != "tool":
            continue
        c = m["content"]
        out.append((c if isinstance(c, str) else "".join(b.get("text", "") for b in c)).strip())
    return out


r = results([["bash", {"command": "sleep 0.5; echo late > bo1.txt; echo wrote"}], ["read", {"path": "bo1.txt:raw"}]])
print("read after bash:", "ok" if len(r) == 2 and r[0].startswith("wrote") and r[1] == "late" else r)

r = results([["bash", {"command": "sleep 1; echo first > bo2.txt; echo one"}],
             ["bash", {"command": "test -e bo2.txt && echo serial || echo parallel"}]])
# whichever call takes the session shell first, the other runs in a copy of it and says so
busy = "[shell busy; state not kept]"
print("bash beside bash:", r[1].split("\n")[0] + (", one copied" if sum(busy in x for x in r) == 1 else "")
      if len(r) == 2 and r[0].startswith("one") else r)

open("bo3.txt", "w").write("a\n")
r = results([["bash", {"command": "sleep 0.5; echo b >> bo3.txt; echo appended"}],
             ["write", {"path": "bo3.txt", "content": "c\n"}]])
print("write after bash:", open("bo3.txt").read().strip(), "|", "ok" if len(r) == 2 and r[0].startswith("appended") else r)
