# the session identity of commands (omp 2637ea27dc, db0979e973); sourced by tests/e2e/run.sh (check, $B, $T)
# bash tool calls: PI_SESSION_ID, OMP_BASH_SESSION (the same id), PI_SESSION_FILE (empty without a session file) and
# PI_TOOL_CALL_ID; eval sh(), `!` commands and services get the id and file (sh() and `!` no call id)
check "session env bash" $'Tool said: id=36 tag=same call=call_1 file=[]'  "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"echo id=${#PI_SESSION_ID} tag=$([ \"${OMP_BASH_SESSION%@*}\" = \"$PI_SESSION_ID\" ] && [ -n \"${OMP_BASH_SESSION##*@}\" ] && echo same) call=$PI_TOOL_CALL_ID file=[$PI_SESSION_FILE]"}'
SE_OUT=$(timeout 30 "$B" --model mock/mock-1 -p 'call:bash:{"command":"echo \"$PI_SESSION_ID|$PI_SESSION_FILE\""}' </dev/null 2>&1)
SE_ID=${SE_OUT#*Tool said: }; SE_ID=${SE_ID%%|*}
check "session env file" "ok"  bash -c "f=\"\${1#*|}\"; f=\"\${f%%\$'\\n'*}\"; [[ -f \"\$f\" && \$f == *\"$SE_ID\"*.jsonl ]] && echo ok || echo \"bad: \$1\"" _ "$SE_OUT"
check "session env sh()" $'Tool said: id=36 file=[] call=[]'  "$B" --model mock/mock-1 --no-session -p 'call:eval:{"language":"py","code":"print(sh(\"echo id=${#PI_SESSION_ID} file=[$PI_SESSION_FILE] call=[$PI_TOOL_CALL_ID]\"), end=\"\")"}'
rm -f se-svc.out
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"echo svc=${#PI_SESSION_ID} > se-svc.out","name":"sesvc"}' </dev/null >/dev/null 2>&1
check "session env service" "svc=36"  bash -c 'for _ in $(seq 30); do [ -s se-svc.out ] && break; sleep 0.1; done; cat se-svc.out'
rm -f se-svc.out
check "session env !cmd" '"output": "id=36 call=[]\n"'  python3 -I -c '
import json, subprocess, sys
p = subprocess.run([sys.argv[1], "--model", "mock/mock-1", "--no-session", "--mode", "rpc"], text=True, capture_output=True, timeout=25,
                   input=json.dumps({"id": "b1", "type": "bash", "command": "echo id=${#PI_SESSION_ID} call=[$PI_TOOL_CALL_ID]"}) + "\n")
for line in p.stdout.splitlines():
    if line.startswith("{") and json.loads(line).get("id") == "b1":
        print(json.dumps({"output": json.loads(line)["data"]["output"]}))' "$B"
