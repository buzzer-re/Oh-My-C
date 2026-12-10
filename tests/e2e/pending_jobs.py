#!/usr/bin/env python3
"""e2e (omp b21bae3d38): task.pendingJobs. `handoff` (default): a subagent that ends while its background bash job runs
returns at once, names the job in <handed-off-jobs>, and the parent receives the job's result. `block`: every turn end
gets the subagent-jobs-block reminder while the job runs.

  pending_jobs.py <omc> <agent dir> <models.yml> <request log>

Prints "handoff <named> <delivered>" and "block <reminded>"."""
import json, os, shutil, subprocess, sys

omc, agent, models, reqlog = sys.argv[1:5]
os.makedirs(agent, exist_ok=True)
shutil.copy(models, agent)
bash = json.dumps({"command": "sleep 2; echo HANDED", "async": True})
task = "call:task:" + json.dumps({"context": "ctx", "tasks": [{"task": "call:bash:" + bash}]})


def run(config):
    with open(os.path.join(agent, "config.yml"), "w") as f:
        f.write(config)
    open(reqlog, "a").close()
    mark = os.path.getsize(reqlog)
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "--wait-async", "-p", task], env=dict(os.environ, OMC_CODING_AGENT_DIR=agent),
                   stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    with open(reqlog) as f:
        f.seek(mark)
        return [json.loads(l) for l in f if l.strip()]


reqs = run("")
text = "\n".join(json.dumps(r.get("messages", [])) for r in reqs)
print("handoff", "<handed-off-jobs>" in text and "- `sleep`: sleep 2; echo HANDED; deadline " in text,
      any("HANDED" in json.dumps(r["messages"][-1]) for r in reqs if r.get("messages")))
reqs = run("task:\n  pendingJobs: block\n")
print("block", any("You cannot finish while 1 background job you own is still running: sleep (sleep 2; echo HANDED)" in json.dumps(r.get("messages", []))
                   for r in reqs))
