# Sourced by tests/e2e/run.sh: tool behaviour of omp v19.9.0 (what the model gets back from bash, read, grep, edit, lsp, ...).
T90="$T/t90"; mkdir -p "$T90/work"
O90=("$B" --model mock/mock-1 --no-session -p)
J90() { python3 -I -c 'import json,sys; print("call:%s:%s" % (sys.argv[1], json.dumps(eval(sys.argv[2]))))' "$1" "$2"; } # tool, python dict
# the last JSON-mode tool result: its isError and text
R90='import json,subprocess,sys
o=subprocess.run([sys.argv[1],"--model","mock/mock-1","--no-session","--mode","json","-p",sys.argv[2]],stdin=subprocess.DEVNULL,stdout=subprocess.PIPE).stdout
m=[x["message"] for x in map(json.loads,o.splitlines()) if x.get("type")=="message_end" and x.get("message",{}).get("role")=="toolResult"][-1]
print("error" if m["isError"] else "ok", json.dumps((m.get("details") or {}).get(sys.argv[3])) if len(sys.argv)>3 else "".join(b.get("text","") for b in m["content"]))'
RES90() { check "$1" "$2" python3 -I -c "$R90" "$B" "$3" ${4:+"$4"}; }
# a service that fails before its ready check is an error; without a check the launch is reported as it is (omp d99605fbc6, caf1d866e7)
RES90 "service failed ready"  "error e90-a: failed"  "$(J90 bash '{"command":"echo no; exit 3","name":"e90-a","ready":{"log":"never","timeout":5}}')"
RES90 "service failed no check"  "ok e90-b"  "$(J90 bash '{"command":"sleep 0.2; exit 3","name":"e90-b"}')"
# `list` is init-only: an append with one is refused instead of losing its tasks (omp e8f70cc809)
check "todo append list" 'Invalid todo arguments: list is only for init; append wants items: ["task", ...] and optional phase: "Name" (one phase per call)' "${O90[@]}" 'call:todo:{"op":"append","list":[{"phase":"A","items":["a"]}]}'
# a sloppy payload stays in the repository of its first file (omp 912419108b); editedPaths names what changed (omp b053ca5da3)
mkdir -p "$T/work/r1/.git" "$T/work/r2/.git"; echo one > "$T/work/r1/a.txt"; echo two > "$T/work/r1/b.txt"; echo three > "$T/work/r2/c.txt"
S90() { python3 -I -c 'import json,sys; print("call:edit:"+json.dumps({"input":"".join("@@:open %s\n@@:find\n%s\n@@:rep\n%s\n" % tuple(a.split("|")) for a in sys.argv[1:])}).replace("@@","\\u0040@"))' "$@"; } # escaped: omc defuses markup typed in a prompt
check "edit one repository" 'Nothing was edited: `r2/c.txt` is outside the repository of `r1/a.txt`, the first file of this call. If you meant to edit it, use a separate edit call. If a `@@:open` row is file text you are writing, not a file to edit, prefix that row with `\`.' env PI_EDIT_VARIANT=sloppy "${O90[@]}" "$(S90 'r1/a.txt|one|1' 'r2/c.txt|three|3')"
PI_EDIT_VARIANT=sloppy RES90 "edited paths" 'ok ["r1/a.txt", "r1/b.txt"]' "$(S90 'r1/a.txt|one|1' 'r1/b.txt|two|2')" editedPaths
check "edit left alone" "three"  cat "$T/work/r2/c.txt"
# an open range of a comma list says that read.defaultLimit cut it, a longer bounded one that the hard cap did (omp 40404315a4)
python3 -I -c 'print("\n".join("row %d" % i for i in range(1,4001)))' > "$T/work/long90.txt"
check "read range limit"  "[Range 10- stopped before line 310 at the 300-line limit (4000 lines total). Use :310- to continue]"  "${O90[@]}" 'read:long90.txt:1-2,10-'
check "read raw range limit"  "ok"  bash -c 'python3 -I -c "$1" "$2" "$3" notes | grep -q "Range 5- stopped before line 305 at the 300-line limit (4000 lines total). Use :raw:305- to continue" && echo ok' _ "$R90" "$B" 'read:long90.txt:raw:1-2,5-'
check "read tail in a list"  "4000:row 4000"  "${O90[@]}" 'read:long90.txt:1-2,-400'
# a pattern no regex engine takes is searched as text, and the result says so (omp 0502b2fc56)
check "grep literal note"  "[Invalid regex (unclosed character class); searched as literal text]"  "${O90[@]}" 'call:grep:{"pattern":"row [unclosed","path":"long90.txt"}'
# rows the spill elided are not editable (omp 5b0768e45c)
python3 -I -c 'print("\n".join("row %d %s" % (i, "x"*60) for i in range(1,1501)))' > "$T/work/wide90.txt"
SEQ90() { python3 -I -c 'import json,sys; t="[wide90.txt#F844]"; print("seq:"+json.dumps([["read",{"path":"wide90.txt:1-700,800-1500"}],["edit",{"input":"%s\nPUT %s.=%s:\n+X" % (t,sys.argv[1],sys.argv[1])}]]))' "$1"; }
check "edit elided row"   "anchors to lines 700 of wide90.txt that [wide90.txt#F844] never displayed"  "${O90[@]}" "$(SEQ90 700)"
check "edit shown row"    "[wide90.txt#"  "${O90[@]}" "$(SEQ90 20)"
# the read result names the file it opened (compaction's file lists), a literal `name:-3` included (omp 1cddcaded4)
echo x > "$T/work/notes90:-3"
RES90 "read target"          'ok {"path": "long90.txt", "sel": "5-6"}'  'read:long90.txt:5-6' readTarget
RES90 "read target literal"  'ok {"path": "notes90:-3"}'  'read:notes90:-3' readTarget
RES90 "read target dir"      'ok {"path": "r1"}'  'read:r1' readTarget
# a web page a cell reads comes whole; the model's own read is a preview (omp 09fc02f9f5)
python3 -I -c 'import http.server,socketserver,sys
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        b="\n".join("line %d %s" % (i,"y"*90) for i in range(1,3001)).encode(); self.send_response(200); self.send_header("Content-Type","text/plain"); self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b)
    def log_message(self,*a): pass
http.server.HTTPServer(("127.0.0.1",int(sys.argv[1])),H).serve_forever()' $((PORT + 90)) & W90=$!
for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/$((PORT + 90))) 2>/dev/null && break; sleep 0.1; done
check "eval read page whole"  "Tool said: True False 2900"  "${O90[@]}" 'call:eval:{"language":"py","code":"u = \"http://127.0.0.1:'$((PORT + 90))'/a.txt\"\np = read(u)\nprint(\"line 3000\" in p, \"truncated;\" in p, read(u, 101).count(\"line \"))"}'
kill $W90 2>/dev/null
# a tool a cell calls passes its own approval and plan mode's rules, like the model's own call
printf 'tools:\n  approval:\n    bash: deny\n' > "$T/agent/config.yml"
check "eval bridge denied"  'ERR Tool "bash" is blocked by user policy.'  "${O90[@]}" 'call:eval:{"language":"py","code":"try: await tool.bash({\"command\":\"echo hi\"})\nexcept RuntimeError as e: print(\"ERR\", e)"}'
printf 'tools:\n  approval:\n    write: prompt\n' > "$T/agent/config.yml"
check "eval bridge prompt"  'ERR Tool "write" requires approval but no interactive UI available.'  "${O90[@]}" 'call:eval:{"language":"py","code":"try: await tool.write({\"path\":\"nope90.txt\",\"content\":\"x\"})\nexcept RuntimeError as e: print(\"ERR\", e)"}'
check "eval bridge wrote nothing"  "absent"  bash -c '[ -e "$1" ] || echo absent' _ "$T/work/nope90.txt"
rm -f "$T/agent/config.yml"
# a bash job an eval cell leaves running is recorded with the cell, so a resumed session knows of it (omp 5248027098)
rm -rf "$T/evjobs" && mkdir -p "$T/evjobs"
timeout 60 "$B" --model mock/mock-1 --session-dir "$T/evjobs" -p "call:eval:$(python3 -I -c 'import json; print(json.dumps({"language": "py", "code": "print(await tool.bash({\"command\": \"sleep 7 & echo\"}))"}))')" </dev/null >/dev/null 2>&1
check "eval background job recorded" '"label":"sleep 7"}]'  grep -rho '"backgroundJobs":\[{[^]]*\]' "$T/evjobs"
# help://read outside a session (omp 837ea4b94b)
check "read help standalone" "- proc://<id>/streams lists a bash job's pipes"  bash -c '"$0" read help://read/urls | head -c 4000' "$B"
