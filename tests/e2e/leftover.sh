# leftover bash processes and `o2ctl services` (omp db0979e973); sourced by tests/e2e/run.sh (check, $B, $T)
# lo_pids <request log>: the pids a leftover reminder listed
lo_pids() { grep -o 'pid [0-9]* (\(&\|nohup\), started' "$1" | awk '{print $2}' | sort -u; }
lo_alive() { kill -0 "$1" 2>/dev/null && echo alive || echo gone; }
: > "$T/req.jsonl"
# the reminder when the main agent yields: each root once with its kind; at session end the `&` one is SIGKILLed with its
# tree, the `nohup` one survives (the command waits until nohup has exec'd sleep, or a slow runner lists `nohup`)
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 77 & nohup sleep 78 >/dev/null 2>&1 & for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do ps -o comm= -p $! | grep -q sleep && break; sleep 0.1; done; echo started"}' </dev/null >/dev/null 2>&1
LO_TEXT=$(python3 -I -c 'import json,sys
r=[json.loads(l) for l in open(sys.argv[1])]
for m in r[-1]["messages"]:
    c=m["content"] if isinstance(m["content"],str) else "".join(b.get("text","") for b in m["content"] if isinstance(b,dict))
    if "Your bash calls left" in c: print(c)' "$T/req.jsonl" | sed -E 's/pid [0-9]+/pid N/; s/started [0-9.]+m?s ago/started T ago/')
check "leftover reminder" $'<system-reminder>\nYour bash calls left 2 processes running:\n- pid N (&, started T ago): `sleep 77`\n- pid N (nohup, started T ago): `sleep 78`\n\nAn inherited session tag is not proof of ownership. NEVER adopt or kill another tool\'s self-managed daemon; report any cleanup risk instead.\nFor jobs you intentionally backgrounded: use `o2ctl services add <name> <pid>` if they need supervision; stop them if no longer needed.\n`&` processes not registered as a service are killed when this session ends.\n`nohup` processes already survive session cleanup; they do not need registration to stay alive.\n</system-reminder>'  echo "$LO_TEXT"
LO_P=($(lo_pids "$T/req.jsonl"))
check "leftover reaped" "gone alive"  echo "$(lo_alive "${LO_P[0]:-0}") $(lo_alive "${LO_P[1]:-0}")"
kill "${LO_P[1]:-0}" 2>/dev/null
# a job still running when the agent yields keeps its processes: no reminder for them
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 3 & sleep 3","async":true}' </dev/null >/dev/null 2>&1
check "leftover running job" "0"  grep -c 'Your bash calls left' "$T/req.jsonl"
# off: no reminder, and the `&` process goes with the session's shell
printf 'bash:\n  reapBackground: false\n' > "$T/agent/config.yml"
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 79 & echo $! > lo.pid"}' </dev/null >/dev/null 2>&1
check "leftover off" "0 gone"  echo "$(grep -c 'Your bash calls left' "$T/req.jsonl") $(lo_alive "$(cat lo.pid)")"
rm -f "$T/agent/config.yml" lo.pid
# (in a project of their own: earlier checks leave services in the work dir's registry)
mkdir -p lo-proj && pushd lo-proj >/dev/null
# o2ctl services: adopt a running pid or %job without restarting it (its stdout file is the log), list, stop; usage and
# reasons on stderr; an adopted service is no leftover and, persistent in print mode, outlives the session
LO_OUT=$(timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 80 > lo.log & o2ctl services add web %1; o2ctl services ls; o2ctl services add web $!; o2ctl services add x abc; o2ctl services add x %9; o2ctl services stop web; o2ctl bogus; o2ctl services add"}' </dev/null 2>&1 | sed -E 's/up [0-9.]+m?s/up T/g; s/pid [0-9]+/pid N/g')
check "o2ctl services" $'Tool said: web [service] — running — up T — pid N — persistent — adopted\noutput: '"$PWD"$'/lo.log (read proc://web)\nweb [service] — running — up T — pid N — persistent — adopted\no2ctl: Service web already exists\no2ctl: abc: not a pid or a %job spec\no2ctl: %9: no job of this shell runs a program by that spec\nweb [service] — exited — up T — persistent — adopted\no2ctl: unknown namespace `bogus` (only `services` exists)\nusage: o2ctl services add <name> <pid|%job>   keep a running process as service <name>, without restarting it\n       o2ctl services ls                      list the services of this project\n       o2ctl services stop <name>             stop service <name> and its process tree\no2ctl: services add takes a service name and a pid or %job\nusage:'  echo "$LO_OUT"
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 81 > lo.log & o2ctl services add keep $! >/dev/null; echo $! > lo.pid"}' </dev/null >/dev/null 2>&1
check "o2ctl adopted kept" "0 alive"  echo "$(grep -c 'Your bash calls left' "$T/req.jsonl") $(lo_alive "$(cat lo.pid)")"
check "o2ctl adopted stop" "keep [service]"  timeout 30 "$B" --model mock/mock-1 --no-session -p 'bash:o2ctl services stop keep'
check "o2ctl adopted gone" "gone"  bash -c "sleep 0.3; kill -0 $(cat lo.pid) 2>/dev/null && echo alive || echo gone"
rm -f lo.log lo.pid
popd >/dev/null
rm -rf lo-proj
