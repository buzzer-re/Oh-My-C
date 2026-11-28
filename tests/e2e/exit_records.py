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
usage: exit_records.py <omc> <scratch dir>
Prints "exit records ok" or the first failing step."""
import glob, json, os, signal, subprocess, sys, time

omc, scratch = sys.argv[1:3]


def fail(msg):
    print("FAIL:", msg)
    sys.exit(1)


def run(name, prompt, sig=None, wait_marker=True):
    sdir = os.path.join(scratch, name)
    os.makedirs(sdir, exist_ok=True)
    p = subprocess.Popen([omc, "--model", "mock/mock-1", "--session-dir", sdir, "-p", prompt], stdin=subprocess.DEVNULL,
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
        or d["toolCallId"] != es[1]["message"]["content"][0]["id"] or list(start)[:6] != ["type", "id", "parentId", "timestamp", "customType", "data"]:
    fail(f"normal: marker {start}")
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
ab = es[-1]["message"]
if ab.get("stopReason") != "aborted" or ab.get("errorMessage") != "Previous OMC process exited before completing the turn." or "errorId" in ab:
    fail(f"sigterm: abort {ab}")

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
print("exit records ok")
