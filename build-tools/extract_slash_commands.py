#!/usr/bin/env python3
"""Extract omp's builtin slash-command registry metadata in registry order.

Usage: build-tools/extract_slash_commands.py <omp checkout> > assets/tui/slash-commands.json

Reads packages/coding-agent/src/slash-commands/builtin-*.ts (plus compact-modes.ts and the thinking
level table for the two computed subcommand lists) as text; nothing upstream is executed. Only top-level
items of the exported `ReadonlyArray<SlashCommandSpec>` arrays (one tab deep) are taken: command objects,
and `speedToggle(name, description)` calls (omp >= 19.3, rebuilt from the helper's body). Subcommands are
either an inline array of objects, (omp >= 19.3) the `subcommands({ name: "description", name: ["description",
"usage"] })` helper, or (omp >= 19.4.1) a `<CONST>.map(({ name, description }) => ({ name, description, usage }))`
over a top-level `const <CONST> = [{ name, ..., description }, ...]` table; a spec
spreading `...replyHandlers(...)` has both handlers. Per command: name, aliases, icon, description (a `get description()`
template keeps `{key:<id>}` placeholders for formatKeyHint), acpDescription, inlineHint, acpInputHint,
allowArgs, allowFileArgs (false only), hostFeature, subcommandOptional, subcommands [{name, description, usage}], and whether the spec has a
text-mode `handle` (ACP/RPC) and a `handleTui`. Dev-time only.
"""
import json
import os
import re
import sys

ORDER = ["builtin-modes.ts", "builtin-collaboration.ts", "builtin-session.ts", "builtin-commit.ts",
         "builtin-lifecycle.ts", "builtin-marketplace.ts", "builtin-skills.ts", "builtin-control.ts"]


def js_string(v):
    if v.startswith('`'):
        return v[1:-1].replace('\\`', '`')
    if v.startswith("'"):
        return json.loads('"' + v[1:-1].replace('"', '\\"').replace("\\'", "'") + '"')
    return json.loads(v)


STR = r'("(?:[^"\\]|\\.)*"|`(?:[^`\\]|\\.)*`|\'(?:[^\'\\]|\\.)*\')'


def str_value(src, key, indent=2):
    """Value of `<indent tabs>key: "..."` in a command object body, or None."""
    m = re.search(r'^' + '\t' * indent + key + r': ' + STR, src, re.M)
    if not m:  # a long value wrapped onto the next line
        m = re.search(r'^' + '\t' * indent + key + r':\n' + '\t' * (indent + 1) + STR + r',?$', src, re.M)
    return js_string(m.group(1)) if m else None


def ident_value(src, body, key):
    """`key: SOME_CONST` resolved against a top-level `const SOME_CONST = "...";` of the file."""
    m = re.search(r'^\t\t' + key + r': ([A-Z][A-Z0-9_]*),$', body, re.M)
    return const_string(src, m.group(1)) if m else None


def getter_description(body):
    m = re.search(r'^\t\tget description\(\) \{\n\t\t\treturn (`(?:[^`\\]|\\.)*`);', body, re.M)
    if not m:
        return None
    t = m.group(1)[1:-1].replace('\\`', '`')
    return re.sub(r'\$\{formatKeyHint\("([^"]+)"\)\}', r'{key:\1}', t)


def tokens(text):
    """JS tokens of a literal: strings (decoded), identifiers and single punctuation characters."""
    out = []
    i = 0
    while i < len(text):
        c = text[i]
        if c.isspace():
            i += 1
        elif text.startswith("//", i):
            i = text.find("\n", i) if "\n" in text[i:] else len(text)
        elif c in "\"'`":
            m = re.compile(STR).match(text, i)
            out.append(("str", js_string(m.group(1))))
            i = m.end()
        elif c.isalnum() or c in "_$":
            m = re.compile(r'[\w$]+').match(text, i)
            out.append(("id", m.group(0)))
            i = m.end()
        else:
            out.append(("p", c))
            i += 1
    return out


def helper_subcommands(body):
    """`subcommands: subcommands({ ... })` (omp >= 19.3): key order, `name: desc` or `name: [desc, usage]`."""
    m = re.search(r'^\t\tsubcommands: subcommands\(\{\n(.*?)^\t\t\}\),?$', body, re.M | re.S)
    if not m:
        return None
    toks = tokens(m.group(1))
    out = []
    i = 0
    while i < len(toks):
        kind, name = toks[i]
        if kind not in ("id", "str") or toks[i + 1] != ("p", ":"):
            raise SystemExit("subcommands({...}): unexpected token %r" % (toks[i],))
        i += 2
        if toks[i][0] == "str":
            out.append({"name": name, "description": toks[i][1]})
            i += 1
        elif toks[i] == ("p", "[") and toks[i + 1][0] == "str" and toks[i + 2] == ("p", ",") \
                and toks[i + 3][0] == "str":
            out.append({"name": name, "description": toks[i + 1][1], "usage": toks[i + 3][1]})
            i += 4
            if toks[i] == ("p", ","):
                i += 1
            if toks[i] != ("p", "]"):
                raise SystemExit("subcommands({...}): bad tuple for " + name)
            i += 1
        elif toks[i] == ("id", "inlineChoice") and toks[i + 1] == ("p", "(") and toks[i + 2][0] == "str":
            # inlineChoice(description[, usage]) (omp >= 19.7): {name, description, usage?, inline: true}
            row = {"name": name, "description": toks[i + 2][1]}
            i += 3
            if toks[i] == ("p", ",") and toks[i + 1][0] == "str":
                row["usage"] = toks[i + 1][1]
                i += 2
            if toks[i] == ("p", ","):
                i += 1
            if toks[i] != ("p", ")"):
                raise SystemExit("subcommands({...}): bad inlineChoice for " + name)
            i += 1
            row["inline"] = True
            out.append(row)
        else:
            raise SystemExit("subcommands({...}): unsupported value for " + name)
        if i < len(toks) and toks[i] == ("p", ","):
            i += 1
    return out


def parse_subcommands(body):
    helper = helper_subcommands(body)
    if helper is not None:
        return helper
    m = re.search(r'^\t\tsubcommands: \[\n(.*?)^\t\t\],?$', body, re.M | re.S)
    if not m:
        m1 = re.search(r'^\t\tsubcommands: \[(\{.*\})\],?$', body, re.M)
        if not m1:
            return None
        items = [m1.group(1)]
    else:
        # each item: "\t\t\t{ ... }," on one line or "\t\t\t{\n ... \n\t\t\t},"
        items = re.findall(r'^\t\t\t\{(.*?)\},?$', m.group(1), re.M | re.S)
    out = []
    for it in items:
        sub = {}
        for key in ("name", "description", "usage"):
            mm = re.search(key + r': ' + STR, it)
            if mm:
                sub[key] = js_string(mm.group(1))
        if "name" in sub:
            out.append(sub)
    return out


def compact_modes(root):
    out = []
    registry = os.path.join(root, "../session/compaction/registry.ts")
    if os.path.exists(registry):  # omp >= 19.4.10: COMPACT_MODES maps COMPACTION_METHOD_DEFS (value, modeDescription)
        src = open(registry, encoding="utf-8").read()
        defs = src[src.index("COMPACTION_METHOD_DEFS"):src.index("] as const;")]
        for m in re.finditer(r'\t\{\n(.*?)\n\t\},', defs, re.S):
            body = m.group(1)
            name = re.search(r'value: "([^"]+)"', body).group(1)
            desc = re.search(r'modeDescription:\s*' + STR, body).group(1)
            sub = {"name": name, "description": js_string(desc)}
            if "rejectsFocus: true" not in body:
                sub["usage"] = "[focus]"
            out.append(sub)
        return out
    src = open(os.path.join(root, "../session/compact-modes.ts"), encoding="utf-8").read()
    for m in re.finditer(r'\t\{\n\t\tname: "([^"]+)",\n\t\tdescription: ' + STR + r',\n(.*?)\n\t\},', src, re.S):
        sub = {"name": m.group(1), "description": js_string(m.group(2))}
        if "rejectsFocus: true" not in m.group(3):
            sub["usage"] = "[focus]"
        out.append(sub)
    return out


def thinking_levels(checkout):
    """CLI_THINKING_LEVELS with getConfiguredThinkingLevelMetadata(level).description."""
    # omp >= 19.3: coding-agent/src/thinking/cli-levels.ts = ["off", ...THINKING_EFFORTS, "auto"]
    path = os.path.join(checkout, "packages/coding-agent/src/thinking/levels.ts")
    if not os.path.exists(path):  # before 19.2
        path = os.path.join(checkout, "packages/tui/src/thinking.ts")
    src = open(path, encoding="utf-8").read()
    desc = {}
    for m in re.finditer(r'\[ThinkingLevel\.(\w+)\]: \{[^}]*?description: "([^"]+)"', src, re.S):
        desc[m.group(1).lower()] = m.group(2)
    for m in re.finditer(r'label: "([^"]+)",\s*description: "([^"]+)"', src):
        desc.setdefault(m.group(1), m.group(2))
    m = re.search(r'label: "auto",\s*description: "([^"]+)"', src)
    if m:
        desc["auto"] = m.group(1)
    levels = ["off", "minimal", "low", "medium", "high", "xhigh", "max", "auto"]
    cli = os.path.join(checkout, "packages/coding-agent/src/thinking/cli-levels.ts")
    effort = os.path.join(checkout, "packages/catalog/src/effort.ts")
    if os.path.exists(cli) and os.path.exists(effort):
        lm = re.search(r'CLI_THINKING_LEVELS[^=]*= \[([^\]]*)\]', open(cli, encoding="utf-8").read())
        esrc = open(effort, encoding="utf-8").read()
        enum = dict(re.findall(r'^\t(\w+) = "([^"]+)",$', esrc, re.M))

        def effort_list(name):  # `NAME ... = [Effort.X, ...OTHER]` (omp >= 19.7 spreads STANDARD_EFFORTS)
            em = re.search(name + r'[^=]*= \[([^\]]*)\]', esrc)
            out = []
            for x in (x.strip() for x in em.group(1).split(",")):
                if x.startswith("..."):
                    out += effort_list(x[3:])
                elif x:
                    out.append(enum[x.split(".")[1]])
            return out

        efforts = effort_list("THINKING_EFFORTS")
        levels = []
        for item in (x.strip() for x in lm.group(1).split(",")):
            if item == "...THINKING_EFFORTS":
                levels += efforts
            elif item:
                levels.append(json.loads(item))
    return [{"name": l, "description": desc.get(l, "")} for l in levels]


def speed_toggle(src, name, description):
    """An entry built by `speedToggle(name, description)` (omp >= 19.3), read from the helper's body."""
    m = re.search(r'^function speedToggle\(.*?^\}$', src, re.M | re.S)
    fn = m.group(0)
    entry = {"name": name}
    im = re.search(r'icon: name === "([^"]+)" \? "([^"]+)" : "([^"]+)"', fn)
    if im:
        entry["icon"] = im.group(2) if name == im.group(1) else im.group(3)
    if re.search(r'^\t\tdescription,$', fn, re.M):
        entry["description"] = description
    inline_flags(fn, entry)
    if re.search(r'^\t\tallowArgs: true', fn, re.M):
        entry["allowArgs"] = True
    if re.search(r'^\t\t\.\.\.replyHandlers\(', fn, re.M):
        entry["handle"] = True
        entry["handleTui"] = True
    return entry


def inline_flags(body, entry):
    """`inline: true` (a bare invocation runs mid-draft, omp >= 19.7) and `inlineArgumentCompleter`: the shared on/off
    toggle (`completeToggle`) or the live reasoning levels (`buildEffortArgumentCompletions`)."""
    if re.search(r'^\t\tinline: true,$', body, re.M):
        entry["inline"] = True
    m = re.search(r'^\t\tinlineArgumentCompleter: (.*),$', body, re.M)
    if m:
        kinds = {"() => completeToggle": "toggle", "buildEffortArgumentCompletions": "effort"}
        if m.group(1) not in kinds:
            raise SystemExit("unsupported inlineArgumentCompleter: " + m.group(1))
        entry["inlineArguments"] = kinds[m.group(1)]


def const_string(src, ident):
    m = re.search(r'^const ' + ident + r' = ' + STR + ';', src, re.M)
    return js_string(m.group(1)) if m else None


def mapped_subcommands(src, body):
    """`subcommands: TABLE.map(({ name, description }) => ({ name, description, usage: "..." }))` (/sampling)."""
    m = re.search(r'^\t\tsubcommands: ([A-Z][A-Z0-9_]*)\.map\(\(\{ name, description \}\) => \(\{\n(.*?)^\t\t\}\)\),$',
                  body, re.M | re.S)
    if not m:
        return None
    usage = re.search(r'^\t\t\tusage: ' + STR + r',?$', m.group(2), re.M)
    table = re.search(r'^const ' + m.group(1) + r' = \[\n(.*?)^\]', src, re.M | re.S)
    if not table:
        raise SystemExit("subcommands: table " + m.group(1) + " not found")
    out = []
    # each row: "\t{ ... }," on one line or "\t{\n ... \n\t},"; name and description are string literals
    for row in re.findall(r'^\t\{(.*?)\},?$', table.group(1), re.M | re.S):
        name = re.search(r'\bname: ' + STR, row)
        desc = re.search(r'\bdescription: ' + STR, row)
        if not name or not desc:
            raise SystemExit("subcommands: unsupported row in " + m.group(1))
        sub = {"name": js_string(name.group(1)), "description": js_string(desc.group(1))}
        if usage:
            sub["usage"] = js_string(usage.group(1))
        out.append(sub)
    return out


def main():
    checkout = sys.argv[1]
    root = os.path.join(checkout, "packages/coding-agent/src/slash-commands")
    out = []
    for name in ORDER:
        src = open(os.path.join(root, name), encoding="utf-8").read()
        # the exported command arrays only: top-level tables (SAMPLING_PARAMETERS) hold objects too
        arrays = re.findall(r'^export const \w+: ReadonlyArray<SlashCommandSpec> = \[\n(.*?)^\];$', src, re.M | re.S)
        if not arrays:
            raise SystemExit(name + ": no exported SlashCommandSpec array")
        # top-level items: "\t{\n" ... "\n\t}," objects and "\tspeedToggle(...)," calls
        item_re = r'^\t\{\n(.*?)^\t\},?$|^\tspeedToggle\("([^"]+)", ' + STR + r'\),$'
        for m in (m for arr in arrays for m in re.finditer(item_re, arr, re.M | re.S)):
            if m.group(2):
                out.append(speed_toggle(src, m.group(2), js_string(m.group(3))))
                continue
            body = m.group(1)
            cname = str_value(body, "name")
            if not cname:
                continue
            entry = {"name": cname}
            aliases = re.search(r'^\t\taliases: \[([^\]]*)\]', body, re.M)
            if aliases:
                entry["aliases"] = [json.loads(a.strip()) for a in aliases.group(1).split(",") if a.strip()]
            icon = str_value(body, "icon")
            if icon:
                entry["icon"] = icon
            desc = str_value(body, "description")
            if desc is None:
                desc = getter_description(body)
            if desc is not None:
                entry["description"] = desc
            inline_flags(body, entry)
            for key in ("acpDescription", "inlineHint", "acpInputHint"):
                v = str_value(body, key)
                if v is None:
                    v = ident_value(src, body, key)
                if v is not None:
                    entry[key] = v
            if re.search(r'^\t\tallowArgs: true', body, re.M):
                entry["allowArgs"] = True
            if re.search(r'^\t\tallowFileArgs: false', body, re.M):
                entry["allowFileArgs"] = False
            hf = re.search(r'^\t\thostFeature: "([a-z]+)"', body, re.M)
            if hf:
                entry["hostFeature"] = hf.group(1)
            if re.search(r'^\t\tsubcommandOptional: true', body, re.M):
                entry["subcommandOptional"] = True
            if re.search(r'^\t\tsubcommands: COMPACT_MODES', body, re.M):
                entry["subcommands"] = compact_modes(root)
                if "acpInputHint: compactInputHint(" in body:
                    entry["acpInputHint"] = "[%s] [focus]" % "|".join(m["name"] for m in entry["subcommands"])
            elif re.search(r'^\t\tsubcommands: CLI_THINKING_LEVELS', body, re.M):
                entry["subcommands"] = thinking_levels(checkout)
            elif (mapped := mapped_subcommands(src, body)) is not None:
                entry["subcommands"] = mapped
            else:
                subs = parse_subcommands(body)
                if subs:
                    entry["subcommands"] = subs
            replies = re.search(r'^\t\t\.\.\.replyHandlers\(', body, re.M)
            if replies or re.search(r'^\t\thandle(:|\()', body, re.M):
                entry["handle"] = True
            if replies or re.search(r'^\t\thandleTui(:|\()', body, re.M):
                entry["handleTui"] = True
            out.append(entry)
    json.dump(out, sys.stdout, ensure_ascii=False, indent=1)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
