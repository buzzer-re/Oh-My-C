#!/usr/bin/env python3
"""RPC checks for /modelpreset against the scope it produces (omp e157dad27a, a5f0144cf2): the preset's default and
the default it leaves in effect are checked against the enabledModels allowlist before anything is written, and a
refused default that another layer still decides names that layer.

  preset_scope_rpc.py <omc> <agent dir> <overlay config>

Prints "preset scope ok" or the first failing step."""
import json, os, subprocess, sys, threading, time

omc, agent, overlay = sys.argv[1], sys.argv[2], sys.argv[3]
cfg = os.path.join(agent, "config.yml")


def run(extra, cmds):
    p = subprocess.Popen([omc, "--model", "mock/mock-1", "--mode", "rpc", "--no-session"] + extra, stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    frames, lock = [], threading.Lock()

    def reader():
        for line in p.stdout:
            try:
                m = json.loads(line)
            except ValueError:
                continue
            with lock:
                frames.append(m)

    threading.Thread(target=reader, daemon=True).start()
    outs = []
    for i, c in enumerate(cmds):
        n0 = len(frames)
        p.stdin.write(json.dumps({"id": "c%d" % i, "type": "prompt", "message": c}) + "\n")
        p.stdin.flush()
        end, got = time.time() + 15, None
        while time.time() < end and got is None:
            with lock:
                got = next((f.get("text") for f in frames[n0:] if f.get("type") == "command_output"), None)
            time.sleep(0.05)
        outs.append(got or "")
    p.kill()
    return outs


def fail(msg):
    print("FAIL", msg)
    sys.exit(1)


before = open(cfg).read()
o = run([], ["/modelpreset switch wide"])
if 'Preset "wide" not applied: default model `mock/mock-2` is not available' not in o[0]:
    fail("wide: %r" % o[0])
if open(cfg).read() != before:
    fail("a refused preset wrote settings")
o = run(["--config", overlay], ["/modelpreset switch nodefault"])
if 'Preset "nodefault" not applied: default model `mock/zzqq` is not available (default set by --config file)' not in o[0]:
    fail("nodefault: %r" % o[0])
if open(cfg).read() != before:
    fail("a refused preset wrote settings")
# an `@slow` default resolves through the roles the preset writes, inside the allowlist
o = run([], ["/modelpreset switch alias"])
if 'Switched to preset "alias" (mock/mock-1' not in o[0]:
    fail("alias: %r" % o[0])
print("preset scope ok")
