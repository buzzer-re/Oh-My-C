# Sourced by tests/e2e/run.sh: Time Traveling Stream Rules (docs/agent.md) in whole runs against mock_openai.py, which
# answers an interrupt with "complied with rule" and a notice after its message with "read the rule notice".
ttsr_dir() { # name [config.yml text]: a project of its own with an agent dir; rules go to $R
    D="$T/ttsr-$1"; R="$D/.omc/rules"
    mkdir -p "$R" "$D/agent"
    cp "$T/agent/models.yml" "$D/agent/"
    printf '%b' "${2:-}" > "$D/agent/config.yml"
    export TTSR_D="$D" TTSR_B="$B"
}
# ttsr [args]: omc in that project (a command, so check's timeout can run it)
mkdir -p "$T/ttsr-bin"
printf '#!/bin/bash\ncd "$TTSR_D" && OMC_CODING_AGENT_DIR="$TTSR_D/agent" exec timeout 60 "$TTSR_B" "$@" </dev/null 2>&1\n' > "$T/ttsr-bin/omc_in"
printf '#!/bin/bash\nexec omc_in --model mock/mock-1 "$@"\n' > "$T/ttsr-bin/ttsr"
printf '#!/bin/bash\nexec python3 -I "%s/ttsr_msgs.py" "%s/req.jsonl" "${1:-60}"\n' "$T" "$T" > "$T/ttsr-bin/ttsr_msgs"
printf '#!/bin/bash\nomc_in ttsr "$@"; echo "rc=$?"\n' > "$T/ttsr-bin/cli_ttsr"
chmod +x "$T/ttsr-bin/"*
TTSR_PATH=$PATH; PATH="$T/ttsr-bin:$PATH"
# the messages of the last main request as `role:start of its text` lines
cat > "$T/ttsr_msgs.py" <<'PY'
import json, sys
reqs = [json.loads(l) for l in open(sys.argv[1])]
msgs = [r for r in reqs if r.get("tools")][-1]["messages"]
for m in msgs[1:]:
    c = m.get("content")
    text = c if isinstance(c, str) else "".join(p.get("text", "") for p in c or [] if not p.get("text", "").startswith("<system-reminder>"))
    calls = "".join(" call=" + t["function"]["name"] for t in m.get("tool_calls") or [])
    print("%s:%s%s" % (m["role"], text.strip()[:int(sys.argv[2])].replace("\n", " "), calls))
PY

# a condition interrupts the stream: the partial reply is dropped, the reminder names the match, the turn runs again
ttsr_dir stream
printf -- '---\ndescription: no forbidden word\ncondition: "FORBIDDEN"\nscope: text\n---\nNever say the forbidden word.\n' > "$R/no-forbidden.md"
check "ttsr retry"     "complied with rule"  ttsr --session-id 0193b0a0-0000-7000-8000-00000000abcd -p "say:this is FORBIDDEN text"
check "ttsr reminder"  $'user:say:this is FORBIDDEN text\nuser:<system-interrupt reason="rule_violation" rule="no-forbidden" path=".omc/rules/no-forbidden.md">'  ttsr_msgs 200
check "ttsr excerpt"   'Matched: "this is FORBIDDEN'  ttsr_msgs 400
# its record keeps the rule quiet when the session is resumed
check "ttsr record"    '"type":"ttsr_injection"'  bash -c "grep -rh ttsr_injection '$D/agent/sessions' | grep -o '\"type\":\"ttsr_injection\".*'"
check "ttsr resumed"   "again FORBIDDEN text"  ttsr -c -p "say:again FORBIDDEN text"
# ttsr.contextMode keep: the interrupted reply stays, with the reminder after it
ttsr_dir keep 'ttsr:\n  contextMode: keep\n'
printf -- '---\ncondition: "FORBIDDEN"\n---\nNever.\n' > "$R/r.md"
check "ttsr keep"      "complied with rule"  ttsr --no-session -p "say:this is FORBIDDEN text"
check "ttsr keep context" $'assistant:this is FORBIDDEN\nuser:<system-interrupt'  bash -c "ttsr_msgs | cut -c1-27"

# an astCondition reads the whole write before it runs: nothing is written
ttsr_dir ast
printf -- '---\nastCondition: "console.log($$$)"\nscope: "tool:edit(*.ts), tool:write(*.ts)"\n---\nUse the logger.\n' > "$R/no-console.md"
check "ttsr ast"       "complied with rule absent"  bash -c "echo \$(ttsr --no-session -p 'write:src/x.ts:function f() {  console.log(1); }') \$([ -e '$D/src/x.ts' ] && echo written || echo absent)"
check "ttsr ast context" $'user:write:src/x.ts:function f() {  console.log(1); }\nuser:<system-interrupt reason="rule_violation" rule="no-console"'  ttsr_msgs 200
check "ttsr ast miss"  "Successfully wrote"  ttsr --no-session -p 'write:src/y.ts:// console.log(1)'
check "ttsr ast scope" "Successfully wrote"  ttsr --no-session -p 'write:src/x.js:console.log(1)'
# through eval's tool bridge the call itself is refused with the rule
check "ttsr eval"      'TTSR matched rule: no-console'  ttsr --no-session -p 'call:eval:{"language":"py","code":"try:\n  await tool.write({\"path\": \"z.ts\", \"content\": \"console.log(1)\"})\nexcept Exception as e:\n  print(e)"}'

# a rule that does not interrupt a call: the call runs, its result stays as it is, and one developer message after the
# batch's results carries the reminder (a built-in rule words it differently)
ttsr_dir tool
printf -- '---\ncondition: MARK\nscope: tool:bash\ninterruptMode: never\n---\nAvoid the marker.\n' > "$R/mark.md"
check "ttsr tool"      "Successfully wrote 4 bytes to w.txt"  ttsr --no-session -p 'batch:[["bash",{"command":"echo MARK one"}],["write",{"path":"w.txt","content":"MARK"}]]'
check "ttsr tool order" $'tool:MARK one\ntool:[w.txt#007E] Successfully wrote 4 bytes to w.txt\nuser:<system-reminder reason="rule_violation" rule="mark" path=".omc/rules/mark.md"> User-defined rule matched'  ttsr_msgs 130
check "ttsr builtin"   'rule="rs-box-leak" path="builtin-defaults:rs-box-leak.md"> Built-in style rule matched'  bash -c "ttsr --no-session -p 'write:x.rs:fn f() { Box::leak(v); }' >/dev/null; ttsr_msgs 160"
# RPC clients and `--mode json` read ttsr_triggered with the whole rule, once
check "ttsr_triggered" "1 mark Avoid the marker. ['tool:bash']"  bash -c "ttsr --no-session --mode json -p 'bash:echo MARK' | python3 -I -c 'import json,sys
e=[json.loads(l) for l in sys.stdin if \"ttsr_triggered\" in l]
r=e[0][\"rules\"][0]
print(len(e), r[\"name\"], r[\"content\"], r[\"scope\"])'"
# a prose match that does not interrupt is reported once the reply is done
ttsr_dir prose
printf -- '---\ncondition: HUSH\ninterruptMode: never\n---\nBe quiet.\n' > "$R/quiet.md"
check "ttsr prose"     "read the rule notice"  ttsr --no-session -p "say:HUSH now"
check "ttsr prose context" $'assistant:HUSH now\nuser:<system-reminder reason="rule_violation" rule="quiet"'  ttsr_msgs

# question rules: asked of the judge once the output is complete (the mock says yes when it holds "yes"); the warning joins
# the run, which waits for the verdict. ttsr.judge auto asks only a native judgment model, off nobody.
ttsr_dir judge 'ttsr:\n  judge: on\nmodelRoles:\n  judge: mock/mock-2\n'
printf -- '---\nquestion: Does it say so?\nscope: "text, tool:write(*.md)"\n---\nDo not say so.\n' > "$R/judged.md"
check "ttsr judge"     "read the rule notice"  ttsr --no-session -p "say:oh yes indeed SLOWJUDGE"
check "ttsr judge context" $'assistant:oh yes indeed SLOWJUDGE\nuser:<system-reminder reason="rule_violation" rule="judged" path=".omc/rules/judged.md"> Rule judge flagged your reply'  ttsr_msgs 130
check "ttsr judge no"  "oh well"  ttsr --no-session -p "say:oh well"
check "ttsr judge call" 'Rule judge flagged your `write` call on `n.md`'  bash -c "ttsr --no-session -p 'write:n.md:yes' >/dev/null; ttsr_msgs 200"
check "ttsr judge fails" "yes FAILJUDGE"  ttsr --no-session -p "say:yes FAILJUDGE"
printf 'ttsr:\n  judge: auto\nmodelRoles:\n  judge: mock/mock-2\n' > "$D/agent/config.yml"
n=$(wc -l < "$T/req.jsonl")
check "ttsr judge auto" "oh yes indeed"  ttsr --no-session -p "say:oh yes indeed"
check "ttsr judge auto asks nobody" "1"  bash -c "echo \$((\$(wc -l < '$T/req.jsonl') - $n))"

# repeat policy (omp 8c71a84a79, ba99634f57, e792797d1c): a rule's repeatMode frontmatter overrides ttsr.repeatMode; once
# fires once, always every turn, after-gap every ttsr.repeatGap (2) completed turns
for mode in once always after-gap; do
    ttsr_dir "rep-$mode" 'ttsr:\n  repeatGap: 2\n'
    printf -- '---\ndescription: no forb\ncondition: "FORB"\nscope: tool:bash\ninterruptMode: never\nrepeatMode: %s\n---\nAvoid the forb marker.\n' $mode > "$R/forb.md"
    ttsr --no-session -p 'seq:[["bash",{"command":"echo FORB1"}],["bash",{"command":"echo FORB2"}],["bash",{"command":"echo FORB3"}]]' >/dev/null
    check "ttsr repeat $mode" "$(case $mode in once) echo 1;; always) echo 3;; *) echo 2;; esac)"  bash -c "ttsr_msgs 700 | grep -c 'Avoid the forb marker'"
done
# a rule scoped to other agents, a disabled one, and one omc cannot match do not fire
ttsr_dir off 'ttsr:\n  disabledRules: [named]\n'
printf -- '---\ncondition: WORD\nagents: scout\n---\nx\n' > "$R/scoped.md"
printf -- '---\ncondition: WORD\n---\nx\n' > "$R/named.md"
printf -- '---\ncondition: WORD\nastCondition: "foo($x)"\n---\nx\n' > "$R/broken.md"
check "ttsr not for main" "WORD here"  ttsr --no-session -p "say:WORD here"
# a subagent's session has rules of its own, those its agent's name is scoped to
ttsr_dir sub
printf -- '---\ncondition: SUBMARK\nscope: tool:bash\nagents: [task]\ninterruptMode: never\n---\nOnly for task agents.\n' > "$R/sub.md"
n=$(wc -l < "$T/req.jsonl")
ttsr --no-session -p 'calls:[["task",{"context":"c","tasks":[{"task":"bash:echo SUBMARK"}]}],["wait",{}]]' >/dev/null
check "ttsr subagent"  "main=0 sub=1"  python3 -I -c 'import json,sys
rs=[json.loads(l) for l in open(sys.argv[1])][int(sys.argv[2]):]
hit={"main":set(),"sub":set()}
for r in rs:
    if not r.get("tools"): continue
    k="sub" if "Complete assignment thoroughly" in json.dumps(r["messages"][1:]) else "main"
    for m in r["messages"][1:]:
        if "Only for task agents." in json.dumps(m): hit[k].add(json.dumps(m))
print("main=%d sub=%d" % (len(hit["main"]), len(hit["sub"])))' "$T/req.jsonl" $n
check "ttsr not in main" "Tool said: SUBMARK"  ttsr --no-session -p "bash:echo SUBMARK"
check "ttsr main untouched" $'assistant: call=bash\ntool:SUBMARK'  ttsr_msgs
# omc ttsr
ttsr_dir cli
printf -- '---\ndescription: No console.\nastCondition: "console.log($$$)"\nscope: "tool:edit(*.ts)"\n---\nUse the logger.\n' > "$R/no-console.md"
printf 'console.log(1);\n' > "$D/a.ts"
check "ttsr list"      '  no-console [native] astCondition: console.log($$$)  scope: tool:edit(*.ts)'  cli_ttsr list
check "ttsr test file" $'Triggered (1)\n  ✓ no-console  astCondition: console.log($$$) [native]\nrc=0'  cli_ttsr test a.ts
check "ttsr test rule" $'No rules triggered. (evaluated 1)\nrc=1'  cli_ttsr test -r .omc/rules/no-console.md --path b.ts --source tool 'log(1)'
check "ttsr scan"      $'Found violations/matches: (1 matches across 1 files)\n  rerun with --verbose'  cli_ttsr scan
printf -- '---\nastCondition: "foo($x)"\n---\nx\n' > "$D/bad.md"
check "ttsr bad rule"  'Rule "bad" has no usable TTSR condition: astCondition foo($x) cannot be matched: metavariable names must be UPPERCASE: $x'  cli_ttsr test -r bad.md x
PATH=$TTSR_PATH; unset TTSR_PATH TTSR_D TTSR_B
