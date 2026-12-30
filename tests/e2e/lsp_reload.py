#!/usr/bin/env python3
"""e2e: `lsp request` with payload "null" sends JSON null; `lsp reload` asks rust-analyzer to reload its workspace while the
crate set is unchanged and restarts it when a new Cargo.toml appeared (reloadWorkspace only refreshes the projects found at
initialize). Uses the fake server tests/e2e/bin-lsp/rust-analyzer.
Usage: lsp_reload.py <omc> <mock request log> <models.yml> <dir>
Prints "lsp reload ok" or the failing steps."""
import json
import shlex, os, shutil, subprocess, sys, time

omc, reqlog, models, root = sys.argv[1:5]
here = os.path.dirname(os.path.abspath(__file__))
work = os.path.join(root, "work")
agent = os.path.join(root, "agent")
log = os.path.join(root, "lsp.log")
os.makedirs(os.path.join(work, "src"), exist_ok=True)
os.makedirs(agent, exist_ok=True)
shutil.copy(models, os.path.join(agent, "models.yml"))
with open(os.path.join(work, "Cargo.toml"), "w") as f:
    f.write('[package]\nname = "a"\nversion = "0.1.0"\n')
with open(os.path.join(work, "src", "lib.rs"), "w") as f:
    f.write("pub fn a() {}\n")
with open(os.path.join(agent, "config.yml"), "w") as f:
    f.write("lsp:\n  enabled: true\n")
env = dict(os.environ, HOME=root, OMC_CODING_AGENT_DIR=agent, MOCK_KEY="x", OMC_NO_TITLE="1", OMC_NO_LOCAL_DISCOVERY="1", FAKE_LSP_LOG=log,
           PATH=os.path.join(here, "bin-lsp") + os.pathsep + os.environ["PATH"])
fails = []


def check(name, cond, detail=""):
    if not cond:
        fails.append(name)
        print("FAIL", name, str(detail)[-900:])


def run(script):
    open(log, "w").close()
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "-p", "calls:" + json.dumps(script)], cwd=work, env=env,
                   stdin=subprocess.DEVNULL, capture_output=True, timeout=90)
    msgs = []
    for line in open(reqlog):
        msgs = [m for m in json.loads(line).get("messages", []) if m.get("role") == "tool"] or msgs
    texts = ["".join(p.get("text", "") for p in m["content"]) if not isinstance(m["content"], str) else m["content"] for m in msgs]
    return texts, [json.loads(line) for line in open(log)]


def call(args):  # the lsp tool runs as a bash tool command (omp de21c0ac45)
    return ["bash", {"command": "lsp -j " + shlex.quote(json.dumps(args))}]


texts, events = run([call({"action": "request", "file": "src/lib.rs", "query": "rust-analyzer/x", "payload": "null"})])
ev = [e for e in events if e.get("method") == "rust-analyzer/x"]
check("payload null sent", ev and ev[0]["hasParams"] and ev[0]["params"] is None, events)

reload_call = call({"action": "reload", "file": "src/lib.rs"})
new_crate = ["bash", {"command": "mkdir -p sub && printf '[package]\\nname=\"s\"\\nversion=\"0.1.0\"\\n' > sub/Cargo.toml"}]
texts, events = run([reload_call])
check("same crates reload", any("Reloaded rust-analyzer" in t for t in texts), texts)
check("reloadWorkspace sent", any(e.get("method") == "rust-analyzer/reloadWorkspace" for e in events), events)
texts, events = run([reload_call, new_crate, reload_call])
check("new crate restarts", texts and "Restarted rust-analyzer" in texts[-1] and "Reloaded rust-analyzer" in texts[0], texts)
check("no reloadWorkspace on restart", sum(e.get("method") == "rust-analyzer/reloadWorkspace" for e in events) == 1, events)
# omp 19.9.0: repeated ContentModified, nearest lines, no-crate note, code-action selection, config refresh
with open(os.path.join(work, "src", "lib.rs"), "w") as f:
    f.write("pub fn a() {}\n\nfn far() {}\n\n\nfn far() {}\nfn FAR2() {}\n")
hov = lambda **k: call(dict({"action": "hover", "file": "src/lib.rs", "line": 1, "symbol": "a"}, **k))
env["FAKE_LSP_MODIFIED"] = "3"
texts, events = run([hov()])
check("content modified retried", sum(e.get("method") == "textDocument/hover" for e in events) == 4, (texts, events))
del env["FAKE_LSP_MODIFIED"]
texts, _ = run([hov(line=2, symbol="far"), hov(line=2, symbol="far2"), hov(line=2, symbol="zzz")])
check("nearest lines", 'Symbol "far" not found on line 2; nearest: lines 3, 6' in texts[0], texts)
check("nearest line, other case", 'Symbol "far2" not found on line 2; nearest: line 7' in texts[1], texts)
check("symbol nowhere", 'Symbol "zzz" not found on line 2; occurs nowhere in the file' in texts[2], texts)
env["FAKE_LSP_NOCRATE"] = "1"
texts, _ = run([hov(action="definition")])
check("no crate note", "No definition found\nnote: rust-analyzer loaded no crate that contains this file" in texts[0], texts)
del env["FAKE_LSP_NOCRATE"]
act = lambda **k: call(dict({"action": "code_actions", "file": "src/lib.rs", "line": 1, "apply": True}, **k))
env["FAKE_LSP_PREFERRED"] = "2"
texts, _ = run([act(), act(query="nope")])
check("preferred action chosen", 'Action "Two" has no workspace edit or command to apply' in texts[0] and "exit code 1" in texts[0], texts)
check("no match is an error", 'No code action matches "nope". Available actions:' in texts[1] and "exit code 1" in texts[1], texts)
env["FAKE_LSP_PREFERRED"] = "none"
texts, _ = run([act()])
check("choice needed", "apply=true needs query (an action's title or index) to choose among\n  0: " in texts[0], texts)
del env["FAKE_LSP_PREFERRED"]
# a reload reads the changed config: the same server with new settings is started again
cfg = '{"servers":{"rust-analyzer":{"settings":{"x":%d}}}}'
with open(os.path.join(work, "lsp.json"), "w") as f:
    f.write(cfg % 1)
texts, events = run([hov(), ["bash", {"command": "echo " + shlex.quote(cfg % 2) + " > lsp.json"}], reload_call, hov()])
check("reload rereads config", sum(e.get("method") == "initialize" for e in events) == 2, (texts, events))
os.unlink(os.path.join(work, "lsp.json"))
# rustup's proxy is a link to rustup: the program behind it is started
fake = os.path.join(root, "rustup-bin")
os.makedirs(fake, exist_ok=True)
with open(os.path.join(fake, "rustup"), "w") as f:
    f.write('#!/bin/sh\n[ "$1 $2 $RUSTUP_AUTO_INSTALL" = "which rust-analyzer 0" ] && echo "$REAL_RA" || exit 1\n')
os.chmod(os.path.join(fake, "rustup"), 0o755)
os.link(os.path.join(fake, "rustup"), os.path.join(fake, "rust-analyzer"))
env["REAL_RA"], old = os.path.join(here, "bin-lsp", "rust-analyzer"), env["PATH"]
env["PATH"] = fake + os.pathsep + old
texts, events = run([hov()])
check("behind the rustup proxy", any(e.get("method") == "initialize" for e in events), texts)
env["PATH"] = old
# idle shutdown (omp 5ca3be9f8f): a server idle past idleTimeoutMs stops, the next call starts it again; 0 keeps it
env["OMC_LSP_IDLE_CHECK_MS"] = "200"
hover = call({"action": "hover", "file": "src/lib.rs", "line": 1, "symbol": "a"})
for idle, want in (("1000", 2), ("0", 1)):
    with open(os.path.join(work, "lsp.json"), "w") as f:
        f.write('{"idleTimeoutMs": %s}' % idle)
    texts, events = run([hover, ["bash", {"command": "sleep 2.5"}], hover])
    starts = sum(e.get("method") == "initialize" for e in events)
    check("idle %s" % idle, starts == want, (starts, events))
os.unlink(os.path.join(work, "lsp.json"))
print("lsp reload ok" if not fails else "lsp reload FAILED: " + ", ".join(fails))
sys.exit(1 if fails else 0)
