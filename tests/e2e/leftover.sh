# leftover bash processes, shell background jobs and `o2ctl services` (omp db0979e973, c1bd7059c0); sourced by
# tests/e2e/run.sh (check, $B, $T)
lo_alive() { kill -0 "$1" 2>/dev/null && echo alive || echo gone; }
if python3 -c 'import pty' 2>/dev/null; then
    # the reminder when the main agent yields lists what no shell job tracks, each root once with its kind (a job's
    # subshell that ends leaves `sleep 77 &` and `nohup sleep 78 &` behind); at session end both are SIGKILLed, `nohup`
    # included. Only interactive runs remind and reap, so this one runs under a pty.
    check "leftover reminder" $'<system-reminder>\nThis session has 2 unregistered background processes:\n- pid N (&, started T ago): `sleep 77`\n- pid N (nohup, started T ago): `sleep 78`\n\nAn inherited session tag is not proof of ownership. NEVER adopt or kill another tool\'s self-managed daemon; report any cleanup risk instead.\nYour unregistered jobs survive turns, not session end, including `nohup`. Need supervision? Adopt your own service with `o2ctl services add <name> <pid>`. Otherwise `wait` for a needed tracked job or stop it if no longer needed.\n</system-reminder>\nreaped=gone gone'  python3 -I "$ROOT/tests/e2e/leftover_tui.py" "$B" "$T/leftover_tui" "$T/req.jsonl"
    # o2ctl services (interactive hosts only): adopt a running pid or %job without restarting it (its stdout file is
    # the log), list, stop; usage and reasons on stderr
    mkdir -p lo-proj && pushd lo-proj >/dev/null
    LO_OUT=$(timeout 60 python3 -I "$ROOT/tests/e2e/tui_calls.py" "$B" "$T/lo_tui" "$T/req.jsonl" 'call:bash:{"command":"sleep 80 > lo.log & o2ctl services add web %1; o2ctl services ls; o2ctl services add web $!; o2ctl services add x abc; o2ctl services add x %9; o2ctl services stop web; o2ctl bogus; o2ctl services add"}' 2>&1 | sed -E 's/up [0-9.]+m?s/up T/g; s/pid [0-9]+/pid N/g')
    check "o2ctl services" $'web [service] — running — up T — pid N — adopted\noutput: '"$PWD"$'/lo.log (read proc://web)\nweb [service] — running — up T — pid N — adopted\no2ctl: Service web already exists\no2ctl: abc: not a pid or a %job spec\no2ctl: %9: no job of this shell runs a program by that spec\nweb [service] — exited — up T — adopted\no2ctl: unknown namespace `bogus` (only `services` exists)\nusage: o2ctl services add <name> <pid|%job>   keep a running process as service <name>, without restarting it\n       o2ctl services ls                      list the services of this project\n       o2ctl services stop <name>             stop service <name> and its process tree\no2ctl: services add takes a service name and a pid or %job'  echo "$LO_OUT"
    # an adopted service is no leftover and no shell job; `o2ctl services stop` ends it
    LO_OUT=$(timeout 60 python3 -I "$ROOT/tests/e2e/tui_calls.py" "$B" "$T/lo_tui2" "$T/req.jsonl" 'call:bash:{"command":"sleep 81 > lo.log & o2ctl services add keep $! >/dev/null; echo $! > lo.pid"}' 'bash:o2ctl services stop keep' 2>&1)
    check "o2ctl adopted kept" "0 0 keep [service]"  echo "$(grep -c 'unregistered background process' "$T/req.jsonl") $(grep -c 'Still running:' <<<"$LO_OUT") $(grep -o 'keep \[service\]' <<<"$LO_OUT" | head -1)"
    check "o2ctl adopted gone" "gone"  bash -c "sleep 0.3; kill -0 $(cat lo.pid) 2>/dev/null && echo alive || echo gone"
    rm -f lo.log lo.pid
    popd >/dev/null
    rm -rf lo-proj
fi
# a print run leaves `cmd &` running past its exit, as an observe-only job, and gets no reminder; the tag names this omc
# process: <session id>@<pid> (omp 18007eb507); print mode serves no `o2ctl services`
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 79 & echo $! > lo.pid; echo \"tag=${OMP_BASH_SESSION#*@}\" > lo.tag; type o2ctl >/dev/null 2>&1 || echo no-$((1+1))-o2ctl"}' </dev/null >/dev/null 2>&1
check "leftover print keeps" "0 alive"  echo "$(grep -c 'unregistered background process' "$T/req.jsonl") $(lo_alive "$(cat lo.pid)")"
check "leftover tag owner" "tag ok"  bash -c 'grep -Eq "^tag=[1-9][0-9]*$" lo.tag && echo tag ok'
check "print no o2ctl" "1"  grep -c 'no-2-o2ctl' "$T/req.jsonl"
check "shell job notice" '- `proc://sleep-2` — sleep 79 (pid N); no deadline; output: `proc://sleep-2/streams`\nWon'"'"'t hold your final answer open.'  bash -c "python3 -I -c 'import json,re,sys; r=[json.loads(l) for l in open(sys.argv[1])][-1]; t=[m for m in r[\"messages\"] if m.get(\"role\")==\"tool\"][-1][\"content\"]; t=t if isinstance(t,str) else \"\".join(b.get(\"text\",\"\") for b in t); print(re.sub(r\"pid [0-9]+\", \"pid N\", t).replace(chr(10), \"\\\\n\"))' '$T/req.jsonl'"
kill "$(cat lo.pid)" 2>/dev/null
rm -f lo.pid lo.tag
# shell background jobs end to end: `&` children get job ids, a `wait` reports how each ended with its last output
# lines (an elapsed wait shows the new complete lines as a tail), proc://<id>/streams lists and pages their output
: > "$T/req.jsonl"
timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["bash",{"command":"(for i in 1 2 3; do sleep 0.4; echo line$i; done; exit 3) & sleep 9 > sj.log 2>&1 & echo fg-done"}],["wait",{}],["read",{"path":"proc://sleep-1/streams"}],["read",{"path":"proc://sh-2/streams/0"}],["write",{"path":"proc://sleep-1/kill","content":""}],["wait",{}]]' </dev/null >/dev/null 2>&1
SJ=$(python3 -I -c 'import json,re,sys
r=[json.loads(l) for l in open(sys.argv[1])][-1]
for m in r["messages"]:
    if m.get("role")=="tool":
        t=m["content"]; t=t if isinstance(t,str) else "".join(b.get("text","") for b in t)
        print(re.sub(r"up [0-9.]+m?s", "up T", re.sub(r"pid [0-9]+", "pid N", t)).replace(sys.argv[2], "W")); print("--")' "$T/req.jsonl" "$PWD")
check "shell jobs notice" $'fg-done\n\n\nStill running:\n- `proc://sh-2` — ( for i in 1 2 3; do sleep 0.4; echo line$i; done; exit 3 ) (pid N); no deadline; output: `proc://sh-2/streams`\n- `proc://sleep-1` — sleep 9 > sj.log 2>&1 (pid N); no deadline; output: `proc://sleep-1/streams`'  echo "$SJ"
check "shell jobs wait" $'### sh-2 [bash] — failed\nLabel: ( for i in 1 2 3; do sleep 0.4; echo line$i; done; exit 3 )\nDelivery: delivered by this wait — it finished while you were waiting.\nError: exit 3\nline1\nline2\nline3\nOutput: local://0.log\n\n## Still Running (1)\n\n- `sleep-1` [bash] — sleep 9 > sj.log 2>&1 — up T; no deadline; last output time unavailable'  echo "$SJ"
check "shell jobs streams" $'proc://sleep-1/streams/0 file open 0 lines, 0B — W/sj.log\n--\nline1\nline2\nline3\n--'  echo "$SJ"
# the kill reports how the job ended, once: no later delivery (omp e7390714f7)
check "shell jobs kill" $'## Cancelled (1)\n\n- Cancelled background job sleep-1.\nLabel: sleep 9 > sj.log 2>&1\nError: cancelled\n--\n'  echo "$SJ"
check "shell jobs kill once" "1 0"  echo "$(grep -c 'Label: sleep 9' <<<"$SJ") $(grep -c 'sleep-1 \[bash\] — cancelled' <<<"$SJ")"
rm -f sj.log
# a settled job's whole output is saved as a session spill its result names, so it outlives the job row; the result
# shows only the last 20 lines (omp 6cc982530c, f41c01863a)
: > "$T/req.jsonl"
timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["bash",{"command":"(sleep 0.3; seq 1 30) &"}],["wait",{}],["read",{"path":"local://0.log"}]]' </dev/null >/dev/null 2>&1
check "shell jobs spill" "spill ok"  python3 -I -c 'import json,sys
r=[json.loads(l) for l in open(sys.argv[1])][-1]
t=[m["content"] for m in r["messages"] if m.get("role")=="tool"]
t=[x if isinstance(x,str) else "".join(b.get("text","") for b in x) for x in t]
tail="\n".join(str(i) for i in range(11, 31)) + "\nOutput: local://0.log"
full="\n".join("%d:%d" % (i, i) for i in range(1, 31))
print("spill ok" if t[1].endswith("```\n" + tail) and t[2].endswith("]\n" + full) else t)' "$T/req.jsonl"
# an elapsed wait shows a running job's new complete lines as a tail, once each
: > "$T/req.jsonl"
timeout 60 "$B" --model mock/mock-1 --no-session -p 'calls:[["bash",{"command":"(sleep 0.5; for i in 1 2 3 4 5 6 7; do echo tick$i; sleep 1; done) &","timeout":30}],["wait",{}],["wait",{}]]' </dev/null >/dev/null 2>&1
check "shell jobs tail" 'tail ok'  python3 -I -c 'import json,re,sys
r=[json.loads(l) for l in open(sys.argv[1])][-1]
t=[m["content"] if isinstance(m["content"],str) else "".join(b.get("text","") for b in m["content"]) for m in r["messages"] if m.get("role")=="tool"]
w1, w2 = t[1], t[2]
ok = "deadline in" in t[0] and re.search(r"<tail src=\"proc://sleep-2/streams/0\" offset=1>\ntick1\n(tick\d\n)+</tail>", w1) and "No job finished within 5.0s. Do independent work first." in w1
seen = re.findall(r"tick\d", w1)
ok = ok and "exit 0" in w2 and not any(s + "\n" in w2 for s in seen) and "tick7" in w2
print("tail ok" if ok else t)' "$T/req.jsonl"
