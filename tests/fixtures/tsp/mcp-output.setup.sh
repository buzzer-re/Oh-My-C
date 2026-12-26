#!/usr/bin/env bash
# a stdio MCP server that answers, one that does not start, and one that wants a sign-in. The last runs with the run: it carries the run's
# directory in its environment.
set -eu
ROOT=$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/../../.." && pwd) agent=$1
export PI_CODING_AGENT_DIR=$agent OMC_CODING_AGENT_DIR=$agent
for _ in 1 2 3 4 5 6 7 8; do
    port=$((20000 + RANDOM % 10000))
    (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null || break
done
python3 -I "$ROOT/tests/e2e/mock_mcp_oauth.py" $port >/dev/null 2>&1 &
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$port) 2>/dev/null && break; sleep 0.1; done
cat > "$agent/mcp.json" <<JSON
{"mcpServers": {
  "good": {"command": "python3", "args": ["-I", "$ROOT/tests/e2e/mock_mcp.py"]},
  "bad": {"command": "false", "enabled": false},
  "signed": {"type": "http", "url": "http://127.0.0.1:$port/mcp", "enabled": false}
}}
JSON
