#!/usr/bin/env python3
"""e2e (omp b21bae3d38, c1bd7059c0): task.pendingJobs. A subagent's bash call leaves `(sleep 2; echo HANDED) &` running,
a shell job. `handoff` (default): the subagent returns at once and names the job in <handed-off-jobs> (print mode: an
observe-only job without a deadline); the job is the parent's now, whose `wait` delivers its output. `block`: every
turn end gets the subagent-jobs-block reminder while the job runs.

  pending_jobs.py <omc> <agent dir> <models.yml> <request log>

Prints "handoff <named> <delivered>" and "block <reminded>"."""
import json, os, shutil, subprocess, sys

omc, agent, models, reqlog = sys.argv[1:5]
os.makedirs(agent, exist_ok=True)
shutil.copy(models, agent)
bash = json.dumps({"command": "(sleep 2; echo HANDED) &"})
# the parent waits for the task's result, then for the job it was handed
script = [["task", {"context": "ctx", "tasks": [{"task": "call:bash:" + bash}]}], ["wait", {}], ["wait", {}]]


def run(config):
    with open(os.path.join(agent, "config.yml"), "w") as f:
        f.write(config)
    open(reqlog, "a").close()
    mark = os.path.getsize(reqlog)
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "-p", "calls:" + json.dumps(script)],
                   env=dict(os.environ, OMC_CODING_AGENT_DIR=agent), stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    with open(reqlog) as f:
        f.seek(mark)
        return [json.loads(l) for l in f if l.strip()]


def text(m):
    c = m.get("content")
    return c if isinstance(c, str) else "".join(p.get("text", "") for p in c or [] if isinstance(p, dict))


def scripted(m):  # the parent's prompt: a text part (after the date reminder) holding the `calls:` script
    c = m.get("content")
    parts = [c] if isinstance(c, str) else [p.get("text", "") for p in c or [] if isinstance(p, dict)]
    return m.get("role") == "user" and any(p.startswith("calls:") for p in parts)


def parent_tools(reqs):
    out = []
    for r in reqs:
        msgs = r.get("messages", [])
        if any(scripted(m) for m in msgs):
            out = [text(m) for m in msgs if m.get("role") == "tool"] or out
    return out


reqs = run("")
tools = parent_tools(reqs)
print("handoff", any("<handed-off-jobs>" in t and "\n- `sleep-2`: ( sleep 2; echo HANDED ); observe-only; no deadline\n" in t for t in tools),
      len(tools) > 2 and "HANDED" in tools[2])
reqs = run("task:\n  pendingJobs: block\n")
print("block", any("You cannot finish while 1 background job you own is still running: sleep-2 (( sleep 2; echo HANDED ))." in json.dumps(r.get("messages", []))
                   for r in reqs))
