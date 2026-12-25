#!/bin/sh
# TSPD_SETUP hook for the tsp_diff.sh script `tools-servers`: the mock MCP server, and github and gitlab through the fake CLIs
# (put tests/e2e/bin-gh and tests/e2e/bin-glab on PATH).
#   PATH=tests/e2e/bin-gh:tests/e2e/bin-glab:$PATH TSPD_SETUP=$PWD/tests/parity/tsp_setup.sh tests/parity/tsp_diff.sh tools-servers
E2E=$(cd "$(dirname "$0")/../e2e" && pwd)
printf '{"mcpServers":{"mockmcp":{"command":"python3","args":["-I","%s/mock_mcp.py"]}}}\n' "$E2E" > "$1/mcp.json"
printf 'github:\n  enabled: true\ngitlab:\n  enabled: true\n' >> "$1/config.yml"
