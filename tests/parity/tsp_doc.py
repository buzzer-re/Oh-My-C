#!/usr/bin/env python3
"""The documents of a mock_tern.py dump as text for tsp_diff.sh: one line per node (indented; kind, role, the other props
as JSON), one section per snapshot, with what changes from run to run replaced by placeholders.
  tsp_doc.py <dump.json> [--strip DIR]...   DIR: a run's scratch directory, printed as <dir>
  tsp_doc.py <dump.json> --main [--strip DIR]...  the `main` region of each snapshot only
  tsp_doc.py <dump.json> --composer [--strip DIR]...  the composer and what hangs over it only, without the session's facts in it
  tsp_doc.py <dump.json> --facts [--strip DIR]...  the composer's facts only: the meter, the chips, the bar's items, the cost;
                                            without what omc leaves out on purpose
  tsp_doc.py <dump.json> --dock [--strip DIR]...  the `dock` region only, without what is in the composer and the tray
  tsp_doc.py <dump.json> --layer [--strip DIR]...  the overlays, and all of a page
  tsp_doc.py <dump.json> --tray [--strip DIR]...  the tray with the row over it, the fleet's receipts in `main`, the Tape's sheet and the
                                            composer's address
  tsp_doc.py <dump.json> --reports [--strip DIR]...  what the terminal is told beside the surface: titles, the directory, progress, the
                                            session to resume, in order, with the snapshots between them
  tsp_doc.py <dump.json> --outline SCRIPT   the frame around the contents instead: surfaces, regions, and what `main` holds
                                            in order with its settle marks, blocks told apart by the prompts SCRIPT types"""
import json, re, sys

DURATIONS = {"age", "took", "stopped", "time"}
STRINGS = [
    (re.compile(r"/sessions/[^/\s]+/[^/\s]*_0190a0a0-0000-7000-8000-0*(\d+)\.jsonl"), r"/sessions/<session \1>"),  # sessions.setup.sh's
    (re.compile(r"/sessions/[^/\s]+/[^/\s]+?(\.jsonl|/local|$)"), r"/sessions/<session>\1"),
    (re.compile(r"(?<![\d.])127\.0\.0\.1(?::|%3A)\d+"), "localhost:<port>"),
    (re.compile(r"(localhost:<port>/authorize\?)[^\s\"]*"), r"\1<query>"),  # each program's own order and client
    (re.compile(r"\blocalhost:\d+/launch\b"), "localhost:<port>/launch"),
    (re.compile(r"/sessions/[^/\s]+/[^/\s]+/(?=[\w.-]+\.md$)"), "/sessions/<session>/"),  # an agent's output
    (re.compile(r"^(live:[\w.]+:tool):\d{13}:"), r"\1:<n>:"),  # the hub's activity rows
    (re.compile(r"^([\w.]+:(?:response|tool)):\w+$"), r"\1:<entry>"),
    (re.compile(r"\b(?:\d{4}-\d\d-\d\dT[\d:.]+Z?|\d{1,2}/\d{1,2}/\d{4}(?:, \d{1,2}:\d\d(?::\d\d)?(?: [AP]M)?)?|\d{4}-\d\d-\d\d)"), "<date>"),
    (re.compile(r"(?<!(?:Sun|Mon|Tue|Wed|Thu|Fri|Sat) )\b\d{1,2} (?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) \d{4}(?=, \d\d:)"), "<date>"),
    (re.compile(r"\b(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) \d{1,2}, \d{4}\b"), "<date>"),
    (re.compile(r"\b\d{1,2}:\d\d(?::\d\d)?(?: [AP]M)?\b"), "<time>"),
    (re.compile(r"\bv?\d+\.\d+\.\d+\b(?!\.\d)(?: \(OMP v[\d.]+ equivalent\))?"), "<version>"),
    (re.compile(r"\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b|\b[0-9a-f]{16,}\b"), "<id>"),
    (re.compile(r"\b\d+(?:\.\d+)?\s?(?:ms|s|m|h)\b(?: \d+s\b)?"), "<duration>"),
    (re.compile(r"\b\d{13}-\w+\.json\b"), "<request>.json"),
    (re.compile(r"\b(?:(?:Sun|Mon|Tue|Wed|Thu|Fri|Sat) )?\d{1,2} (?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec)(?: \d{4})?\b"), "<day>"),
    (re.compile(r"\b(state|code_challenge)=[\w-]+"), r"\1=<random>"),
    (re.compile(r"^~[\d.]+[km]? / [\d.]+[km]$"), "<context>"),  # a plan's keep-context meter: each program counts its own prompt
    (re.compile(r"\bomc\b"), "omp"),  # the product's name; roles are omp's in both
    (re.compile(r"^Reload extensions and everything"), "Reload everything"),  # omc has no extensions
]
RANDOM_ROLES = {"omp.welcome.tip-text": "<tip>"}


MODIFIERS = ("ctrl", "alt", "shift", "super")


def chord(keys):
    """a keycap's modifiers in one order: omc keeps chords in its own"""
    return sorted((k for k in keys if k in MODIFIERS), key=MODIFIERS.index) + [k for k in keys if k not in MODIFIERS]


def normal(v, ids, strip, key=None):
    if isinstance(v, dict) and v.get("id") == "ssh": v = {k: x for k, x in v.items() if k != "count"}  # the machine's: /etc/ssh/ssh_config counts
    if isinstance(v, dict): return {normal(k, ids, strip) if key == "hits" else k: normal(x, ids, strip, k) for k, x in sorted(v.items())}
    if isinstance(v, list): return [normal(x, ids, strip) for x in (chord(v) if key == "keys" else v)]
    if isinstance(v, str):
        if v in ids: return "@" + ids[v]  # a reference to a node: ids are each program's own
        for d in strip: v = v.replace(d, "<dir>")
        for pattern, to in STRINGS: v = pattern.sub(to, v)
        return v
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        if key in DURATIONS or (key or "").endswith("Ns") or v > 1e11: return "<n>"  # the last: a wall clock in ms
    return v


def names(n, ids):
    ids[n["id"]] = (n.get("p") or {}).get("role") or n["k"]
    for c in n.get("c") or []: names(c, ids)


def joined(spans):
    """a price as one span with its neighbours of the same style, which newer versions of omp split it off"""
    out = []
    for x in spans:
        if out and "$" in out[-1]["t"] + x["t"] and set(x) | set(out[-1]) <= {"s", "t"} and x.get("s") == out[-1].get("s"):
            out[-1] = dict(x, t=out[-1]["t"] + x["t"])
        else: out.append(x)
    return out


# settings, choices and pages only one has (omc has no plugins, release channels, side conversations, Tern acts of theirs or per-session
# presets, but a choice of the context icon and no live calls), one with a default of its own (textVerbosity), one that does less (media.enabled: images), and rows worded otherwise
OWN_SETTINGS = {"update.channel", "steeringTarget", "btw.ternActions", "textVerbosity", "media.enabled", "statusLine.contextIcon",
                "speech.speed", "speech.voice", "tts.localSpeed", "tts.localVoice", "tools.textToolCalls", "edit.recoverInlineEdits", "isolation.backend"}
OWN_CHOICES = {"modelRoleStorage": {"session"}}
LAST_SECTIONS = {}


def prefs(p, ids, strip, pad, out):
    """a settings page: its rows one by one, and only when they are not those of the snapshot before"""
    dump = lambda v: json.dumps(normal(v, ids, strip), ensure_ascii=False, separators=(",", ":"))
    pages, sections, rows = p.pop("pages", []), p.pop("sections", []), []
    out.append(pad + "  pages " + dump([x for x in pages if x["id"] != "plugins"]))
    for s in sections:
        rows.append(pad + "  section " + dump({k: v for k, v in s.items() if k != "rows"}))
        for r in sorted(s["rows"], key=lambda r: r["id"]):  # each version registers them in an order of its own
            c = r["control"]
            if r["id"] in OWN_SETTINGS or r["id"].startswith("live."): continue
            if r["id"] in OWN_CHOICES: c = r["control"] = dict(c, options=[o for o in c["options"] if o["value"] not in OWN_CHOICES[r["id"]]])
            if r.get("defaultLabel") == "[object Object]": r["defaultLabel"] = "Unlimited"  # what omp makes of an empty map
            if r["id"] == "compaction.methodOrder": c["values"] = sorted(c["values"])  # 19.8.14 has another default order
            rows.append(pad + "    " + dump(r))
    if LAST_SECTIONS.get("rows") == rows: rows = [pad + "  sections as before"]
    else: LAST_SECTIONS["rows"] = rows
    out.extend(rows)


DAY = next(pattern for pattern, to in STRINGS if to == "<day>")


def calendar(p):
    """a chart over days without what the day of the run decides: which column a day is in, and the months above them"""
    if len(p.get("cells") or []) == 7:
        days = [(c, t) for cells, tips in zip(p["cells"], p["tips"]) for c, t in zip(cells, tips)]
        p = dict(p, cols="<months>", tips=None, cells=sorted((c, DAY.sub("<day>", t)) for c, t in days if c), quiet=sorted({DAY.sub("<day>", t) for c, t in days if c == 0}))
    return p


# omc has no links of extensions, dictation, live calls or asides
OWN_SHORTCUTS = ("Pick an extension link", "Speech-to-text", "Start/stop live voice", "Fold")


def shortcuts(rows):
    """the rows of /hotkeys both have; a chord's modifiers in one order"""
    kept = [r["cells"] for r in rows if not r["cells"]["action"][0]["t"].startswith(OWN_SHORTCUTS)]
    for c in kept: c["keys"] = [dict(k, t="+".join(sorted(k["t"].split("+")[:-1]) + k["t"].split("+")[-1:])) if k.get("s") == "key" else k for k in c["keys"]]
    return kept


def estimates(v):
    """a node of /context without the small token counts: each program's own estimate of its own prompt and tools"""
    if n := v.get("p"):
        if n.get("parts"): n["parts"] = [dict(x, value="<n>") if x["value"] < 0.002 else x for x in n["parts"] if x["value"] >= 0.0001]
        v["p"] = json.loads(re.sub(r"\b\d+((?: tokens)?(?: · | \())<?0(?:\.\d)?%|\b\d+(?= tokens\b)", lambda m: "<n>" + (m[1] or ""), json.dumps(n, ensure_ascii=False)))
    for c in v.get("c") or []: estimates(c)


def side_answer(n):
    """a /btw note's head or its one line: omc has no key that folds a note, and steers with an answer's request only, not with the whole
    conversation"""
    steers = lambda x: x["k"] == "icon" and ((x["p"].get("actions") or {}).get("click") == "btw-steer")
    acts = n["p"].get("actions") or {}
    for menu in ("hold", "menu"):
        if menu in acts: acts[menu] = [x for x in acts[menu] if x == "-" or x["id"] != "btw-steer"]
    n["c"] = [dict(x, c=[y for y in x.get("c") or [] if not steers(y)]) for x in n.get("c") or []]
    for x in [n] + n["c"]:
        if "title" in x["p"]: x["p"]["title"] = x["p"]["title"].split("  ")[0]


def copies_only(n):
    """a turn in an agent's transcript without the acts on the session's own turns: in omp they find no such turn, omc leaves them out"""
    p = n.get("p") or {}
    if (p.get("actions") or {}).get("click") == "edit-turn": return None
    if hold := (p.get("actions") or {}).get("hold"): n = dict(n, p=dict(p, actions=dict(p["actions"], hold=[a for a in hold if not a["id"].endswith("-turn")])))
    return dict(n, c=[c for c in map(copies_only, n.get("c") or []) if c])


def lines(n, ids, strip, depth, out):
    if (n.get("p") or {}).get("role") in ("omp.btw.aside.head", "omp.btw.aside.folded"): side_answer(n)
    if (n.get("p") or {}).get("role") == "omp.btn" and n["p"].get("text") == "Branch to chat": return  # omp notes the date in the session meanwhile, then cannot
    if (n.get("p") or {}).get("role") == "omp.hub.transcript": n = copies_only(n)
    if (n.get("p") or {}).get("role") == "omp.context": estimates(n)
    if (n.get("p") or {}).get("role") == "omp.hub.activity":  # rows of one millisecond stand in either order, in omp too
        def row(c):
            found = []
            lines(c, ids, strip, 0, found)
            return found
        n = dict(n, c=sorted(n.get("c") or [], key=row))
    p = dict(n.get("p") or {})
    if n["k"] == "text" and isinstance(p.get("spans"), list): p["spans"] = joined(p["spans"])
    role = p.pop("role", None)
    if n["k"] == "prefs":
        rows = []
        prefs(p, ids, strip, "  " * depth, rows)
        out.append("  " * depth + "prefs " + json.dumps(normal(p, ids, strip), ensure_ascii=False, separators=(",", ":")))
        out.extend(rows)
        for c in n.get("c") or []: lines(c, ids, strip, depth + 1, out)
        return
    if role == "omp.prefs.preview.status":  # clicks nothing carries out, in omp neither; what each program's prompt takes
        for seg in (n.get("c") or [{}])[0].get("c") or []:
            seg["p"].pop("actions", None)
            for s in seg["p"].get("spans") or []: s["t"] = re.sub(r"^[\d.]+%/|^\S*/(?=<run>/$)", "<n>/", re.sub(r"(?:omp|omc|again)/$", "<run>/", s["t"]))
    if role == "omp.jobs.widget": return  # omc has no job widgets and traces no shell steps
    if role == "omp.jobs.command": n, p = dict(n, k="code"), {"text": "<command>"}
    if role == "omp.jobs.follow": p["title"] = p["title"].split(";")[0]
    if n["k"] == "chart": p = calendar(p)
    if role == "omp.info.names": p["items"] = [x for x in p["items"] if not str(x["k"]).startswith("Computer ")]  # omc has no computer use
    if role == "omp.hotkeys.table": p["rows"] = shortcuts(p["rows"])
    if str(p.get("text")).startswith("| Tool | Description |"): p["text"] = "<each program's tools>"
    if role in RANDOM_ROLES: p = {"text": RANDOM_ROLES[role]}
    if n["k"] == "input" and any(d in p.get("text", "") for d in strip):  # the caret counts the scratch directory's name
        text = p["text"]
        for d in strip: text = text.replace(d, "<dir>")
        p["cursor"] += len(text) - len(p["text"])
    if role == "omp.tool.bash.command" and (n["k"] == "shell" or p.get("text") is not None): n, p = dict(n, k="code"), {"text": "<command>"}  # omp's `shell` view
    if role == "omp.bash" and p.get("took") == 0: del p["took"]  # a replayed `!` run: nobody took its time
    if role == "omp.run.time" and p.get("stopped") == 0: return
    if role == "omp.approval.shell": n, p = dict(n, k="text"), {"text": "<command>"}  # omp's `shell` view, which omc has not
    if n["k"] == "meter" and p.get("style") == "ring": p["value"] = "<left>"  # a countdown
    if role == "omp.compaction" and isinstance(p.get("head"), list):  # the kept context holds each program's own prompt
        p["head"] = [dict(x, t=re.sub(r"^[\d.]+K? tokens$", "<n> tokens", x["t"])) for x in p["head"]]
    row = "  " * depth + n["k"] + (" " + role if isinstance(role, str) else "")
    if p: row += " " + json.dumps(normal(p, ids, strip), ensure_ascii=False, separators=(",", ":"))
    out.append(row)
    for c in n.get("c") or []: lines(c, ids, strip, depth + 1, out)


def surface(s, strip, out):
    ids = {}
    names(s["doc"], ids)
    settled = set(s["settled"])
    main = next((c for c in s["doc"].get("c") or [] if c["id"] == "main"), {})
    out.append("surface %s title=%s role=%s%s" % (s["mode"], s["title"], s["role"], "" if s["open"] else " closed"))
    out.append("  focus=%s settled=%s sheets=%s" % (
        ids.get(s["focus"], s["focus"]), "".join("x" if c["id"] in settled else "." for c in main.get("c") or []), ",".join(s["sheets"])))
    lines(s["doc"], {k: v for k, v in ids.items() if "/" in k}, strip, 1, out)


def main_region(s, strip, out):
    """the transcript: what `main` holds, with its settle marks"""
    ids, settled = {}, set(s["settled"])
    names(s["doc"], ids)
    for n in next((c for c in s["doc"].get("c") or [] if c["id"] == "main"), {}).get("c") or []:
        out.append("settled" if n["id"] in settled else "live")
        lines(n, {k: v for k, v in ids.items() if "/" in k}, strip, 1, out)


# what one product has and the other lacks: commands, a mention scope, omp's eval preludes counted among the integrations
COMMANDS = set("""vibe precise text-tools dose browser live autoresearch security ratchet secrets perf commit restart marketplace green
annotate import-transcript switch-folder ultrafast""".split())


# debug tools of omp's runtime, which omc does not have
DEBUG_TOOLS = {"Report: performance issue", "Profile: work scheduling", "View: recent logs", "Test: terminal protocols", "View: raw SSE stream",
               "Start: JS remote debugger"}


def composer(s, strip, out):
    """the prompt field with its bar, cards and popups; a spacer stands where the facts leave the bar empty"""
    def common(n):
        p = dict(n.get("p") or {})
        if n["k"] == "picker" and "scopes" in p:
            p["scopes"] = [{k: v for k, v in x.items() if (x["id"], k) != ("integrations", "count")} for x in p["scopes"] if x["id"] != "secrets"]
        kept = lambda x: x["k"] != "item" or not isinstance(x["p"].get("label"), list) or "".join(t["t"] for t in x["p"]["label"]) not in COMMANDS
        return dict(n, p=p, c=[common(x) for x in n.get("c") or [] if kept(x)])
    ids = {}
    names(s["doc"], ids)
    ids = {k: v for k, v in ids.items() if "/" in k}
    out.append("focus=%s" % ids.get(s["focus"], s["focus"]))

    def without(n):
        p = {k: v for k, v in (n.get("p") or {}).items() if k != "hostChips"}
        c = [without(x) for x in n.get("c") or [] if (x.get("p") or {}).get("role") not in FACTS and (x["k"], x.get("p")) != ("row", {"grow": 1})]
        return dict(n, p=p, c=c)

    def find(n):
        if str((n.get("p") or {}).get("role")).startswith("omp.editor"): lines(without(n), ids, strip, 0, out)
        else:
            for c in n.get("c") or []: find(c)
    for region in s["doc"].get("c") or []:
        if region["id"] == "layer":
            for n in region.get("c") or []: lines(common(n), ids, strip, 0, out)
        else: find(region)
FACTS = ["omp.composer." + r for r in ("context", "model", "effort", "rate", "extras", "usage")]


# omc has no git screen to open, and estimates its own first request, which is not omp's
OWN_FACTS = [(r'"actions":\{"click":"status\.git"\},', ""),
             (r'"label":"\d+%"(.*)"title":"Context \d+% used\\n[\d.]+K of(.*)"value":[\d.]+', r'"label":"<n>"\1"title":"Context <n> used\\n<n> of\2"value":<n>')]


def facts(n, ids, strip, out):
    """what the status line tells the composer: these nodes in document order, and Tern's own chips the bar takes"""
    p = n.get("p") or {}
    if p.get("role") in FACTS:
        found = []
        lines(n, ids, strip, 1, found)
        for old, new in OWN_FACTS: found = [re.sub(old, new, x) for x in found]
        return out.extend(found)
    if "hostChips" in p: out.append("  hostChips " + json.dumps(p["hostChips"]))
    for c in n.get("c") or []: facts(c, ids, strip, out)


# buttons of the model hub: omc has no provider icons to choose, and asks only local servers for their models
OMP_ACTIONS = ("icon", "refresh")


def session_tree(p):
    """/tree without what either program journals beside the conversation, each at a place of its own; the entries of this run by number"""
    label = lambda x: "".join(t["t"] for t in x["label"])
    own = {x["id"] for x in p["items"] if label(x).startswith("[custom: ")}
    live = {}
    for x in p["items"]:
        if x["id"] not in own and not x["id"].startswith("0000"): live[x["id"]] = "<entry %d>" % len(live)
    p = json.loads(json.dumps(dict(p, items=[x for x in p["items"] if x["id"] not in own], order=[x for x in p["order"] if x not in own])))
    for x in p["items"]: x["id"] = live.get(x["id"], x["id"])
    p.update(total="<n>", order=[live.get(x, x) for x in p["order"]], current=[live.get(x, x) for x in p["current"]])
    if "selected" in p: p["selected"] = live.get(p["selected"], p["selected"])
    if isinstance(p["empty"], list): p["empty"][0]["t"] = re.sub(r"^\d+", "<n>", p["empty"][0]["t"])
    return p


def both_have(n):
    """`n` without the debug tools and picker buttons only omp has"""
    p = n.get("p") or {}
    if n["k"] == "picker" and p.get("title") == "Session tree": n = dict(n, p=(p := session_tree(p)))
    label = p.get("label")
    if n["k"] == "item" and isinstance(label, list) and "".join(t["t"] for t in label) in DEBUG_TOOLS: return None
    if n["k"] == "picker" and p.get("actions"): n = dict(n, p=dict(p, actions=[a for a in p["actions"] if a["id"] not in OMP_ACTIONS]))
    return dict(n, c=[c for c in map(both_have, n.get("c") or []) if c])


def dock_region(s, strip, out):
    """the live rows over the composer: where that is, not what is in it. Left out: a tray and omc's list of agents in its place,
    and the progress of judgment batches and downloads, which omc does not run"""
    ids = {}
    names(s["doc"], ids)
    ids = {k: v for k, v in ids.items() if "/" in k}
    for n in next((c for c in s["doc"].get("c") or [] if c["id"] == "dock"), {}).get("c") or []:
        p = n.get("p") or {}
        if p.get("role") == "omp.tray" or n["k"] == "rows": continue
        n = both_have(n)
        if not p: n = dict(n, c=[c for c in n.get("c") or [] if (c.get("p") or {}).get("role") not in ("omp.hud.judge", "omp.hud.downloads")])
        if p.get("transition"): n = dict(n, c=[c for c in n.get("c") or [] if (c.get("p") or {}).get("role") == "omp.dock.dialog"])
        lines(n, ids, strip, 1, out)


def layer_region(s, strip, out):
    """what is over the session: the overlays of the `layer` region, and everything on a page, which is a surface of its own"""
    page = s["mode"] == "screen"
    if page: out.append("  page title=%s role=%s" % (s["title"], s["role"]))
    ids = {}
    names(s["doc"], ids)
    ids = {k: v for k, v in ids.items() if "/" in k}
    for region in s["doc"].get("c") or []:
        if region["id"] != "layer" and not page: continue
        if page: out.append("  " + region["id"])
        for n in region.get("c") or []: lines(both_have(n), ids, strip, 1 + page, out)


def tray_region(s, strip, out):
    """what shows the subagents: the tray, its caption in the row over it, their receipts, the Tape, and whom a draft goes to"""
    ids = {}
    names(s["doc"], ids)
    ids = {k: v for k, v in ids.items() if "/" in k}
    if s["mode"] == "screen": return

    def find(n):
        p = n.get("p") or {}
        acts = [c for c in n.get("c") or [] if (c.get("p") or {}).get("role") == "omp.job.acts"]
        if acts: n = dict(n, p={k: p[k] for k in ("role", "collapsed", "key")}, c=acts)  # a job's thread; omp's card goes on following the job
        if n["k"] == "agent" and p.get("open") or acts:
            p.pop("thinking", None)
            found = []
            lines(n, ids, strip, 1, found)
            out.extend(found)
        elif p.get("role") in ("omp.tray", "omp.tray.caption", "omp.fleet.receipt", "omp.fleet.sent", "omp.overlay.tape", "omp.composer.to"):
            found = []
            lines(n, ids, strip, 1, found)
            out.extend(re.sub(r"(?<=mock-1 · )\w+", "<level>", x) for x in found)  # omp picks the task agent's effort with a request of its own
        elif n["k"] == "picker":  # the model picker for an agent: how it is set up, not the models
            (p.get("level") or {}).pop("value", None)  # the agent's effort, as above
            lines(dict(n, p={k: v for k, v in p.items() if k in ("noun", "placeholder", "actions", "selected", "scopeStyle", "level", "icon")}, c=[]), ids, strip, 1, out)
        else:
            for c in n.get("c") or []: find(c)
    find(s["doc"])


def reports(d, strip, out):
    """the OSC reports byte for byte, payloads decoded; the program's name and path, the host's name, times, pids and signatures replaced"""
    import base64, hashlib, socket
    plain = lambda b: base64.b64decode(b, validate=True).decode()

    def text(s):
        for x in strip: s = s.replace(x, "<dir>")
        s = re.sub(r"(/sessions/-)[\w-]*-om[pc]-", r"\1", s)
        return re.sub(r"[^/\s]+\.jsonl", "<session>.jsonl", s)
    for _, seq in d["reports"]:
        if seq.startswith("== "):
            out.append(seq)
            continue
        code = seq[2:].split(";")[0]
        if code == "0" and re.match("\x1b]0;\u03c0 [\u2800-\u28ff]", seq): continue  # a killed omp's surface is gone a moment before its title
        if code == "7577":
            body, mac = re.fullmatch("\x1b\\]7577;(.*):mac=([0-9a-f]{64})\x1b\\\\", seq).groups()
            if hashlib.sha256((body + ":" + TOKEN).encode()).hexdigest() != mac: raise SystemExit("a signature of another token: " + seq)
            f = dict(x.split("=", 1) for x in body.split(":"))
            if "argv" in f:
                argv = [plain(w) for w in f["argv"].split(",")]
                if not argv[0].startswith("/"): raise SystemExit("no absolute program: " + argv[0])
                f["argv"], f["cwd"] = json.dumps(["<program>"] + [text(w) for w in argv[1:]]), text(plain(f["cwd"]))
            f.update(pid="<pid>", time="<n>")
            seq = "\x1b]7577;" + ":".join(k + "=" + v for k, v in f.items()) + ":mac=<mac>\x1b\\"
        elif code == "1337" and "=" in seq.split("=", 1)[1]:
            head, value = seq[:-1].rsplit("omp_session_file=", 1)
            seq = head + "omp_session_file=" + text(plain(value)) + seq[-1]
        elif code == "7":
            url, host = "\x1b]7;file://", socket.gethostname()
            if not seq.startswith(url + host + "/"): raise SystemExit("a directory of another host: " + seq)
            seq = url + "<host>" + seq[len(url + host):]
        elif code == "7501":
            if "?" in seq: continue  # omp asks whether the terminal keeps them, twice
            seq = seq.replace("app=omc", "app=omp")
        elif code in ("10", "11", "12", "4", "99", "133"): continue  # queries, notifications
        out.append(text(seq).replace("\x1b", "<ESC>").replace("\a", "<BEL>"))


TOKEN = "parity-token-of-no-terminal"


def words(v):
    """every letter and digit a node or prop shows"""
    if isinstance(v, str): return re.sub(r"\W|_", "", re.sub(r"\x1b\[[0-9;:]*m", "", v))
    if isinstance(v, dict): return "".join(words(x) for x in v.values())
    if isinstance(v, list): return "".join(words(x) for x in v)
    return ""


def shown(n):
    p = n.get("p") or {}
    if p.get("hidden"): return ""
    return words([v for k, v in p.items() if k not in ("role", "key", "actions")]) + "".join(shown(c) for c in n.get("c") or [])


def outline(s, prompts, out):
    settled, kids = set(s["settled"]), {c["id"]: c.get("c") or [] for c in s["doc"].get("c") or []}
    out.append("surface %s title=%s role=%s%s" % (s["mode"], s["title"], s["role"], "" if s["open"] else " closed"))
    main, left = kids.get("main", []), list(prompts)
    while main and main[0]["id"] not in settled and not any(p in shown(main[0]) for p in left): main = main[1:]  # the welcome
    for n in main:
        text = shown(n)
        what = "prompt" if left and left[0] in text else "block" if text else "empty"
        if what == "prompt": left.pop(0)
        out.append("  main: %s %s" % ("settled" if n["id"] in settled else "live", what))
    out.append("  dock: %s" % ("composer" if any(shown(n) for n in kids.get("dock", [])) else "empty"))
    for n in kids.get("layer", []): out.append("  layer: %s" % n["k"])


def main():
    args, strip = sys.argv[1:], []
    if "--outline" in args:
        script = json.load(open(args[args.index("--outline") + 1], encoding="utf-8"))
        prompts, out = [words(s["keys"])[:24] for s in script if "keys" in s], []
        d = json.load(open(args[0], encoding="utf-8"))
        for name, found in d["snapshots"].items():
            out.append("== " + name)
            for s in found: outline(s, prompts, out)
        return print("\n".join(out))
    only = {"--main": main_region, "--composer": composer, "--dock": dock_region, "--layer": layer_region, "--tray": tray_region, "--facts": lambda s, strip, out: facts(s["doc"], {}, strip, out)}
    region = next((only[a] for a in args if a in only), None)
    args = [a for a in args if a not in only and a != "--reports"]
    while "--strip" in args:
        at = args.index("--strip")
        strip.append(args[at + 1])
        del args[at:at + 2]
    d = json.load(open(args[0], encoding="utf-8"))
    if "--reports" in sys.argv:
        out = []
        reports(d, strip, out)
        return print("\n".join(out))
    if region:
        out = []
        for name, found in d["snapshots"].items():
            out.append("== " + name)
            for s in found: region(s, strip, out)
        return print("\n".join(out))
    out = ["hello " + json.dumps(normal(d["hello"] or {}, {}, strip), ensure_ascii=False)]
    sections = list(d["snapshots"].items()) + ([("exit", d["surfaces"] + d["removed"])] if d["exit"] is not None else [])
    for name, found in sections:
        out += ["", "== " + name]
        for s in found: surface(s, strip, out)
    print("\n".join(out))


main()
