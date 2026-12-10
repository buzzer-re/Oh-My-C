#!/usr/bin/env python3
"""e2e: `wait` (tools/wait.ts): a wait with nothing new returns after 5 s, a back-to-back one takes the 4m window, jobs finishing moments apart share one result, a progress note neither ends a wait nor interrupts bash while a
direct message ends it, and a subagent cannot broadcast.
Usage: wait_ladder.py <omc> <request log> <models.yml> <scratch dir> ladder|lone|peers"""
import json, os, shutil, subprocess, sys, time

omc, reqlog, models, scratch, part = sys.argv[1:6]
agent, work, home = (os.path.join(scratch, d) for d in ("agent", "work", "home"))
for d in (agent, work, home): os.makedirs(d, exist_ok=True)
shutil.copy(models, os.path.join(agent, "models.yml"))
env = dict(os.environ, OMC_CODING_AGENT_DIR=agent, HOME=home)
fails = 0


def check(name, ok, got=""):
    global fails
    if not ok:
        fails += 1
        print(f"FAIL {name}: {got!r}")


def run(script):
    open(reqlog, "w").close()
    t0 = time.time()
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "-p", "seq:" + json.dumps(script)], cwd=work, env=env,
                   stdin=subprocess.DEVNULL, capture_output=True, timeout=28)
    return time.time() - t0


def requests():
    """The session's own requests: a subagent's script travels as its assignment."""
    def own(r):
        for m in r.get("messages", []):
            c = m.get("content")
            blocks = [c] if isinstance(c, str) else [p.get("text", "") for p in c or [] if isinstance(p, dict)]
            if m.get("role") == "user" and any(b.startswith("seq:") for b in blocks): return True
        return False
    return [r for r in map(json.loads, open(reqlog)) if own(r)]


def tool_results(rs):
    """Tool result texts by call order of the longest request (a later run may have elided uneventful results)."""
    best = []
    for r in rs:
        msgs = [m for m in r.get("messages", []) if m.get("role") == "tool"]
        if len(msgs) >= len(best): best = msgs
    return ["".join(p.get("text", "") for p in m["content"]) if not isinstance(m["content"], str) else m["content"] for m in best]


if part == "ladder":
    # a first idle wait returns after 5 s; the back-to-back one takes the top window (4m), so it lasts until the job
    # settles, even when it shares its turn with another call (omp 3312e428d0)
    t = run([["bash", {"command": "sleep 9 &"}], ["wait", {}], [["wait", {}], ["bash", {"command": "true"}]]])
    res = []
    for r in requests():  # each wait as first sent, before a later pruning pass could elide it
        msgs = [m for m in r.get("messages", []) if m.get("role") == "tool"]
        if msgs and len(msgs) > len(res):
            res.extend("".join(p.get("text", "") for p in m["content"]) if not isinstance(m["content"], str) else m["content"]
                       for m in msgs[len(res):])
    # an elapsed wait names the window it spent and what to do once nothing else is left (omp 545b727cdd)
    check("first wait", len(res) >= 3 and res[1].startswith("## Still Running (1)\n\n- `sleep-2` [bash] \u2014 sleep 9 \u2014 up ")
          and res[1].endswith("; no deadline\nno output since launch\n\nNo job finished within 5.0s. Do independent work first. "
                              "Nothing else left? Call `wait` again now; it then blocks up to 4m."), res)
    check("second wait top window", len(res) >= 3 and "## Completed (1)" in res[2] and "<system-notice>" not in res[2] and t > 8, (t, res))
elif part == "idle":
    # wait.idleTimeout (omp 71a3ccb70f): a duration is the one window of every job wait, `none` blocks until the job
    # settles; the description follows the mode
    def desc():
        r = next(x for x in map(json.loads, open(reqlog)) if x.get("tools"))
        return next(t["function"]["description"] for t in r["tools"] if t["function"]["name"] == "wait")
    cfg = os.path.join(agent, "config.yml")
    open(cfg, "w").write("wait:\n  idleTimeout: 2s\nasync:\n  printWake: false\n")
    run([["bash", {"command": "sleep 6 &"}], ["wait", {}], ["wait", {}]])
    res = tool_results(requests())
    check("fixed window", len(res) >= 3 and res[1].endswith("No job finished within 2.0s. Still need the result? Call `wait` again; "
          "it blocks up to 2.0s.") and res[2].count("within 2.0s") == 1, res)
    check("fixed description", "it then blocks up to 2.0s on your jobs/services." in desc(), desc())
    open(cfg, "w").write("wait:\n  idleTimeout: none\n")
    t = run([["bash", {"command": "sleep 7 &"}], ["wait", {}]])
    res = tool_results(requests())
    check("until news", len(res) >= 2 and "## Completed (1)" in res[1] and t > 6, (t, res))
    check("until news description", "A wait on your own jobs/services returns only once one finishes or a message arrives." in desc(), desc())
    os.unlink(cfg)
elif part == "lone":
    # a back-to-back wait alone in its turn takes the top rung at once: it lasts until the job settles
    t = run([["bash", {"command": "sleep 14 &"}], ["wait", {}], ["wait", {}]])
    res = tool_results(requests())
    check("lone wait top rung", len(res) >= 3 and "## Completed (1)" in res[2] and t > 12, (t, res))
else:
    # shell jobs finishing 1 s apart share one result (each runs past a quick success, which stays quiet)
    run([["bash", {"command": "(sleep 1.2; echo a) &"}], ["bash", {"command": "(sleep 2.2; echo b) &"}], ["wait", {}]])
    res = tool_results(requests())
    check("settle window", len(res) >= 3 and "## Completed (2)" in res[2] and "Still Running" not in res[2], res)
    # a subagent cannot broadcast
    run([["task", {"context": "c", "tasks": [{"task": 'call:write:{"path":"agent://all","content":"hi"}'}]}], ["wait", {}]])
    res = tool_results(requests())
    check("subagent broadcast refused", len(res) >= 2 and "Only the main agent can broadcast. Message the one agent that can answer via `agent://<id>`." in res[1], res)
    # a progress note does not end the wait (the job result does) and arrives as an aside after it
    kid = [["bash", {"command": "sleep 0.3"}], ["write", {"path": "agent://Main?progress", "content": "halfway there"}], ["bash", {"command": "sleep 1.5"}]]
    run([["task", {"context": "c", "tasks": [{"task": "seq:" + json.dumps(kid)}]}], ["wait", {}]])
    rs = requests()
    res = tool_results(rs)
    check("progress keeps the wait", len(res) >= 2 and "## Completed (1)" in res[1], res)
    texts = json.dumps([r.get("messages") for r in rs])
    check("progress aside", "(progress; its reply follows later)" in texts and "Active interruptible wait stopped" not in texts, texts[-600:])
    # a direct message ends the wait and arrives right after it as an agent-authored user turn (omp 7b42b1be60)
    kid = [["bash", {"command": "sleep 0.3"}], ["write", {"path": "agent://Main", "content": "direct hello"}], ["bash", {"command": "sleep 3"}]]
    run([["task", {"context": "c", "tasks": [{"task": "seq:" + json.dumps(kid)}]}], ["wait", {}]])
    rs = requests()
    res = tool_results(rs)
    check("direct ends the wait", len(res) >= 2 and res[1] == "Wait interrupted by message.", res)
    after = [m for r in rs for m in r.get("messages", [])]
    turn = [m for m in after if m.get("role") == "user" and "Incoming IRC message from agent" in json.dumps(m) and "direct hello" in json.dumps(m)]
    check("message as a user turn", bool(turn) and "Active interruptible wait stopped early" in json.dumps(turn[-1]), after[-4:])
print("wait ok" if not fails else "wait failed")
sys.exit(1 if fails else 0)
