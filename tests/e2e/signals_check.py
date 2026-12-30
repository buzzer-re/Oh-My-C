#!/usr/bin/env python3
"""Turn-lifecycle signals of an interactive run captured with `script` (tests/e2e/run.sh).
usage: signals_check.py <typescript> <kind>
Extracts the title (OSC 0), title stack (CSI 22/23;2t), OSC 7501 and notification (BEL / OSC 9 / tmux passthrough)
sequences, collapses consecutive working-spinner titles to one `π * <label>` row, and compares them with the
sequence omp writes (v18.14.2; the error message's text follows v18.17.0's run-status.ts; the boot order v18.18.7's) for the same scenario. Prints "signals ok" or a diff."""
import base64, re, sys

data = open(sys.argv[1], "rb").read()
kind = sys.argv[2]
pat = re.compile(rb"\x1b\][0-9]*;.*?(?:\x07|\x1b\\)|\x1b\[2[23];2t|\x1bPtmux;.*?\x1b\x1b\\\x1b\\|\x07", re.S)
SPIN = re.compile("[⠀-⣿]")
got = []
probed = False
for m in pat.finditer(data):
    s = m.group(0).decode("utf-8", "replace")
    if s.startswith("\x1b]") and not re.match(r"\x1b\]((0|7501|9|99);)", s):
        continue  # other OSCs (hyperlinks, colors, clipboard): their BEL terminator is no notification
    if s.startswith("\x1b]0;"):
        s = SPIN.sub("*", s)
    if s == "\x1b]7501;?\x1b\\":
        probed = True  # asked once, after the first report
        continue
    if got and got[-1] == s and "*" in s:
        continue
    got.append(s)

T = lambda t: "\x1b]0;" + t + "\x07"
b64 = lambda t: base64.b64encode(t.encode()).decode()
R = lambda r: "\x1b]7501;" + r + "\x1b\\"
want = {
    # a plain turn on a BEL terminal: push, claim, idle, label, working spinner, done, completion BEL, teardown
    # the command-line prompt holds `working` from the first report (omp 5d5142e3fd, d62d143c22: initProgramStatus
    # startupRun); the title writes its idle `π >` first, then the spinner (checked against omp 18.18.7 under `script`)
    "turn": ["\x1b[22;2t", T("π >"), T("π *"), R("state=working:app=omc"), T("π * work"),
             T("π > work"), R("state=done:app=omc"), "\x07", R("state=clear"), T(""), "\x1b[23;2t"],
    # an OSC 9 terminal (WezTerm) failing with error.notify on, then a completed turn
    "error": ["\x1b[22;2t", T("π >"), T("π *"), R("state=working:app=omc"), T("π * work"),
              T("π > work"), R("state=error:app=omc:msg=400 bad things (type=invalid_request_error) raw-http-request=<dump>"), "\x1b]9;omc: Stopped with error\x1b\\",
              R("state=clear"), T(""), "\x1b[23;2t"],
    # a paused run stays `working`, saying what it waits for, with its background job as a child record; its wake ends it (omp 87118dbdf1)
    "job": ["\x1b[22;2t", T("π >"), T("π *"), R("state=working:app=omc"), T("π * work"),
            R("state=working:app=omc:msg=" + b64("Running it")), R("state=working:app=omc"),
            R("state=working:app=omc:msg=" + b64("Waiting for background job <job>")),
            R("state=working:app=omc:msg=" + b64("Waiting for background work")), R("state=working:app=omc"),
            T("π > work"), R("state=done:app=omc"), "\x07", R("state=clear"), T(""), "\x1b[23;2t"],
    # tui.titlePrefix (omp 1eac58bdcd): its control characters dropped, the marker leads every composed title
    "prefix": ["\x1b[22;2t", T("🔵 π >"), T("🔵 π *"), R("state=working:app=omc"), T("🔵 π * work"),
               T("🔵 π > work"), R("state=done:app=omc"), "\x07", R("state=clear"), T(""), "\x1b[23;2t"],
}[kind]
# the error message carries the rejected request's dump line (event-controller passes errorMessage whole): its path varies
def unpath(s):
    m = re.match(r"(\x1b\]7501;state=error:app=omc:msg=)([A-Za-z0-9+/=]+)(.*)", s, re.S)
    if not m:
        return s
    text = base64.b64decode(m.group(2)).decode()
    return m.group(1) + re.sub(r"raw-http-request=\S+", "raw-http-request=<dump>", text) + m.group(3)
got = [unpath(s) for s in got]
job = next((m.group(1) for s in got for m in [re.search(r":id=jobs/([^:]+):", s)] if m), None)
if job:  # the job's id is a random slug
    got = [re.sub(r"(?<=msg=)[A-Za-z0-9+/=]+", lambda m: b64(base64.b64decode(m.group(0)).decode().replace(job, "<job>")), s.replace("jobs/" + job, "jobs/<job>")) for s in got]
if kind == "job":  # the spinner's frames fall anywhere between the reports
    got = [s for i, s in enumerate(got) if s != T("π * work") or i == got.index(s)]
    records = [s for s in got if "id=jobs/" in s]  # they follow the frames, not the reports
    got = [s for s in got if s not in records]
    probed = probed and records == [R("state=working:id=jobs/<job>:app=omc:title=" + b64("Running it")), R("state=clear:id=jobs/<job>")]
if got == want and probed:
    print("signals ok")
else:
    print("signals mismatch")
    for i in range(max(len(got), len(want))):
        g = got[i] if i < len(got) else None
        w = want[i] if i < len(want) else None
        print(("   " if g == w else "!! ") + repr(g) + "  want " + repr(w))
