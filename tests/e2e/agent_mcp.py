#!/usr/bin/env python3
"""e2e (omp 1541f0deef, f2a53d5794): agent `mcp:` frontmatter and task.agentMcp choose the MCP servers a subagent sees
(its tools and the mcp:// listing); the main session keeps every server.

  agent_mcp.py <omc> <dir> <models.yml> <mock_mcp.py> <request log>

Prints one "<case>: main <has mcp> | sub <has mcp> <mcp:// listed>" line per case."""
import json, os, shutil, subprocess, sys

omc, root, models, mock, reqlog = sys.argv[1:6]


def requests(mark):
    seen = []
    f = open(reqlog)
    f.seek(mark)
    for line in f:
        r = json.loads(line)
        if not r.get("tools"):
            continue
        text = json.dumps(r["messages"])
        sub = "say:child" in text and "call:task" not in text
        system = json.dumps(r["messages"][0])
        mcp = "echo_text" in system or any("mockmcp" in t["function"]["name"] for t in r["tools"])
        seen.append(("sub %s %s" % (mcp, "mcp://" in system)) if sub else ("main %s" % mcp))
    return " | ".join(sorted(set(seen)))


def run(case, config, agent_md=None):
    d = os.path.join(root, case)
    agent = os.path.join(d, "agent")
    os.makedirs(agent, exist_ok=True)
    shutil.copy(models, agent)
    with open(os.path.join(agent, "mcp.json"), "w") as f:
        json.dump({"mcpServers": {"mockmcp": {"command": "python3", "args": ["-I", mock]}}}, f)
    with open(os.path.join(agent, "config.yml"), "w") as f:
        f.write(config)
    name = "task"
    if agent_md:
        os.makedirs(os.path.join(d, ".omc", "agents"), exist_ok=True)
        with open(os.path.join(d, ".omc", "agents", "scoped.md"), "w") as f:
            f.write(agent_md)
        name = "scoped"
    open(reqlog, "a").close()
    mark = os.path.getsize(reqlog)
    task = {"context": "ctx", "tasks": [{"task": "say:child", "agent": name}]}
    subprocess.run([omc, "--model", "mock/mock-1", "--no-session", "-p", "call:task:" + json.dumps(task)], cwd=d,
                   env=dict(os.environ, OMC_CODING_AGENT_DIR=agent), stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    print("%s: %s" % (case, requests(mark)))


run("override-none", "task:\n  agentMcp:\n    task: none\n")
run("override-list", "task:\n  agentMcp:\n    task: [mockmcp]\n")
run("override-other", "task:\n  agentMcp:\n    task: [other]\n")
run("frontmatter-none", "", "---\nname: scoped\ndescription: scoped agent\nmcp: none\n---\nDo the task.\n")
run("frontmatter-override", "task:\n  agentMcp:\n    scoped: '*'\n", "---\nname: scoped\ndescription: scoped agent\nmcp: none\n---\nDo the task.\n")
