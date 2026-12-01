# leftover bash processes and `o2ctl services` (omp db0979e973); sourced by tests/e2e/run.sh (check, $B, $T)
# lo_pids <request log>: the pids a leftover reminder listed
lo_pids() { grep -o 'pid [0-9]* (\(&\|nohup\), started' "$1" | awk '{print $2}' | sort -u; }
lo_alive() { kill -0 "$1" 2>/dev/null && echo alive || echo gone; }
# the reminder when the main agent yields: each root once with its kind; at session end the `&` one is SIGKILLed with its
# tree, the `nohup` one survives (the command waits until nohup has exec'd sleep, or a slow runner lists `nohup`). Only
# interactive runs remind and reap (omp 4570465aa4), so this one runs under a pty.
if python3 -c 'import pty' 2>/dev/null; then
    check "leftover reminder" $'<system-reminder>\nYour bash calls left 2 processes running:\n- pid N (&, started T ago): `sleep 77`\n- pid N (nohup, started T ago): `sleep 78`\n\nAn inherited session tag is not proof of ownership. NEVER adopt or kill another tool\'s self-managed daemon; report any cleanup risk instead.\nFor jobs you intentionally backgrounded: use `o2ctl services add <name> <pid>` if they need supervision; stop them if no longer needed.\n`&` processes not registered as a service are killed when this session ends.\n`nohup` processes already survive session cleanup; they do not need registration to stay alive.\n</system-reminder>\nreaped=gone alive'  python3 -I "$ROOT/tests/e2e/leftover_tui.py" "$B" "$T/leftover_tui" "$T/req.jsonl"
fi
# a print run leaves `cmd &` servers running past its exit and gets no reminder (omp 4570465aa4); the tag names this
# omc process: <session id>@<pid> (omp 18007eb507)
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 79 & echo $! > lo.pid; echo \"tag=${OMP_BASH_SESSION#*@}\" > lo.tag"}' </dev/null >/dev/null 2>&1
check "leftover print keeps" "0 alive"  echo "$(grep -c 'Your bash calls left' "$T/req.jsonl") $(lo_alive "$(cat lo.pid)")"
check "leftover tag owner" "tag ok"  bash -c 'grep -Eq "^tag=[1-9][0-9]*$" lo.tag && echo tag ok'
kill "$(cat lo.pid)" 2>/dev/null
# a job still running when the agent yields keeps its processes: no reminder for them
: > "$T/req.jsonl"
timeout 30 "$B" --model mock/mock-1 --no-session -p 'call:bash:{"command":"sleep 3 & sleep 3","async":true}' </dev/null >/dev/null 2>&1
check "leftover running job" "0"  grep -c 'Your bash calls left' "$T/req.jsonl"
rm -f lo.pid lo.tag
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
