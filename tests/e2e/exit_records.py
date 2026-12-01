#!/usr/bin/env python3
"""Exit diagnostics records omc writes (omp session/exit-diagnostics.ts, AgentSession #recordToolExecutionStart /
#recordSessionExit, pi-utils postmortem.ts), print mode against the mock model:
  normal  `bash:echo hi`: a tool_execution_start marker {toolCallId, toolName, startedAt, args.command} between the
          assistant call and its result, a normal session_exit {reason dispose, kind normal, recordedAt} at the end
  sigterm `bash:sleep 20`, SIGTERM once the tool runs: exit 143, "[Stopped by SIGTERM]" and the recovery hint on
          stderr; session_exit {sigterm, signal, pendingToolCalls: [the bash call with startedAt]} right after the
          marker, then the aborted result and the interrupted-turn abort (no errorId)
  sigint  the same with SIGINT: exit 130, no hints, kind signal reason sigint, a plain abort
  noturn  a SIGTERM before any assistant message records no exit
  rpc     RPC mode, SIGTERM once the tool runs: the exit record ends the file (no teardown); resuming it (-r -p) warns
          about the pending call (describePendingToolCalls) and closes the turn first (sdk.ts: an "outcome unknown"
          result and the interrupted-turn abort before the new prompt)
usage: exit_records.py <omc> <scratch dir>
Prints "exit records ok" or the first failing step."""
import glob, json, os, signal, subprocess, sys, time

omc, scratch = sys.argv[1:3]


def fail(msg):
    print("FAIL:", msg)
    sys.exit(1)


def run(name, prompt, sig=None, wait_marker=True, extra=()):
    sdir = os.path.join(scratch, name)
    os.makedirs(sdir, exist_ok=True)
    p = subprocess.Popen([omc, "--model", "mock/mock-1", "--session-dir", sdir, *extra, "-p", prompt], stdin=subprocess.DEVNULL,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if sig:
        deadline = time.time() + 20
        while time.time() < deadline:
            time.sleep(0.1)
            if not wait_marker:
                time.sleep(1.5)
                break
            fs = glob.glob(os.path.join(sdir, "*.jsonl"))
            if fs and "tool_execution_start" in open(fs[0]).read():
                time.sleep(0.5)
                break
        p.send_signal(sig)
    try:
        out, err = p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        fail(f"{name}: omc did not exit")
    fs = glob.glob(os.path.join(sdir, "*.jsonl"))
    entries = [json.loads(l) for l in open(fs[0])] if fs else []
    entries = [e for e in entries if e.get("type") not in ("title", "session")]
    rel = [e for e in entries if e["type"] == "message" or e.get("customType") in ("tool_execution_start", "session_exit")]
    return p.returncode, out, err, entries, rel


def kinds(rel):
    return ["message " + e["message"]["role"] if e["type"] == "message" else e["customType"] for e in rel]


def chained(entries):  # every entry's parentId is the previous entry (one branch)
    return all(entries[i]["parentId"] == entries[i - 1]["id"] for i in range(1, len(entries)))


rc, out, err, all_, es = run("normal", "bash:echo hi")
if rc != 0 or "Tool said: hi" not in out:
    fail(f"normal: rc={rc} out={out!r} err={err!r}")
if kinds(es) != ["message user", "message assistant", "tool_execution_start", "message toolResult", "message assistant", "session_exit"]:
    fail(f"normal: sequence {kinds(es)}")
if not chained(all_):
    fail("normal: entries not chained")
start = next(e for e in es if e.get("customType") == "tool_execution_start")
d = start["data"]
if list(d) != ["toolCallId", "toolName", "startedAt", "args"] or d["toolName"] != "bash" or d["args"] != {"command": "echo hi"} \
        or d["toolCallId"] != es[1]["message"]["content"][0]["id"] or list(start) != ["type", "customType", "data", "id", "parentId", "timestamp", "runtime"]:
    fail(f"normal: marker {start}")
# omp's entry layout: type, the fresh fields (id, parentId, timestamp, runtime), then the rest; thinking changes carry
# `configured`; every entry is stamped with the build (runtime-identity.ts: an installed build's version)
for e in all_:
    want = ["type", "customType", "data", "id", "parentId", "timestamp", "runtime"] if e["type"] == "custom" else \
        ["type", "id", "parentId", "timestamp", "runtime"]
    if list(e)[:len(want)] != want or not isinstance(e["runtime"].get("version"), str) or len(e["runtime"]) != 1:
        fail(f"normal: entry layout {list(e)} {e.get('runtime')}")
if not any(e["type"] == "thinking_level_change" and "configured" in e for e in all_):
    fail("normal: thinking_level_change without configured")
ex = es[-1]["data"]
if list(ex) != ["reason", "kind", "recordedAt"] or ex["reason"] != "dispose" or ex["kind"] != "normal":
    fail(f"normal: exit {ex}")

rc, out, err, all_, es = run("sigterm", "bash:sleep 20", signal.SIGTERM)
sid = os.path.basename(glob.glob(os.path.join(scratch, "sigterm", "*.jsonl"))[0]).split("_", 1)[1][:-6]
if rc != 143 or f"\n[Stopped by SIGTERM]\n[Recovery]\n  Main: omc --resume {sid}\n" not in err:
    fail(f"sigterm: rc={rc} err={err!r}")
if kinds(es) != ["message user", "message assistant", "tool_execution_start", "session_exit", "message toolResult", "message assistant"]:
    fail(f"sigterm: sequence {kinds(es)}")
if not chained(all_):
    fail("sigterm: entries not chained")
ex = es[3]["data"]
pend = ex.get("pendingToolCalls") or [{}]
call = es[1]["message"]
if ex["reason"] != "sigterm" or ex["kind"] != "signal" or len(pend) != 1 or \
        list(pend[0]) != ["toolName", "assistantTimestamp", "toolCallId", "args", "startedAt"] or \
        pend[0]["assistantTimestamp"] != call["timestamp"] or pend[0]["args"] != {"command": "sleep 20"} or \
        pend[0]["startedAt"] != es[2]["data"]["startedAt"]:
    fail(f"sigterm: exit {ex}")
res = es[4]["message"]
if res["content"][0]["text"] != "Command aborted" or not res["isError"] or res.get("details") != {}:
    fail(f"sigterm: aborted result {res}")
ab = es[-1]["message"]
if ab.get("stopReason") != "aborted" or ab.get("errorMessage") != "Previous OMC process exited before completing the turn." or "errorId" in ab:
    fail(f"sigterm: abort {ab}")

# an auto-background wait the abort wins: the output so far, without the [Command cancelled] notice
rc, out, err, all_, es = run("partial", "bash:echo partial; sleep 20", signal.SIGTERM)
res = next((e["message"] for e in es if e["type"] == "message" and e["message"]["role"] == "toolResult"), {})
if rc != 143 or (res.get("content") or [{}])[0].get("text") != "partial\n":
    fail(f"partial: rc={rc} {res}")

rc, out, err, all_, es = run("sigint", "bash:sleep 20", signal.SIGINT)
if rc != 130 or "Recovery" in err:
    fail(f"sigint: rc={rc} err={err!r}")
ex = next((e["data"] for e in es if e.get("customType") == "session_exit"), {})
if ex.get("reason") != "sigint" or ex.get("kind") != "signal" or not ex.get("pendingToolCalls"):
    fail(f"sigint: exit {ex}")
if es[-1]["message"].get("errorMessage") == "Previous OMC process exited before completing the turn.":
    fail("sigint: the turn was labelled interrupted")

rc, out, err, all_, es = run("noturn", "slow:10:done", signal.SIGTERM, wait_marker=False)
if rc != 143 or any(e.get("customType") == "session_exit" for e in es) or kinds(es)[-1:] != ["message assistant"]:
    fail(f"noturn: rc={rc} {kinds(es)}")
sdir = os.path.join(scratch, "rpc")
os.makedirs(sdir, exist_ok=True)
p = subprocess.Popen([omc, "--model", "mock/mock-1", "--session-dir", sdir, "--mode", "rpc"], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
p.stdin.write(json.dumps({"id": "1", "type": "prompt", "message": "bash:sleep 20"}) + "\n")
p.stdin.flush()
deadline = time.time() + 20
while time.time() < deadline:
    line = p.stdout.readline()
    if not line or '"tool_execution_start"' in line:
        break
time.sleep(0.5)
p.send_signal(signal.SIGTERM)
try:
    _, err = p.communicate(timeout=30)
except subprocess.TimeoutExpired:
    p.kill()
    fail("rpc: omc did not exit")
f = glob.glob(os.path.join(sdir, "*.jsonl"))[0]
rel = [json.loads(l) for l in open(f)]
rel = [e for e in rel if e.get("type") == "message" or e.get("customType") in ("tool_execution_start", "session_exit")]
if p.returncode != 143 or "[Stopped by SIGTERM]" not in err or kinds(rel)[-3:] != ["message assistant", "tool_execution_start", "session_exit"]:
    fail(f"rpc: rc={p.returncode} {kinds(rel)} err={err!r}")
r = subprocess.run([omc, "--model", "mock/mock-1", "-r", f, "-p", "say:again"], stdin=subprocess.DEVNULL, capture_output=True,
                   text=True, timeout=30)
call_id = rel[-3]["message"]["content"][0]["id"]
want = (f"Previous session ended while 1 tool call remained pending: bash {call_id} command `sleep 20`. The prior OMC "
        "process exited before recording tool result(s).\n")
if r.returncode != 0 or want not in r.stderr:
    fail(f"rpc resume: rc={r.returncode} err={r.stderr!r}")
rel = [json.loads(l) for l in open(f)]
rel = [e for e in rel if e.get("type") == "message" or e.get("customType") in ("tool_execution_start", "session_exit")]
tail = kinds(rel)[3:]
res, ab = rel[4]["message"], rel[5]["message"]
if tail != ["session_exit", "message toolResult", "message assistant", "message user", "message assistant", "session_exit"] or \
        res["content"][0]["text"] != "Previous OMC process exited before this tool returned; its outcome is unknown." or \
        not res["isError"] or ab["errorMessage"] != "Previous OMC process exited before completing the turn.":
    fail(f"rpc resume: {tail} {res} {ab}")
# switchToResumedProject: `-r <file>` from another directory runs in the session's project, so its journaled
# date/cwd reminder still applies (no second one)
other = os.path.join(scratch, "elsewhere")
os.makedirs(other, exist_ok=True)
f = glob.glob(os.path.join(scratch, "normal", "*.jsonl"))[0]
r = subprocess.run([omc, "--model", "mock/mock-1", "-r", f, "-p", "bash:pwd"], stdin=subprocess.DEVNULL, capture_output=True,
                   text=True, timeout=30, cwd=other)
reminders = sum(1 for l in open(f) if '"date-cwd-reminder"' in l)
if r.returncode != 0 or f"Tool said: {os.getcwd()}" not in r.stdout or reminders != 1:
    fail(f"resume cwd: rc={r.returncode} out={r.stdout!r} reminders={reminders}")

# with async.printWake off print mode is single-shot: a background task the run spawned is cancelled at the end, and
# the answer prints once; by default (and with --wait-async) it waits for it and wakes the session with its result
NOWAKE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "no-print-wake.yml")
t0 = time.time()
rc, out, err, all_, es = run("task", 'call:task:{"context":"c","tasks":[{"task":"slow:6:sub done"}]}', extra=("--config", NOWAKE))
answers = [e for e in es if e["type"] == "message" and e["message"]["role"] == "assistant" and e["message"].get("stopReason") == "stop"]
if rc != 0 or "Tool said: Spawned agent" not in out or len(answers) != 1 or time.time() - t0 > 5:
    fail(f"task: rc={rc} {len(answers)} answers in {time.time() - t0:.1f}s out={out!r}")
rc, out, err, all_, es = run("taskwait", 'call:task:{"context":"c","tasks":[{"task":"slow:1:sub done"}]}', extra=("--wait-async",))
if rc != 0 or "Spawned agent" in out or not any(e.get("customType") == "async-result" for e in all_):
    fail(f"task --wait-async: rc={rc} out={out!r}")
rc, out, err, all_, es = run("taskdefault", 'call:task:{"context":"c","tasks":[{"task":"slow:1:sub done"}]}')
if rc != 0 or "Spawned agent" in out or not any(e.get("customType") == "async-result" for e in all_):
    fail(f"task (default print wake): rc={rc} out={out!r}")
print("exit records ok")
